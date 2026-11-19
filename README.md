# GlobeCore

本项目是一套**独立实现**的 **C++ 共享渲染引擎，四平台产物**：

| 平台 | 宿主 | 桥接 | 产物 |
|------|------|------|------|
| **Android** | Kotlin + `GLSurfaceView` | JNI | AAR（`com.zys:globecore`） |
| **HarmonyOS NEXT** | ArkTS + `XComponent` | NAPI | HAR（`@zys/globecore`） |
| **Windows** | Qt5 `QOpenGLWidget` | 直接 C++ 调用（无 JNI/NAPI 编解码层） | 可执行 exe |
| **Linux**（含麒麟/UOS/龙芯） | Qt5 `QOpenGLWidget` | 同上 | 可执行二进制 |

门面层（`NativeMapView` 等）只做接口转发，相机、瓦片网格、取瓦片与缓存、矢量读取/三角剖分、
OpenGL ES 2.0 绘制全部在 native 完成，并内联编译了 GDAL/OGR、PROJ、libcurl 全套第三方静态库能力。

当前版本 **0.1.6.0**：矢量几何编辑（GEOS 驱动的要素删除/按线分割面/面合并，首次几何写前整份自动备份、备份失败拒绝写）、KML 样式通道补全（LabelStyle/IconStyle 解析，scale=0 显式隐藏标注，内嵌 PNG 图标手写解码去重出图）、图层级元数据 `vectorLayerMeta`（几何类型/要素数/四至随读取链零额外开销返回，宿主缓存免冷启动重开文件）。上一版 0.1.5.0：版本号单一真源（仓库根 `VERSION` + 构建期派生构建 ID + 三宿主 `NativeVersion` 读取）、GeoPackage 工程库改造（测量/样地按几何类型分表、`photos` 与测量表加 `remark`、建表 `SPATIAL_INDEX=YES` 并自愈补建 rtree、零面积图层级四至退回 `NULL` 修 ArcMap 10.8 属性表首屏空白）、3D 定位标识改纯色无光照通路、鸿蒙触摸桥长按事件透传。再上一版 0.1.4.0：GeoPackage 工程读写（`geopackage_io`，七表结构 + JSON 桥接 + 原子写 + SetFID 记录 id 持久化）、着色器精度修复（顶点阶段归一化法向/视线方向，修复真机 3D 光照无过渡问题）、瓦片缓存 MBTiles 单文件后端（含 `added_at` 入库时间列）；tag 后追加（未重新打版）：鸿蒙 HAR 构建补齐引擎源清单（修复 so 链接缺符号）、photos 表新增 `photo_data` BLOB（主照片随工程文件入库）、鸿蒙侧 GeoPackage NAPI 桥（`NativeGpkg`/`NativeTiles`）与共享引擎源 `geopackage_core`。

## 它是干什么的

一句话：**给手机 App 和桌面应用一个能显示 2D 地图 / 3D 地球、能直接读 shp·tif·kml、能离线用的地图渲染内核**。
瓦片下载与缓存、坐标系转换、几何三角剖分、GL 着色器都不用自己写——`NativeMapView` 摆进布局，调几个
方法就有地图；GDAL/OGR、PROJ、libcurl 全部静态链进产物，宿主**无需 NDK/CMake、不接任何在线地图厂商
SDK**。

### 能力清单

| 分类 | 具体能力 | 入口 |
|---|---|---|
| 视图 | 2D 平面墨卡托（正交）/ 3D WGS84 球体（透视，可旋转、俯仰、地平裁剪），两模式共用一套相机，切换保持视角连续 | `setViewMode` / `setCamera` / `getCamera` |
| 底图 | 任意 XYZ 瓦片图源（`{z}/{x}/{y}` URL 模板）多层叠加；注记层透明混合置顶；超出图源最大级别拉伸末级纹理（无限放大不出 404 占位块）；URL 传空即纯离线读缓存 | `addTileLayer` |
| 缓存 | 瓦片缓存双后端：`cacheDir` 以 `.mbtiles` 结尾走 SQLite **MBTiles 单文件**（WAL、标准 tiles/metadata 表、TMS y 翻转、扩展列 `added_at` 入库时间，老库自动 ALTER 补列），否则按 `<cacheDir>/<z>/<x>_<y>.tile` 目录落盘；2D/3D 纹理缓存同键复用；取瓦片走 native 后台线程池，就绪异步上屏 | 同上（`cacheDir`） |
| 本地影像 | tif/img 等 GDAL 可打开格式，双通路：`addRasterLayer` native 重投影后按全球墨卡托即时切片并回写缓存复用（级别由栅格分辨率自动推算）；`addRasterImageLayer` 整幅直读单张贴图按 WGS84 四至贴面（UI 线程零 GDAL 立即返回，超 GL 纹理/内存帽沿 overviews 降采样，全幅 sidecar 磁盘缓存二次打开秒级就绪） | `addRasterLayer` / `addRasterImageLayer` |
| 矢量 | shp/kml/kmz/dwg/dxf 等 OGR 可打开格式**直读文件**→ 重投影 WGS84 → earcut 三角剖分；面填充/描边/线/点/图标 billboard/文字标注（字形图集，可复用系统 CJK 字体，零 APK 增量） | `addVectorLayer` / `VectorStyle` / `setFontPath` |
| 大数据矢量 | 按屏幕范围增量重载（Swap-on-ready，重载期无空窗）、单次要素预算、加载中状态轮询、按级别隐藏、样式变更就地换层不闪图 | `updateVectorExtent` / `hasVectorLoading` / `setVectorMinLevel` / `setVectorLayerVisible` / `removeVectorLayer` |
| 拾取与属性 | 单击命中 `[layerIndex, fid]`；回取要素 WGS84 几何用于选中高亮；屏幕点→经纬度（采集/测量加点）；范围过滤 + 字段白名单 + 几何简化读取、按 FID 全字段回取、属性 SQL 查询、要素计数、按 FID 写回源文件 | `pickVector` / `featureGeometry` / `screenToGeo` / `NativeVector` |
| 几何编辑 | gdb/shp 源文件要素**删除 / 按线分割面 / 面合并**（GEOS 运算，WGS84 折线首末段自动延长贯穿；分割最大块留原 FID、合并保留指定 FID 与属性）；每个数据集进程内首次几何写前整份自动备份（gdb 整目录 / shp 文件族，固定名滚动留最新 1 份），备份失败拒绝写 | `NativeVector.deleteVectorFeature` / `splitPolygonByLine` / `mergeVectorFeatures` |
| 图层元数据 | 读取链顺带返回图层级几何类型（采样归并）/全量要素数/全量 WGS84 四至，零额外 GDAL 打开，宿主写文档缓存免冷启动重开文件 | `NativeMapView.vectorLayerMeta` / `VectorLayerMeta` |
| 业务叠加层 | 运行时内存几何层（点/线/面覆盖式推送）：测量、轨迹、拍照标识、样地等业务图形；瞬态高亮层可退出拾取竞争 | `addOverlayLayer` / `updateOverlay*` / `setOverlayNoPick` |
| 定位标记 | 蓝点或自定义罗盘图标 + 方位角箭头，屏幕固定尺寸不随缩放，可由 1Hz 定位回调驱动 | `setLocationMarker` / `setLocationMarkerIcon` |
| 坐标转换 | PROJ 任意 EPSG / PROJ 文本互转；`proj.db` 与格网改正数随模块分发（Android assets / 鸿蒙 rawfile），宿主一行初始化 | `NativeSrs.initProjData` / `convert` |
| 数据元信息 | 文件四至（非 WGS84 自动重投影）、坐标系描述、字段名清单、GDAL 版本与已注册驱动清单 | `NativeLayerInfo` |
| 交互手势 | 平移 / 捏合缩放（聚焦缩放）/ 单击取点 / 松手惯性滑行；双指旋转与双指俯仰（tilt，钳 [0,80]）仅 3D 生效，识别器可摘出复用 | `MapGestures` / `setOnTapListener` |
| 运行开销 | OpenGL ES 2.0；按需渲染（静止不重绘，省电）；门面方法只做 native 状态更新，可任意线程调用（含 Surface 创建前） | — |
| 多平台 | 同一套 C++ 引擎源四侧共用（鸿蒙/桌面经 `GLOBECORE_ENGINE_ROOT` 直接引用，不复制不搬迁）：Android JNI/AAR，HarmonyOS NEXT NAPI/HAR，Windows/Linux Qt5 Widgets 可执行程序 | — |

