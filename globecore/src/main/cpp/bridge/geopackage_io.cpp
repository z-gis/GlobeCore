// GeoPackage 工程数据读写（0.4.0.0）
// 使用 OGR GeoPackage 驱动（已内嵌在 GDAL 中）创建/读取 .gpkg 文件。
// Kotlin 侧 Project ↔ JSON（JNI 传输格式）→ 本文件解析 JSON 逐要素写表；
// 读取侧遍历各表要素序列化回同一 JSON 结构（与 Project.fromJson 兼容）。
// Android JNI 导出为薄封装，与 vector_io.cpp 同风格。

#include <string>
#include <vector>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <fstream>

#include "gdal/ogrsf_frmts.h"
#include "gdal/gdal_priv.h"
#include "gdal/cpl_error.h"

#include "util/JsonParser.h"
#include "util/Log.h"

#include <jni.h>

using globecore::JsonValue;
using globecore::parseJson;

// ---- JSON 转义（输出侧，复用 vector_io.cpp 风格）----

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

/** JsonValue → JSON 字符串（用于 survey_plots.attributes 原样存取） */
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

/**
 * 要素层创建选项：关掉 RTree 空间索引。
 *
 * GeoPackage 驱动默认为每个要素层建 rtree_<table>_<col> 虚拟表 + 一组 INSERT/UPDATE/DELETE
 * 触发器，触发器体引用 GDAL 在 SQLite 连接上注册的 ST_IsEmpty / ST_MinX / ST_MaxX / ST_MinY /
 * ST_MaxY 扩展函数。这些函数只存在于 GDAL（或 libgpkg）运行时；app 侧日常业务写入走
 * Android 框架 SQLiteDatabase 做增量 DML，函数不存在 → 每次 INSERT/UPDATE 在编译触发器时
 * 直接失败（no such function: ST_IsEmpty），整条采集链路静默丢数据（0.4.1.x 现场事故）。
 * 空间索引是可选优化（gpkg 1.2 允许无 gpkg_rtree_index 扩展注册），ArcGIS/QGIS 读取不依赖它，
 * 故建库时即不创建，而不是建完再删——删得掉触发器，但删的动作本身也要在纯 SQLite 里发生。
 */
static char **noSpatialIndexOptions() {
    static char *kSpatialIndexOff[] = {const_cast<char *>("SPATIAL_INDEX=NO"), nullptr};
    return kSpatialIndexOff;
}

// ---- 按几何类型分表（拆表）----

/**
 * 量测/样地一张表混存点线面时，gpkg_geometry_columns 只能声明 GEOMETRY，
 * ArcMap 10.8 的 Describe.shapeType 按**首个要素**猜类型（点→Point 或 Multipoint），
 * 其余类型的要素被吞：GetCount 与游标行数不一致（实测 3 条量测只出 1 条、面样地整层丢），
 * 空表更直接判成 Any，游标报「不支持此几何类型」、要素转要素类报 ERROR 000210。
 * GeoPackage 允许把 geometry_type_name 写实（POINT/LINESTRING/POLYGON），故按类型拆表，
 * 每张表只存一种几何——这也是 ArcGIS/QGIS 侧唯一可靠的读法。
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

// ---- GeoPackage 写入 ----

/**
 * 创建 GeoPackage 文件并写入工程数据。
 * 表结构（空间表按几何类型拆分，每层 gpkg_geometry_columns 写实类型，ArcGIS/QGIS 可靠识别）：
 *   - tracks:           LineString, name, date, color, hidden, line_width
 *   - measures_point:   Point, name, date, type, result, color, hidden, closed, line_width
 *   - measures_line:    LineString, 同上
 *   - measures_polygon: Polygon, 同上
 *   - photos:           Point, name, photo_path, timestamp, attachments(JSON), visible, group_id
 *   - media_groups:     (非空间) name, created_time, visible（fid 即 id）
 *   - survey_point:     Point, name, plot_type, attributes(JSON)
 *   - survey_polygon:   Polygon, 同上
 *   - project_meta:     key, value
 *   - layer_refs:       layer_path
 * 老库的 measures / survey_plots 混装单表不再创建；读取侧仍兼容（见 readGeoPackage），
 * 原地迁移见 Android GeoPackageDml.prepareSchema 与鸿蒙 gpkgPrepareSchema。
 */
