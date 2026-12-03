#!/bin/sh
# Rebuilds the compiled test programs (needs: pip install ziglang)
set -e
cd "$(dirname "$0")"
CC="python3 -m ziglang cc"
F="-mcpu=arm946e_s -O2 -ffreestanding -fno-builtin -nostdlib -Wl,-T,link.ld"
$CC -target arm-freestanding-eabi $F -o prog_arm.elf prog.c
$CC -target thumb-freestanding-eabi $F -o prog_thumb.elf prog.c
$CC -target arm-freestanding-eabi $F -DMIXED -o prog_mixed.elf prog.c
for v in arm thumb mixed; do python3 -m ziglang objcopy -O binary prog_$v.elf prog_$v.bin; done
