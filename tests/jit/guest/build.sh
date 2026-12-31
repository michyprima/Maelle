#!/bin/bash
# Builds game.cpp and the core as they are with devkitPPC, using the console's flags, into a program guest/host.cpp runs
# in Unicorn, and builds the host; game.sh calls this for its gcc- modes
# Usage: build.sh <build folder> <Unicorn folder> [mutation number, planted in a copy of the core by patch.py]
set -e
here=$(cd "$(dirname "$0")"; pwd)
core=$(cd "$here/../../../src/core"; pwd)
out=$1; uni=$2; mutation=${3:-0}
# Absolute, since the core is built from another folder
mkdir -p "$out/obj"; out=$(cd "$out"; pwd); uni=$(cd "$uni" 2>/dev/null && pwd || echo "$uni")
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
bin=${DEVKITPPC:-$DEVKITPRO/devkitPPC}/bin
[ -x "$bin/powerpc-eabi-g++" ] || { echo "the gcc- modes need devkitPPC in $bin"; exit 1; }
mkdir -p "$out/obj"
if [ "$mutation" != 0 ]; then
    # Only copies that changed get newer, so only they're built again
    rm -rf "$out/new"; mkdir -p "$out/new"; cp -R "$core/" "$out/new/"
    python3 -I "$here/../patch.py" "$out/new" "$mutation" plant
    rsync -rc --delete "$out/new/" "$out/src/"
    core="$out/src"
    mkdir -p "$out/ui/console"; cp "$here/../../../src/ui/console/frame_log.h" "$out/ui/console/"
fi

# As in the Makefile, without wut, which only the network code uses, and with the harness's coreinit for the codegen area;
# FRAME_LOG and AUDIO_CAPTURE give game.cpp the sound, as in the console's debug builds
machine="-DESPRESSO -mcpu=750 -meabi -mhard-float"
# JIT_GUEST_WUT=1 compiles the core against wut's own headers, as the console build does, with the system functions it
# calls in wut_stubs.cpp, so functions compile to the same shape as on the console (for profiles made here)
guestInclude="-I$here/include"
[ "$JIT_GUEST_WUT" != 1 ] || guestInclude="-I$here/include-wut -idirafter $DEVKITPRO/wut/include"
# JIT_GUEST_NOAUDIO=1 leaves out the core's sound hook and the frame log's counters, which the console's normal builds
# don't have; the sound hash, out.wav and the ring's dry count are then empty
audioCapture="-DFRAME_LOG -DAUDIO_CAPTURE"
[ "$JIT_GUEST_NOAUDIO" != 1 ] || audioCapture=
# JIT_GUEST_GPU=1 adds the GPU 3D renderer as it is, drawing with the simulated GPU of tests/gpu3d/sim, for game.cpp's gpu
sim="$here/../../gpu3d/sim" ui="$here/../../../src/ui/console"
gpu=()
# JIT_GUEST_UI=1 builds the whole app that way, with tests/gpu3d/sim/ui.cpp in place of game.cpp
if [ "$JIT_GUEST_UI" = 1 ]; then JIT_GUEST_GPU=1 JIT_GUEST_NOAUDIO=1 JIT_GUEST_MAIN=${JIT_GUEST_MAIN:-$sim/ui.cpp} audioCapture=; fi
if [ "$JIT_GUEST_GPU" = 1 ]; then gpu=(-DGUEST_GPU "-I$sim"); JIT_GUEST_WUT=1
    [ "$JIT_GUEST_UI" != 1 ] || gpu+=(-DGUEST_UI)
    guestInclude="-I$here/include-wut -idirafter $DEVKITPRO/wut/include"; fi
dirs=$(cd "$core"; find . -type d -not -path './faad2*' -not -path './net/libslirp*' | sed "s|^\.|-I$core|")
flags="-g -Ofast -fno-allow-store-data-races -flto -ffunction-sections $machine -DENDIAN_BIG -DNO_FDOPEN -DLOG_LEVEL=0
    -DJIT_GUEST $audioCapture $JIT_TEST_CFLAGS $JIT_GUEST_CFLAGS ${gpu[*]} -I$here $guestInclude $dirs -w"
faad="-g -O2 -w -ffunction-sections $machine -DHAVE_INTTYPES_H=1 -DHAVE_MEMCPY=1 -DHAVE_STRING_H=1 -DHAVE_STRINGS_H=1
    -DHAVE_SYS_STAT_H=1 -DHAVE_SYS_TYPES_H=1 -DHAVE_LRINTF=1 -DPACKAGE_VERSION=\"2.11.4\" -DAPPLY_DRC -DLC_ONLY_DECODER
    -DDISABLE_SBR -I$core/faad2"