/** 点层四至写成「包住全部要素再外扩」的实心框（鸿蒙侧同口径见 bridge/geopackage_core.cpp
 *  padPointExtents，那边的基准是 rtree 单元并框）。
 *  ArcMap 10.8 GUI 属性表首屏按 gpkg_contents 四至做空间枚举取 OID：紧框的框边会切进自己的点
 *  （实测旧库 3 点只出深在框内的 fid1），留 NULL 又少读最后一行（实测 4 行只出 1/2/3、单点层 0 行，
 *  双击列头才补齐）；只有严格包住每个要素的实心框出得全。外扩 5e-4 度（≈55 m，图上不可见）。
 *  本文件建库走 SPATIAL_INDEX=NO（Android 的 GDAL SQLite 没编 ST_*，带触发器会编译失败静默丢数据），
 *  没有 rtree 单元可量，故基准取 OGR 的层内存并框——由要素几何算出，重复导出不会把框越写越大。 */
static void padPointExtents(GDALDataset *ds) {
    static const double kPad = 0.0005;
    for (int i = 0; i < ds->GetLayerCount(); i++) {
        OGRLayer *ly = ds->GetLayer(i);
        if (ly == nullptr) continue;
        OGRwkbGeometryType gt = wkbFlatten(ly->GetGeomType());
        if (gt != wkbPoint && gt != wkbMultiPoint) continue;   // 线/面有面积、实测显示正常
        OGREnvelope env;
        if (ly->GetExtent(&env, TRUE) != OGRERR_NONE) continue;  // 空层：四至留给上面的退化规则
        char sql[640];
        snprintf(sql, sizeof(sql),
                 "UPDATE gpkg_contents SET min_x=%.9f, max_x=%.9f, min_y=%.9f, max_y=%.9f"
                 " WHERE table_name='%s'",
                 fmax(-180.0, env.MinX - kPad), fmin(180.0, env.MaxX + kPad),
                 fmax(-90.0, env.MinY - kPad), fmin(90.0, env.MaxY + kPad),
                 ly->GetName());
        CPLErrorReset();
        OGRLayer *res = ds->ExecuteSQL(sql, nullptr, "SQLITE");
        if (res != nullptr) ds->ReleaseResultSet(res);
    }
}

/** Android 框架 SQLiteDatabase 没编 rtree 模块（logcat 实测 CREATE VIRTUAL TABLE ... USING rtree
 *  报 no such module: rtree），Kotlin 侧既建不了也删不了 rtree 虚拟表：旧包清老库索引时影子表
 *  （普通表）删得掉、虚拟表删不掉，留下的半残目录项让 ArcMap 10.8 打开属性表直接报
 *  「无法确定 OID」（arcpy/GDAL 读同一张表却全绿，故 provider 侧检查反证不了它）。
 *  GDAL 自带 SQLite 编了 rtree，故索引统一在此重建：逐表 DROP 旧 rtree 对象 → CREATE VIRTUAL
 *  TABLE → 按 OGR 包络逐要素灌格 → 登记 gpkg_extensions → 点层四至写成外扩实心框。
 *  **不建触发器**：GDAL 默认那组触发器引用 ST_*，app 侧框架 SQLite 增量写会在编译触发器时失败
 *  并静默丢数据（0.4.1.x 事故）；索引改由 app 在每笔增量写提交后调本函数整体重建。幂等。 */