### 适合这些场景

- **离线可用的移动端 GIS**（外业调查、样地、国土/林业巡检）：瓦片缓存 + 本地 shp/tif 直读，无网也能出图
- **离线可用的桌面 GIS**（内网数据浏览、现场核查、大屏展示）：同一引擎跑 Windows/Linux，无需额外开发
- 已有自建 WMTS / 高德 / OSM 等**任意 XYZ 图源**，只想快速塞进 App、不想写渲染层与缓存层
- 需要**读 GIS 文件并做属性交互**：点选要素、展示字段、SQL 查询、属性改写回写
- 需要 2D 地图与 3D 地球在**同一视图、同一相机**之间来回切换
- **HarmonyOS NEXT（纯血鸿蒙，无 AOSP 兼容层）** 需要一套原生 GLES 地图内核（0.1.1.0 起）

### 不包含

- 不带业务 UI（图层树、底图切换面板、工具条等由宿主自绘；仓库内两端 demo 仅作调用示例）
- 不内置地理编码、路径规划、POI 检索；几何编辑仅到 gdb/shp 源文件的删除/分割/合并（0.1.6.0 起），运行时叠加层几何仍由宿主自行驱动
- 不提供 iOS 产物，也不做服务端矢量切片（瓦片要么在线取、要么由本地栅格现切）
- 不依赖、未链接、未衍生任何第三方地球渲染引擎源码（详见文末「许可与第三方声明」）

> 看完这段决定要用 → 直接跳「API 概览与快速上手」（Kotlin 最小用例）或「鸿蒙 HarmonyOS NEXT
> 集成」（ArkTS 最小用例）或「桌面宿主」（Qt5 Widgets）；想先跑起来看效果 → 两端 demo 见「功能演示 App」与「演示工程
> globecore-harmonyos」，桌面 demo 见 `globecore-desktop/`。

## 仓库结构

```
GlobeCore/
├── globecore/                    # Android Library 模块（Kotlin 门面 + cpp 渲染内核；引擎源在此）
│   └── src/main/cpp/
│       ├── jniLibs/<abi>/           # 第三方预编译 .a（编译产物，不入仓，见「0 → 1 从零构建」）
│       └── include/                 # 三方头（gdal/proj/curl/openssl/sqlite/zlib 由构建生成，不入仓）
│                                    #   stb/、earcut.cpp 与 geos/ 为仓库自带 vendored 源/头，随仓提供
├── globecore-android/               # 功能演示 App（MainActivity 菜单逐项体验，project 依赖库模块）
├── globecore-harmonyos/             # HarmonyOS NEXT 工程（DevEco Studio 打开；library HAR + entry 演示 HAP）
│   └── library/src/main/cpp/        #   鸿蒙专属源（EGL/XComponent/NAPI）+ 经 GLOBECORE_ENGINE_ROOT 引用引擎源
├── globecore-desktop/               # 桌面宿主工程（Windows/Linux，Qt5 Widgets）
│   ├── CMakeLists.txt               #   依赖定位 + GL 后端选择 + 引擎源引用
│   └── src/                         #   QOpenGLWidget 宿主 + 图层面板 + 主窗口
├── build-scripts/                   # 第三方静态库编译脚本（WSL/Linux；--target android|ohos|windows|linux）
└── gradle/ + 根构建脚本             # 独立 Gradle 工程（Gradle 9.4.1 / AGP 9.2.1）
```

> 若干本地文件**不入仓**：`操作说明.md`、`版本迭代.md`、`HAR发布指南.md`（HAR ohpm 发布
> 操作手册）与 `build-har.ps1` / `publish-har.ps1`（HAR 本地构建/发布脚本，涉及维护者本机
> ohpm 私钥环境）仅存于维护者工作区，克隆本仓库不会得到；上述排除不影响「0 → 1 从零构建」
> 与各端集成流程。

