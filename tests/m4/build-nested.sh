#!/bin/bash
# build.sh: build nested.elf with clang and an ELF linker (LLD=ld.lld or "rust-lld -flavor gnu")
set -e
cd "$(dirname "$0")"
: "${LLD:=$(ls ~/.rustup/toolchains/*/lib/rustlib/*/bin/rust-lld 2>/dev/null | head -1) -flavor gnu}"
F="-target aarch64-none-elf -march=armv8.2-a -O1 -ffreestanding -mgeneral-regs-only -mstrict-align -fno-stack-protector"
clang $F -c start.S -o start.o
clang $F -Wall -Wno-unused-parameter -c nested.c -o nested.o
$LLD -T link.ld start.o nested.o -o nested.elf
rm -f start.o nested.o
