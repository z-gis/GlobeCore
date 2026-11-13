// 库版本 / 构建 ID 的唯一实现点：值由构建期生成的 globecore_version.h 注入。
#include "core/Version.h"

// 生成头缺席时回退（IDE 单文件语法检查、不经本仓 CMake 的构建）：unknown 版本一眼可辨，不硬失败。
#if defined(__has_include)
#if __has_include("globecore_version.h")
#include "globecore_version.h"
#endif
#endif
#ifndef GLOBECORE_VERSION
#define GLOBECORE_VERSION "0.0.0+unknown"
#endif
#ifndef GLOBECORE_BUILD_ID
#define GLOBECORE_BUILD_ID GLOBECORE_VERSION
#endif

namespace globecore {

const char *engineVersion() { return GLOBECORE_VERSION; }

const char *engineBuildId() { return GLOBECORE_BUILD_ID; }

} // namespace globecore
