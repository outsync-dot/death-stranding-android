#!/bin/sh
# Rebuild runtime/src/fex_stubs.inc (needs the NDK's clang: NDK_BIN=.../toolchains/llvm/prebuilt/<host>/bin)
set -e; cd "$(dirname "$0")"; B=$NDK_BIN; O=${OUT:-./obj}; mkdir -p "$O"
cat > "$O/s.ld" <<'L'
SECTIONS { . = 0xE5E20000; .t : { *(.stub) *(.text*) . = ALIGN(64); *(.rodata*) } D = 0xE5E24000; /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) } }
L
"$B/clang" --target=x86_64-linux-android26 -O2 -msse4.1 -ffp-contract=off -ffreestanding -fno-builtin -fPIC -fvisibility=hidden -fno-stack-protector \
  -fno-asynchronous-unwind-tables -fcf-protection=none -fno-jump-tables -mno-red-zone -Wall -c stubs.c -o "$O/s.o"
"$B/ld.lld" -T "$O/s.ld" "$O/s.o" -o "$O/s.elf"
"$B/llvm-objcopy" -O binary -j .t "$O/s.elf" "$O/s.bin"
"$B/llvm-nm" "$O/s.elf" > "$O/s.sym"
python -I - "$O/s.bin" "$O/s.sym" > ../src/fex_stubs.inc <<'P'
import sys
b=open(sys.argv[1],'rb').read(); print('/* made by runtime/fexstub/build.sh from stubs.c: do not edit */')
for l in open(sys.argv[2]):
    a,t,n=l.split()
    if n.startswith('s_'): print('#define FX_%s 0x%x' % (n[2:].upper(), int(a,16)-0xE5E20000))
print('static const uint8_t g_fex_stub2_bin[] = {')
for i in range(0,len(b),24): print(' '+','.join('0x%02x'%x for x in b[i:i+24])+',')
print('};')
P