## 0 → 1 从零构建

新克隆本仓库**不含**下列编译产物，需要先运行 `build-scripts` 一键生成，之后 Gradle / Android
Studio 才能编译通过：

| 产物 | 位置 | 是否入仓 | 生成方式 |
|---|---|---|---|
| 第三方 `.a`（每 ABI 16 个） | `globecore/src/main/cpp/jniLibs/{x86_64,arm64-v8a}/` | ❌ | `build-all.sh`（GEOS 经 `build-geos.sh`） |
| 三方头文件 | `globecore/src/main/cpp/include/{gdal,proj,curl,openssl,sqlite}`、`zlib.h`/`zconf.h` | ❌ | `build-all.sh`（install_headers，双平台共用） |
| PROJ 运行期数据 | `globecore/src/main/assets/proj/`（proj.db 等） | ❌ | `build-all.sh`（install_proj_data） |
| 鸿蒙第三方 `.a`（每 ABI 16 个） | `build-scripts/out/ohos/{arm64-v8a,x86_64}/` | ❌ | `build-all.sh --target ohos` |
| 鸿蒙 PROJ 运行期数据 | `globecore-harmonyos/library/src/main/resources/rawfile/proj/` | ❌ | 同上（install_proj_data 按平台落位） |

native 构建需要每 ABI 16 个 `.a`（约 580MB/ABI，其中 libgdal.a 约 330MB、libgeos.a 约 135MB），体积过大不随仓库分发：

```
libgdal.a  libproj.a  libsqlite3.a  libkmlbase.a  libkmldom.a  libkmlengine.a
libkmlxsd.a  libkmlconvenience.a  libkmlregionator.a  liburiparser.a
libminizip.a  libexpat.a  libz.a  libcurl.a  libgeos.a  libgeos_c.a
```

> GEOS（3.12.2，供 GDAL 几何运算：分割/合并）由 `build-scripts/build-geos.sh` 产出，
> 自带「已装即跳过」幂等闸；GDAL 以 `GDAL_USE_GEOS=ON` 重新配置链接。

> ⚠️ `jniLibs/` 的 ABI 目录名必须与 `ANDROID_ABI` 完全一致。
> `libcurl.a` 内部已静态打包 OpenSSL 1.1.1w + zlib，无需再单独链
> libssl/libcrypto。

### 路径 A：用 build-scripts 一键自行编译（推荐）

> **注意**：预编译产物包（`globecore-prebuilt-libs-*.zip`）已停止随版本发布，请使用路径 B 自行编译。
> 历史版本 v0.1.0.0 曾提供预编译包，但当前版本 0.1.6.0 的三方库可能有更新，建议重新编译以确保兼容性。

脚本位于 **`build-scripts/`**，在 **WSL2 / Linux** 下运行（Windows 直接跑不通）。一次执行即
**同时产出 x86_64 与 arm64-v8a 两套共 28 个 `.a`**，并自动刷新 `include/` 三方头与
`assets/proj/` 数据，全部落回仓库对应目录。

依赖（脚本会自动探测 / 下载，一般无需手动准备）：
- Android NDK **r23b**（编译期工具链；与模块自身 Gradle 构建用的 NDK 28.x 不冲突，静态库 ABI 兼容）
- cmake ≥ 3.22（Linux 版）
- 网络可达 github / osgeo / sqlite 等源码站（首次会下载各 tarball）

只需一条命令：

```bash
cd build-scripts
bash build-all.sh
```

要点：
- 无需手改 ABI / MAIN_DIR。脚本内置双 ABI 循环，按依赖顺序构建
  （expat → minizip/zlib → uriparser → openssl → curl → boost 头 → libkml → sqlite3 → proj → geos → gdal）。
- **WSL 下若脚本在 Windows 挂载盘（`/mnt/<盘>`，9p/drvfs）**：NDK/cmake 解压出的符号链接与可执行位
  无法保留，脚本会自动把构建工作区重定向到原生目录 `~/android-jni-build`（ext4），产物仍按仓库路径
  落回挂载盘上的 `jniLibs/`、`include/`、`assets/proj/`。
- 可离线复用：把已下载的 `*.tar.gz`/`*.zip` 与 `boost/` 头放进 `build-scripts/third-party/`
  （`PKG_CACHE`），脚本会 `cp -n` 种入工作区，避免重复下载。
- **鸿蒙产物**：把 `--target ohos` 追加到任一命令即可（`bash build-all.sh --target ohos`），
  ABI 换为 `arm64-v8a`（真机）+ `x86_64`（DevEco 模拟器），工具链改用 OHOS NDK。
  华为侧 NDK 需登录账号下载，脚本只探测不自动下载：解压 Command Line Tools SDK 里的
  `.../sdk/default/openharmony/native` 后 `export OHOS_NDK_ROOT=<路径>/openharmony/native`
  （或放入 `build-scripts/ndk/` 下），探测口径 `llvm/bin/clang` + `build/cmake/ohos.toolchain.cmake`。
  产物落 `build-scripts/out/ohos/<abi>/`，三方头与 `assets/proj` ↔ `rawfile/proj` 按平台自动分流，
  与 Android 产物目录完全隔离、可重复交叉构建。

各源码包版本（须与生成头文件配套）：

| 源码包 | 版本 | 产物 |
|---|---|---|
| gdal | 3.7.0 | libgdal.a |
| proj | 9.0.0 | libproj.a + assets/proj 数据 |
| sqlite-autoconf | 3370200 | libsqlite3.a |
| libkml | 1.3.0 | libkml{base,dom,engine,xsd,convenience,regionator}.a |
| expat | 2.4.8 | libexpat.a |
| zlib | 1.2.13 | libz.a + libminizip.a |
| uriparser | 0.9.8 | liburiparser.a |
| openssl | 1.1.1w | 并入 libcurl.a |
| curl | 8.4.0 | libcurl.a |
| geos | 3.12.2 | libgeos.a + libgeos_c.a（GDAL_USE_GEOS=ON） |
| boost | （仅头文件） | libkml 编译依赖 |

