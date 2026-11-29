#!/bin/sh
# Build both SMP shims for the caller's wrapper layout.
set -eu
src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:?Usage: build.sh OUTPUT_DIR SHIM_ADDRESS WRAPPER_ENTRY}
address=${2:?Missing shim address}
entry=${3:?Missing wrapper continuation address}
cross=${CROSS_COMPILE:-powerpc-linux-gnu-}
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)

"${cross}gcc" -c -mcpu=8548 -o "$out/bootpg.o" "$src/bootpg.S"
"${cross}ld" -Ttext=0xfffff000 -o "$out/bootpg.elf" "$out/bootpg.o"
"${cross}objcopy" -O binary "$out/bootpg.elf" "$out/bootpg.bin"

for mode in standard 800mhz; do
    flags=
    [ "$mode" != 800mhz ] || flags=-DCISCO_CPU_800
    "${cross}gcc" -c -mcpu=8548 $flags -DWRAPPER_ENTRY="$entry" \
        "-Wa,-I$out" -o "$out/shim-$mode.o" "$src/shim.S"
    "${cross}ld" -Ttext="$address" -o "$out/shim-$mode.elf" "$out/shim-$mode.o"
    "${cross}objcopy" -O binary "$out/shim-$mode.elf" "$out/shim-$mode.bin"
done
