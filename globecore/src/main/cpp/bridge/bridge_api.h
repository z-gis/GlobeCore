// bridge_api.h —— 数据 IO 桥（PROJ/GDAL 能力）的双平台共享核心 API。
//
// 设计口径（0.1.1.0 双平台改造）：桥接层是引擎仅有的三个平台适配点之一（日志/GL宿主/桥接）。
// 各 bridge/*.cpp 的计算逻辑收敛为本文件声明的纯 C++ 函数（std 字符串/容器进出、JSON 文本
// 作传输格式），平台绑定层各自薄封装：Android JNI 导出（同文件 #ifndef __OHOS__ 段）把
// jstring/jarray 转成 std 类型调核心；鸿蒙 NAPI（globecore-harmonyos cpp/ohos/napi_*.cpp）把
// napi_value 转成 std 类型调同一核心。双平台行为逐字节一致，单次改动同时生效。
#ifndef GLOBECORE_BRIDGE_API_H
#define GLOBECORE_BRIDGE_API_H

#include <cstdint>
#include <string>
#include <vector>

namespace gcbridge {

// ── srs.cpp：PROJ 初始化 / 坐标转换 / 版本 ──

/// PROJ 版本号，major*10000 + minor*100 + patch
int projVersion();

/// 设置全局 PROJ 上下文 proj.db 搜索路径（数据目录由宿主解压资源后传入），并做一次 EPSG:4326 校验
void initProjDataPath(const std::string &path);

/// 坐标转换（"源|目标" 管道缓存）：成功返回 true 并写出 outX/outY；管道创建失败或转换出错返回 false
bool convert(double x, double y, const std::string &srcCrs, const std::string &tgtCrs,
             double &outX, double &outY);

// ── gdal_info.cpp：GDAL 版本与驱动清单 ──

/// GDAL 版本字符串（GDALVersionInfo VERSION_NUM，形如 "30804"）
std::string gdalVersion();

/// 全部矢量驱动清单文本，逐行 "NAME（读/写|只读）"
std::string vectorDrivers();

// ── layer_info.cpp：图层四至 / 字段名 / 坐标系 ──

/// 图层四至（矢量优先、栅格兜底，投影坐标系重投影到 WGS84）：
/// layerName 非空时读取指定矢量子图层，为空保持首图层行为。
/// 成功写出 extent[4]={minLon,minLat,maxLon,maxLat} 返回 true；打不开/无四至/CAD 无 SRS 返回 false
bool layerExtent(const std::string &path, double extent[4], const std::string &layerName = std::string());

/// 矢量数据子图层名列表（FileGDB 图层选择等）；打不开返回空列表
std::vector<std::string> vectorLayerNames(const std::string &path);

/// 矢量指定图层字段名列表（layerName 为空取首图层）；打不开返回空列表
std::vector<std::string> vectorFieldNames(const std::string &path,
                                          const std::string &layerName = std::string());

/// 图层原始坐标系描述："名称\nproj4定义"；无 SRS 或打不开返回空串
std::string layerSrs(const std::string &path, const std::string &layerName = std::string());

/// 矢量指定图层几何类型：0 点 / 1 线 / 2 面 / -1 未知或混合（打不开同 -1）。
/// KML/KMZ 层声明不可信（驱动一律报点），按要素采样判定；单一几何给对应类型，混合/空层 -1
int layerGeomType(const std::string &path, const std::string &layerName = std::string());

/// 矢量指定图层几何构成掩码：bit0 点 / bit1 线 / bit2 面（可组合，如 KML 混合层=7）。
/// shp/gpkg/gdb 等层声明类型已知时直读；KML/KMZ 层声明不可信（驱动一律报点）按要素采样，
/// 空层名时并集扫全部子层（首层可能是空文件夹）；wkbUnknown 同样采样（合计上限 2000 条）。
/// 打不开/空层返回 0
int layerGeomMask(const std::string &path, const std::string &layerName = std::string());

// ── vector_io.cpp：矢量要素读取 / SQL 查询 / 统计 / 属性读写（JSON 传输） ──

/// 读要素集：返回 {"features":[...]}；打开失败返回空串（对应 JNI null）；
/// CAD 无坐标系返回 {"error":"..."}。hasFilter=false 全量读取（SQL 等），NaN 语义与 Android 口径一致：
/// 四至任一为 NaN 视为不过滤。includeAll=false 白名单模式仅保留 labelField 字段；
/// simplify=true 按 simplifyTolerance（度）做 Douglas-Peucker 简化。
std::string readVectorFeatures(const std::string &path,
                               double minLon, double minLat, double maxLon, double maxLat,
                               bool hasFilter, bool includeAll, const std::string &labelField,
                               bool simplify, double simplifyTolerance,
                               const std::string &layerName = std::string());

/// SQL 查询（OGR SQL / SQLite 方言）：成功 {"features":[...]}（可空数组），失败 {"error":"..."}；
/// 数据源打不开返回空串（对应 JNI null）
std::string queryVectorFeatures(const std::string &path, const std::string &sql);

/// 要素总数（layerName 非空时仅指定图层，否则遍历子图层精确计数）；打不开/指定层不存在返回 -1
long long countVectorFeatures(const std::string &path, const std::string &layerName = std::string());

/// 按 FID 就地写回属性字段（仅改现有字段；keys/values 等长）；
/// layerName 非空时严格限定该图层，避免多图层 FID 碰撞；成功 true，只读驱动/未命中/类型错误 false
bool updateFeatureAttributes(const std::string &path, long long featureId,
                             const std::vector<std::string> &keys,
                             const std::vector<std::string> &values,
                             const std::string &layerName = std::string());

/// 按 FID 单要素全字段回取（句柄 LRU 缓存复用，layerName 非空时严格限定图层）：
/// {"fields":{...}}；未找到/打不开返回空串
std::string getFeatureAttributes(const std::string &path, long long featureId,
                                 const std::string &layerName = std::string());

// ── vector_io.cpp：几何编辑（gdb/shp 面图斑分割/删除/合并，JSON 结果） ──
// 三者共同口径：layerName 必传；backupDir 必传（进程内首次写前整份备份，失败拒绝写）；
// 成功 {"ok":true,...}，失败 {"ok":false,"error":"..."}。运算在图层自身 SRS 下进行。

/// 删除要素（任意几何类型；shp 为标记删除，不自动 REPACK）
std::string deleteVectorFeature(const std::string &path, long long featureId,
                                const std::string &layerName, const std::string &backupDir);

/// 按线分割面图斑：lineWktWgs84 为 WGS84 折线 WKT（首末段自动延长贯穿）；
/// 最大块留原 FID（属性不动），其余块复制属性新建；面积闭合门禁不过不落库；
/// 成功 {"ok":true,"count":N,"newFids":[...]}
std::string splitPolygonByLine(const std::string &path, long long featureId,
                               const std::string &lineWktWgs84, const std::string &layerName,
                               const std::string &backupDir);

/// 合并两个面图斑：保留 fidKeep 的 FID 与属性，删除 fidRemove（不相离时结果为多部件）；
/// 成功 {"ok":true}
std::string mergeVectorFeatures(const std::string &path, long long fidKeep, long long fidRemove,
                                const std::string &layerName, const std::string &backupDir);

} // namespace gcbridge

#endif // GLOBECORE_BRIDGE_API_H
