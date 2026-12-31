#!/bin/sh
# Linux x86-64 Lazy JIT host build for Death Stranding.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

if [ ! -f jit/target/x86_64-unknown-linux-gnu/release/libre2jit.a ] || [ -n "$FORCE_JIT" ]; then
  echo "== building Rust Cranelift JIT (x86_64-unknown-linux-gnu)"
  (cd jit && cargo build --release --target x86_64-unknown-linux-gnu)
fi

if [ ! -f build/dxvk-host/libhp_dxvk.a ]; then
  echo "== building DXVK Native (host)"
  sh tools/build_dxvk.sh host
fi

B=build/host-lazy; [ "${W64_GAME:-ds}" = e33 ] && B=build/host-lazy-e33
mkdir -p $B/rt
GAMEDEF=""
[ "${W64_GAME:-ds}" = "ds" ] && GAMEDEF="-DW64_GAME_DS=1"
[ "${W64_GAME:-ds}" = "e33" ] && GAMEDEF="-DW64_GAME_DS=1 -DW64_GAME_E33=1"     # the DS Direct3D 12 parts, without the ds.exe patches
RT="-O1 -g -DW64_LAZY_JIT=1 $GAMEDEF -Wall -Wno-unused-function -Wno-unused-variable -fwrapv -fno-strict-aliasing -ffp-contract=off -Iruntime/include -Iruntime/src -Ithird_party/stb"
for f in runtime/src/*.c runtime/include/eh64.c host/main.c; do
  o=$B/rt/$(basename "$f" .c).o
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ runtime/src/w64.h -nt "$o" ] || [ runtime/src/game_profile.h -nt "$o" ] || [ runtime/include/cpu64.h -nt "$o" ]; then
    clang $RT -c "$f" -o "$o"
  fi
done

D=build/dxvk-src
DX="-DDXVK_NATIVE -DDXVK_PLATFORM_LINUX -DNOMINMAX -I$D -I$D/include -I$D/src/util -I$D/include/native -I$D/include/native/windows -I$D/include/native/directx -I$D/generated"
o=$B/rt/hp_d3d11.o
if [ ! -f "$o" ] || [ gfx/hp_d3d11.cpp -nt "$o" ]; then
  clang++ -std=c++17 -O1 -g -w $DX -c gfx/hp_d3d11.cpp -o "$o"
fi

# Death Stranding: Direct3D 12 through vkd3d-proton (tools/build_vkd3d.sh host)
D12LIBS=""
if [ -n "$GAMEDEF" ]; then
  sh tools/build_vkd3d.sh host | grep -E "FAILED|error" || true
  V=build/vkd3d-host
  VI="-Ibuild/vkd3d-src/include -I$V/include -Ibuild/vkd3d-src/khronos/Vulkan-Headers/include"
  mkdir -p $B/d12; o=$B/d12/hp_d3d12.o
  if [ ! -f "$o" ] || [ gfx/hp_d3d12.c -nt "$o" ] || [ $V/libs/vkd3d/libvkd3d-proton.a -nt "$o" ]; then
    clang -O1 -g -Wall -Wno-unused-function $VI -c gfx/hp_d3d12.c -o "$o"
  fi
  D12LIBS="$o -Wl,--start-group $V/libs/vkd3d/libvkd3d-proton.a $V/libs/vkd3d-shader/libvkd3d-shader.a $V/libs/vkd3d-common/libvkd3d_common.a $V/subprojects/dxil-spirv/libdxil-spirv.a $V/subprojects/dxil-spirv/libdxbc_spv_module.a $V/subprojects/dxil-spirv/subprojects/dxbc-spirv/libdxbc_spv.a $V/libs/d3d12core/libvkd3d-proton-d3d12core.so.p/main.c.o $V/libs/d3d12core/libvkd3d-proton-d3d12core.so.p/debug.c.o -Wl,--end-group -lstdc++"
fi

clang++ -o $B/wd-lazy $B/rt/*.o \
  jit/target/x86_64-unknown-linux-gnu/release/libre2jit.a \
  build/dxvk-host/libhp_dxvk.a $D12LIBS \
  -lvulkan -lX11 -lpthread -ldl -lm
ls -lh $B/wd-lazy
