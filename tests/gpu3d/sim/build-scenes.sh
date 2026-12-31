#!/bin/bash
# Builds the ROM with the scenes that check.cpp draws
# Usage: build-scenes.sh [ROM to take the logo from]
set -e
here=$(cd "$(dirname "$0")"; pwd); logo=${1:-$here/../build/maelle-3d.nds}
tools=${DEVKITARM:-/opt/devkitpro/devkitARM}/bin/arm-none-eabi
out=$here/../build/check; mkdir -p "$out"
common="-O2 -marm -nostdlib -nostartfiles -ffreestanding -fno-builtin -Wl,--no-warn-rwx-segments -T$here/../../rom/link.ld"
"$tools-gcc" $common -mcpu=arm946e-s -DARM9 -Wl,--defsym=BASE=0x02000000 -Wl,--defsym=STACKS=0x023F0000 \
    "$here/../start.S" "$here/scenes9.c" -lgcc -o "$out/scenes9.elf"
"$tools-gcc" $common -mcpu=arm7tdmi -Wl,--defsym=BASE=0x02180000 -Wl,--defsym=STACKS=0x0380E000 \
    "$here/../start.S" "$here/../arm7.c" -lgcc -o "$out/scenes7.elf"
for n in 9 7; do "$tools-objcopy" -O binary "$out/scenes$n.elf" "$out/scenes$n.bin"; done
# A clean checkout has no replay ROM. The check boots directly, so ndstool's homebrew header works too.
if [ -z "$1" ] && [ ! -f "$logo" ]; then
    logo=$out/header.nds
    "${DEVKITPRO:-/opt/devkitpro}/tools/bin/ndstool" -c "$logo" -7 "$out/scenes7.bin" -9 "$out/scenes9.bin" > /dev/null
fi
python3 -I "$here/../../rom/make_rom.py" "$out/scenes9.bin" "$out/scenes7.bin" "$logo" "$out/scenes.nds"
