# GlobeCoreVersionGen.cmake —— 构建期（cmake -P）生成 globecore_version.h
#
# 由 cmake/GlobeCoreVersion.cmake 注册的 add_custom_command 调用，故每次构建都会重算：
# 放在 configure 期算的话，AGP/hvigor 增量构建不重跑 configure，改了源码而 ID 纹丝不动，
# 恰好废掉这个 ID 的用途（判别「本次改动是否真进了装机产物」）。
#
# 入参（-D）：GLOBECORE_REPO_ROOT / GLOBECORE_ENGINE_ROOT / GLOBECORE_GEN_DIR / GIT_EXECUTABLE（可为空）
#          GLOBECORE_DIRTY_ROOTS（`,` 分隔的绝对目录列表，缺省只判 ENGINE_ROOT）
# 落盘用 copy_if_different：内容未变不动 mtime，避免每次构建连带重编全引擎。

if(NOT DEFINED GLOBECORE_REPO_ROOT OR NOT DEFINED GLOBECORE_ENGINE_ROOT OR NOT DEFINED GLOBECORE_GEN_DIR)
    message(FATAL_ERROR "GlobeCoreVersionGen: 缺少 -DGLOBECORE_REPO_ROOT/-DGLOBECORE_ENGINE_ROOT/-DGLOBECORE_GEN_DIR")
endif()

# ── 版本号：仓库根 VERSION 单行 ──────────────────────────────────────────
set(_version_file "${GLOBECORE_REPO_ROOT}/VERSION")
if(NOT EXISTS "${_version_file}")
    message(FATAL_ERROR "GlobeCoreVersionGen: 版本文件缺失 ${_version_file}")
endif()
file(STRINGS "${_version_file}" _version LIMIT_COUNT 1)
string(STRIP "${_version}" _version)
if(_version STREQUAL "")
    message(FATAL_ERROR "GlobeCoreVersionGen: VERSION 文件为空")
endif()

# ── git 提交号 + dirty 判定 ──────────────────────────────────────────────
set(_sha "unknown")
set(_dirty 0)
if(GIT_EXECUTABLE AND IS_DIRECTORY "${GLOBECORE_REPO_ROOT}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
                    WORKING_DIRECTORY "${GLOBECORE_REPO_ROOT}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_QUIET
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_rc EQUAL 0 AND NOT _out STREQUAL "")
        set(_sha "${_out}")
    endif()

    # dirty 只看传入的源码根（引擎源 + 宿主桥接目录）：改 README/文档不该让产物 ID 变脏
    if(NOT DEFINED GLOBECORE_DIRTY_ROOTS)
        set(GLOBECORE_DIRTY_ROOTS "${GLOBECORE_ENGINE_ROOT}")
    endif()
    string(REPLACE "," ";" _roots "${GLOBECORE_DIRTY_ROOTS}")
    foreach(_root IN LISTS _roots)
        if(_root STREQUAL "")
            continue()
        endif()
        file(TO_CMAKE_PATH "${_root}" _root)
        # 目录不存在时 git status 会静默返回空 → 误判「干净」，故显式告警（宿主层级写错一眼可见）
        if(NOT IS_DIRECTORY "${_root}")
            message(WARNING "GlobeCoreVersionGen: dirty 判定目录不存在，已跳过：${_root}")
            continue()
        endif()
        file(RELATIVE_PATH _rel "${GLOBECORE_REPO_ROOT}" "${_root}")
        # 仓外目录（如误传绝对路径）git 会报错：跳过，不影响其余根的判定
        execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain -- "${_rel}"
                        WORKING_DIRECTORY "${GLOBECORE_REPO_ROOT}"
                        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_QUIET)
        if(_rc EQUAL 0 AND NOT _out STREQUAL "")
            set(_dirty 1)
        endif()
    endforeach()
endif()

if(_sha STREQUAL "unknown")
    set(_build_id "${_version}+nogit")
elseif(_dirty EQUAL 1)
    set(_build_id "${_version}+g${_sha}-dirty")
else()
    set(_build_id "${_version}+g${_sha}")
endif()

# ── 生成并仅在变化时落盘 ─────────────────────────────────────────────────
set(GLOBECORE_VERSION "${_version}")
set(GLOBECORE_GIT_SHA "${_sha}")
set(GLOBECORE_GIT_DIRTY "${_dirty}")
set(GLOBECORE_BUILD_ID "${_build_id}")

file(MAKE_DIRECTORY "${GLOBECORE_GEN_DIR}")
set(_tpl "${GLOBECORE_REPO_ROOT}/cmake/globecore_version.h.in")
set(_tmp "${GLOBECORE_GEN_DIR}/globecore_version.h.tmp")
set(_dst "${GLOBECORE_GEN_DIR}/globecore_version.h")
configure_file("${_tpl}" "${_tmp}" @ONLY)
execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_tmp}" "${_dst}")
file(REMOVE "${_tmp}")

message(STATUS "globecore build id = ${_build_id}")