## 构建 AAR

1. 完成上面「0 → 1」拿到 `.a` + 头 + PROJ 数据。
2. 构建：

   ```bat
   gradlew.bat :globecore:assembleRelease
   ```

   产物：`globecore/build/outputs/aar/globecore-release.aar`（另自动产出同名带版本号副本
   `outputs/aar-versioned/globecore-<version>-release.aar`，便于宿主按版本落 `libs/` 管理）。
   首次构建会由 CMake 全量编译 native 内核并静态链接 GDAL 链。

构建环境：JDK 21+（wrapper 自动解析）、Android SDK（compileSdk 37）、NDK `28.2.13676358`、
CMake `3.22.1`。验证链接是否缺库：报 `cannot find -lxxx` / `Unable to find library` 即 `.a`
缺文件或目录名不对。

## 引用方式：Maven 坐标（推荐，Gradle/IDE 自动下载）

发布产物托管在本仓库的 **GitHub Pages Maven 仓**，宿主**无需手动下载 AAR**——在 `settings.gradle.kts`
的 `dependencyResolutionManagement.repositories` 里加一行仓库，再按坐标引用：

```kotlin
// settings.gradle.kts
dependencyResolutionManagement {
    repositories {
        google()
        mavenCentral()
        maven { url = uri("https://z-gis.github.io/GlobeCore/maven") } // globecore
    }
}
```

```kotlin
// app/build.gradle.kts
android {
    defaultConfig {
        minSdk = 24
        ndk { abiFilters += listOf("x86_64", "arm64-v8a") }
    }
}
dependencies {
    implementation("com.zys:globecore:0.1.6.0")   // 自动下载；传递依赖（androidx core-ktx）随之带入
}
```

> 注意：仓库地址要加在 **`dependencyResolutionManagement.repositories`**（解析 `implementation` 依赖用）；
> 只加进 `pluginManagement.repositories` 不对——那处只管 Gradle 插件，坐标会报
> `Could not find com.zys:globecore:x.y.z`。本仓库的 `globecore-android` 演示模块同样按此配置，
> 把 `implementation(project(":globecore"))` 换成上面的 Maven 坐标即可验证“外部消费者”体验。
>
> 与下方手动 files() 方式的区别：Maven 坐标会自动解析传递依赖（无需再手写 `core-ktx`）。
> 其余（`NativeSrs.initProjData` 初始化、宿主自行声明 `INTERNET` 权限、`NativeMapView` 用法）与
> 「AAR 三步曲」的第二~四步完全一致。
>
> 发布方式：**本地手工部署**（仓库 CI workflow 已移除，推 `v*` tag 不会触发自动发布）——本地编 AAR
> 后 overlay 部署到 `gh-pages:/maven` 分支（保留历史版本目录，Gradle `publish` 产物拷入 gh-pages
> worktree 提交推送）。

## 备选：手动引入 AAR 文件（无网络仓库时的“三步曲”）

globecore 以 **AAR 文件**方式集成，无需引入源码模块。

**第一步：放入 AAR** —— 把 `globecore-release.aar` 复制到宿主工程 `app/libs/`（宿主无需安装
NDK/CMake，渲染内核已编译进 AAR 的 `jni/*.so`）。

**第二步：声明依赖** —— `app/build.gradle.kts`：

```kotlin
dependencies {
    // files() 方式不解析传递依赖，宿主需自带 androidx core-ktx
    implementation(files("libs/globecore-release.aar"))
    implementation("androidx.core:core-ktx:1.10.1")
}

android {
    defaultConfig {
        minSdk = 24
        ndk {
            // AAR 仅打包这两个 ABI，宿主保持一致避免运行期找不到 .so
            abiFilters += listOf("x86_64", "arm64-v8a")
        }
    }
}
```

AAR 内置的 `proguard.txt`（consumer rules）会自动生效，宿主开混淆也无需额外配置。

**第三步：启动初始化** —— PROJ 数据（proj.db 与格网改正数文件）随 AAR assets 分发、合入宿主
APK。宿主启动时（首次坐标转换 / 建图层之前）调用一次：

```kotlin
// 解压 assets/proj 到 filesDir/proj 并设置 PROJ 搜索路径；已存在的文件跳过，幂等可重复调
com.zys.globecore.NativeSrs.initProjData(context)
```

未初始化时坐标转换按既有口径返回 `null`（不崩溃），调用方需自行回退。验证集成：

```kotlin
NativeSrs.convert(116.4, 39.9, "EPSG:4326", "EPSG:3857")  // 非 null 即成功
```

集成常见问题：
- **`UnsatisfiedLinkError: libglobecore.so`**：宿主 abiFilters 未包含目标 ABI，或 APK 里同名
  .so 被其它依赖覆盖。
- **坐标转换全部返回 null**：漏了第三步 `initProjData`。
- **升级 AAR 后 assets 旧数据残留**：解压逻辑按「文件已存在即跳过」，升级 PROJ 数据需先清应用数据
  （或自行删除 `filesDir/proj`）。

## API 概览与快速上手

公开 API 均为 Kotlin 门面类（`com.zys.globecore` 包），JNI 细节封装在 internal 的
`NativeLib` 中，宿主不需要直接接触。各方法语义以源码 KDoc 为准，本节只给地图接入最小路径。

门面类一览：

| 类 | 职责 |
|---|---|
| `NativeMapView` | 地图视图（继承 GLSurfaceView）：相机、视图模式、瓦片/栅格/矢量/叠加层、拾取、定位标记 |
| `NativeSrs` | PROJ 初始化（`initProjData`）与任意坐标系互转（`convert`）、PROJ 版本 |
| `NativeLayerInfo` | 矢量/栅格文件元信息：四至、坐标系、字段名（建图层前探测用） |
| `NativeVector` | 矢量读写与 SQL 查询桥接（GDAL/OGR 能力入口） |
| `NativeVersion` | 引擎版本号 `engineVersion()` 与构建 ID `engineBuildId()`（关于页/日志用，见「版本号与构建 ID」） |
| `Camera` / `Position` / `VectorExtent` / `VectorStyle` / `FeatureGeometry` | 值对象 |
| `MapGestures` | 手势识别（已内联进 `NativeMapView`，自定义视图时复用） |

