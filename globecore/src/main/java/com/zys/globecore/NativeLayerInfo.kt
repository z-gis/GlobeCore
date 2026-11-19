package com.zys.globecore

/**
 * 图层元信息门面：矢量/栅格文件的四至、坐标系、字段名与 GDAL 版本/驱动清单，
 * 符号实现见 cpp/bridge/layer_info.cpp 与 gdal_info.cpp（`Java_com_zys_globecore_NativeLayerInfo_*`）。
 *
 * 依赖方向约定：globecore 先于 app 存在，JNI 符号只挂本模块类名；
 * app 侧（图层管理对话框、主界面缩放到图层、关于页）经本门面委托调用。
 */
object NativeLayerInfo {

    init {
        // 加载失败仅记录：后续 external 调用抛 UnsatisfiedLinkError，由调用方各自兜底（与宿主原行为一致）
        try {
            System.loadLibrary("globecore")
        } catch (e: UnsatisfiedLinkError) {
            android.util.Log.e("NativeLayerInfo", "Failed to load native library 'globecore'", e)
        }
    }

    /** 图层四至 [minLon, minLat, maxLon, maxLat]（矢量优先，栅格兜底，自动转 WGS84）；失败返回 null */
    external fun getLayerExtent(path: String, layerName: String = ""): DoubleArray?

    /** 图层坐标系描述文本（EPSG/PROJ 文本）；无法解析返回 null */
    external fun getLayerSrs(path: String, layerName: String = ""): String?

    /** 矢量数据子图层名清单（供 FileGDB 图层选择）；打开失败返回 null */
    external fun getVectorLayerNames(path: String): Array<String>?

    /** 指定矢量图层的字段名清单（供 SQL 查询与标注字段列表）；打开失败返回 null */
    external fun getVectorFieldNames(path: String, layerName: String = ""): Array<String>?

    /** 图层几何类型：0 点 / 1 线 / 2 面 / -1 未知（打开失败或混合几何）；空层名取首图层（KML 为跨子层并集采样） */
    external fun getLayerGeomType(path: String, layerName: String = ""): Int

    /** 图层几何构成掩码：bit0 点 / bit1 线 / bit2 面（可组合，KML 混合层=7）；打开失败/空层 0 */
    external fun getLayerGeomMask(path: String, layerName: String = ""): Int

    /** GDAL 版本字符串（如 "GDAL 3.9"），供关于页显示 */
    external fun getGdalVersion(): String?

    /** 已注册的矢量驱动清单文本（供关于页显示） */
    external fun getVectorDrivers(): String?
}
