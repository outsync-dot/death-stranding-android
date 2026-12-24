#!/bin/sh
# Prepare vkd3d-proton v3.2 (gfx/vkd3d/prepare.py) and build its static libraries (D3D12 -> Vulkan).
#   tools/build_vkd3d.sh host      -> build/vkd3d-host     (Linux x86-64, in wdrecomp-build:2; GCC: clang 14 lacks C++20 bits dxbc-spirv uses)
#   tools/build_vkd3d.sh android   -> build/vkd3d-android  (NDK arm64)
# Needs meson >= 1.1 and widl (docker/Dockerfile).
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
T=${1:-host}
git config --global --add safe.directory '*' 2>/dev/null || true
SRC=build/vkd3d-src
if [ ! -f $SRC/PREPARE_SHA256 ] || [ "$(cat $SRC/PREPARE_SHA256)" != "$(sha256sum gfx/vkd3d/prepare.py | cut -d' ' -f1)" ]; then
  python3 gfx/vkd3d/prepare.py third_party/vkd3d-proton $SRC
  sha256sum gfx/vkd3d/prepare.py | cut -d' ' -f1 > $SRC/PREPARE_SHA256
  rm -rf build/vkd3d-$T
fi
# Only the static libraries: the runtime links them and provides hp_vkd3d_* itself, so
# vkd3d-proton's own d3d12/d3d12core shared objects (which cannot resolve those) are not built.
LIBS="libs/vkd3d/libvkd3d-proton.a libs/vkd3d-shader/libvkd3d-shader.a libs/vkd3d-common/libvkd3d_common.a
  subprojects/dxil-spirv/libdxil-spirv.a subprojects/dxil-spirv/libdxbc_spv_module.a
  subprojects/dxil-spirv/subprojects/dxbc-spirv/libdxbc_spv.a
  libs/d3d12core/libvkd3d-proton-d3d12core.so.p/main.c.o libs/d3d12core/libvkd3d-proton-d3d12core.so.p/debug.c.o"
# (d3d12core main.c/debug.c objects: vkd3d_debug_control_* that libvkd3d-proton.a calls)
OPTS="--buildtype=release -Ddefault_library=static -Denable_tests=false -Denable_extras=false"
if [ "$T" = host ]; then
  [ -f build/vkd3d-host/build.ninja ] || CC=gcc CXX=g++ meson setup build/vkd3d-host $SRC $OPTS >/dev/null
  HDRS=$(ninja -C build/vkd3d-host -t targets all | grep -oE "^include/vkd3d_[a-z0-9_]+\.h" | sort -u)
  ninja -C build/vkd3d-host $LIBS $HDRS
else
  NDK=${ANDROID_NDK:-$(ls -d /sdk/ndk/* | tail -1)}
  TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
  cat > build/vkd3d-android.cross <<X
[binaries]
c = '$TC/aarch64-linux-android29-clang'
cpp = '$TC/aarch64-linux-android29-clang++'
ar = '$TC/llvm-ar'
strip = '$TC/llvm-strip'
widl = '/usr/bin/widl-stable'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
[built-in options]
cpp_link_args = ['-static-libstdc++']
X
  [ -f build/vkd3d-android/build.ninja ] || meson setup build/vkd3d-android $SRC $OPTS --cross-file build/vkd3d-android.cross >/dev/null
  HDRS=$(ninja -C build/vkd3d-android -t targets all | grep -oE "^include/vkd3d_[a-z0-9_]+\.h" | sort -u)
  ninja -C build/vkd3d-android $LIBS $HDRS
fi