最小用例：显示在线瓦片底图：

```kotlin
class MapActivity : AppCompatActivity() {

    private lateinit var map: NativeMapView

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // 一次性：解压 AAR 内置 proj 数据并配置 PROJ 搜索路径（见上文第三步）
        NativeSrs.initProjData(this)

        map = NativeMapView(this)
        setContentView(map)

        // 瓦片层：磁盘缓存目录 + URL 模板（{z}/{x}/{y} 占位）+ 图源最大级别
        map.addTileLayer(
            cacheDir = File(filesDir, "tiles/img").absolutePath,
            urlTemplate = "https://.../wmts?...&TILEMATRIX={z}&TILEROW={y}&TILECOL={x}",
            maxLevel = 18,
        )
        // 相机：经纬度（度）+ 高度（米）
        map.setCamera(Camera(latitude = 39.9, longitude = 116.4, altitude = 3_000_000.0))
    }

    // GLSurfaceView 生命周期要求
    override fun onResume() { super.onResume(); map.onResume() }
    override fun onPause() { super.onPause(); map.onPause() }
    override fun onDestroy() { map.destroy(); super.onDestroy() }  // 释放 native 实例
}
```

3D 球体：

```kotlin
map.setViewMode(NativeMapView.ViewMode.THREE_D)  // 与 2D 共用相机状态，切换保持视角连续
```

矢量图层与拾取：

```kotlin
// OGR 可打开的任意格式；样式颜色为 #AARRGGBB 打包 Int；异步读取+三角剖分，就绪自动重绘
// （后续参数：图标像素/尺寸、加载范围、要素上限，均有默认值）
val idx = map.addVectorLayer(path, style /* VectorStyle */)

map.setOnTapListener { x, y ->
    val hit = map.pickVector(x, y)                       // [layerIndex, fid]，未命中 null
    if (hit != null) { val geo = map.featureGeometry(hit[0].toInt(), hit[1]) }
    val pos = map.screenToGeo(x, y)                       // 单击转经纬度（采集/测量加点）
}
```

大数据集用 `updateVectorExtent(index, extent, maxFeatures)` 按屏幕范围增量重载（Swap-on-ready
无空窗），`hasVectorLoading()` 轮询驱动「加载中」提示。

业务叠加层（测量/轨迹/拍照标识）：`addOverlayLayer` 建运行时内存几何层，经
`updateOverlayPoints/Lines/Polygons` 覆盖式推送，`removeOverlayLayer` 移除；瞬态高亮层可
`setOverlayNoPick` 退出拾取竞争。

线程约定：
- 所有 `NativeMapView` 公开方法只做 native 状态更新 + `requestRender`，不涉及 GL 调用，可在任意
  线程调用（含 Surface 创建前）；
- 矢量读取、瓦片下载在 native 后台线程池完成，就绪后回调 `requestRender` 异步上屏。

## 功能演示 App（globecore-android 模块）

仓库内置一个演示应用，逐项展示库能力：

1. 瓦片底图（在线高德影像，**仅 3D**）+ 放大/缩小/旋转/仰角按钮 + 单击取点
2. 2D / 3D 视图切换 + 倾斜视角 + 放大/缩小
3. 矢量图层（内置 GeoJSON，默认 2D）+ 要素拾取高亮 + 放大/缩小
4. 动态叠加层（默认 2D）：测量口径——顶点标记层即时出点 + 几何层连线/成面（双图层）+ 放大/缩小
5. 定位标记蓝点 + 方向箭头（模拟 1Hz 回调）

运行：先完成「0 → 1」拿到 `.a`/头/PROJ 数据，Android Studio 打开本仓库并 **Sync**，选择
`globecore-android` 配置直接装机；或

```bat
gradlew.bat :globecore-android:assembleDebug
```

底图默认用高德在线影像（免 token，需联网），可在 `TileSources.kt` 换成自有图源。
0.1.1.1 起 Android demo **移除内置离线世界图基图**、默认高德影像，并按演示项配相机姿态按钮。

## 鸿蒙 HarmonyOS NEXT 集成（0.1.1.0 新增）

### 架构与对应关系

HarmonyOS NEXT（API 12 / 5.0.0，纯血鸿蒙，无 AOSP 兼容层）下引擎同一套 C++ 源直接参与编译，
平台差异收敛为三类适配点：

| 职责 | Android | HarmonyOS NEXT |
|---|---|---|
| 引擎源 | `globecore/src/main/cpp/*` | 经 CMake 变量 `GLOBECORE_ENGINE_ROOT` 直接引用同一目录，不复制不搬迁 |
| 日志 | `android/log` | hilog（`Log.h` 按 `__OHOS__` 分派，引擎其余代码零平台 `#ifdef`） |
| GL 宿主 | Kotlin `GLSurfaceView` 转发 surface 生命周期 | `XComponent(SURFACE)` + native EGL 渲染线程（`ohos/EglContext`、`ohos/XComponentBridge`），渲染后端仍为 GLES（向下兼容 ES 2.0 绘制指令，`render/` 层零重写） |
| 桥接 | JNI（`GlobeEngineJni.cpp`） | NAPI（`ohos/napi_*.cpp`，导出清单与 JNI 一一对应） |
| 门面 | Kotlin `com.zys.globecore` | ArkTS HAR `@zys/globecore`（`globecore-harmonyos/library`，类名/方法名/参数序完整对齐） |
| 资源 | AAR `assets/proj` | HAR `resources/rawfile/proj`（均经 `NativeSrs.initProjData` 解压到沙箱 `filesDir/proj`） |
| 产物 | AAR（`com.zys:globecore`） | HAR（`@zys/globecore`，so 名 `libglobecore.so`） |

### 集成三步曲（对齐 Android 侧口径）

**第一步：引入 HAR** —— 包名 **`@zys/globecore`**。ohpm 仓当前发布到 0.1.4（0.1.6 尚未发布，发版是手工动作），本地开发期宿主 `oh-package.json5` 按产物 `file:` 引用：

