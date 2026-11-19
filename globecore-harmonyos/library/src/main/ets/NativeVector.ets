// NativeVector.ets —— 矢量数据 IO 门面（对应 Android NativeVector.kt，
// 实现见 engine bridge/vector_io.cpp gcbridge 核心 + ohos/napi_vector_io.cpp NAPI 导出）。
//
// 返回值统一为 JSON 字符串（native 与 ArkTS 间以 JSON 传递，要素数上限在 C++ 层控制防 OOM）。
// 宿主侧 JSON 解析与业务包装在 app 层（对齐 Android GdalVectorReader）。
import gc from 'libglobecore.so';

export class NativeVector {

  /**
   * 读取要素列表：extent 四分量任一为 NaN 时读全部，否则按 WGS84 范围空间过滤
   * （NaN 归一在 NAPI 层完成，口径同 JNI wrapper）。
   * includeAllFields=false 时 C++ 仅保留 labelField 白名单字段（延迟属性读取模式）；
   * simplifyGeometry=true 时重投影后经 OGRGeometry::Simplify(tolerance) 简化顶点。
   */
  static readVectorFeatures(path: string, minLon: number, minLat: number,
    maxLon: number, maxLat: number, includeAllFields: boolean, labelField: string,
    simplifyGeometry: boolean, simplifyTolerance: number, layerName: string = ''): string | null {
    return gc.nativeReadVectorFeatures(path, minLon, minLat, maxLon, maxLat,
      includeAllFields, labelField, simplifyGeometry, simplifyTolerance, layerName);
  }

  /** 按 FID 单要素回取全字段（延迟属性读取模式配套），未找到 null */
  static getFeatureAttributes(path: string, featureId: number, layerName: string = ''): string | null {
    return gc.nativeGetFeatureAttributes(path, featureId, layerName);
  }

  /** 执行属性 SQL 查询，返回命中要素 JSON（语句错误含 {"error":"…"}） */
  static queryVectorFeatures(path: string, sql: string): string | null {
    return gc.nativeQueryVectorFeatures(path, sql);
  }

  /** 快速统计要素总数（layerName 空串遍历全部子图层求和），打开失败 -1 */
  static countVectorFeatures(path: string, layerName: string = ''): number {
    return gc.nativeCountVectorFeatures(path, layerName);
  }

  /** 按 FID 就地写回属性字段到源文件；只读驱动/字段不存在 false */
  static updateFeatureAttributes(path: string, featureId: number,
    keys: string[], values: string[], layerName: string = ''): boolean {
    return gc.nativeUpdateFeatureAttributes(path, featureId, keys, values, layerName);
  }

  /** 删除要素（gdb/shp，任意几何类型）；返回 JSON {"ok":true} / {"ok":false,"error":"…"}。
   *  backupDir 必传：进程内首次几何写前整份备份，备份失败拒绝写 */
  static deleteVectorFeature(path: string, featureId: number,
    layerName: string, backupDir: string): string {
    return gc.nativeDeleteVectorFeature(path, featureId, layerName, backupDir);
  }

  /** 按线分割面图斑（lineWkt 为 WGS84 折线 WKT）；最大块留原 FID，其余块复制属性新建；
   *  返回 JSON {"ok":true,"count":N,"newFids":[…]} / {"ok":false,"error":"…"} */
  static splitPolygonByLine(path: string, featureId: number, lineWkt: string,
    layerName: string, backupDir: string): string {
    return gc.nativeSplitPolygonByLine(path, featureId, lineWkt, layerName, backupDir);
  }

  /** 合并两个面图斑：保留 fidKeep 的 FID 与属性，删除 fidRemove；返回 JSON {"ok":…} */
  static mergeVectorFeatures(path: string, fidKeep: number, fidRemove: number,
    layerName: string, backupDir: string): string {
    return gc.nativeMergeVectorFeatures(path, fidKeep, fidRemove, layerName, backupDir);
  }
}
