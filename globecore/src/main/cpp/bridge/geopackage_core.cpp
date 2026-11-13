// geopackage_core.cpp —— GeoPackage 工程数据读/整写/增量写的平台无关核心（0.4.0.4 鸿蒙配套）。
//
// 读/整写逻辑从 bridge/geopackage_io.cpp 原样抽取（函数改为 gcbridge 导出，行为零变化，
// JSON 逐字节同构）；增量 DML 按 Android 侧 GeoPackageDml.kt 逐一移植为 GDAL 实现。
// 不直接 #include <sqlite3.h>、不依赖 sqlite3 符号——一切走 GDAL（OGRLayer
// CreateFeature/GetFeature/SetFeature/DeleteFeature + GDALDataset::ExecuteSQL 透传）。
// 本文件仅纳入鸿蒙构建（Android 侧 geopackage_io.cpp / GeoPackageDml.kt 不动）。
#include <string>
#include <vector>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <climits>
#include <algorithm>

#include "gdal/ogrsf_frmts.h"
#include "gdal/gdal_priv.h"
#include "gdal/cpl_error.h"

#include "util/JsonParser.h"
#include "util/Log.h"

#include "geopackage_core.h"

using globecore::JsonValue;
using globecore::parseJson;

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

// ---- JSON 转义（输出侧，复用 geopackage_io.cpp 原样实现）----

static void jsonEscape(std::string &out, const char *s) {
    if (s == nullptr) return;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char) *p;
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char) c;
                }
        }
    }
}

// ---- JSON 读取辅助（解析侧）----

static std::string jsonStr(const JsonValue &v, const char *key) {
    const JsonValue &f = v.at(key);
    return f.isString() ? f.strVal : std::string();
}

static long long jsonInt(const JsonValue &v, const char *key, long long def = 0) {
    const JsonValue &f = v.at(key);
    return f.isNumber() ? (long long) f.numVal : def;
}

static bool jsonBool(const JsonValue &v, const char *key, bool def = false) {
    const JsonValue &f = v.at(key);
    return f.isBool() ? f.boolVal : def;
}

/** 解析 [[lon,lat,alt],...] 点列 */
static void jsonPoints(const JsonValue &v, std::vector<double> &out) {
    const JsonValue &pts = v.at("points");
    if (!pts.isArray()) return;
    for (const JsonValue &pt : pts.arr) {
        if (!pt.isArray() || pt.arr.size() < 2) continue;
        out.push_back(pt.at(0).numVal);
        out.push_back(pt.at(1).numVal);
        const JsonValue &z = pt.at(2);
        out.push_back(z.isNumber() ? z.numVal : 0.0);
    }
}

/** JsonValue → JSON 字符串（用于 survey_plots.attributes / photos.attachments 原样存取） */
static void writeJsonValue(std::string &out, const JsonValue &v) {
    switch (v.type) {
        case JsonValue::Type::Null:
            out += "null";
            break;
        case JsonValue::Type::Bool:
            out += v.boolVal ? "true" : "false";
            break;
        case JsonValue::Type::Number: {
            char buf[40];
            double d = v.numVal;
            if (d == std::floor(d) && std::fabs(d) < 1e15) {
                snprintf(buf, sizeof(buf), "%lld", (long long) d);
            } else {
                snprintf(buf, sizeof(buf), "%.10g", d);
            }
            out += buf;
            break;
        }
        case JsonValue::Type::String:
            out += '"';
            jsonEscape(out, v.strVal.c_str());
            out += '"';
            break;
        case JsonValue::Type::Array:
            out += '[';
            for (size_t i = 0; i < v.arr.size(); i++) {
                if (i) out += ',';
                writeJsonValue(out, v.arr[i]);
            }
            out += ']';
            break;
        case JsonValue::Type::Object:
            out += '{';
            {
                bool first = true;
                for (const auto &kv : v.obj) {
                    if (!first) out += ',';
                    first = false;
                    out += '"';
                    jsonEscape(out, kv.first.c_str());
                    out += "\":";
                    writeJsonValue(out, kv.second);
                }
            }
            out += '}';
            break;
    }
}

// ---- OGR 字段写入辅助 ----

static void setFieldStr(OGRFeature *feat, const char *name, const std::string &val) {
    if (val.empty()) return; // 空串视为未设置（对应 Kotlin null）
    feat->SetField(name, val.c_str());
}

static void setFieldInt(OGRFeature *feat, const char *name, long long val) {
    feat->SetField(name, (GIntBig) val);
}

static void setFieldBool(OGRFeature *feat, const char *name, bool val) {
    feat->SetField(name, val ? 1 : 0);
}

/** 更新侧字符串列：空串写 NULL（对齐 Kotlin putStr；新建侧 setFieldStr 空串跳过不建列值） */
static void setUpdateStr(OGRFeature *feat, const char *name, const std::string &val) {
    int idx = feat->GetFieldIndex(name);
    if (idx < 0) return;
    if (val.empty()) feat->SetFieldNull(idx);
    else feat->SetField(idx, val.c_str());
}

// ---- OGR 几何构建 ----

static OGRLineString *pointsToLine(const std::vector<double> &pts) {
    auto *line = new OGRLineString();
    for (size_t i = 0; i + 2 < pts.size(); i += 3) {
        line->addPoint(pts[i], pts[i + 1], pts[i + 2]);
    }
    return line;
}

static OGRPolygon *pointsToPolygon(const std::vector<double> &pts) {
    auto *poly = new OGRPolygon();
    auto *ring = new OGRLinearRing();
    for (size_t i = 0; i + 2 < pts.size(); i += 3) {
        ring->addPoint(pts[i], pts[i + 1], pts[i + 2]);
    }
    ring->closeRings(); // 自动补首点闭合（OGR 面要求）
    poly->addRingDirectly(ring);
    return poly;
}

// ---- 表创建 ----

static OGRSpatialReference *makeWgs84() {
    auto *srs = new OGRSpatialReference();
    srs->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    srs->SetWellKnownGeogCS("WGS84");
    return srs;
}

static void createLayerFields(OGRLayer *layer, const std::vector<std::pair<const char *, OGRFieldType>> &fields) {
    for (size_t i = 0; i < fields.size(); i++) {
        OGRFieldDefn fd(fields[i].first, fields[i].second);
        // 文本字段长度统一 255（ArcMap 10.8 读侧声明口径；SQLite 不校验 TEXT(n)，不影响实际存储）
        if (fields[i].second == OFTString) fd.SetWidth(255);
        layer->CreateField(&fd);
    }
}

// ---- 建空间索引（鸿蒙专属口径，与 Android 侧 geopackage_io.cpp 有意分歧）----

/**
 * ArcMap 10.8 的 GUI（拖入出图 / 属性表枚举 OID）是**经 rtree 空间索引**读要素的：缺索引时
 * TOC 仍出层，但属性表报「从表中读取 OID 时出错。已停止读取行」、地图空白。arcpy SearchCursor
 * 走全表扫描不依赖索引，故此前 arcpy 复验全绿并未覆盖 GUI 这条路径（实测补建 rtree 后 GUI 正常）。
 * 因此鸿蒙建库必须带 rtree（SPATIAL_INDEX=YES，即 GDAL 默认）。
 *
 * 这与 Android 侧相反：Android 增量写走框架 SQLiteDatabase，没有 GDAL 的 ST_IsEmpty/ST_MinX/...
 * 函数，rtree 触发器编译即失败、写入静默丢数据（0.4.1.x 现场事故），故 Android 仍 SPATIAL_INDEX=NO。
 * 鸿蒙增量 DML 全程走 native GDAL，ST_* 在 GPKG 连接上已注册，GDAL 标准 rtree 触发器可正常维护，
 * 索引安全且必需。两端产物不再逐字一致（鸿蒙多 rtree 虚拟表/触发器/gpkg_extensions 登记），是有意为之。
 * 存量 rtree-free 工程由 gpkgPrepareSchema → healSpatialIndex 开库一次性补建（见下）。
 */
static char **spatialIndexOptions() {
    static char *kSpatialIndexOn[] = {const_cast<char *>("SPATIAL_INDEX=YES"), nullptr};
    return kSpatialIndexOn;
}

static void padPointExtents(GDALDataset *ds);      // 定义在 execSql 之后（点层四至写外扩实心框，见彼处注释）
static std::string sqlQuote(const std::string &s);

// ---- 按几何类型分表（拆表，与 Android 侧逐字同口径）----

/**
 * 量测/样地一张表混存点线面时，gpkg_geometry_columns 只能声明 GEOMETRY，
 * ArcMap 10.8 的 Describe.shapeType 按**首个要素**猜类型，其余类型的要素被吞
 * （实测 3 条量测只出 1 条、面样地整层丢）；空表判成 Any，游标报「不支持此几何类型」、
 * 要素转要素类报 ERROR 000210。故按类型拆表，每张表只存一种几何并写实类型。
 * 读侧对老库的单表 measures/survey_plots 仍兼容（见 readGeoPackage）。
 */
static const char *measureTableOf(const std::string &type) {
    if (type == "point") return "measures_point";
    if (type == "area" || type == "polygon") return "measures_polygon";
    // distance / line / angle 及未知类型一律按线
    return "measures_line";
}

static const char *surveyTableOf(const std::string &plotType) {
    return plotType == "point" ? "survey_point" : "survey_polygon";
}

/**
 * 按声明类型构造几何。点列不足以构成该类型时返回 nullptr（该要素写空几何），
 * **绝不把异型几何塞进写实类型的层**——OGR 会拒绝 SetGeometry，整条要素静默丢失。
 */
static OGRGeometry *buildMeasureGeom(const std::string &type, const std::vector<double> &pts) {
    if (type == "point")
        return pts.size() >= 3 ? new OGRPoint(pts[0], pts[1], pts[2]) : nullptr;
    if (type == "area" || type == "polygon")
        return pts.size() >= 9 ? pointsToPolygon(pts) : nullptr;   // 面至少 3 个拐点
    return pts.size() >= 6 ? pointsToLine(pts) : nullptr;          // 线至少 2 点
}

static OGRGeometry *buildSurveyGeom(const std::string &plotType, const std::vector<double> &pts) {
    if (plotType == "point")
        return pts.size() >= 3 ? new OGRPoint(pts[0], pts[1], pts[2]) : nullptr;
    return pts.size() >= 9 ? pointsToPolygon(pts) : nullptr;
}