```json5
// oh-package.json5（本地开发口径，调查宝两端即此写法）
{
  "dependencies": {
    "@zys/globecore": "file:../../GlobeCore/globecore-harmonyos/library/build/default/outputs/default/@zys-globecore-0.1.6.har"
    //"@zys/globecore": "0.1.6"   // ohpm 发布后改回按版本引用
  }
}
```

无 ohpm 环境时备选：把 DevEco `Build Module → Make Module HAR` 产出的
`@zys-globecore-<版本>.har` 放入宿主后 `file:` 引用；源码仓库直接引用时 `file:` 指向
`library` 模块（仓库内演示工程 entry 即 `"@zys/globecore": "file:../library"`）。

**第二步：声明权限** —— 取瓦片走 native libcurl，宿主 `module.json5` 自行声明（HAR 不携权限）：

```json5
// module.json5（module 节内）
{
  "requestPermissions": [{ "name": "ohos.permission.INTERNET" }]
}
```

**第三步：启动初始化** —— Ability `onCreate` 里调一次（幂等；首次坐标转换/栅格重投影之前）：

```typescript
import { NativeSrs } from '@zys/globecore';

// 解压 HAR rawfile/proj 到 filesDir/proj 并配置 PROJ 搜索路径（this.context 为 UIAbilityContext）
NativeSrs.initProjData(this.context);
```

未初始化时坐标转换按既有口径返回 `null`（不崩溃）；验证集成：

```typescript
NativeSrs.convert(116.4, 39.9, 'EPSG:4326', 'EPSG:3857')  // 非 null 即成功
```

### 地图接入最小路径

`NativeMapView` 是 `@Component` struct（**不可 `new`**）：声明在 `build()` 里，组件引用经 `onReady`
回调挂载后再驱动 API（相机/图层可在 XComponent 就绪前设置，native 句柄在组件
`aboutToAppear` 已创建）：

```typescript
import { NativeMapView, Camera, ViewMode } from '@zys/globecore';

@Entry
@Component
struct MapPage {
  private mapView: NativeMapView | undefined = undefined;

  private initMap(view: NativeMapView): void {
    this.mapView = view;
    view.addTileLayer(`${getContext(this).filesDir}/tiles/osm`,
      'https://tile.openstreetmap.org/{z}/{x}/{y}.png', 19);
    view.setCamera(new Camera(39.9, 116.4, 3000000.0));
    view.setViewMode(ViewMode.THREE_D);
  }

  build() {
    NativeMapView({
      density: 1.0,
      onReady: (v: NativeMapView): void => {
        this.initMap(v);
      },
    })
      .width('100%').height('100%')
  }
}
```

其余 API（矢量/栅格/叠加层/拾取/定位标记/手势）与 Kotlin 侧逐一对应，参「API 概览与快速上手」；
生命周期无需手动 onPause/onResume：native EGL 线程随 XComponent 加载/卸载自动 attach/detach。

### 演示工程 globecore-harmonyos

DevEco Studio（5.0+，API 12 SDK）打开 `globecore-harmonyos/`，`ohpm install` 后直接 run `entry`：
清单页 `Index` 五项（底图 / 3D / 矢量 / 叠加层 / 定位标记）路由到综合演示页
`MapDemoPage`，能力口径对齐 `globecore-android`。矢量/栅格样例文件经 hdc 推送到应用沙箱
`filesDir` 即自动被演示页发现：

```bat
hdc file send D:\data\sample.shp /data/app/el2/100/base/com.zys.globecore.harmonyos/files/sample.shp
```

（需开发者模式 + root / `hdc shell mount -o remount,rw`；无样例文件时底图功能不受影响，仅 toast 提示。）

编译前提：先完成「0 → 1」鸿蒙分支（`build-all.sh --target ohos` 产出 `build-scripts/out/ohos`），
否则 CMake 报找不到 `.a`。常见问题：
- **`cannot find -lxxx` / IMPORTED 库不存在**：鸿蒙 `.a` 未产出，或 ABI 目录名与 `OHOS_ARCH` 不一致。
- **`dlopen failed: libglobecore.so`**：HAR 打包未含目标 ABI 的 so；真机 `arm64-v8a`，模拟器 `x86_64`。
- **坐标转换全部返回 null**：漏了第三步 `initProjData`；升级 PROJ 数据需先清应用数据（解压按
  「文件已存在即跳过」）。
- **日志查看**：`hdc shell hilog | findstr GlobeCore`（引擎 `Log.h` 鸿蒙分支统一走 hilog，TAG=globecore）。

## 桌面宿主（globecore-desktop）

Windows / Linux（含麒麟/UOS/龙芯）第四宿主：Qt5 Widgets + `QOpenGLWidget` **直接调用引擎 C++ 核心**
（无 JNI/NAPI 编解码薄层）。引擎侧仅「加分支」适配：`Log.h` 加 `GLOBECORE_DESKTOP` 分支（stderr）、
部分 JNI 导出段加 `!GLOBECORE_DESKTOP` 守卫，移动端行为零影响。GL 后端：Windows 必走 **ANGLE**
（原生桌面 GL 无 `ARB_ES2_compatibility`，GLSL ES 着色器编不过）；Linux 走 Mesa GLES2 或 glew。

```bash
# Windows（Git-Bash；VS2019 + Qt 5.15.2 + ANGLE + vcpkg 三方，项目内自包含布局）
cd globecore-desktop && bash tools/gcd-rebuild.sh && bash tools/gcd-deploy.sh

# Linux / WSLg / 麒麟 / UOS（系统包 GDAL/PROJ/curl/sqlite；勿在 /mnt 挂载盘构建）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux -j8
```

两端均已实测跑通 XYZ 底图、3D 球面、GDAL 矢量（含 KML/KMZ）、栅格 GeoTIFF（含投影重投影 VRT、
超大栅格 sidecar 缓存）与中文标注。目录结构、GL 后端决策、三方库来源、冒烟工具与已知格式缺口
详见 **`globecore-desktop/README.md`**。

## 版本说明

