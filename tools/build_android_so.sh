#!/bin/sh
# Build libmain.so + libSDL3.so + libadrenotools hooks (+ bundled Mesa Turnip) for arm64-v8a.
# env: ANDROID_SDK (default /sdk), JOBS (default 14)
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=${ANDROID_SDK:-/sdk}
NDK=$SDK/ndk/27.3.13750724
CMAKE=$SDK/cmake/3.31.6/bin/cmake
NINJA=$SDK/cmake/3.31.6/bin/ninja
GAME_ID=${W64_GAME:-ds}
GAMEDEF=""
BD=$ROOT/build/android-lazy
if [ "$GAME_ID" = "ds" ]; then GAMEDEF="-DW64_GAME_DS=ON"; BD=$ROOT/build/android-lazy-ds; fi
if [ "$GAME_ID" = "e33" ]; then GAMEDEF="-DW64_GAME_DS=ON -DW64_GAME_E33=ON"; BD=$ROOT/build/android-lazy-e33; fi
mkdir -p "$BD"
$CMAKE -S "$ROOT/android/native" -B "$BD" -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DW64_LAZY_JIT=ON $GAMEDEF > "$BD.cmake.log" 2>&1 || { tail -40 "$BD.cmake.log"; exit 1; }
if [ $# -gt 0 ]; then "$NINJA" -C "$BD" -j"${JOBS:-14}" "$@"; exit $?; fi
"$NINJA" -C "$BD" -j"${JOBS:-14}" main
J="$ROOT/android/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$J"
S="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
"$S" --strip-unneeded -o "$J/libmain.so" "$BD/libmain.so"
"$S" --strip-unneeded -o "$J/libSDL3.so" "$(find "$BD" -name libSDL3.so | head -1)"
if [ "$GAME_ID" = "ds" ] && [ "$WD_PUBLIC" != 1 ] && [ -f "$ROOT/third_party/fsr4lite/fsr412_lite.c" ]; then   # FSR 4 Lite (gfx/hp_fsr4.c dlopen()s it)
  "$NINJA" -C "$BD" -j"${JOBS:-14}" mlr_fsr4lite
  "$S" --strip-unneeded -o "$J/libmlr_fsr4lite.so" "$BD/libmlr_fsr4lite.so"
fi
if [ -d "$BD/adrenotools" ]; then
  "$NINJA" -C "$BD" -j"${JOBS:-14}" main_hook file_redirect_hook gsl_alloc_hook hook_impl
  for h in libmain_hook.so libfile_redirect_hook.so libgsl_alloc_hook.so libhook_impl.so; do
    SRC=$(find "$BD/adrenotools" -name "$h" | head -n1)
    [ -n "$SRC" ] && "$S" --strip-unneeded -o "$J/$h" "$SRC"
  done
fi
if [ -f "$ROOT/third_party/turnip/libvulkan_turnip.so" ]; then
  T="$ROOT/third_party/turnip/libvulkan_turnip.so"
  # Expedition 33: Unreal wants 64-bit image atomics for Direct3D 12, Turnip has them on Adreno 740 since after 26.0 (own Mesa 26.3.3 build)
  if [ "$W64_GAME" = e33 ] && [ -f "$ROOT/third_party/turnip/libvulkan_turnip_e33.so" ]; then T="$ROOT/third_party/turnip/libvulkan_turnip_e33.so"; fi
  cp "$T" "$J/libvulkan_turnip.so"
fi
# Frame generation (vkd3d swapchain.c dlopen()s it): Bloodframe, MIT, github.com/ducvd89/bloodframe,
# built with its build-android.sh. It links the NDK's shared libc++.
if [ -f "$ROOT/third_party/bloodframe/libbloodframe.so" ]; then
  cp "$ROOT/third_party/bloodframe/libbloodframe.so" "$J/libbloodframe.so"
  cp "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$J/libc++_shared.so"
fi
# Recompiling on the device (RecompileService.java): programs from tools/build_dsllc.sh, named like libraries because
# Android only installs those, and the NDK's empty libc/libm/libdl to link against.
if [ -f "$ROOT/third_party/dsllc/dsllc" ]; then
  for f in dsllc llvm_aot; do cp "$ROOT/third_party/dsllc/$f" "$J/lib$f.so"; done
  for f in m c dl; do cp "$ROOT/third_party/dsllc/lib$f.so" "$J/libstub_$f.so"; done
fi
ls -lh "$J"