static bool rebuildSpatialIndex(const std::string &filePath) {
    GDALAllRegister();
    GDALDataset *ds = static_cast<GDALDataset *>(
            GDALOpenEx(filePath.c_str(), GDAL_OF_VECTOR | GDAL_OF_UPDATE, nullptr, nullptr, nullptr));
    if (ds == nullptr) {
        LOGE("rebuildSpatialIndex 打开失败: %s %s", filePath.c_str(), CPLGetLastErrorMsg());
        return false;
    }
    auto exec = [ds](const std::string &sql) {
        CPLErrorReset();
        OGRLayer *res = ds->ExecuteSQL(sql.c_str(), nullptr, "SQLITE");
        if (res != nullptr) ds->ReleaseResultSet(res);
        return CPLGetLastErrorType() == CE_None;
    };
    auto sqlQuote = [](const std::string &s) {
        std::string out;
        for (char ch : s) {
            if (ch == '\'') out += "''";
            else out += ch;
        }
        return out;
    };

    struct GeomCol {
        std::string table, col, gtype;
    };
    std::vector<GeomCol> cols;
    if (OGRLayer *gc = ds->ExecuteSQL(
                "SELECT table_name, column_name, geometry_type_name FROM gpkg_geometry_columns",
                nullptr, "SQLITE")) {
        for (OGRFeature *f = gc->GetNextFeature(); f != nullptr; f = gc->GetNextFeature()) {
            cols.push_back(GeomCol{f->GetFieldAsString(0), f->GetFieldAsString(1), f->GetFieldAsString(2)});
            OGRFeature::DestroyFeature(f);
        }
        ds->ReleaseResultSet(gc);
    }

    for (const GeomCol &c : cols) {
        const std::string rtab = "rtree_" + c.table + "_" + c.col;
        // 半残索引（影子表实体已丢）DROP 虚拟表会失败：吞掉，残留目录项走 writable_schema 直删
        exec("DROP TABLE IF EXISTS \"" + rtab + "\"");
        std::vector<std::string> left;
        if (OGRLayer *q = ds->ExecuteSQL(
                    ("SELECT name FROM sqlite_master WHERE name='" + sqlQuote(rtab) +
                            "' OR name LIKE '" + sqlQuote(rtab) + "_%'").c_str(), nullptr, "SQLITE")) {
            for (OGRFeature *f = q->GetNextFeature(); f != nullptr; f = q->GetNextFeature()) {
                left.push_back(f->GetFieldAsString(0));
                OGRFeature::DestroyFeature(f);
            }
            ds->ReleaseResultSet(q);
        }
        if (!left.empty()) {
            exec("PRAGMA writable_schema=ON");
            for (const std::string &n : left)
                exec("DELETE FROM sqlite_master WHERE name='" + sqlQuote(n) + "'");
            exec("PRAGMA writable_schema=OFF");
            // 直删目录项不改 schema cookie，同连接缓存还是旧的：RESET 强制重读（老 SQLite 无此值则忽略）
            exec("PRAGMA writable_schema=RESET");
            LOGW("rebuildSpatialIndex: %s 直删残留目录项 %zu 个", rtab.c_str(), left.size());
        }
        if (!exec("CREATE VIRTUAL TABLE \"" + rtab + "\" USING rtree(id, minx, maxx, miny, maxy)")) {
            LOGE("rebuildSpatialIndex: %s 建虚拟表失败 %s", rtab.c_str(), CPLGetLastErrorMsg());
            continue;
        }
        double box[4] = {0, 0, 0, 0};
        bool hasBox = false;
        long filled = 0;
        OGRLayer *ly = ds->GetLayerByName(c.table.c_str());
        if (ly != nullptr) {
            ly->ResetReading();
            for (OGRFeature *f = ly->GetNextFeature(); f != nullptr; f = ly->GetNextFeature()) {
                OGRGeometry *g = f->GetGeometryRef();
                if (g != nullptr && !g->IsEmpty()) {
                    OGREnvelope e;
                    g->getEnvelope(&e);
                    char sql[512];
                    snprintf(sql, sizeof(sql),
                             "INSERT INTO \"%s\" (id, minx, maxx, miny, maxy)"
                             " VALUES (%lld, %.17g, %.17g, %.17g, %.17g)",
                             rtab.c_str(), (long long) f->GetFID(),
                             e.MinX, e.MaxX, e.MinY, e.MaxY);
                    if (exec(sql)) filled++;
                    if (!hasBox) {
                        box[0] = e.MinX; box[1] = e.MaxX; box[2] = e.MinY; box[3] = e.MaxY;
                        hasBox = true;
                    } else {
                        box[0] = fmin(box[0], e.MinX); box[1] = fmax(box[1], e.MaxX);
                        box[2] = fmin(box[2], e.MinY); box[3] = fmax(box[3], e.MaxY);
                    }
                }
                OGRFeature::DestroyFeature(f);
            }
        }
        exec("CREATE TABLE IF NOT EXISTS gpkg_extensions (table_name TEXT, column_name TEXT, "
             "extension_name TEXT NOT NULL, definition TEXT NOT NULL, scope TEXT NOT NULL, "
             "CONSTRAINT ge_tce UNIQUE (table_name, column_name, extension_name))");
        exec("INSERT OR REPLACE INTO gpkg_extensions (table_name, column_name, extension_name,"
             " definition, scope) VALUES ('" + sqlQuote(c.table) + "','" + sqlQuote(c.col) +
             "','gpkg_rtree_index','F.3 RTree Spatial Index','write-only')");
        if (c.gtype == "POINT" || c.gtype == "MULTIPOINT") {
            char sql[512];
            if (!hasBox) {
                snprintf(sql, sizeof(sql),
                         "UPDATE gpkg_contents SET min_x=NULL, max_x=NULL, min_y=NULL, max_y=NULL"
                         " WHERE table_name='%s'", sqlQuote(c.table).c_str());
            } else {
                snprintf(sql, sizeof(sql),
                         "UPDATE gpkg_contents SET min_x=%.9f, max_x=%.9f, min_y=%.9f, max_y=%.9f"
                         " WHERE table_name='%s'",
                         fmax(-180.0, box[0] - 0.0005), fmin(180.0, box[1] + 0.0005),
                         fmax(-90.0, box[2] - 0.0005), fmin(90.0, box[3] + 0.0005),
                         sqlQuote(c.table).c_str());
            }
            exec(sql);
        }
        LOGI("rebuildSpatialIndex: %s 灌入 %ld 格", rtab.c_str(), filled);
    }
    GDALClose(ds);
    return true;
}