### 版本号与构建 ID（单一真源）

- **版本唯一真源**：仓库根 `VERSION` 文件（当前 `0.1.6.0`，单行）。发版只改这一行——
  Maven 坐标与 AAR 文件名（`globecore/build.gradle.kts` 读取它）、native 侧版本与构建 ID 全部同源。
  鸿蒙 `oh-package.json5` 由 hvigor 静态读取、无法引用文件，故沿用三段 semver（`0.1.6`）；
  CMake 配置期对账两者前三段，不一致直接告警。
- **构建 ID**：`<版本>+g<git 短提交>`，相关源码有未提交改动时追加 `-dirty`，
  构建环境无 git 时为 `+nogit`。由 `cmake/GlobeCoreVersion.cmake` 在**构建期**（非配置期）生成
  `globecore_version.h` 注入 `core/Version.cpp`，三个宿主（Android AAR / 鸿蒙 HAR / 桌面 Qt）共用同一规则。
  放构建期是因为 AGP/hvigor 增量构建不重跑 configure，配置期算出的提交号改码后不会刷新。
- **dirty 判定范围**：默认只看引擎源；宿主自有桥接代码不在引擎源内，需经 `DIRTY_ROOTS` 多值参数一并传入——
  鸿蒙传引擎源 + `library/src/main/cpp` + `library/src/main/ets`，桌面传引擎源 + Qt 宿主目录，
  否则只改 NAPI/ArkTS/Qt 桥不会标 dirty，ID 反而给出「源码干净」的错判。多根跨命令行以 `,` 传输
  （`|` 在 Windows 上是 cmd 管道、会在自定义命令里把参数断成两条；`;` 是 CMake 列表分隔同样不可靠）。
- **读取**：C++ `globecore::engineVersion()/engineBuildId()`；Kotlin `NativeVersion`；
  ArkTS `NativeVersion`（HAR 已导出）；引擎初始化日志亦打印一行 `globecore <版本> (build <ID>)`。
  装机日志的 ID 与当前源码 commit 对得上 = 本次改动确实重编并重链接进了产物；仍是旧 ID = 宿主还在吃旧 HAR/AAR。
- **历史口径变更**：0.1.4.0 及以前由源码里手工维护 `#define GLOBECORE_BUILD_ID "v0.1.4-日期-序号"`，
  每次重建手改一行；现已废弃，改码即自动变 ID。

- **0.1.6.0（当前发布）**：四组改动——
  ① **矢量几何编辑**：`gcbridge::deleteVectorFeature` / `splitPolygonByLine` / `mergeVectorFeatures`
  三接口（JNI/NAPI 双桥 + Kotlin/ArkTS `NativeVector` 门面），GEOS 3.12.2 经 `GDAL_USE_GEOS=ON`
  静态链入（`build-scripts/build-geos.sh` 产出 libgeos.a/libgeos_c.a，GEOS 头随仓 vendored）；
  分割按 WGS84 折线切面（首末段自动延长贯穿，最大块留原 FID）、合并保留指定 FID 与属性；
  **每个数据集进程生命周期内首次几何写前整份自动备份**（gdb 整目录 / shp 文件族，
  `<基名>.<路径哈希8位>.bak` 固定名滚动留最新 1 份），备份失败拒绝写；
  ② **KML 样式通道补全**：`KmlStyle` 解析 LabelStyle（color/scale，scale=0 → 显式隐藏标注，
  GIS 导出「面不注记」口径）与 IconStyle（href/scale/hotSpot），hasFill/hasLine/hasLabel/hasIcon
  按通道标记，未定义通道沿用整层默认；内嵌 PNG 图标经新增 `util/PngDecode`（纯 zlib inflate，
  8-bit 非隔行全色型 + tRNS；GDAL 静态构建无 PNG 驱动）解码、按 href 去重，解码失败回退宿主默认图标；
  ③ **图层级元数据**：`NativeMapView.vectorLayerMeta` 返回 `VectorLayerMeta`（几何类型按已加载要素
  采样归并、全量要素数、全量 WGS84 四至），取自读取链零额外 GDAL 打开，供宿主写文档缓存免冷启动重开文件；
  ④ 要素读取链接受标注字段覆盖与图标索引表（宿主指定标注字段、KML 图标按源 href 出图）。
  三方库新增 GEOS，其余版本未变更。
- **0.1.5.0**：四组改动——
  ① **版本单一真源**：仓库根 `VERSION` 为唯一手写点，`cmake/GlobeCoreVersion.cmake` 构建期生成 `globecore_version.h`
  注入 `core/Version.cpp`，三宿主各出 `NativeVersion`（Kotlin / ArkTS / 桌面）读 `engineVersion()`/`engineBuildId()`；
  AAR 文件名与 Maven 坐标、HAR `oh-package.json5` 版本同源，废弃源码里手工维护的 `GLOBECORE_BUILD_ID`；
  ② **GeoPackage 工程库**：测量/样地按几何类型分表（`measures_point/_line/_polygon`、`survey_point/_polygon`，
  各表声明具体 `geometry_type_name`）、`photos` 与测量表新增 `remark` 列、建表 `SPATIAL_INDEX=YES` 并对存量库
  开库自愈补建 rtree、**零面积图层级四至退回 `NULL`**（`<1e-9` 度容差判退化；单个点要素的零面积四至会让
  ArcMap 10.8 GUI 首屏属性表空白，增量写与整文件导出四处落点全覆盖）；
  ③ **3D 定位标识**：箭头/引线/蓝点改走新增的纯色无光照通路 `globeFlatColorProgram_`，与 2D 同颜色口径（标识是
  UI 叠加层，不当地表受光），占位瓦片仍保留 Lambert + rim glow；
  ④ **鸿蒙触摸桥**：`XComponentBridge::handleLongPress` 落地并透传 ArkTS，回传坐标口径实测为 **surface px**
  （宿主按 `px ÷ densityPixels` 换算 vp）；长按后抬手补发的单击仍由 native 投递，消费/抑制归宿主。
  本版**未含**：`pickVectorAll`（重叠要素全候选拾取，方案阶段 2）、要素删除的引擎接口。
