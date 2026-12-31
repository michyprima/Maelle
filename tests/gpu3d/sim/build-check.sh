#!/bin/bash
# Runs check.cpp on the simulated GPU, and builds the Wii U app that compares the console with it
# Usage: build-check.sh <Unicorn folder, as game.sh leaves it> [sim: only the simulator's part]
# CHECK_FLAGS=-DCHECK_NATIVE leaves out the high-res scenes, which take most of the time, and CHECK_FLAGS=-DCHECK_ONLY=<name>
# only does one group of checks. CHECK_FRAMES=<folder> has frames from games to draw as well, as check.py frames packs them
set -e
here=$(cd "$(dirname "$0")"; pwd); repo=$(cd "$here/../../.."; pwd); uni=$1
out=$repo/tests/gpu3d/build/check
"$here/build-scenes.sh"
JIT_GUEST_CFLAGS="$JIT_GUEST_CFLAGS $CHECK_FLAGS" JIT_GUEST_MAIN=$here/check.cpp JIT_GUEST_GPU=1 JIT_GUEST_NOAUDIO=1 "$repo/tests/jit/guest/build.sh" "$out/guest" "$uni"
# The simulator's results, in a folder of its own since the core leaves its settings and saves there
mkdir -p "$out/run"
(cd "$out/run"; "$out/guest/host" "$out/guest/guest.elf" "$out/scenes.nds" "$out/simulator.bin" - - "$CHECK_FRAMES" > log.txt)
tail -1 "$out/run/log.txt"
[ "$2" != sim ] || exit 0
rm -rf "$out/content"; mkdir -p "$out/content/frames"
[ -z "$CHECK_FRAMES" ] || cp "$CHECK_FRAMES"/* "$out/content/frames/"
cp "$out/scenes.nds" "$out/content/"
python3 "$here/check.py" expect "$out/simulator.bin" "$out/content/expected.bin"
# Everything of Maelle but its interface; the manual isn't used, so it's left as it is
cd "$repo"
core=$(cd src; find core -type d -maxdepth 2 -not -path 'core/faad2*' -not -path 'core/net/*' | sed 's|^|src/|' | tr '\n' ' ')
# The Makefile always builds the manual's pages, whose header is with the interface
[ -f build-manual/manual_pages.cpp ] || python3 src/ui/console/manual.py build-manual/wiki build-manual/manual_pages.cpp
# Make doesn't track CHECK_FLAGS, and wut's WUHB rule doesn't depend on the files in APP_CONTENT.
# Recompile the check each time so it gets the requested group and seeds, and relink to repack the new results.
rm -f "$repo/build-wiiu-maelle-gpucheck/app.o"
CPATH=$repo/src/ui/console CPPFLAGS="$CHECK_FLAGS" make -j8 -o manual BUILD=build-wiiu-maelle-gpucheck NAME=maelle-gpucheck \
    APP_NAME="Maelle GPU Check" APP_SHORTNAME="GPU Check" APP_CONTENT="$out/content" \
    SRCS="tests/gpu3d/sim/app $core savesync/common" \
    DATA="src/ui/console/images src/ui/console/shaders tests/gpu3d/sim/shaders"
echo "Built $repo/maelle-gpucheck.wuhb"