static bool writeGeoPackage(const std::string &filePath, const std::string &projectJson) {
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
        OGRLayer *layer = ds->CreateLayer("tracks", srs, wkbLineString25D, noSpatialIndexOptions());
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
            s.layer = ds->CreateLayer(s.table, srs, s.gtype, noSpatialIndexOptions());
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
        OGRLayer *layer = ds->CreateLayer("photos", srs, wkbPoint25D, noSpatialIndexOptions());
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
            s.layer = ds->CreateLayer(s.table, srs, s.gtype, noSpatialIndexOptions());
            if (s.layer == nullptr) {
                LOGE("CreateLayer %s 失败", s.table);
                continue;
            }
            createLayerFields(s.layer, {
                    {"name",      OFTString},
                    {"plot_type", OFTString},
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

/**
 * 从 GeoPackage 读取工程数据，返回与 Project.fromJson 兼容的 JSON 字符串。
 * 文件不存在或结构不符时返回空串。
 */
static std::string readGeoPackage(const std::string &filePath) {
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
        // 逗号才不会多也不会少）；老工程不动库也能在新版 app 里完整读回。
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

// ---- JNI 导出 ----

extern "C"
JNIEXPORT jboolean JNICALL
Java_com_zys_mobilemap_project_GeoPackageWriter_nativeWriteGeoPackage(
        JNIEnv *env, jobject /*thiz*/, jstring filePath, jstring projectJson) {

    if (filePath == nullptr || projectJson == nullptr) return JNI_FALSE;

    const char *fp = env->GetStringUTFChars(filePath, nullptr);
    if (fp == nullptr) return JNI_FALSE;
    std::string fpStr(fp);
    env->ReleaseStringUTFChars(filePath, fp);

    const char *pj = env->GetStringUTFChars(projectJson, nullptr);
    if (pj == nullptr) return JNI_FALSE;
    std::string pjStr(pj);
    env->ReleaseStringUTFChars(projectJson, pj);

    return writeGeoPackage(fpStr, pjStr) ? JNI_TRUE : JNI_FALSE;
}

extern "C"
JNIEXPORT jboolean JNICALL
Java_com_zys_mobilemap_project_GeoPackageWriterKt_nativeRebuildSpatialIndex(
        JNIEnv *env, jobject /*thiz*/, jstring filePath) {

    if (filePath == nullptr) return JNI_FALSE;

    const char *fp = env->GetStringUTFChars(filePath, nullptr);
    if (fp == nullptr) return JNI_FALSE;
    std::string fpStr(fp);
    env->ReleaseStringUTFChars(filePath, fp);

    return rebuildSpatialIndex(fpStr) ? JNI_TRUE : JNI_FALSE;
}

extern "C"
JNIEXPORT jstring JNICALL
Java_com_zys_mobilemap_project_GeoPackageWriter_nativeReadGeoPackage(
        JNIEnv *env, jobject /*thiz*/, jstring filePath) {

    if (filePath == nullptr) return nullptr;

    const char *fp = env->GetStringUTFChars(filePath, nullptr);
    if (fp == nullptr) return nullptr;
    std::string fpStr(fp);
    env->ReleaseStringUTFChars(filePath, fp);

    std::string json = readGeoPackage(fpStr);
    if (json.empty()) return nullptr;
    return env->NewStringUTF(json.c_str());
}

// 按 fid 惰性读取单张主照片 BLOB（photo_data）；库无该列（老库未重写）或无记录返回 nullptr。
// 打开工程不读 BLOB，仅在显示照片且回退时调用，避免秒级 IO。
extern "C"
JNIEXPORT jbyteArray JNICALL
Java_com_zys_mobilemap_project_GeoPackageWriter_nativeReadPhotoBlob(
        JNIEnv *env, jobject /*thiz*/, jstring filePath, jlong fid) {

    if (filePath == nullptr || fid <= 0) return nullptr;

    const char *fp = env->GetStringUTFChars(filePath, nullptr);
    if (fp == nullptr) return nullptr;
    std::string fpStr(fp);
    env->ReleaseStringUTFChars(filePath, fp);

    GDALAllRegister();
    GDALDataset *ds = static_cast<GDALDataset *>(
            GDALOpenEx(fpStr.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY, nullptr, nullptr, nullptr));
    if (ds == nullptr) return nullptr;

    jbyteArray result = nullptr;
    OGRLayer *layer = ds->GetLayerByName("photos");
    if (layer != nullptr) {
        OGRFeature *feat = layer->GetFeature((GIntBig) fid);
        if (feat != nullptr) {
            int bi = feat->GetFieldIndex("photo_data");
            if (bi >= 0 && !feat->IsFieldNull(bi)) {
                int size = 0;
                GByte *data = feat->GetFieldAsBinary(bi, &size);
                if (data != nullptr && size > 0) {
                    result = env->NewByteArray(size);
                    if (result != nullptr) {
                        env->SetByteArrayRegion(result, 0, size, reinterpret_cast<const jbyte *>(data));
                    }
                }
            }
            OGRFeature::DestroyFeature(feat);
        }
    }
    GDALClose(ds);
    return result;
}
