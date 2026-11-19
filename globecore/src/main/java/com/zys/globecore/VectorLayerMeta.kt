package com.zys.globecore

/**
 * 矢量图层级元数据（B1-a），由 [NativeMapView.vectorLayerMeta] 返回：取自 native 读取链的全量口径值，
 * 零额外 GDAL 打开，供宿主写回文档缓存（几何类型/要素数/四至），免每次冷启动重开文件。
 *  - [geomType]：0=空/未知、1=点、2=线、3=面、4=混合（按已加载要素采样归并）；
 *  - [featureCount]：数据全量要素总数，`-1` 表示本次未能确定（屏幕过滤重载取不到驱动计数），
 *    宿主应沿用旧缓存而非以子集冒充；
 *  - [hasExtent] + [extent]：数据全量 WGS84 四至 [minLon, minLat, maxLon, maxLat]，未知时 hasExtent=false。
 */
class VectorLayerMeta(
    val geomType: Int,
    val featureCount: Long,
    val hasExtent: Boolean,
    val extent: DoubleArray
)