# GlobeCoreVersion.cmake —— 库版本 / 构建 ID 的统一注入（Android AAR、鸿蒙 HAR、桌面 Qt 三宿主共用）
#
# 背景：版本原先靠源码里手工维护的 `#define GLOBECORE_BUILD_ID "v0.1.4-日期-序号"`，每次重建都要
# 手改一行、且与各构建配置里的版本号（globecore/build.gradle.kts、oh-package.json5）各写一份、易漂移。
# 现改为：版本号取仓库根 `VERSION`（唯一真源），构建 ID 取该版本 + git 短提交号 + 引擎源 dirty 标记，
# 由构建期生成的 globecore_version.h 提供，源码不再手写。
#
# 用法（各宿主 CMakeLists 在 add_library/add_executable 之后调一次）：
#   include(<repo>/cmake/GlobeCoreVersion.cmake)
#   globecore_version_setup(TARGET globecore ENGINE_SRC_ROOT ${GLOBECORE_ENGINE_ROOT})
#
# 产物：C++ 侧 `core/Version.h` 暴露 globecore::engineVersion() / engineBuildId()，
# JNI 与 NAPI 各导出一个 getter 供 Kotlin / ArkTS 门面读取（关于页、日志同一口径）。

if(DEFINED GLOBECORE_VERSION_CMAKE_INCLUDED)
    return()
endif()
set(GLOBECORE_VERSION_CMAKE_INCLUDED TRUE)

# 仓根在 include 期（本模块作用域）定死：函数体内的 CMAKE_CURRENT_LIST_DIR 是**调用方**文件所在目录，
# 三个宿主各自层级不同，放进函数里反推会算错。
get_filename_component(GLOBECORE_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# git 缺失（纯净源码包、CI 无 .git、Windows 未装）不视为错误：生成脚本回退 `+nogit`，构建照常。
find_package(Git QUIET)

function(globecore_version_setup)
    cmake_parse_arguments(ARG "" "TARGET;ENGINE_SRC_ROOT" "DIRTY_ROOTS" ${ARGN})
    if(NOT ARG_TARGET OR NOT ARG_ENGINE_SRC_ROOT)
        message(FATAL_ERROR "globecore_version_setup: 需同时给出 TARGET 与 ENGINE_SRC_ROOT")
    endif()
    # dirty 判定范围：默认只看引擎源；宿主自有桥接目录（鸿蒙 ohos/ + ets/、桌面 Qt 宿主）应一并传入，
    # 否则只改 NAPI 桥不会标 dirty，ID 反而给出「源码干净」的错判。
    if(NOT ARG_DIRTY_ROOTS)
        set(ARG_DIRTY_ROOTS "${ARG_ENGINE_SRC_ROOT}")
    endif()

    # 仓根由 include 期定好的 GLOBECORE_REPO_ROOT 提供（见本文件顶部说明）
    set(_repo_root "${GLOBECORE_REPO_ROOT}")
    set(_version_file "${_repo_root}/VERSION")
    if(NOT EXISTS "${_version_file}")
        message(FATAL_ERROR "globecore 版本文件缺失：${_version_file}")
    endif()
    file(STRINGS "${_version_file}" _version LIMIT_COUNT 1)
    string(STRIP "${_version}" _version)
    message(STATUS "globecore version = ${_version} (git: ${GIT_EXECUTABLE})")

    # 鸿蒙 HAR 的 oh-package.json5 由 hvigor 静态读取、无法引用文件，故在此对账：
    # 取 VERSION 的前三段（0.1.4.0 → 0.1.4，ohpm 只收三段 semver）与 HAR 声明比对，不一致只告警不阻断。
    set(_har_pkg "${_repo_root}/globecore-harmonyos/library/oh-package.json5")
    if(EXISTS "${_har_pkg}")
        string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" _version_semver "${_version}")
        file(READ "${_har_pkg}" _har_txt)
        string(REGEX MATCH "\"version\"[ \t\r\n]*:[ \t\r\n]*\"([^\"]+)\"" _har_match "${_har_txt}")
        if(NOT CMAKE_MATCH_1 STREQUAL _version_semver)
            message(WARNING "globecore 版本漂移：VERSION=${_version}（前三段 ${_version_semver}）"
                            " vs oh-package.json5=${CMAKE_MATCH_1}，发版前请对齐")
        endif()
    endif()

    # 依赖集：引擎源的 .cpp/.h（排除 include/ 下的三方头，那套随预编译库走、与 ID 无关）。
    # CONFIGURE_DEPENDS 让增删文件本身也刷新依赖表。
    file(GLOB_RECURSE _engine_srcs CONFIGURE_DEPENDS
            "${ARG_ENGINE_SRC_ROOT}/*.cpp" "${ARG_ENGINE_SRC_ROOT}/*.h")
    list(FILTER _engine_srcs EXCLUDE REGEX "/include/")

    set(_gen_dir "${CMAKE_BINARY_DIR}/globecore_gen")
    set(_gen_header "${_gen_dir}/globecore_version.h")

    # 构建期重算（非 configure 期）：AGP/hvigor 增量构建不重跑 configure，configure 期算出的
    # 提交号/dirty 会在改码后仍是旧值，正好废掉这个 ID 的用途。copy_if_different 保证内容未变时
    # 不动 mtime，不会每次构建都连带重编全引擎。
    # 注意：VERBATIM 下 -D 值不能再手工加引号，否则引号会成为值的一部分（路径变 "X"/VERSION）。
    # 多目录用 `,` 作传输分隔：`;` 是 CMake 列表分隔、经命令行易被切断，`|` 在 Windows 上是 cmd 管道
    # （VERBATIM 只给含空格/引号的值加引号，含 `|` 的不加，实测 `-DVAR=A|B` 会在 `|` 处断成两条命令），
    # `,` 对 cmd/sh/CMake 都不特殊。路径本身含逗形的场景不存在于此仓，生成脚本再按 `,` 拆回列表。
    list(JOIN ARG_DIRTY_ROOTS "," _dirty_roots)
    add_custom_command(OUTPUT "${_gen_header}"
            COMMAND "${CMAKE_COMMAND}"
                    -DGLOBECORE_REPO_ROOT=${_repo_root}
                    -DGLOBECORE_ENGINE_ROOT=${ARG_ENGINE_SRC_ROOT}
                    -DGLOBECORE_GEN_DIR=${_gen_dir}
                    -DGLOBECORE_DIRTY_ROOTS=${_dirty_roots}
                    -DGIT_EXECUTABLE=${GIT_EXECUTABLE}
                    -P "${_repo_root}/cmake/GlobeCoreVersionGen.cmake"
            DEPENDS "${_repo_root}/cmake/GlobeCoreVersionGen.cmake"
                    "${_repo_root}/cmake/globecore_version.h.in"
                    "${_version_file}"
                    ${_engine_srcs}
            COMMENT "globecore: generate build id (VERSION + git)"
            VERBATIM)
    set_source_files_properties("${_gen_header}" PROPERTIES GENERATED TRUE)

    # 生成的头挂进 target：既拿到 include 路径，也让 Version.cpp 依赖该输出（先产头再编）
    target_sources(${ARG_TARGET} PRIVATE "${_gen_header}")
    target_include_directories(${ARG_TARGET} PRIVATE "${_gen_dir}")
endfunction()
