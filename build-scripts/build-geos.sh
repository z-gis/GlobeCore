#!/bin/bash
# build-geos.sh —— 供 build-all.sh 在 build_one_abi 内 source 的 per-ABI 子脚本。
# 交叉编译 GEOS 静态库（libgeos.a C++ 核心 + libgeos_c.a C API）并 install 到 $PREFIX。
# GDAL 经 CMAKE_PREFIX_PATH 的 config 模式（geos-config.cmake）自动发现 GEOS::geos_c；
# 最终 App 链接时 libgeos_c.a 之后必须再链 libgeos.a（C API 只是壳，实体在 C++ 核心）。
# 依赖 build_one_abi 注入：ABI PREFIX TARGET MAIN_DIR GC_CMAKE_TARGET_ARGS GC_SYSROOT_USR
#                          NDK_ROOT(仅 android) API CFLAGS CXXFLAGS LDFLAGS

GEOS_VER=${GEOS_VER:-3.12.2}

# 已装即跳过（探针/重跑幂等）；FORCE_GEOS=1 强制重编
if [ -f "$PREFIX/lib/libgeos_c.a" ] && [ -f "$PREFIX/lib/libgeos.a" ] && [ "${FORCE_GEOS:-0}" != "1" ]; then
  echo "geos $GEOS_VER already installed in $PREFIX, skip"
  return 0 2>/dev/null || exit 0
fi

cd "$MAIN_DIR"
if [ ! -f "geos-${GEOS_VER}.tar.bz2" ]; then
  wget -q "https://download.osgeo.org/geos/geos-${GEOS_VER}.tar.bz2"
fi
rm -rf "geos-${GEOS_VER}"
tar xjf "geos-${GEOS_VER}.tar.bz2"
cd "geos-${GEOS_VER}"

rm -rf "build-$TARGET-$ABI"
mkdir "build-$TARGET-$ABI"
cd "build-$TARGET-$ABI"

# 目标工具链：android 维持历史手写 CMAKE_SYSTEM_NAME 方案；ohos 用官方 ohos.toolchain.cmake
if [ "$TARGET" = "ohos" ]; then
cmake .. \
  -DCMAKE_INSTALL_PREFIX=$PREFIX \
  $GC_CMAKE_TARGET_ARGS \
  "-DCMAKE_PREFIX_PATH=$PREFIX;$GC_SYSROOT_USR" \
  -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=NEVER \
  -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=NEVER \
  -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_TESTING=OFF \
  -DBUILD_DOCUMENTATION=OFF \
  -DBUILD_GEOSOP=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_C_FLAGS="$CFLAGS" \
  -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
  -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS"
else
cmake .. \
  -DCMAKE_INSTALL_PREFIX=$PREFIX \
  -DCMAKE_SYSTEM_NAME=Android \
  -DCMAKE_ANDROID_NDK=$NDK_ROOT \
  -DCMAKE_ANDROID_ARCH_ABI=$ABI \
  -DCMAKE_SYSTEM_VERSION=$API \
  "-DCMAKE_PREFIX_PATH=$PREFIX;$GC_SYSROOT_USR" \
  -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=NEVER \
  -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=NEVER \
  -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_TESTING=OFF \
  -DBUILD_DOCUMENTATION=OFF \
  -DBUILD_GEOSOP=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_C_FLAGS="$CFLAGS" \
  -DCMAKE_CXX_FLAGS="$CXXFLAGS" \
  -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS"
fi
make -j$(nproc)
make install
cd "$MAIN_DIR"