- **0.1.4.0**：三项合入——
  ① **GeoPackage 工程读写**：新增 `bridge/geopackage_io.cpp`，OGR GPKG 驱动实现工程文件（七表：tracks / measures / photos / media_groups / survey_plots / project_meta / layer_refs）整体读写，Kotlin/ArkTS 侧以 JSON 跨桥传输；写入整文件 tmp+rename **原子替换**，五张要素表 **SetFID 落盘**使记录 id 持久化（重写不重编号），读侧缺列宽容回退、写侧整文件重建自动升级 schema；
  ② **着色器精度修复**：顶点着色器中 `vNormal`/`vViewDir` 归一化移至顶点阶段，避免 `mediump` varying 插值大数值 ECEF 坐标丢精度，修复真机 3D 光照无明暗过渡问题（模拟器 SwiftShader 不受影响）；
  ③ **瓦片缓存 MBTiles 后端**：`TileCache` baseDir 以 `.mbtiles` 结尾即走 SQLite 单文件后端（WAL、TMS y 翻转、标准 tiles/metadata 表），tiles 表带扩展列 `added_at`（入库时间 Unix 秒，新建即带、老库打开自动 ALTER 补列、旧行 NULL=未知）；目录式 `<z>/<x>_<y>.tile` 旧布局保留可用，双后端按路径后缀分派。
  v0.1.4.0 tag 后追加（未重新打版）：鸿蒙 HAR CMake 补齐 11 个落后引擎源（修复 `libglobecore.so`
  链接缺符号）；`geopackage_io` photos 表新增 `photo_data` BLOB 列（主照片随工程文件入库，
  分享单文件自带照片，文件缺失时读侧回退库内 BLOB）。
- **0.1.3.x**：tif/img 栅格加载专项与稳定性修复——手写 PNG 编码器取代缺失的 GDAL PNG 驱动（栅格瓦片可生成可落盘）、投影栅格 LOCAL_CS 退化修复与四至单一口径（`raster/RasterSrsRepair.h`）、新增 `removeTileLayer` 删层墓碑回收、读带统一 WGS84 VRT 口径；修复图层容器 UI/GL 线程竞争崩溃（`GlobeEngine::layersMtx_`），瓦片加载改「级别最细优先 + 祖先链深度帽」排序（叶子先出图）；另含 RHI 抽象层（GLES2 默认，Vulkan 骨架经 `GLOBECORE_VULKAN_BACKEND` 编译守卫）与 terrain/gltf/MVT/KTX2 模块骨架。技术明细见仓库内 `版本迭代.md`（本地文件）。
- **0.1.2.0**：修复两处 KML/KMZ 渲染色问题——① 无名/非 styleUrl 型 KML/KMZ（ArcGIS、
  MapInfo 导出）按「几何前两个顶点坐标签名」兜底取色，避免要素全无名时按名映射恒空而不按原文件配色；
  ② 图层管理改「整层样式」生效：新增 `hasFillColor`/`hasLineColor` 按通道覆盖标志，仅在整层未显式设该
  通道时才用 KML 源色覆盖，使填充/描边颜色可被整层样式覆盖、线宽统一。改动落在 `vector/`（`KmlStyle`、
  `VectorReader`、`VectorBuilder`、`VectorGeometry`）、`GlobeEngine` 及 JNI/NAPI 桥接与 `VectorStyle` 门面，
  两端共用引擎源同步；Android `com.zys:globecore:0.1.2.0` 与鸿蒙 `@zys/globecore:0.1.2` 一并发版，
  API/ABI/产物兼容 0.1.1.0，三方库版本未变更。
- **0.1.1.1**：Android / HarmonyOS 两端 **demo** 调整（不改库 API/ABI/产物）——删除内置离线基图、默认改高德在线影像；
  演示项按 01 仅 3D（放大/缩小/旋转/仰角按钮）、02 2D/3D 切换、03/04 默认 2D 重排；鸿蒙矢量 demo
  随包 `rawfile/sample.geojson`（解压到 `filesDir`）免推送即可拾取；两端 demo 删除坐标转换演示页（PROJ demo 入口，库 `NativeSrs` 保留），测量叠加层改「顶点标记层 + 几何层」双图层
  （对齐 MobileMap-android），首点即出点给出即时点击反馈。引擎与桥接层零改动。
- **0.1.1.0**：新增 HarmonyOS NEXT 双平台支持（`globecore-harmonyos` 工程 + `build-scripts --target ohos`）；
  Android 侧仅 `Log.h` 平台分派适配，API/ABI/产物与 0.1.0.0 完全兼容；三方库版本未变更。
  GitHub Release tag `v0.1.1.0` 与 Maven `com.zys:globecore:0.1.1.0` 发布随本次改造一并打点
  （当时走 `.github/workflows/publish-maven.yml` 自动发布；该 workflow 现已移除，改为本地手工部署）。
- **0.1.0.0**：Android 单平台首个正式版（AAR + Maven 仓 + prebuilt-libs 产物包）。

## 许可与第三方声明

本项目为**独立实现**，仅参照同类开源地球渲染器的公开行为与概念进行设计，**未使用、未链接、未衍生**任何
第三方渲染引擎源码；本项目与任何第三方开源项目**无任何隶属或背书关系**。
本仓库源码按 MobileMap 项目许可发布。产物 AAR 静态链接以下第三方库，对外分发时须保留其版权声明：

| 库 | 版本 | 许可证 |
|---|---|---|
| GDAL | 3.7.0 | MIT |
| PROJ | 9.0.0 | MIT |
| libkml | 1.3.0 | BSD-3 |
| SQLite | 3.37.2 | public domain |
| expat | 2.4.8 | MIT |
| zlib | 1.2.13 | zlib |
| uriparser | 0.9.8 | MIT |
| minizip | (zlib 附带) | zlib |
| OpenSSL | 1.1.1w | Apache-style 2.0（并入 libcurl.a） |
| libcurl | 8.4.0 | curl |
| GEOS | 3.12.2 | LGPL-2.1 |
| boost（仅头文件，libkml 依赖） | — | BSL-1.0 |
