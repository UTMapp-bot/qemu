#!/bin/bash
# random.sh [COUNT [SEED]]: run random x86 instructions in TCG and in the engine, and compare
# Run it in the source directory; needs build/qemu-system-x86_64. Classes: 1 to 3 integer and
# SSE by opcode map, 4 AVX, 5 x87, 6 each AVX opcode, 8 SSE and AVX with other modes in MXCSR.
N=${1:-4000} S=${2:-1} O=$(mktemp -d) Q=build/qemu-system-x86_64
run() { # accel class output
    $Q -accel "$1" -cpu max,-sha-ni,-adx,-sse4a -m 256 -display none -monitor none -serial none \
       -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=0x4 \
       -device isa-debugcon,chardev=o -chardev file,id=o,path="$3" \
       -device loader,addr=0x3000000,data=0,data-len=8 -device loader,addr=0x3000008,data=$N,data-len=8 \
       -device loader,addr=0x3000010,data=$S,data-len=8 -device loader,addr=0x3000018,data=$2,data-len=8 \
       -kernel tests/m4/random.elf 2> "$3.err"
}
for c in 1 2 3 4 5 6 8; do
    run tcg $c $O/tcg.$c & run tcg,hybrid=on $c $O/engine.$c & wait
    paste $O/tcg.$c $O/engine.$c | awk -v c=$c '$1 != "SF" && $0 !~ /SF$/ {
        n++; h = NF / 2; for (i = 1; i <= h; i++) if ($i != $(i + h)) { d++; if (l++ < 5) p = p " " NR - 1; break } }
        END { printf "class %d: %d compared, %d differ%s\n", c, n, d, p ? ", first:" p : "" }'
    grep -h "hybrid=on" $O/engine.$c.err
done
echo "outputs: $O"
