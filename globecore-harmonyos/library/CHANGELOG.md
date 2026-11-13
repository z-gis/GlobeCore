# Changelog

本项目遵循 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/) 与[语义化版本](https://semver.org/lang/zh-CN/)。

## [0.1.5]

对应调查宝（MobileMap-harmonyos / MobileMap-android）0.4.2.0。

### Added
- `NativeVersion`：ArkTS 门面 + NAPI 导出 `engineVersion()` / `engineBuildId()`，宿主「关于」页可直接读引擎版本与构建 ID；版本单一真源为仓库根 `VERSION`，构建期派生，不再手写构建标识。
- 长按事件透传：`XComponentBridge::handleLongPress` 落地并经 `MapGestures` 回调给 ArkTS（回传坐标为 surface px，宿主按 `px ÷ densityPixels` 换算 vp）。

### Changed
- GeoPackage 引擎源（`bridge/geopackage_core.cpp`）：测量/样地按几何类型分表；`photos` 与测量表新增 `remark` 列；建表 `SPATIAL_INDEX=YES` 并对存量库开库自愈补建 rtree。
- **修复**：零面积图层级四至退回 `NULL`（增量写 `finishTable` 与整文件导出 `writeGeoPackage` 两处，`<1e-9` 度容差判退化）——单个点要素的零面积四至会让 ArcMap 10.8 GUI 首屏属性表空白。
- `index.d.ts` 补长按与 `NativeVersion` 类型声明；`oh-package.json5` 版本 0.1.4 → 0.1.5。

## [0.1.4]

### Added
- GeoPackage 工程读写鸿蒙侧 NAPI 桥（`NativeGpkg`、`napi_geopackage.cpp`），与 Android 端对齐。
- 新增 `NativeTiles` 瓦片缓存辅助导出。

### Changed
- CMake 补齐 `bridge/geopackage_core.cpp` 引擎共享源。
- `index.d.ts` 补 GeoPackage / 瓦片相关类型声明。

## [0.1.3]

### Changed
- 同步 Android 端 0.1.4.0 引擎改动：栅格/底图瓦片缓存入库时间（`added_at`）与相关工作。

## [0.1.2]

### Changed
- 版本号由 0.1.1 提升至 0.1.2，与 Android 端 0.1.2.0 保持一致。

## [0.1.1]

### Added
- 鸿蒙（HarmonyOS NEXT）地图渲染 HAR：ArkTS 门面 + NAPI + 共享 C++ 渲染引擎。
- 支持 2D/3D 视图、瓦片底图（在线/离线）、矢量图层与要素拾取高亮、测量加点连线、定位标记。
- 内置 PROJ 投影数据（`NativeSrs.initProjData`）与 HTTPS CA 证书校验（`NativeNet.initCaBundle`）。
- 坐标反算、SRS 解析、矢量范围查询等公开 API（详见 `Index.ets` 导出清单）。
- 打包 `arm64-v8a`、`x86_64` 两个 ABI 的 `libglobecore.so`（静态链接 GDAL / PROJ / libcurl 等）。

## [0.1.0]

### Added
- GlobeCore C++ 渲染引擎初版，独立实现 Mercator 投影与球体渲染。
