#!/bin/sh
# Compiler for recompiling on the device: dsllc (jit/dsllc) and llvm_aot for Android. Runs in the build image.
#   build_dsllc.sh <llvm-project-18.1.8.src.tar.xz> <work folder> <out folder>
set -e
W=$(cd "$(dirname "$0")/.." && pwd); TAR=$1; B=$2; OUT=$3; NDK=${NDK:-/sdk/ndk/27.3.13750724}; P=llvm-project-18.1.8.src
mkdir -p "$B" "$OUT"
[ -d "$B/$P/lld" ] || tar xJf "$TAR" -C "$B" $P/llvm $P/cmake $P/third-party $P/lld $P/libunwind/include
C="-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_INCLUDE_TESTS=OFF
 -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF
 -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_BINDINGS=OFF"
[ -x "$B/host/bin/llvm-tblgen" ] || { cmake -S "$B/$P/llvm" -B "$B/host" $C -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
  ninja -C "$B/host" -j "${JOBS:-10}" llvm-tblgen | tail -1; }
cmake -S "$B/$P/llvm" -B "$B/android" $C -DLLVM_ENABLE_PROJECTS=lld -DLLVM_EXTERNAL_PROJECTS=dsllc \
  -DLLVM_EXTERNAL_DSLLC_SOURCE_DIR="$W/jit/dsllc" -DLLVM_TABLEGEN="$B/host/bin/llvm-tblgen" -DLLVM_HOST_TRIPLE=aarch64-linux-android29 \
  -DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-linux-android29 -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=29 -DANDROID_STL=c++_static -DLLVM_BUILD_TOOLS=OFF -DLLVM_BUILD_UTILS=OFF \
  -DCMAKE_EXE_LINKER_FLAGS="-Wl,--gc-sections -Wl,-z,max-page-size=16384 -s" >/dev/null
ninja -C "$B/android" -j "${JOBS:-10}" dsllc | tail -3
cp "$B/android/bin/dsllc" "$OUT/"
cd "$W/jit"; T=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
CARGO_TARGET_DIR="$B/rust" CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$T/aarch64-linux-android29-clang cargo build ${CARGO_FLAGS:---locked} \
  --release --target aarch64-linux-android --config 'profile.release.lto=false' --config 'profile.release.panic="unwind"' \
  --config 'profile.release.codegen-units=16' --config 'profile.release.package.re2-jit.opt-level=2' --bin llvm_aot
"$T/llvm-strip" -o "$OUT/llvm_aot" "$B/rust/aarch64-linux-android/release/llvm_aot"
L=$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/29; cp "$L/libc.so" "$L/libm.so" "$L/libdl.so" "$OUT/"
ls -la "$OUT"