namespace gcbridge {

/**
 * 创建 GeoPackage 文件并写入工程数据（tmp+rename 原子替换，与 Android 写侧同一实现）。
 * 表结构（空间表按几何类型拆分，每层 gpkg_geometry_columns 写实类型，ArcGIS/QGIS 可靠识别）：
 *   - tracks:           LineString, name, date, color, hidden, line_width
 *   - measures_point:   Point, name, date, type, result, remark, color, hidden, closed, line_width
 *   - measures_line:    LineString, 同上
 *   - measures_polygon: Polygon, 同上
 *   - photos:           Point, name, photo_path, photo_data, timestamp, attachments(JSON), visible, group_id, remark
 *   - media_groups:     (非空间) name, created_time, visible（fid 即 id）
 *   - survey_point:     Point, name, plot_type, attributes(JSON)
 *   - survey_polygon:   Polygon, 同上
 *   - project_meta:     key, value
 *   - layer_refs:       layer_path
 * 老库的 measures / survey_plots 混装单表不再创建；读取侧仍兼容（见 readGeoPackage），
 * 原地迁移见本文件 gpkgPrepareSchema（与 Android GeoPackageDml.prepareSchema 同口径）。
 */
bool writeGeoPackage(const std::string &filePath, const std::string &projectJson) {
    GDALAllRegister();

    // 解析工程 JSON（失败则只建空表结构）
    JsonValue root = parseJson(projectJson);
    if (!root.isObject()) {
        LOGE("工程 JSON 解析失败: %s", filePath.c_str());
    }

    // 原子写：先写 <path>.tmp 临时文件，全部成功后 rename 原子替换正式文件；
    // 中途失败/进程被杀只留 .tmp 残片，正式工程文件（唯一副本）不受影响
    const std::string tmpPath = filePath + ".tmp";
    remove(tmpPath.c_str());

    // 创建 GeoPackage 数据集
    GDALDriver *driver = GetGDALDriverManager()->GetDriverByName("GPKG");
    if (driver == nullptr) {
        LOGE("GPKG 驱动未注册");
        return false;
    }

    GDALDataset *ds = driver->Create(tmpPath.c_str(), 0, 0, 0, GDT_Unknown, nullptr);
    if (ds == nullptr) {
        LOGE("GeoPackage 创建失败: %s", filePath.c_str());
        return false;
    }

    // ---- tracks 图层 ----
    {
        OGRSpatialReference *srs = makeWgs84();
        // 几何均为三维（点列含 alt）：必须建 25D 层，否则 gpkg_geometry_columns.z 落成 0，与实际 blob 不符
        OGRLayer *layer = ds->CreateLayer("tracks", srs, wkbLineString25D, spatialIndexOptions());
        srs->Release();
        if (layer != nullptr) {
            createLayerFields(layer, {
                    {"name",       OFTString},
                    {"date",       OFTString},
                    {"color",      OFTString},
                    {"hidden",     OFTInteger},
                    {"line_width", OFTInteger},
            });

            const JsonValue &tracks = root.at("tracks");
            if (tracks.isArray()) {
                for (const JsonValue &t : tracks.arr) {
                    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                    const long long recId = jsonInt(t, "id", 0);
                    if (recId > 0) feat->SetFID((GIntBig) recId);  // 持久化记录 id：重写不重编号（分组引用/Media 目录按 id 命名）
                    setFieldStr(feat, "name", jsonStr(t, "name"));
                    setFieldStr(feat, "date", jsonStr(t, "date"));
                    setFieldStr(feat, "color", jsonStr(t, "color"));
                    setFieldBool(feat, "hidden", jsonBool(t, "hidden"));
                    setFieldInt(feat, "line_width", jsonInt(t, "lineWidth", 3));
                    std::vector<double> pts;
                    jsonPoints(t, pts);
                    feat->SetGeometryDirectly(pointsToLine(pts));
                    if (layer->CreateFeature(feat) != OGRERR_NONE) {
                        LOGE("tracks 要素写入失败");
                    }
                    OGRFeature::DestroyFeature(feat);
                }
            }
        }
    }

    // ---- measures 分表（measures_point / measures_line / measures_polygon）----
    {
        struct MeasureSlot {
            const char *table;
            OGRwkbGeometryType gtype;
            OGRLayer *layer;
        };
        MeasureSlot slots[] = {
                {"measures_point",   wkbPoint25D,      nullptr},
                {"measures_line",    wkbLineString25D, nullptr},
                {"measures_polygon", wkbPolygon25D,    nullptr},
        };
        OGRSpatialReference *srs = makeWgs84();
        for (MeasureSlot &s : slots) {
            // 三张层一律建（当前无该型要素时为空层）：写实类型后空层在 ArcMap 里 shapeType
            // 仍来自 gpkg_geometry_columns，不像老版空 GEOMETRY 表判成 Any 而不可用。
            s.layer = ds->CreateLayer(s.table, srs, s.gtype, spatialIndexOptions());
            if (s.layer == nullptr) {
                LOGE("CreateLayer %s 失败", s.table);
                continue;
            }
            createLayerFields(s.layer, {
                    {"name",       OFTString},
                    {"date",       OFTString},
                    {"type",       OFTString},
                    {"result",     OFTString},
                    {"remark",     OFTString},
                    {"color",      OFTString},
                    {"hidden",     OFTInteger},
                    {"closed",     OFTInteger},
                    {"line_width", OFTInteger},
            });
        }
        srs->Release();

        const JsonValue &measures = root.at("measures");
        if (measures.isArray()) {
            for (const JsonValue &m : measures.arr) {
                const std::string type = jsonStr(m, "type");
                OGRLayer *layer = nullptr;
                for (MeasureSlot &s : slots)
                    if (strcmp(s.table, measureTableOf(type)) == 0) layer = s.layer;
                if (layer == nullptr) continue;

                OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                const long long recId = jsonInt(m, "id", 0);
                if (recId > 0) feat->SetFID((GIntBig) recId);
                setFieldStr(feat, "name", jsonStr(m, "name"));
                setFieldStr(feat, "date", jsonStr(m, "date"));
                setFieldStr(feat, "type", type);
                setFieldStr(feat, "result", jsonStr(m, "result"));
                setFieldStr(feat, "remark", jsonStr(m, "remark"));
                setFieldStr(feat, "color", jsonStr(m, "color"));
                setFieldBool(feat, "hidden", jsonBool(m, "hidden"));
                setFieldBool(feat, "closed", jsonBool(m, "closed"));
                setFieldInt(feat, "line_width", jsonInt(m, "lineWidth", 3));

                std::vector<double> pts;
                jsonPoints(m, pts);
                OGRGeometry *geom = buildMeasureGeom(type, pts);
                if (geom != nullptr) feat->SetGeometryDirectly(geom);
                if (layer->CreateFeature(feat) != OGRERR_NONE) {
                    LOGE("%s 要素写入失败", layer->GetName());
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
    }

    // ---- photos 图层 ----
    // photo_data BLOB：主照片本体随工程入库（分享单文件自包含）。
    // 写入优先级：photo_path 文件存在 → 读文件；文件缺失 → 从旧库（替换前的 filePath）
    // 同 fid 继承 BLOB（本体被清理后数据仍在）；两者皆无 → NULL。
    // 旧库只读打开，与 .tmp 新建互不冲突。
    {
        OGRLayer *legacyPhotos = nullptr;
        GDALDataset *legacyDs = nullptr;
        if (!filePath.empty()) {
            GDALDataset *probe = static_cast<GDALDataset *>(
                    GDALOpenEx(filePath.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
            if (probe != nullptr) {
                legacyPhotos = probe->GetLayerByName("photos");
                if (legacyPhotos != nullptr) {
                    legacyDs = probe;  // 保持打开直到写完
                } else {
                    GDALClose(probe);
                }
            }
        }

        OGRSpatialReference *srs = makeWgs84();
        // 拍照点位几何带 alt：同 tracks，建 25D 层让 z 声明正确
        OGRLayer *layer = ds->CreateLayer("photos", srs, wkbPoint25D, spatialIndexOptions());
        srs->Release();
        if (layer != nullptr) {
            createLayerFields(layer, {
                    {"name",        OFTString},
                    {"photo_path",  OFTString},
                    {"photo_data",  OFTBinary},
                    {"timestamp",   OFTInteger64},
                    {"attachments", OFTString},
                    {"visible",     OFTInteger},
                    {"group_id",    OFTInteger64},
                    {"remark",      OFTString},
            });

            const JsonValue &photos = root.at("photos");
            if (photos.isArray()) {
                for (const JsonValue &p : photos.arr) {
                    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                    const long long recId = jsonInt(p, "id", 0);
                    if (recId > 0) feat->SetFID((GIntBig) recId);
                    setFieldStr(feat, "name", jsonStr(p, "name"));
                    setFieldStr(feat, "remark", jsonStr(p, "remark"));
                    setFieldInt(feat, "timestamp", jsonInt(p, "timestamp"));
                    // attachments 数组整体序列化为 JSON 字符串存列；
                    // photo_path 列继续写入（= 首个附件 path），供 QGIS 直接查看主照片
                    std::string mainPath;
                    const JsonValue &atts = p.at("attachments");
                    if (atts.isArray() && !atts.arr.empty()) {
                        std::string attsJson;
                        writeJsonValue(attsJson, atts);
                        setFieldStr(feat, "attachments", attsJson);
                        mainPath = jsonStr(atts.arr[0], "path");
                        setFieldStr(feat, "photo_path", mainPath);
                    }
                    // 主照片 BLOB：文件本体优先，缺失时从旧库同 fid 继承
                    std::vector<GByte> blob;
                    if (!mainPath.empty()) {
                        std::ifstream f(mainPath, std::ios::binary);
                        if (f) {
                            f.seekg(0, std::ios::end);
                            std::streamoff sz = f.tellg();
                            if (sz > 0) {
                                blob.resize(static_cast<size_t>(sz));
                                f.seekg(0, std::ios::beg);
                                f.read(reinterpret_cast<char *>(blob.data()), sz);
                                blob.resize(static_cast<size_t>(f.gcount()));
                            }
                        }
                    }
                    if (!blob.empty()) {
                        feat->SetField(layer->GetLayerDefn()->GetFieldIndex("photo_data"),
                                       (int) blob.size(), blob.data());
                    } else if (legacyPhotos != nullptr && recId > 0) {
                        OGRFeature *old = legacyPhotos->GetFeature((GIntBig) recId);
                        if (old != nullptr) {
                            int bi = old->GetFieldIndex("photo_data");
                            if (bi >= 0 && !old->IsFieldNull(bi)) {
                                int oldSize = 0;
                                GByte *oldData = old->GetFieldAsBinary(bi, &oldSize);
                                if (oldData != nullptr && oldSize > 0) {
                                    feat->SetField(layer->GetLayerDefn()->GetFieldIndex("photo_data"),
                                                   oldSize, oldData);
                                }
                            }
                            OGRFeature::DestroyFeature(old);
                        }
                    }
                    setFieldBool(feat, "visible", jsonBool(p, "visible", true));
                    setFieldInt(feat, "group_id", jsonInt(p, "groupId", -1));
                    double lon = p.at("lon").numVal;
                    double lat = p.at("lat").numVal;
                    double alt = p.at("alt").numVal;
                    feat->SetGeometryDirectly(new OGRPoint(lon, lat, alt));
                    if (layer->CreateFeature(feat) != OGRERR_NONE) {
                        LOGE("photos 要素写入失败");
                    }
                    OGRFeature::DestroyFeature(feat);
                }
            }
        }
        if (legacyDs != nullptr) GDALClose(legacyDs);
    }

    // ---- media_groups 图层（非空间表，fid 即 id）----
    {
        OGRLayer *layer = ds->CreateLayer("media_groups", nullptr, wkbNone, nullptr);
        if (layer != nullptr) {
            createLayerFields(layer, {
                    {"name",         OFTString},
                    {"created_time", OFTInteger64},
                    {"visible",      OFTInteger},
            });

            const JsonValue &groups = root.at("mediaGroups");
            if (groups.isArray()) {
                for (const JsonValue &g : groups.arr) {
                    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                    const long long recId = jsonInt(g, "id", 0);
                    if (recId > 0) feat->SetFID((GIntBig) recId);
                    setFieldStr(feat, "name", jsonStr(g, "name"));
                    setFieldInt(feat, "created_time", jsonInt(g, "createdTime"));
                    setFieldBool(feat, "visible", jsonBool(g, "visible", true));
                    if (layer->CreateFeature(feat) != OGRERR_NONE) {
                        LOGE("media_groups 要素写入失败");
                    }
                    OGRFeature::DestroyFeature(feat);
                }
            }
        }
    }

    // ---- survey_plots 分表（survey_point / survey_polygon）----
    {
        struct SurveySlot {
            const char *table;
            OGRwkbGeometryType gtype;
            OGRLayer *layer;
        };
        SurveySlot slots[] = {
                {"survey_point",   wkbPoint25D,   nullptr},
                {"survey_polygon", wkbPolygon25D, nullptr},
        };
        OGRSpatialReference *srs = makeWgs84();
        for (SurveySlot &s : slots) {
            s.layer = ds->CreateLayer(s.table, srs, s.gtype, spatialIndexOptions());
            if (s.layer == nullptr) {
                LOGE("CreateLayer %s 失败", s.table);
                continue;
            }
            createLayerFields(s.layer, {
                    {"name",       OFTString},
                    {"plot_type",  OFTString},
                    {"attributes", OFTString},
            });
        }
        srs->Release();

        const JsonValue &plots = root.at("surveyPlots");
        if (plots.isArray()) {
            for (const JsonValue &s : plots.arr) {
                const std::string plotType = jsonStr(s, "plotType");
                OGRLayer *layer = nullptr;
                for (SurveySlot &sl : slots)
                    if (strcmp(sl.table, surveyTableOf(plotType)) == 0) layer = sl.layer;
                if (layer == nullptr) continue;

                OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                const long long recId = jsonInt(s, "id", 0);
                if (recId > 0) feat->SetFID((GIntBig) recId);
                setFieldStr(feat, "name", jsonStr(s, "name"));
                setFieldStr(feat, "plot_type", plotType);
                const JsonValue &attrs = s.at("attributes");
                if (attrs.type != JsonValue::Type::Null) {
                    std::string attrsJson;
                    writeJsonValue(attrsJson, attrs);
                    setFieldStr(feat, "attributes", attrsJson);
                }

                std::vector<double> pts;
                jsonPoints(s, pts);
                OGRGeometry *geom = buildSurveyGeom(plotType, pts);
                if (geom != nullptr) feat->SetGeometryDirectly(geom);
                if (layer->CreateFeature(feat) != OGRERR_NONE) {
                    LOGE("%s 要素写入失败", layer->GetName());
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
    }

    // ---- project_meta 图层（非空间表）----
    {
        OGRLayer *layer = ds->CreateLayer("project_meta", nullptr, wkbNone, nullptr);
        if (layer != nullptr) {
            createLayerFields(layer, {
                    {"key",   OFTString},
                    {"value", OFTString},
            });

            auto writeMeta = [layer](const char *key, const std::string &value) {
                if (value.empty()) return;
                OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                feat->SetField("key", key);
                feat->SetField("value", value.c_str());
                layer->CreateFeature(feat);
                OGRFeature::DestroyFeature(feat);
            };
            writeMeta("name", jsonStr(root, "name"));
            writeMeta("description", jsonStr(root, "description"));
            writeMeta("srs", jsonStr(root, "srs"));
            writeMeta("createTime", std::to_string(jsonInt(root, "createTime")));
            writeMeta("updateTime", std::to_string(jsonInt(root, "updateTime")));
        }
    }

    // ---- layer_refs 图层（非空间表）----
    {
        OGRLayer *layer = ds->CreateLayer("layer_refs", nullptr, wkbNone, nullptr);
        if (layer != nullptr) {
            createLayerFields(layer, {
                    {"layer_path", OFTString},
            });

            const JsonValue &refs = root.at("layerRefs");
            if (refs.isArray()) {
                for (const JsonValue &r : refs.arr) {
                    if (!r.isString() || r.strVal.empty()) continue;
                    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
                    feat->SetField("layer_path", r.strVal.c_str());
                    layer->CreateFeature(feat);
                    OGRFeature::DestroyFeature(feat);
                }
            }
        }
    }

    // 零面积四至退回 NULL：单个点要素（或南北向退化的线）经 GDAL 自动写四至后 min_x≈max_x、
    // min_y≈max_y，ArcMap 10.8 GUI 首屏按四至做空间枚举读不到 OID，属性表空白。退化判定用
    // <1e-9 度容差而非严格相等——单点坐标经 float 往返会差 ~1e-14，严格相等永不成立。
    // 这里只兜无面积的非点层；点层紧接着由 padPointExtents 统一改写成外扩实心框。
    {
        CPLErrorReset();
        OGRLayer *fixRes = ds->ExecuteSQL(
                "UPDATE gpkg_contents SET min_x=NULL, max_x=NULL, min_y=NULL, max_y=NULL"
                " WHERE data_type='features' AND min_x IS NOT NULL"
                " AND abs(max_x - min_x) < 1e-9 AND abs(max_y - min_y) < 1e-9",
                nullptr, "SQLITE");
        if (fixRes != nullptr) ds->ReleaseResultSet(fixRes);
    }

    padPointExtents(ds);

    GDALClose(ds);
    // POSIX rename 原子替换已存在目标；失败时保留 .tmp 供排查，正式文件仍是上次完整副本
    if (rename(tmpPath.c_str(), filePath.c_str()) != 0) {
        LOGE("GeoPackage 替换正式文件失败（.tmp 已保留）: %s -> %s", tmpPath.c_str(), filePath.c_str());
        return false;
    }
    LOGI("GeoPackage 写入成功: %s", filePath.c_str());
    return true;
}

} // namespace gcbridge

// ---- GeoPackage 读取 ----

// ---- OGR 字段读取辅助 ----

static std::string getFieldStr(OGRFeature *feat, const char *name) {
    int idx = feat->GetFieldIndex(name);
    if (idx < 0 || !feat->IsFieldSet(idx) || feat->IsFieldNull(idx)) return "";
    return feat->GetFieldAsString(idx);
}

static long long getFieldInt(OGRFeature *feat, const char *name) {
    int idx = feat->GetFieldIndex(name);
    if (idx < 0 || !feat->IsFieldSet(idx) || feat->IsFieldNull(idx)) return 0;
    return (long long) feat->GetFieldAsInteger64(idx);
}

/** 带默认值的整列读取：旧版 gpkg 缺列时回默认值（读侧兼容） */
static long long getFieldIntDef(OGRFeature *feat, const char *name, long long def) {
    int idx = feat->GetFieldIndex(name);
    if (idx < 0 || !feat->IsFieldSet(idx) || feat->IsFieldNull(idx)) return def;
    return (long long) feat->GetFieldAsInteger64(idx);
}

// ---- JSON 输出辅助 ----

static void outStrField(std::string &out, const char *key, const std::string &value, bool &first) {
    if (value.empty()) return; // 空字段跳过（Kotlin 侧 optString 有兜底）
    if (!first) out += ",";
    first = false;
    out += "\"";
    out += key;
    out += "\":\"";
    jsonEscape(out, value.c_str());
    out += "\"";
}

static void outIntField(std::string &out, const char *key, long long value, bool &first) {
    if (!first) out += ",";
    first = false;
    out += "\"";
    out += key;
    out += "\":";
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", value);
    out += buf;
}

static void outDoubleField(std::string &out, const char *key, double value, bool &first) {
    if (!first) out += ",";
    first = false;
    out += "\"";
    out += key;
    out += "\":";
    char buf[48];
    snprintf(buf, sizeof(buf), "%.8f", value);
    out += buf;
}

static void outBoolField(std::string &out, const char *key, bool value, bool &first) {
    if (!first) out += ",";
    first = false;
    out += "\"";
    out += key;
    out += "\":";
    out += value ? "true" : "false";
}

/** 输出线/环点列为 [[x,y,z],...]；skipClosingDup=true 时去掉与首点重合的末点（面闭合环） */
static void outLinePoints(std::string &out, const OGRLineString *line, bool skipClosingDup) {
    out += "[";
    int n = line->getNumPoints();
    if (skipClosingDup && n > 1 &&
        line->getX(0) == line->getX(n - 1) && line->getY(0) == line->getY(n - 1)) {
        n--;
    }
    for (int i = 0; i < n; i++) {
        if (i) out += ",";
        char buf[128];
        snprintf(buf, sizeof(buf), "[%.8f,%.8f,%.3f]",
                 line->getX(i), line->getY(i), line->getZ(i));
        out += buf;
    }
    out += "]";
}

/** 通用几何 → points 数组（Point→单点；Line→点列；Polygon→外环去闭合点） */
static void outGeomPoints(std::string &out, const OGRGeometry *geom) {
    if (geom == nullptr) {
        out += "[]";
        return;
    }
    switch (wkbFlatten(geom->getGeometryType())) {
        case wkbPoint: {
            auto *pt = (const OGRPoint *) geom;
            char buf[128];
            snprintf(buf, sizeof(buf), "[[%.8f,%.8f,%.3f]]", pt->getX(), pt->getY(), pt->getZ());
            out += buf;
            break;
        }
        case wkbLineString:
            outLinePoints(out, (const OGRLineString *) geom, false);
            break;
        case wkbPolygon: {
            auto *poly = (const OGRPolygon *) geom;
            const OGRLinearRing *ring = poly->getExteriorRing();
            if (ring != nullptr) {
                outLinePoints(out, ring, true);
            } else {
                out += "[]";
            }
            break;
        }
        default:
            out += "[]";
            break;
    }
}

/** 读取指定图层，逐要素输出 JSON 数组元素（first 跨要素维护逗号） */
static void readSpatialLayer(GDALDataset *ds, const char *layerName, std::string &out,
                             bool &firstElem, const char *kind) {
    OGRLayer *layer = ds->GetLayerByName(layerName);
    if (layer == nullptr) return;

    layer->ResetReading();
    OGRFeature *feat;
    while ((feat = layer->GetNextFeature()) != nullptr) {
        if (!firstElem) out += ",";
        firstElem = false;
        out += "{";

        bool first = true;
        outIntField(out, "id", (long long) feat->GetFID(), first);
        outStrField(out, "name", getFieldStr(feat, "name"), first);

        if (strcmp(kind, "tracks") == 0) {
            outStrField(out, "date", getFieldStr(feat, "date"), first);
            outStrField(out, "color", getFieldStr(feat, "color"), first);
            outBoolField(out, "hidden", getFieldInt(feat, "hidden") != 0, first);
            outIntField(out, "lineWidth", getFieldIntDef(feat, "line_width", 3), first);
        } else if (strcmp(kind, "measures") == 0) {
            outStrField(out, "date", getFieldStr(feat, "date"), first);
            outStrField(out, "type", getFieldStr(feat, "type"), first);
            outStrField(out, "result", getFieldStr(feat, "result"), first);
            outStrField(out, "remark", getFieldStr(feat, "remark"), first);
            outStrField(out, "color", getFieldStr(feat, "color"), first);
            outBoolField(out, "hidden", getFieldInt(feat, "hidden") != 0, first);
            outBoolField(out, "closed", getFieldInt(feat, "closed") != 0, first);
            outIntField(out, "lineWidth", getFieldIntDef(feat, "line_width", 3), first);
        } else if (strcmp(kind, "photos") == 0) {
            // photos 的 lon/lat/alt 由几何提取（下方单独处理）
            long long ts = getFieldInt(feat, "timestamp");
            outIntField(out, "timestamp", ts, first);
            outBoolField(out, "visible", getFieldIntDef(feat, "visible", 1) != 0, first);
            outIntField(out, "groupId", getFieldIntDef(feat, "group_id", -1), first);
            outStrField(out, "remark", getFieldStr(feat, "remark"), first);
            // attachments：优先 attachments 列 JSON（原样嵌入）；空且 photo_path 非空时
            // 回退生成单元素 attachments（name 取文件名、path=photo_path、time=timestamp）
            std::string atts = getFieldStr(feat, "attachments");
            if (atts.empty() || atts[0] != '[') {
                std::string photoPath = getFieldStr(feat, "photo_path");
                if (!photoPath.empty()) {
                    size_t pos = photoPath.find_last_of("/\\");
                    std::string fname = (pos == std::string::npos) ? photoPath : photoPath.substr(pos + 1);
                    std::string fb = "[{\"name\":\"";
                    jsonEscape(fb, fname.c_str());
                    fb += "\",\"path\":\"";
                    jsonEscape(fb, photoPath.c_str());
                    fb += "\",\"time\":";
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%lld", ts);
                    fb += buf;
                    fb += "}]";
                    atts = fb;
                } else {
                    atts = "[]";
                }
            }
            if (!first) out += ",";
            first = false;
            out += "\"attachments\":";
            out += atts;
        } else if (strcmp(kind, "survey_plots") == 0) {
            outStrField(out, "plotType", getFieldStr(feat, "plot_type"), first);
            // attributes 为 JSON 字符串，原样嵌入输出（非转义字符串）
            std::string attrs = getFieldStr(feat, "attributes");
            if (!attrs.empty() && attrs[0] == '{') {
                if (!first) out += ",";
                first = false;
                out += "\"attributes\":";
                out += attrs;
            }
        }

        if (strcmp(kind, "photos") == 0) {
            // PhotoRecord 需要 lon/lat/alt 显式字段
            const OGRGeometry *geom = feat->GetGeometryRef();
            double lon = 0, lat = 0, alt = 0;
            if (geom != nullptr && wkbFlatten(geom->getGeometryType()) == wkbPoint) {
                auto *pt = (const OGRPoint *) geom;
                lon = pt->getX();
                lat = pt->getY();
                alt = pt->getZ();
            }
            outDoubleField(out, "lon", lon, first);
            outDoubleField(out, "lat", lat, first);
            outDoubleField(out, "alt", alt, first);
        } else {
            // 其余空间表输出 points 数组
            if (!first) out += ",";
            first = false;
            out += "\"points\":";
            outGeomPoints(out, feat->GetGeometryRef());
        }

        out += "}";
        OGRFeature::DestroyFeature(feat);
    }
}

namespace gcbridge {

/**
 * 从 GeoPackage 读取工程数据，返回与 Project.fromJson 兼容的 JSON 字符串。
 * 文件不存在或结构不符时返回空串。
 */
std::string readGeoPackage(const std::string &filePath) {
    GDALAllRegister();

    GDALDataset *ds = (GDALDataset *) GDALOpenEx(
            filePath.c_str(),
            GDAL_OF_VECTOR | GDAL_OF_READONLY,
            nullptr, nullptr, nullptr);

    if (ds == nullptr) {
        LOGE("GeoPackage 打开失败: %s", filePath.c_str());
        return "";
    }

    std::string out = "{";
    bool first = true;

    // ---- project_meta ----
    {
        OGRLayer *meta = ds->GetLayerByName("project_meta");
        long long createTime = 0, updateTime = 0;
        if (meta != nullptr) {
            meta->ResetReading();
            OGRFeature *feat;
            while ((feat = meta->GetNextFeature()) != nullptr) {
                std::string key = getFieldStr(feat, "key");
                std::string value = getFieldStr(feat, "value");
                if (key == "name") {
                    outStrField(out, "name", value, first);
                } else if (key == "description") {
                    outStrField(out, "description", value, first);
                } else if (key == "srs") {
                    outStrField(out, "srs", value, first);
                } else if (key == "createTime") {
                    createTime = std::strtoll(value.c_str(), nullptr, 10);
                } else if (key == "updateTime") {
                    updateTime = std::strtoll(value.c_str(), nullptr, 10);
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
        outIntField(out, "createTime", createTime, first);
        outIntField(out, "updateTime", updateTime, first);
    }

    // ---- 空间数据表 ----
    out += ",\"tracks\":[";
    {
        bool firstElem = true;
        readSpatialLayer(ds, "tracks", out, firstElem, "tracks");
    }
    out += "]";

    out += ",\"measures\":[";
    {
        // 分表三张 + 老库单表 measures 合并进同一 JSON 数组（firstElem 跨表共享，
        // 内存模型与 UI 都不感知拆表）；老库不存在分表、新库不存在老表，两侧各取其一。
        bool firstElem = true;
        readSpatialLayer(ds, "measures_point", out, firstElem, "measures");
        readSpatialLayer(ds, "measures_line", out, firstElem, "measures");
        readSpatialLayer(ds, "measures_polygon", out, firstElem, "measures");
        readSpatialLayer(ds, "measures", out, firstElem, "measures");
    }
    out += "]";

    out += ",\"photos\":[";
    {
        bool firstElem = true;
        readSpatialLayer(ds, "photos", out, firstElem, "photos");
    }
    out += "]";

    // ---- media_groups ----
    out += ",\"mediaGroups\":[";
    {
        OGRLayer *groups = ds->GetLayerByName("media_groups");
        bool firstElem = true;
        if (groups != nullptr) {
            groups->ResetReading();
            OGRFeature *feat;
            while ((feat = groups->GetNextFeature()) != nullptr) {
                if (!firstElem) out += ",";
                firstElem = false;
                out += "{";
                bool first = true;
                outIntField(out, "id", (long long) feat->GetFID(), first);
                outStrField(out, "name", getFieldStr(feat, "name"), first);
                outIntField(out, "createdTime", getFieldInt(feat, "created_time"), first);
                outBoolField(out, "visible", getFieldIntDef(feat, "visible", 1) != 0, first);
                out += "}";
                OGRFeature::DestroyFeature(feat);
            }
        }
    }
    out += "]";

    out += ",\"surveyPlots\":[";
    {
        bool firstElem = true;
        readSpatialLayer(ds, "survey_point", out, firstElem, "survey_plots");
        readSpatialLayer(ds, "survey_polygon", out, firstElem, "survey_plots");
        readSpatialLayer(ds, "survey_plots", out, firstElem, "survey_plots");
    }
    out += "]";

    // ---- layer_refs ----
    out += ",\"layerRefs\":[";
    {
        OGRLayer *refs = ds->GetLayerByName("layer_refs");
        bool firstElem = true;
        if (refs != nullptr) {
            refs->ResetReading();
            OGRFeature *feat;
            while ((feat = refs->GetNextFeature()) != nullptr) {
                std::string path = getFieldStr(feat, "layer_path");
                if (!path.empty()) {
                    if (!firstElem) out += ",";
                    firstElem = false;
                    out += "\"";
                    jsonEscape(out, path.c_str());
                    out += "\"";
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
    }
    out += "]";

    out += "}";

    GDALClose(ds);
    LOGI("GeoPackage 读取成功: %s", filePath.c_str());
    return out;
}

} // namespace gcbridge

// ==================== 增量 DML（GeoPackageDml.kt 的 GDAL 移植）====================

// ---- 增量写公共骨架 ----

/** 独立连接包裹：每次操作独立 GDALOpenEx(UPDATE) → 操作 → GDALClose（等价 Kotlin withDb
 *  的独立事务，防与整写 tmp+rename 换文件产生句柄竞态）；GDALClose 自动提交。 */
struct GpkgDb {
    GDALDataset *ds = nullptr;

    explicit GpkgDb(const std::string &path) {
        GDALAllRegister();
        ds = static_cast<GDALDataset *>(
                GDALOpenEx(path.c_str(), GDAL_OF_VECTOR | GDAL_OF_UPDATE, nullptr, nullptr, nullptr));
        if (ds == nullptr) {
            LOGE("gpkg 增量写打开失败: %s", path.c_str());
        }
    }

    ~GpkgDb() {
        if (ds != nullptr) GDALClose(ds);
    }

    bool ok() const { return ds != nullptr; }
};

/** SQL 透传（SQLITE 方言直交 SQLite 执行；非查询语句返回空结果集，错误静默吞掉，
 *  对齐 Kotlin runCatching 语义——增量写失败不致命，下次整文件重建可兜底） */
static void execSql(GDALDataset *ds, const std::string &sql) {
    CPLErrorReset();
    OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
    if (res != nullptr) ds->ReleaseResultSet(res);
}

/** 点层 rtree 单元表是否存在（索引缺失时不动已写好的四至，免得把「缩放到图层」也弄丢） */
static bool rtreeTableExists(GDALDataset *ds, const std::string &rtreeName) {
    std::string sql = "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='" +
                      sqlQuote(rtreeName) + "'";
    CPLErrorReset();
    OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
    if (res == nullptr) return false;
    bool has = false;
    OGRFeature *f = res->GetNextFeature();
    if (f != nullptr) {
        has = (f->GetFieldAsInteger(0) > 0);
        OGRFeature::DestroyFeature(f);
    }
    ds->ReleaseResultSet(res);
    return has;
}

/** 点层 rtree 单元的并框读回；表为空（无要素）返回 false。
 *  取 rtree 而非逐要素几何：ArcMap 首屏就是拿 gpkg_contents 四至去和这些单元做空间比对，
 *  以单元并框为基准外扩，才保证每个单元严格落在框内（float 量化只会把单元撑大，不会缩小）；
 *  且基准来自数据本身而非已存四至，重复改写不会把框越写越大。 */
static bool rtreeUnionBox(GDALDataset *ds, const std::string &rtreeName, double box[4]) {
    std::string sql = "SELECT MIN(minx),MAX(maxx),MIN(miny),MAX(maxy) FROM \"" + rtreeName + "\"";
    CPLErrorReset();
    OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
    if (res == nullptr) return false;
    bool ok = false;
    OGRFeature *f = res->GetNextFeature();
    if (f != nullptr) {
        ok = true;
        for (int i = 0; i < 4; i++) {
            if (!f->IsFieldSetAndNotNull(i)) {
                ok = false;
                break;
            }
            box[i] = f->GetFieldAsDouble(i);
        }
        OGRFeature::DestroyFeature(f);
    }
    ds->ReleaseResultSet(res);
    return ok;
}

/** 点层四至写成「包住全部 rtree 单元再外扩」的实心框。
 *  ArcMap 10.8 GUI 属性表首屏按 gpkg_contents 四至做空间枚举取 OID，三种框的实测差别：
 *  紧框（角点=量化后的坐标，与要素坐标差 1~5 ULP）——框边切进自己的点，旧库 photos 三点只出
 *  深在框内的 fid1，新建两点被各切一侧整层空白；NULL——退化的非空间扫也少读最后一行，
 *  实测 4 行只出 1/2/3（双击列头才补齐）、单点层 0 行；只有严格包住全部单元的实心框能出全。
 *  故点层既不写紧框也不留 NULL，一律写外扩 PAD 的框；外扩量远大于 ULP 差与 float 量化差，
 *  图上只多约 50 m 边距，不可见。线/面本身有面积、实测显示正常，不在此列。 */
static void padPointExtents(GDALDataset *ds) {
    static const double kPad = 0.0005;
    std::vector<std::pair<std::string, std::string> > layers;
    CPLErrorReset();
    OGRLayer *res = ds->ExecuteSQL("SELECT table_name, column_name FROM gpkg_geometry_columns"
                                   " WHERE geometry_type_name IN ('POINT','MULTIPOINT')",
                                   nullptr, "SQLITE");
    if (res != nullptr) {
        OGRFeature *f;
        while ((f = res->GetNextFeature()) != nullptr) {
            layers.push_back(std::make_pair(std::string(f->GetFieldAsString(0)),
                                            std::string(f->GetFieldAsString(1))));
            OGRFeature::DestroyFeature(f);
        }
        ds->ReleaseResultSet(res);
    }
    for (size_t i = 0; i < layers.size(); i++) {
        const std::string &t = layers[i].first;
        std::string rtab = "rtree_" + t + "_" + layers[i].second;
        if (!rtreeTableExists(ds, rtab)) continue;   // 无空间索引：不碰已写好的四至
        double box[4];
        if (!rtreeUnionBox(ds, rtab, box)) {
            // 索引表在但一格没有（空层）：退回 NULL
            std::string nullSql =
                    "UPDATE gpkg_contents SET min_x=NULL, max_x=NULL, min_y=NULL, max_y=NULL"
                    " WHERE table_name='";
            nullSql += sqlQuote(t);
            nullSql += "'";
            execSql(ds, nullSql);
            continue;
        }
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "UPDATE gpkg_contents SET min_x=%.9f, max_x=%.9f, min_y=%.9f, max_y=%.9f"
                      " WHERE table_name='%s'",
                      std::max(-180.0, box[0] - kPad), std::min(180.0, box[1] + kPad),
                      std::max(-90.0, box[2] - kPad), std::min(90.0, box[3] + kPad),
                      sqlQuote(t).c_str());
        execSql(ds, buf);
    }
}

/** SQL 字符串字面量转义（单引号双写） */
static std::string sqlQuote(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        if (c == '\'') out += "''";
        else out += c;
    }
    return out;
}

/** 二进制 → 小写 hex（BLOB 经 x'hex' 字面量拼 SQL 写 photo_att_data） */
static std::string hexEncode(const void *data, size_t size) {
    static const char kHex[] = "0123456789abcdef";
    const auto *p = static_cast<const unsigned char *>(data);
    std::string out;
    out.resize(size * 2);
    for (size_t i = 0; i < size; i++) {
        out[i * 2] = kHex[p[i] >> 4];
        out[i * 2 + 1] = kHex[p[i] & 0x0F];
    }
    return out;
}

/** hex → 二进制（SELECT hex(data) 读回解码）；非法字符/奇数长度返回 false */
static bool hexDecode(const std::string &hex, std::vector<uint8_t> &out) {
    if (hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back((uint8_t) ((hi << 4) | lo));
    }
    return true;
}

/** gpkg_contents.last_change/bbox 与 gpkg_ogr_contents 要素计数随写更新（表不存在时静默跳过）。
 *  bbox 为 [minx,maxx,miny,maxy]，可空（空则仅刷 last_change）。 */
static void finishTable(GDALDataset *ds, const char *table, const double *bbox) {
    std::string sql = "UPDATE gpkg_contents SET last_change=strftime('%Y-%m-%dT%H:%M:%fZ','now')";
    const bool degenerate = (bbox != nullptr && bbox[0] == bbox[1] && bbox[2] == bbox[3]);
    if (bbox != nullptr) {
        char num[8][40];
        for (int i = 0; i < 4; i++) {
            snprintf(num[i * 2], 40, "%.17g", bbox[i]);
            snprintf(num[i * 2 + 1], 40, "%.17g", bbox[i]);
        }
        sql += ", min_x=min(COALESCE(min_x,";
        sql += num[0]; sql += "),"; sql += num[1];
        sql += "), max_x=max(COALESCE(max_x,"; sql += num[2]; sql += "),"; sql += num[3];
        sql += "), min_y=min(COALESCE(min_y,"; sql += num[4]; sql += "),"; sql += num[5];
        sql += "), max_y=max(COALESCE(max_y,"; sql += num[6]; sql += "),"; sql += num[7];
        sql += ")";
    }
    sql += " WHERE table_name='";
    sql += table;
    sql += "'";
    execSql(ds, sql);

    // 单个点要素的并框是零面积的（min_x≈max_x 且 min_y≈max_y）。ArcMap 10.8 GUI 首屏经
    // 空间枚举读 OID 时，对这种退化四至查不到行（属性表空白，双击列头触发非空间全表重查才出）。
    // 判退化为“两维跨度都 <1e-9 度（≈0.1mm）”而非严格相等：GDAL 在 CreateFeature 阶段会先写
    // 一份四至，单点经 float 往返后 min_x 与 max_x 会差 ~1e-14，严格相等永远不成立（实测漏网）。
    // 点层随后由 padPointExtents 写成外扩实心框，此处兜的是无面积的非点层。
    if (degenerate) {
        std::string nullSql =
                "UPDATE gpkg_contents SET min_x=NULL, max_x=NULL, min_y=NULL, max_y=NULL"
                " WHERE table_name='";
        nullSql += table;
        nullSql += "' AND abs(max_x - min_x) < 1e-9 AND abs(max_y - min_y) < 1e-9";
        execSql(ds, nullSql);
    }

    padPointExtents(ds);

    std::string sql2 = "UPDATE gpkg_ogr_contents SET feature_count=(SELECT COUNT(*) FROM \"";
    sql2 += table;
    sql2 += "\") WHERE table_name='";
    sql2 += table;
    sql2 += "'";
    execSql(ds, sql2);
}

/** 几何四至 → [minx,maxx,miny,maxy]；空几何返回 false */
static bool geomBbox(const OGRGeometry *geom, double bbox[4]) {
    if (geom == nullptr || geom->IsEmpty()) return false;
    OGREnvelope env;
    geom->getEnvelope(&env);
    bbox[0] = env.MinX;
    bbox[1] = env.MaxX;
    bbox[2] = env.MinY;
    bbox[3] = env.MaxY;
    return true;
}

/** 附件表是否已有 (fid, idx) 行 */
static bool auxHas(GDALDataset *ds, long long fid, long long idx) {
    std::string sql = "SELECT 1 FROM photo_att_data WHERE fid=" + std::to_string(fid) +
                      " AND idx=" + std::to_string(idx);
    OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
    bool has = false;
    if (res != nullptr) {
        OGRFeature *f = res->GetNextFeature();
        has = (f != nullptr);
        if (f != nullptr) OGRFeature::DestroyFeature(f);
        ds->ReleaseResultSet(res);
    }
    return has;
}

/** 跑一条返回单值的 SELECT，读首行首列整数；无结果集或无行返回 -1。
 *  与 execSql 不同：这里不静默吞错，把返回值带回交调用方判 HasSpatialIndex/CreateSpatialIndex 成败。 */
static int sqlScalarInt(GDALDataset *ds, const std::string &sql) {
    CPLErrorReset();
    OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
    if (res == nullptr) return -1;
    int val = -1;
    OGRFeature *f = res->GetNextFeature();
    if (f != nullptr) {
        val = f->GetFieldAsInteger(0);
        OGRFeature::DestroyFeature(f);
    }
    ds->ReleaseResultSet(res);
    return val;
}

/** 存量 rtree-free 工程补建空间索引（additive：只加 rtree 虚拟表/触发器/gpkg_extensions 登记，
 *  不动几何、属性、照片 BLOB）。ArcMap 10.8 GUI 经 rtree 枚举 OID，缺索引则属性表报「读取 OID 出错」、
 *  地图空白（详见 spatialIndexOptions 头注）。鸿蒙 DML 全走 native GDAL，ST_* 已注册，故直接用 GDAL 的
 *  CreateSpatialIndex——与建库 SPATIAL_INDEX=YES 同一套索引/触发器，后续 GDAL 增量写自动维护。
 *  幂等：HasSpatialIndex 为真的表跳过；只处理 app 业务要素表，不碰导入层（自带索引）。 */
static void healSpatialIndex(GDALDataset *ds) {
    static const char *kFeatureTables[] = {
            "tracks", "photos",
            "measures_point", "measures_line", "measures_polygon",
            "survey_point", "survey_polygon",
            "measures", "survey_plots"};   // 末两张为老库混装单表，迁移后通常已不存在
    for (const char *t : kFeatureTables) {
        if (ds->GetLayerByName(t) == nullptr) continue;
        const std::string table(t);
        if (sqlScalarInt(ds, "SELECT HasSpatialIndex('" + table + "','geom')") == 1) continue;
        const int ret = sqlScalarInt(ds, "SELECT CreateSpatialIndex('" + table + "','geom')");
        if (ret == 1) LOGI("补建空间索引: %s", t);
        else LOGE("补建空间索引失败: %s (ret=%d) %s", t, ret, CPLGetLastErrorMsg());
    }
}

namespace gcbridge {

// ---- schema 检查 / 准备 ----

bool gpkgSchemaCurrent(const std::string &path) {
    // 文件不存在返回 true，由新建流程负责建库（对齐 Kotlin schemaCurrent）
    {
        std::ifstream probe(path, std::ios::binary);
        if (!probe) return true;
    }
    GDALAllRegister();
    GDALDataset *ds = static_cast<GDALDataset *>(
            GDALOpenEx(path.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
    if (ds == nullptr) return false;

    // 增量写要求的业务表。量测/样地两种历史形状都算「结构在」：
    //   新库 = measures_point/measures_line/measures_polygon + survey_point/survey_polygon（按类型分表）
    //   老库 = measures + survey_plots 混装单表（交给 gpkgPrepareSchema 原地迁移）
    // 这里若因拆表返回 false，宿主会走整文件重建（writeProjectFile）——那会丢掉库内照片 BLOB，
    // 而 BLOB 是唯一本体（入库即删源文件），故拆表绝不能触发重建分支。
    static const char *kBaseTables[] = {
            "tracks", "photos", "media_groups", "project_meta", "layer_refs"};
    auto hasTable = [ds](const char *t) { return ds->GetLayerByName(t) != nullptr; };
    bool ok = true;
    for (const char *t : kBaseTables) {
        if (!hasTable(t)) {
            ok = false;
            break;
        }
    }
    if (ok) {
        const char *kTyped[] = {"measures_point", "measures_line", "measures_polygon",
                                "survey_point", "survey_polygon"};
        bool typed = true;
        for (const char *t : kTyped)
            if (!hasTable(t)) { typed = false; break; }
        if (!typed)
            ok = hasTable("measures") && hasTable("survey_plots");   // 老库混装单表形状
    }

    auto hasCols = [ds](const char *layerName, std::initializer_list<const char *> cols) {
        OGRLayer *layer = ds->GetLayerByName(layerName);
        if (layer == nullptr) return true;   // 该形状本就不含此表，交由上面的形状判定把关
        OGRFeatureDefn *defn = layer->GetLayerDefn();
        for (const char *c : cols) {
            if (defn->GetFieldIndex(c) < 0) return false;
        }
        return true;
    };
    ok = ok && hasCols("photos", {"name", "photo_path", "photo_data", "timestamp",
                                  "attachments", "visible", "group_id"})
            && hasCols("tracks", {"name", "date", "color", "hidden", "line_width"});
    // 量测列集在分表与老库单表上是同一套，逐张已存在的表校验即可
    static const char *kMeasureTables[] = {"measures_point", "measures_line", "measures_polygon", "measures"};
    for (const char *t : kMeasureTables) {
        ok = ok && hasCols(t, {"name", "date", "type", "result", "color",
                               "hidden", "closed", "line_width"});
    }
    static const char *kSurveyTables[] = {"survey_point", "survey_polygon", "survey_plots"};
    for (const char *t : kSurveyTables) {
        ok = ok && hasCols(t, {"name", "plot_type", "attributes"});
    }
    GDALClose(ds);
    return ok;
}

/** 按表名取图层下标（GDALDataset::DeleteLayer 只认下标）；不存在返回 -1 */
static int layerIndexOf(GDALDataset *ds, const char *name) {
    for (int i = 0; i < ds->GetLayerCount(); i++) {
        OGRLayer *l = ds->GetLayer(i);
        if (l != nullptr && strcmp(l->GetName(), name) == 0) return i;
    }
    return -1;
}

/**
 * 老库混装单表 → 分表的原地迁移（纯本库内要素搬运，不碰 photos/photo_att_data 的 BLOB）。
 * 口径与 Android GeoPackageDml.migrateToTypedTables 一致：
 *  - 逐条按几何真实类型归类，几何缺失时按属性列（type / plot_type）兜底；
 *  - 任一条无法归类则整体回滚，老表原样保留（宁可 GIS 端仍旧少数，不可丢数据）；
 *  - 分表用 GDAL CreateLayer 补建（写实类型 + 自动登记 gpkg_contents/geometry_columns/ogr_contents，
 *    SPATIAL_INDEX=YES 与建库同口径，GDAL 自动建 rtree），迁移完删除老表并清掉其注册行。
 * 返回是否发生了迁移（false 也可能是无需迁移）。
 */
static bool migrateLegacyToTypedLayers(GDALDataset *ds) {
    struct Plan {
        const char *legacy;
        const char *typed[3];        // 目标分表（按几何类型下标 0/1/2 = 点/线/面；样地只用 0/2）
        const char *typeCol;         // 兜底属性列
        OGRwkbGeometryType gtype[3];
    };
    Plan plans[] = {
            {"measures",    {"measures_point", "measures_line", "measures_polygon"}, "type",
             {wkbPoint25D, wkbLineString25D, wkbPolygon25D}},
            {"survey_plots", {"survey_point", nullptr, "survey_polygon"}, "plot_type",
             {wkbPoint25D, wkbPolygon25D, wkbPolygon25D}},
    };

    bool migrated = false;
    for (Plan &plan : plans) {
        OGRLayer *legacy = ds->GetLayerByName(plan.legacy);
        if (legacy == nullptr) continue;

        // 1) 先整体分类：任何一条归不了类就放弃这张表的迁移（此时尚未写入，无需回滚）
        std::vector<OGRFeature *> clones;
        std::vector<int> slotIdx;
        bool classifiable = true;
        legacy->ResetReading();
        OGRFeature *f = nullptr;
        while (classifiable && (f = legacy->GetNextFeature()) != nullptr) {
            int slot = -1;
            OGRGeometry *geom = f->GetGeometryRef();
            if (geom != nullptr && !geom->IsEmpty()) {
                switch (wkbFlatten(geom->getGeometryType())) {
                    case wkbPoint:      slot = 0; break;
                    case wkbLineString: slot = 1; break;
                    case wkbPolygon:    slot = 2; break;
                    default:            slot = -1; break;   // Multi*/GeometryCollection 等一律视为不可归类
                }
            }
            if (slot < 0 && plan.typeCol != nullptr) {
                const int idx = f->GetFieldIndex(plan.typeCol);
                const char *v = (idx >= 0) ? f->GetFieldAsString(idx) : nullptr;
                if (v != nullptr && *v != '\0') {
                    if (strcmp(plan.legacy, "measures") == 0) {
                        slot = (strcmp(measureTableOf(v), plan.typed[0]) == 0) ? 0
                             : (strcmp(measureTableOf(v), plan.typed[1]) == 0) ? 1 : 2;
                    } else {
                        slot = (strcmp(surveyTableOf(v), plan.typed[0]) == 0) ? 0 : 2;
                    }
                }
            }
            if (slot < 0 || plan.typed[slot] == nullptr) {
                classifiable = false;
                OGRFeature::DestroyFeature(f);
                break;
            }
            clones.push_back(f->Clone());
            slotIdx.push_back(slot);
            OGRFeature::DestroyFeature(f);
        }
        if (f != nullptr) OGRFeature::DestroyFeature(f);   // 因 classifiable=false 退出的那条

        if (!classifiable) {
            for (OGRFeature *c : clones) OGRFeature::DestroyFeature(c);
            LOGE("拆表迁移中止：%s 存在无法归类的要素，老表保留原样", plan.legacy);
            continue;
        }
        if (clones.empty()) {
            // 空老表：直接删除即可（ArcMap 侧混装空表判 Any 不可用，留着只会碍事）
            const int emptyIdx = layerIndexOf(ds, plan.legacy);
            if (emptyIdx < 0 || ds->DeleteLayer(emptyIdx) != OGRERR_NONE) {
                LOGE("拆表：空老表 %s 删除失败", plan.legacy);
                continue;
            }
            migrated = true;
            continue;
        }

        // 2) 补建缺失的分表（GDAL 建表即自动写实类型并登记三张元数据表）
        for (int s = 0; s < 3; s++) {
            if (plan.typed[s] == nullptr) continue;
            if (ds->GetLayerByName(plan.typed[s]) != nullptr) continue;
            OGRSpatialReference *srs = makeWgs84();
            OGRLayer *created = ds->CreateLayer(plan.typed[s], srs, plan.gtype[s], spatialIndexOptions());
            srs->Release();
            if (created == nullptr) {
                LOGE("拆表：补建分表 %s 失败", plan.typed[s]);
                classifiable = false;
                break;
            }
            if (strcmp(plan.legacy, "measures") == 0) {
                createLayerFields(created, {
                        {"name",       OFTString},
                        {"date",       OFTString},
                        {"type",       OFTString},
                        {"result",     OFTString},
                        {"remark",     OFTString},
                        {"color",      OFTString},
                        {"hidden",     OFTInteger},
                        {"closed",     OFTInteger},
                        {"line_width", OFTInteger},
                });
            } else {
                createLayerFields(created, {
                        {"name",       OFTString},
                        {"plot_type",  OFTString},
                        {"attributes", OFTString},
                });
            }
        }
        if (!classifiable) {
            for (OGRFeature *c : clones) OGRFeature::DestroyFeature(c);
            continue;
        }

        // 3) 逐条落进分表；有一条失败就整体停手（老表仍在，读侧按老表出数，不产生重复行）
        bool allOk = true;
        double bbox[3][4] = {{0},{0},{0}};
        bool hasBox[3] = {false, false, false};
        for (size_t i = 0; i < clones.size(); i++) {
            OGRLayer *target = ds->GetLayerByName(plan.typed[slotIdx[i]]);
            if (target == nullptr) { allOk = false; break; }
            OGRFeature *c = clones[i];
            if (target->CreateFeature(c) != OGRERR_NONE) {
                LOGE("拆表：%s → %s 要素写入失败（fid=%lld）",
                     plan.legacy, plan.typed[slotIdx[i]], (long long) c->GetFID());
                allOk = false;
                break;
            }
            double b[4];
            if (geomBbox(c->GetGeometryRef(), b)) {
                if (!hasBox[slotIdx[i]]) {
                    bbox[slotIdx[i]][0] = b[0]; bbox[slotIdx[i]][1] = b[1];
                    bbox[slotIdx[i]][2] = b[2]; bbox[slotIdx[i]][3] = b[3];
                    hasBox[slotIdx[i]] = true;
                } else {
                    bbox[slotIdx[i]][0] = std::min(bbox[slotIdx[i]][0], b[0]);
                    bbox[slotIdx[i]][1] = std::max(bbox[slotIdx[i]][1], b[1]);
                    bbox[slotIdx[i]][2] = std::min(bbox[slotIdx[i]][2], b[2]);
                    bbox[slotIdx[i]][3] = std::max(bbox[slotIdx[i]][3], b[3]);
                }
            }
        }
        std::vector<long long> fids;
        fids.reserve(clones.size());
        for (OGRFeature *c : clones) fids.push_back((long long) c->GetFID());
        for (OGRFeature *c : clones) OGRFeature::DestroyFeature(c);

        if (!allOk) {
            // 已写入的分表行留着无害吗？——有害：读侧会同时读到老表与分表，出现重复要素。
            // 故按 fid 精确回删本次写入的分表行，老表保持原样。
            for (size_t i = 0; i < slotIdx.size(); i++) {
                OGRLayer *target = ds->GetLayerByName(plan.typed[slotIdx[i]]);
                if (target != nullptr) target->DeleteFeature((GIntBig) fids[i]);
            }
            LOGE("拆表迁移中止：%s 部分要素写入失败，已回删分表", plan.legacy);
            continue;
        }

        // 4) 删老表（GDAL 会连带清掉 gpkg_contents / gpkg_geometry_columns / gpkg_ogr_contents 注册行）
        const int legacyIdx = layerIndexOf(ds, plan.legacy);
        if (legacyIdx < 0 || ds->DeleteLayer(legacyIdx) != OGRERR_NONE) {
            LOGE("拆表：老表 %s 删除失败，保留双份（读侧会重复，需人工处理）", plan.legacy);
        }
        for (int s = 0; s < 3; s++) {
            if (plan.typed[s] != nullptr && hasBox[s]) finishTable(ds, plan.typed[s], bbox[s]);
        }
        LOGI("拆表迁移：%s 已并入分表", plan.legacy);
        migrated = true;
    }
    return migrated;
}

// 幂等补列：老库缺 remark 时 ALTER 补上。remark 刻意不进 schemaCurrent 必需列集——否则老库判缺列
// 会触发整文件重建，丢掉库内照片 BLOB（唯一本体）。remark 为新增字段、老库本无值，拆表迁移无需搬值，
// 只要保证迁移后列存在即可（GDAL 同句柄 schema 缓存不影响：下次 DML 重新开库即见新列）。
static void addColumnIfMissing(GDALDataset *ds, const char *table, const char *col, const char *decl) {
    OGRLayer *layer = ds->GetLayerByName(table);
    if (layer == nullptr) return;
    if (layer->GetLayerDefn()->GetFieldIndex(col) >= 0) return;
    execSql(ds, std::string("ALTER TABLE \"") + table + "\" ADD COLUMN \"" + col + "\" " + decl);
}

bool gpkgPrepareSchema(const std::string &path) {
    GpkgDb db(path);
    if (!db.ok()) return false;
    // 鸿蒙走 GDAL 不清 rtree（GDAL 自带 rtree 模块；Android 清理是因平台 SQLite 无该模块），
    // 反而要为存量 rtree-free 库补建索引（见末尾 healSpatialIndex，ArcMap GUI 直开必需）。
    // 先补建附件 BLOB 附加表（不注册 gpkg_contents，GDAL/QGIS 不可见）
    execSql(db.ds, "CREATE TABLE IF NOT EXISTS photo_att_data (fid INTEGER NOT NULL, "
                   "idx INTEGER NOT NULL, data BLOB NOT NULL, PRIMARY KEY (fid, idx))");
    // gpkg_geometry_columns.z 为 BOOLEAN（只允许 0/1）：老库把混装表写成 z=2、带 Z 的表写成 0，
    // 与实际三维几何不符；业务表几何均带 Z，统一修正为 1（与 Android prepareSchema 同口径）
    execSql(db.ds, "UPDATE gpkg_geometry_columns SET z=1 WHERE (z IS NULL OR z<>1) "
                   "AND table_name IN ('tracks','measures','measures_point','measures_line',"
                   "'measures_polygon','photos','survey_plots','survey_point','survey_polygon')");
    // 照片/测量补 remark 列（幂等）；老 measures 单表也补，迁移补建的分表已含 remark
    addColumnIfMissing(db.ds, "photos", "remark", "TEXT");
    addColumnIfMissing(db.ds, "measures_point", "remark", "TEXT");
    addColumnIfMissing(db.ds, "measures_line", "remark", "TEXT");
    addColumnIfMissing(db.ds, "measures_polygon", "remark", "TEXT");
    addColumnIfMissing(db.ds, "measures", "remark", "TEXT");
    // 量测/样地混装单表 → 按几何类型分表（ArcMap 只认写实类型；纯库内搬运，不动照片 BLOB）
    migrateLegacyToTypedLayers(db.ds);
    // 存量 rtree-free 要素表补建空间索引（additive，幂等；迁移补建的分表已带索引，此处自动跳过）。
    // 放在迁移之后：确保按几何类型分表已就位，逐张存在的业务表补索引，ArcMap GUI 方能枚举 OID 出图。
    healSpatialIndex(db.ds);
    // 存量库的点层四至回改：老版本写的是量化紧框（框边切进自己的点）或 NULL（首屏少读最后一行），
    // 这里按 rtree 单元并框外扩重写成实心框。必须在 healSpatialIndex 之后：读的就是它刚补的索引。
    padPointExtents(db.ds);
    return true;
}

// ---- 轨迹 ----

long long gpkgInsertTrack(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject()) return -1;
    GpkgDb db(path);
    if (!db.ok()) return -1;
    OGRLayer *layer = db.ds->GetLayerByName("tracks");
    if (layer == nullptr) return -1;

    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
    const long long recId = jsonInt(root, "id", 0);
    if (recId > 0) feat->SetFID((GIntBig) recId);
    setFieldStr(feat, "name", jsonStr(root, "name"));
    setFieldStr(feat, "date", jsonStr(root, "date"));
    setFieldStr(feat, "color", jsonStr(root, "color"));
    setFieldBool(feat, "hidden", jsonBool(root, "hidden"));
    setFieldInt(feat, "line_width", jsonInt(root, "lineWidth", 3));
    std::vector<double> pts;
    jsonPoints(root, pts);
    double bbox[4];
    bool hasBbox = false;
    if (pts.size() >= 3) {
        auto *line = pointsToLine(pts);
        hasBbox = geomBbox(line, bbox);
        feat->SetGeometryDirectly(line);
    }
    if (layer->CreateFeature(feat) != OGRERR_NONE) {
        OGRFeature::DestroyFeature(feat);
        LOGE("gpkgInsertTrack 要素写入失败: %s", path.c_str());
        return -1;
    }
    const long long fid = (long long) feat->GetFID();
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, "tracks", hasBbox ? bbox : nullptr);
    return fid;
}

bool gpkgUpdateTrack(const std::string &path, long long id, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject() || id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("tracks");
    if (layer == nullptr) return false;
    OGRFeature *feat = layer->GetFeature((GIntBig) id);
    if (feat == nullptr) return false;

    setUpdateStr(feat, "name", jsonStr(root, "name"));
    setUpdateStr(feat, "color", jsonStr(root, "color"));
    setFieldBool(feat, "hidden", jsonBool(root, "hidden"));
    setFieldInt(feat, "line_width", jsonInt(root, "lineWidth", 3));
    const bool ok = layer->SetFeature(feat) == OGRERR_NONE;
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, "tracks", nullptr);
    return ok;
}

bool gpkgDeleteTrack(const std::string &path, long long id) {
    if (id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("tracks");
    if (layer == nullptr) return false;
    const bool ok = layer->DeleteFeature((GIntBig) id) == OGRERR_NONE;
    finishTable(db.ds, "tracks", nullptr);
    return ok;
}

// ---- 测量（按几何类型入 measures_point / measures_line / measures_polygon；老库单表兜底）----

/** 量测候选表顺序：三张分表在前，老库混装单表最后（未迁移的老库仍能读写，与 Kotlin measureTableOrder 同口径） */
static const char *const kMeasureCandidates[] = {
        "measures_point", "measures_line", "measures_polygon", "measures"};

/** 按 fid 在候选表里找要素，回带命中的表名；找不到返回 nullptr */
static OGRLayer *findFeatureByFid(GDALDataset *ds, const char *const *names, size_t count,
                                  long long id, const char **outTable) {
    for (size_t i = 0; i < count; i++) {
        OGRLayer *l = ds->GetLayerByName(names[i]);
        if (l == nullptr) continue;
        OGRFeature *f = l->GetFeature((GIntBig) id);
        if (f != nullptr) {
            OGRFeature::DestroyFeature(f);
            if (outTable != nullptr) *outTable = names[i];
            return l;
        }
    }
    if (outTable != nullptr) *outTable = nullptr;
    return nullptr;
}

long long gpkgInsertMeasure(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject()) return -1;
    GpkgDb db(path);
    if (!db.ok()) return -1;
    const std::string type = jsonStr(root, "type");
    const char *table = measureTableOf(type);
    OGRLayer *layer = db.ds->GetLayerByName(table);
    if (layer == nullptr) layer = db.ds->GetLayerByName("measures");   // 未迁移的老库
    if (layer == nullptr) {
        LOGE("gpkgInsertMeasure: 分表 %s 与老表 measures 均不存在，放弃写入", table);
        return -1;
    }
    const char *writtenTable = layer->GetName();

    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
    const long long recId = jsonInt(root, "id", 0);
    if (recId > 0) feat->SetFID((GIntBig) recId);
    setFieldStr(feat, "name", jsonStr(root, "name"));
    setFieldStr(feat, "date", jsonStr(root, "date"));
    setFieldStr(feat, "type", type);
    setFieldStr(feat, "result", jsonStr(root, "result"));
    setFieldStr(feat, "remark", jsonStr(root, "remark"));
    setFieldStr(feat, "color", jsonStr(root, "color"));
    setFieldBool(feat, "hidden", jsonBool(root, "hidden"));
    setFieldBool(feat, "closed", jsonBool(root, "closed"));
    setFieldInt(feat, "line_width", jsonInt(root, "lineWidth", 3));

    std::vector<double> pts;
    jsonPoints(root, pts);
    double bbox[4];
    bool hasBbox = false;
    // 几何按**目标表的声明类型**构造：分表写错型会被 OGR 拒绝，整条静默丢失
    std::string geomKind = type;
    if (strcmp(writtenTable, "measures_point") == 0) geomKind = "point";
    else if (strcmp(writtenTable, "measures_polygon") == 0) geomKind = "area";
    else if (strcmp(writtenTable, "measures_line") == 0) geomKind = "distance";
    OGRGeometry *geom = buildMeasureGeom(geomKind, pts);
    if (geom != nullptr) {
        hasBbox = geomBbox(geom, bbox);
        feat->SetGeometryDirectly(geom);
    }
    if (layer->CreateFeature(feat) != OGRERR_NONE) {
        OGRFeature::DestroyFeature(feat);
        LOGE("gpkgInsertMeasure 要素写入失败: %s", path.c_str());
        return -1;
    }
    const long long fid = (long long) feat->GetFID();
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, writtenTable, hasBbox ? bbox : nullptr);
    return fid;
}

bool gpkgUpdateMeasure(const std::string &path, long long id, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject() || id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    const char *table = nullptr;
    OGRLayer *layer = findFeatureByFid(db.ds, kMeasureCandidates, 4, id, &table);
    if (layer == nullptr) {
        LOGW("gpkgUpdateMeasure: 各量测表均未找到 fid=%lld", id);
        return false;
    }
    OGRFeature *feat = layer->GetFeature((GIntBig) id);
    if (feat == nullptr) return false;

    // 对齐 updateMeasureStyle：仅颜色与线宽
    setUpdateStr(feat, "color", jsonStr(root, "color"));
    setFieldInt(feat, "line_width", jsonInt(root, "lineWidth", 3));
    const bool ok = layer->SetFeature(feat) == OGRERR_NONE;
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, table, nullptr);
    return ok;
}

bool gpkgDeleteMeasure(const std::string &path, long long id) {
    if (id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    // 同 fid 可能同时残留在分表与未迁移的老表里：逐表删净，删掉一条算一条
    bool ok = false;
    for (const char *t : kMeasureCandidates) {
        OGRLayer *layer = db.ds->GetLayerByName(t);
        if (layer == nullptr) continue;
        OGRFeature *feat = layer->GetFeature((GIntBig) id);
        if (feat == nullptr) continue;
        OGRFeature::DestroyFeature(feat);
        if (layer->DeleteFeature((GIntBig) id) == OGRERR_NONE) {
            ok = true;
            finishTable(db.ds, t, nullptr);
        }
    }
    if (!ok) LOGW("gpkgDeleteMeasure: 各量测表均未找到 fid=%lld", id);
    return ok;
}

// ---- 拍照 ----

long long gpkgInsertPhoto(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject()) return -1;
    GpkgDb db(path);
    if (!db.ok()) return -1;
    OGRLayer *layer = db.ds->GetLayerByName("photos");
    if (layer == nullptr) return -1;

    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
    const long long recId = jsonInt(root, "id", 0);
    if (recId > 0) feat->SetFID((GIntBig) recId);
    setFieldStr(feat, "name", jsonStr(root, "name"));
    setFieldStr(feat, "remark", jsonStr(root, "remark"));
    setFieldInt(feat, "timestamp", jsonInt(root, "timestamp"));
    setFieldBool(feat, "visible", jsonBool(root, "visible", true));
    setFieldInt(feat, "group_id", jsonInt(root, "groupId", -1));
    const double lon = root.at("lon").numVal;
    const double lat = root.at("lat").numVal;
    const double alt = root.at("alt").numVal;
    feat->SetGeometryDirectly(new OGRPoint(lon, lat, alt));
    if (layer->CreateFeature(feat) != OGRERR_NONE) {
        OGRFeature::DestroyFeature(feat);
        LOGE("gpkgInsertPhoto 要素写入失败: %s", path.c_str());
        return -1;
    }
    const long long fid = (long long) feat->GetFID();
    OGRFeature::DestroyFeature(feat);
    const double bbox[4] = {lon, lon, lat, lat};
    finishTable(db.ds, "photos", bbox);
    return fid;
}

bool gpkgUpdatePhoto(const std::string &path, long long id, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject() || id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("photos");
    if (layer == nullptr) return false;
    OGRFeature *feat = layer->GetFeature((GIntBig) id);
    if (feat == nullptr) return false;

    // 键出现才更新（对齐 updatePhotoColumns 可空语义）；空串写 NULL（putStr 口径）
    bool dirty = false;
    const JsonValue &name = root.at("name");
    if (name.isString()) {
        setUpdateStr(feat, "name", name.strVal);
        dirty = true;
    }
    const JsonValue &remark = root.at("remark");
    if (remark.isString()) {
        setUpdateStr(feat, "remark", remark.strVal);
        dirty = true;
    }
    const JsonValue &gid = root.at("groupId");
    if (gid.isNumber()) {
        setFieldInt(feat, "group_id", (long long) gid.numVal);
        dirty = true;
    }
    const JsonValue &vis = root.at("visible");
    if (vis.isBool()) {
        setFieldBool(feat, "visible", vis.boolVal);
        dirty = true;
    }
    // attachments/photo_path：鸿蒙补充键（Android 由 addPhotoAttachment 一并写入，
    // 鸿蒙 NAPI 签名不带 JSON，拆到本函数）；attachments 允许传数组，序列化后存列
    const JsonValue &atts = root.at("attachments");
    if (atts.isString()) {
        setUpdateStr(feat, "attachments", atts.strVal);
        dirty = true;
    } else if (atts.isArray()) {
        std::string attsJson;
        writeJsonValue(attsJson, atts);
        setUpdateStr(feat, "attachments", attsJson);
        dirty = true;
    }
    const JsonValue &pp = root.at("photo_path");
    if (pp.isString()) {
        setUpdateStr(feat, "photo_path", pp.strVal);
        dirty = true;
    }
    bool ok = true;
    if (dirty) ok = layer->SetFeature(feat) == OGRERR_NONE;
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, "photos", nullptr);
    return ok;
}

bool gpkgDeletePhoto(const std::string &path, long long id) {
    if (id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("photos");
    if (layer == nullptr) return false;
    const bool ok = layer->DeleteFeature((GIntBig) id) == OGRERR_NONE;
    execSql(db.ds, "DELETE FROM photo_att_data WHERE fid=" + std::to_string(id));
    finishTable(db.ds, "photos", nullptr);
    return ok;
}

bool gpkgAddPhotoAttachment(const std::string &path, long long fid, long long idx,
                            const void *data, size_t size) {
    if (fid <= 0 || data == nullptr || size == 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;

    if (idx <= 0) {
        // 主照片 BLOB：photos.photo_data（OFTBinary，OGR 二进制列直写）
        OGRLayer *layer = db.ds->GetLayerByName("photos");
        if (layer == nullptr) return false;
        OGRFeature *feat = layer->GetFeature((GIntBig) fid);
        if (feat == nullptr) return false;
        const int bi = feat->GetFieldIndex("photo_data");
        if (bi < 0) {
            OGRFeature::DestroyFeature(feat);
            return false;
        }
        feat->SetField(bi, (int) size, data);
        const bool ok = layer->SetFeature(feat) == OGRERR_NONE;
        OGRFeature::DestroyFeature(feat);
        finishTable(db.ds, "photos", nullptr);
        return ok;
    }

    // 附件 BLOB：photo_att_data（不注册 gpkg_contents 的附加表），BLOB 经 x'hex' 字面量拼 SQL
    const std::string hex = hexEncode(data, size);
    execSql(db.ds, "INSERT OR REPLACE INTO photo_att_data (fid, idx, data) VALUES (" +
                   std::to_string(fid) + "," + std::to_string(idx) + ",x'" + hex + "')");
    finishTable(db.ds, "photos", nullptr);
    return auxHas(db.ds, fid, idx); // 回查确认落库（execSql 吞错，以结果为准）
}

bool gpkgReadPhotoBlob(const std::string &path, long long fid, long long idx,
                       std::vector<uint8_t> &out) {
    out.clear();
    if (path.empty() || fid <= 0) return false;
    GDALAllRegister();
    GDALDataset *ds = static_cast<GDALDataset *>(
            GDALOpenEx(path.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
    if (ds == nullptr) return false;

    bool ok = false;
    if (idx <= 0) {
        // 主照片：photos.photo_data（OFTBinary 读出 Binary.paData/nCount 等价物）
        OGRLayer *layer = ds->GetLayerByName("photos");
        if (layer != nullptr) {
            OGRFeature *feat = layer->GetFeature((GIntBig) fid);
            if (feat != nullptr) {
                const int bi = feat->GetFieldIndex("photo_data");
                if (bi >= 0 && feat->IsFieldSetAndNotNull(bi)) {
                    int n = 0;
                    GByte *p = feat->GetFieldAsBinary(bi, &n);
                    if (p != nullptr && n > 0) {
                        out.assign(p, p + n);
                        ok = true;
                    }
                }
                OGRFeature::DestroyFeature(feat);
            }
        }
    } else {
        // 附件：SELECT hex(data) 再解码（附加表 GDAL 不可见，走 SQL 透传）
        const std::string sql = "SELECT hex(data) FROM photo_att_data WHERE fid=" +
                                std::to_string(fid) + " AND idx=" + std::to_string(idx);
        OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
        if (res != nullptr) {
            OGRFeature *f = res->GetNextFeature();
            if (f != nullptr) {
                const char *hexStr = f->GetFieldAsString(0);
                if (hexStr != nullptr && hexDecode(hexStr, out) && !out.empty()) ok = true;
                OGRFeature::DestroyFeature(f);
            }
            ds->ReleaseResultSet(res);
        }
    }
    GDALClose(ds);
    return ok;
}

// ---- 分组 ----

bool gpkgInsertGroup(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject()) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("media_groups");
    if (layer == nullptr) return false;

    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
    const long long recId = jsonInt(root, "id", 0);
    if (recId > 0) feat->SetFID((GIntBig) recId);
    setFieldStr(feat, "name", jsonStr(root, "name"));
    setFieldInt(feat, "created_time", jsonInt(root, "createdTime"));
    setFieldBool(feat, "visible", jsonBool(root, "visible", true));
    const bool ok = layer->CreateFeature(feat) == OGRERR_NONE;
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, "media_groups", nullptr);
    return ok;
}

bool gpkgUpdateGroup(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    const long long id = jsonInt(root, "id", 0);
    if (!root.isObject() || id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("media_groups");
    if (layer == nullptr) return false;
    OGRFeature *feat = layer->GetFeature((GIntBig) id);
    if (feat == nullptr) return false;

    setUpdateStr(feat, "name", jsonStr(root, "name"));
    const bool ok = layer->SetFeature(feat) == OGRERR_NONE;
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, "media_groups", nullptr);
    return ok;
}

bool gpkgDeleteGroup(const std::string &path, long long id) {
    if (id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *layer = db.ds->GetLayerByName("media_groups");
    if (layer == nullptr) return false;
    const bool ok = layer->DeleteFeature((GIntBig) id) == OGRERR_NONE;
    // 组内点位移到未分组（-1），与内存语义一致
    execSql(db.ds, "UPDATE photos SET group_id=-1 WHERE group_id=" + std::to_string(id));
    finishTable(db.ds, "media_groups", nullptr);
    finishTable(db.ds, "photos", nullptr);
    return ok;
}

bool gpkgSetGroupPhotosVisible(const std::string &path, long long groupId, bool visible) {
    GpkgDb db(path);
    if (!db.ok()) return false;
    execSql(db.ds, std::string("UPDATE photos SET visible=") + (visible ? "1" : "0") +
                   " WHERE group_id=" + std::to_string(groupId));
    finishTable(db.ds, "photos", nullptr);
    return true;
}

// ---- 样地 ----

bool gpkgUpsertSurveyPlot(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    const long long id = jsonInt(root, "id", 0);
    if (!root.isObject() || id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    const std::string plotType = jsonStr(root, "plotType");
    const char *table = surveyTableOf(plotType);
    OGRLayer *layer = db.ds->GetLayerByName(table);
    if (layer == nullptr) layer = db.ds->GetLayerByName("survey_plots");   // 未迁移的老库
    if (layer == nullptr) {
        LOGE("gpkgUpsertSurveyPlot: 分表 %s 与老表 survey_plots 均不存在，放弃写入 fid=%lld", table, id);
        return false;
    }
    const char *writtenTable = layer->GetName();

    // fid 冲突替换（对齐 Kotlin insertWithOnConflict CONFLICT_REPLACE）
    bool exists = false;
    {
        OGRFeature *probe = layer->GetFeature((GIntBig) id);
        if (probe != nullptr) {
            exists = true;
            OGRFeature::DestroyFeature(probe);
        }
    }

    OGRFeature *feat = OGRFeature::CreateFeature(layer->GetLayerDefn());
    feat->SetFID((GIntBig) id);
    setFieldStr(feat, "name", jsonStr(root, "name"));
    setFieldStr(feat, "plot_type", plotType);
    const JsonValue &attrs = root.at("attributes");
    if (attrs.isString()) {
        setFieldStr(feat, "attributes", attrs.strVal);
    } else if (attrs.type != JsonValue::Type::Null) {
        std::string attrsJson;
        writeJsonValue(attrsJson, attrs);
        setFieldStr(feat, "attributes", attrsJson);
    }

    std::vector<double> pts;
    jsonPoints(root, pts);
    double bbox[4];
    bool hasBbox = false;
    // 点样地只写点几何、面样地只写面几何；点数不足以构成面时留空几何，不写错型
    std::string geomKind = plotType;
    if (strcmp(writtenTable, "survey_point") == 0) geomKind = "point";
    else if (strcmp(writtenTable, "survey_polygon") == 0) geomKind = "polygon";
    OGRGeometry *geom = buildSurveyGeom(geomKind, pts);
    if (geom != nullptr) {
        hasBbox = geomBbox(geom, bbox);
        feat->SetGeometryDirectly(geom);
    }
    const bool ok = exists ? (layer->SetFeature(feat) == OGRERR_NONE)
                           : (layer->CreateFeature(feat) == OGRERR_NONE);
    OGRFeature::DestroyFeature(feat);
    finishTable(db.ds, writtenTable, hasBbox ? bbox : nullptr);

    // 写入分表后，同 fid 若还残留在老库混装单表里必须一并清掉，否则读侧会出双份
    if (strcmp(writtenTable, "survey_plots") != 0) {
        OGRLayer *legacy = db.ds->GetLayerByName("survey_plots");
        if (legacy != nullptr) {
            OGRFeature *stale = legacy->GetFeature((GIntBig) id);
            if (stale != nullptr) {
                OGRFeature::DestroyFeature(stale);
                if (legacy->DeleteFeature((GIntBig) id) == OGRERR_NONE)
                    finishTable(db.ds, "survey_plots", nullptr);
            }
        }
    }
    return ok;
}

bool gpkgDeleteSurveyPlot(const std::string &path, long long id) {
    if (id <= 0) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;
    static const char *kSurveyCandidates[] = {"survey_point", "survey_polygon", "survey_plots"};
    bool ok = false;
    for (const char *t : kSurveyCandidates) {
        OGRLayer *layer = db.ds->GetLayerByName(t);
        if (layer == nullptr) continue;
        OGRFeature *feat = layer->GetFeature((GIntBig) id);
        if (feat == nullptr) continue;
        OGRFeature::DestroyFeature(feat);
        if (layer->DeleteFeature((GIntBig) id) == OGRERR_NONE) {
            ok = true;
            finishTable(db.ds, t, nullptr);
        }
    }
    if (!ok) LOGW("gpkgDeleteSurveyPlot: 各样地表均未找到 fid=%lld", id);
    return ok;
}

// ---- 工程元数据 ----

bool gpkgSyncMeta(const std::string &path, const std::string &json) {
    JsonValue root = parseJson(json);
    if (!root.isObject()) return false;
    GpkgDb db(path);
    if (!db.ok()) return false;

    // 五键 upsert（DELETE+INSERT，project_meta.key 无唯一索引）；空值删行对齐写侧
    auto upsertMeta = [&db](const char *key, const std::string &value) {
        execSql(db.ds, std::string("DELETE FROM project_meta WHERE key='") + sqlQuote(key) + "'");
        if (value.empty()) return;
        execSql(db.ds, std::string("INSERT INTO project_meta (key, value) VALUES ('") +
                       sqlQuote(key) + "','" + sqlQuote(value) + "')");
    };
    upsertMeta("name", jsonStr(root, "name"));
    upsertMeta("description", jsonStr(root, "description"));
    upsertMeta("srs", jsonStr(root, "srs"));
    upsertMeta("createTime", std::to_string(jsonInt(root, "createTime")));
    upsertMeta("updateTime", std::to_string(jsonInt(root, "updateTime")));

    // layer_refs 全替换
    const JsonValue &refs = root.at("layerRefs");
    if (refs.isArray()) {
        execSql(db.ds, "DELETE FROM layer_refs");
        for (const JsonValue &r : refs.arr) {
            if (!r.isString() || r.strVal.empty()) continue;
            execSql(db.ds, std::string("INSERT INTO layer_refs (layer_path) VALUES ('") +
                           sqlQuote(r.strVal) + "')");
        }
        finishTable(db.ds, "layer_refs", nullptr);
    }
    finishTable(db.ds, "project_meta", nullptr);
    return true;
}

// ---- 照片文件清扫 ----

/** 解析某照片全部附件 (idx, path)：attachments JSON 优先，回退 photo_path 单附件
 *  （照 GeoPackageDml.attachmentPathsOf） */
static std::vector<std::pair<long long, std::string>> attachmentPathsOf(
        const std::string &photoPath, const std::string &attachments) {
    std::vector<std::pair<long long, std::string>> out;
    if (!attachments.empty()) {
        JsonValue arr = parseJson(attachments);
        if (arr.isArray()) {
            for (size_t i = 0; i < arr.arr.size(); i++) {
                const JsonValue &o = arr.arr[i];
                if (!o.isObject()) continue;
                std::string p = jsonStr(o, "path");
                if (!p.empty()) out.emplace_back((long long) i, p);
            }
        }
    }
    if (out.empty() && !photoPath.empty()) out.emplace_back(0, photoPath);
    return out;
}

bool gpkgSweepPhotoFiles(const std::string &path, const std::string &mediaRoot) {
    // 列不齐时先整文件重建，photo_data 列可能不存在（对齐 Kotlin 入口检查）
    if (!gpkgSchemaCurrent(path)) return false;
    char rootBuf[PATH_MAX];
    if (realpath(mediaRoot.c_str(), rootBuf) == nullptr) return false;
    const std::string root = rootBuf;

    GpkgDb db(path);
    if (!db.ok()) return false;
    OGRLayer *photos = db.ds->GetLayerByName("photos");
    if (photos == nullptr) return false;

    struct Row {
        long long fid;
        std::string photoPath;
        std::string attachments;
        bool hasMain;
    };
    std::vector<Row> rows;
    photos->ResetReading();
    OGRFeature *feat;
    while ((feat = photos->GetNextFeature()) != nullptr) {
        Row r;
        r.fid = (long long) feat->GetFID();
        r.photoPath = getFieldStr(feat, "photo_path");
        r.attachments = getFieldStr(feat, "attachments");
        const int bi = feat->GetFieldIndex("photo_data");
        r.hasMain = bi >= 0 && feat->IsFieldSetAndNotNull(bi);
        rows.push_back(std::move(r));
        OGRFeature::DestroyFeature(feat);
    }

    bool swept = false;
    for (const Row &row : rows) {
        for (const auto &kv : attachmentPathsOf(row.photoPath, row.attachments)) {
            const long long idx = kv.first;
            const std::string &p = kv.second;
            if (p.empty()) continue;
            // 绝对路径直接用；相对路径拼 mediaRoot（媒体根外的不动）
            const std::string full = (p[0] == '/') ? p : (root + "/" + p);
            char canonBuf[PATH_MAX];
            if (realpath(full.c_str(), canonBuf) == nullptr) continue; // 文件不存在
            const std::string canon = canonBuf;
            if (canon.compare(0, root.size(), root) != 0) continue; // 非托管目录

            const bool has = (idx == 0) ? row.hasMain : auxHas(db.ds, row.fid, idx);
            if (has) {
                // BLOB 已在库 → 删除磁盘原件（历史版本的照片文件退役）
                if (std::remove(canon.c_str()) == 0) swept = true;
                continue;
            }
            // BLOB 缺失且磁盘原件存在 → 读入库（主照片 photo_data / 附件附加表）后删除文件
            std::ifstream f(canon, std::ios::binary);
            if (!f) continue;
            f.seekg(0, std::ios::end);
            std::streamoff sz = f.tellg();
            if (sz <= 0) continue;
            std::vector<char> bytes((size_t) sz);
            f.seekg(0, std::ios::beg);
            f.read(bytes.data(), sz);
            bytes.resize((size_t) f.gcount());
            if (bytes.empty()) continue;

            bool stored = false;
            if (idx == 0) {
                OGRFeature *pf = photos->GetFeature((GIntBig) row.fid);
                if (pf != nullptr) {
                    const int bi = pf->GetFieldIndex("photo_data");
                    if (bi >= 0) {
                        pf->SetField(bi, (int) bytes.size(), bytes.data());
                        stored = photos->SetFeature(pf) == OGRERR_NONE;
                    }
                    OGRFeature::DestroyFeature(pf);
                }
            } else {
                execSql(db.ds, "INSERT OR REPLACE INTO photo_att_data (fid, idx, data) VALUES (" +
                               std::to_string(row.fid) + "," + std::to_string(idx) + ",x'" +
                               hexEncode(bytes.data(), bytes.size()) + "')");
                stored = auxHas(db.ds, row.fid, idx);
            }
            if (stored && std::remove(canon.c_str()) == 0) swept = true;
        }
    }
    if (swept) finishTable(db.ds, "photos", nullptr);
    return swept;
}

} // namespace gcbridge
