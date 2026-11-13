#ifndef GLOBECORE_CORE_Version_H
#define GLOBECORE_CORE_Version_H

namespace globecore {

/**
 * 库版本号，取自仓库根 VERSION 文件（构建期生成，见仓根 cmake/GlobeCoreVersion.cmake）。
 * 形如 "0.1.4.0"。返回静态字符串，永不为空、调用方无需释放。
 */
const char *engineVersion();

/**
 * 构建 ID：`<版本>+g<git 短提交>`，引擎源有未提交改动时追加 `-dirty`，无 git 时为 `+nogit`。
 * 用途是判别「装机产物是否就是当前这份改过的源码」——改码未重链接时提交号/dirty 必然不同。
 * 定义只在 core/Version.cpp 一处展开宏：若放进头文件做 inline，各宿主 include 路径是否含生成头
 * 会导致同一进程内取到不同值（ODR 不一致）。
 */
const char *engineBuildId();

} // namespace globecore

#endif // GLOBECORE_CORE_Version_H