# Everything again when a header or the flags change, otherwise only what's newer than its object
stamp="$out/obj/flags"
if [ "$(cat "$stamp" 2>/dev/null)" != "$flags" ] ||
    [ -n "$(find "$core" "$here" "$here/../shim/coreinit" "$sim" -name '*.h' -newer "$stamp" 2>/dev/null | head -1)" ]; then
    for obj in "$out"/obj/*.o; do [ ! -f "$obj" ] || rm -f "$obj"; done
fi
pids=()
build() {
    local src=$1 obj=$2; shift 2
    if [ ! -e "$obj" ] || [ "$src" -nt "$obj" ]; then "$@" -c "$src" -o "$obj" & pids+=($!); fi
    while [ "$(jobs -r | wc -l)" -ge 12 ]; do sleep 0.05; done
}
# GCC tells functions only this file can see, like lambdas and static functions, apart in profiles by the source path as
# given and the object's name, so the core is built the way the Makefile builds it: from a folder one level below the
# repository, as ../src/core/..., with the object named after the source file alone. Profiles made here then fit the
# console build wherever the repository is (tests/pgo/generate.sh); a mutation's copy of the core is built in place
if [ "$mutation" = 0 ]; then cd "$core/../../tests"; srcdir=../src/core; else srcdir=$core; fi
for f in $(cd "$core"; find . -name '*.cpp' -not -path './net/libslirp*'); do
    # The network code is built as for the console, with its socket headers from wut, after everything else so the
    # harness's coreinit comes first
    extra=(); [ "$f" != ./net/net_slirp.cpp ] || extra=(-D__WIIU__ -D__WUT__ -idirafter "$DEVKITPRO/wut/include")
    base=$(basename "$f" .cpp)
    build "$srcdir/${f#./}" "$out/obj/$(echo "${f#./}" | tr '/' '_').o" "$bin/powerpc-eabi-g++" $flags "${extra[@]}" \
        -dumpdir '' -dumpbase "$base"
done
for f in $(cd "$core/faad2"; ls *.c); do
    build "$core/faad2/$f" "$out/obj/faad2_${f%.c}.o" "$bin/powerpc-eabi-gcc" $faad
done
# JIT_GUEST_MAIN has another program in place of game.cpp, which is tests/gpu3d/sim/check.cpp
app=(-D__WIIU__ -D__WUT__ "-I$out" "-I$ui" "-I$ui/.." "-I$ui/../../../savesync/common" -idirafter "$DEVKITPRO/portlibs/wiiu/include")
[ "$JIT_GUEST_UI" = 1 ] || app=()
build "${JIT_GUEST_MAIN:-$here/../game.cpp}" "$out/obj/game.o" "$bin/powerpc-eabi-g++" $flags "${app[@]}"
build "$here/runtime.cpp" "$out/obj/runtime.o" "$bin/powerpc-eabi-g++" $flags
if [ "$JIT_GUEST_WUT" = 1 ]; then build "$here/wut_stubs.cpp" "$out/obj/wut_stubs.o" "$bin/powerpc-eabi-g++" $flags; else rm -f "$out/obj/wut_stubs.o"; fi
build "$here/network.cpp" "$out/obj/network.o" "$bin/powerpc-eabi-g++" $flags -D__WIIU__ -D__WUT__ -idirafter "$DEVKITPRO/wut/include"
build "$here/../shim/slirp.c" "$out/obj/slirp.o" "$bin/powerpc-eabi-gcc" -O2 -w $machine
libs=()
if [ "$JIT_GUEST_GPU" != 1 ]; then rm -f "$out/obj/gpu_shaders.o" "$out/obj/gpu_guest.o" "$out/obj/gpu_gx2.o" "$out/obj/gpu_renderer.o"; else
    build "$ui/gpu3d_wiiu.cpp" "$out/obj/gpu_renderer.o" "$bin/powerpc-eabi-g++" $flags -D__WIIU__ -D__WUT__
    build "$sim/guest.cpp" "$out/obj/gpu_guest.o" "$bin/powerpc-eabi-g++" $flags -fno-lto
    build "$sim/gx2.cpp" "$out/obj/gpu_gx2.o" "$bin/powerpc-eabi-g++" $flags -D__WIIU__ -D__WUT__
    if [ "$JIT_GUEST_UI" = 1 ]; then
        # Use the same offline manual fallback and MiGoomba variant as the console build.
        manual="$ui/../../../build-manual"
        [ -f "$manual/manual_pages.cpp" ] || python3 "$ui/manual.py" "$manual/wiki" "$manual/manual_pages.cpp"
        [ -f "$ui/migoomba/Makefile" ] || { echo "MiGoomba is missing: run git submodule update --init"; exit 1; }
        make -C "$ui/migoomba" DEVKITARM="${DEVKITARM:-$DEVKITPRO/devkitARM}" VARIANT=maelle
        printf '#define MAELLE_VERSION "simulated"\n#define MAELLE_BUILT "simulated"\n#define MAELLE_DEV 0\n' > "$out/version.h"
        for f in "$ui"/*.cpp "$ui"/../*.cpp "$ui"/../../../savesync/common/*.cpp "$manual/manual_pages.cpp"; do
            case $f in */main_wiiu.cpp|*/gpu3d_wiiu.cpp) continue ;; esac
            build "$f" "$out/obj/ui_$(basename "$f" .cpp).o" "$bin/powerpc-eabi-g++" $flags "${app[@]}"
        done
    fi
    for f in "$ui"/shaders/*.gsh ${JIT_GUEST_MAIN:+"$sim"/shaders/check*.gsh}; do
        case $f in */gpu3d*|*/check*) ;; *) [ "$JIT_GUEST_MAIN" ] || continue ;; esac
        n=$(basename "$f" .gsh)
        printf '.section .rodata\n.balign 32\n.global %s_gsh\n%s_gsh:\n.incbin "%s"\n' "$n" "$n" "$f"
    done > "$out/shaders.s"
    if [ "$JIT_GUEST_UI" = 1 ]; then
        # Under the names that ld and bin2o give them; forwarders can't be made here, so their program is empty
        data() { printf '.balign 32\n.global %s\n%s:\n.incbin "%s"\n.global %s\n%s:\n' "$1" "$1" "$3" "$2" "$2"; }
        for f in "$ui"/images/*.bmp; do n=_binary_src_ui_console_images_$(basename "$f" .bmp)_bmp; data ${n}_start ${n}_end "$f"; done >> "$out/shaders.s"
        data migoomba_maelle_gba migoomba_maelle_gba_end "$ui/migoomba/migoomba_maelle.gba" >> "$out/shaders.s"
        data icon_tga_gz icon_tga_gz_end "$ui/forwarder/icon.tga.gz" >> "$out/shaders.s"
        : > "$out/forwarder.rpx"; data forwarder_rpx forwarder_rpx_end "$out/forwarder.rpx" >> "$out/shaders.s"
    fi
    build "$out/shaders.s" "$out/obj/gpu_shaders.o" "$bin/powerpc-eabi-gcc" $machine
    # Only WHB's shader loading comes from libwut; everything it needs is in guest.cpp
    (cd "$out"; "$bin/powerpc-eabi-ar" x "$DEVKITPRO/wut/lib/libwut.a" gfx_shader.o gfd.o gfx.o)
    libs=("$out/gfx_shader.o" "$out/gfd.o")
    [ "$JIT_GUEST_UI" != 1 ] || libs+=("$out/gfx.o") # And its setup and drawing of the displays
fi
for p in "${pids[@]}"; do wait "$p" || { echo "guest build failed"; exit 1; }; done
echo "$flags" > "$stamp"
"$bin/powerpc-eabi-g++" -g -Ofast -flto=auto -Wno-odr $machine $JIT_TEST_LDFLAGS "$out"/obj/*.o "${libs[@]}" -Wl,-Ttext-segment=0x02200000 -o "$out/guest.elf"

hostSources=("$here/host.cpp"); [ "$JIT_GUEST_GPU" != 1 ] || hostSources+=("$sim/latte.cpp")
hostFlags="$uni ${gpu[*]}"
if [ ! -e "$out/host" ] || [ "$(cat "$out/host.flags" 2>/dev/null)" != "$hostFlags" ] ||
    [ -n "$(find "${hostSources[@]}" "$here/layout.h" "$sim"/*.h -newer "$out/host")" ]; then
    clang++ -std=c++17 -O2 -w "${gpu[@]}" -I"$here" -I"$uni/include" "${hostSources[@]}" -L"$uni/build" -lunicorn -lz -Wl,-rpath,"$uni/build" -o "$out/host"
    echo "$hostFlags" > "$out/host.flags"
fi
