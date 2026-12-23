#!/bin/bash
# Checks loading ROMs into RAM with the padding left for when it is read, on the Mac, see README.md
# Usage: romload.sh <a DS ROM with padding> <folder with the system files>
set -e
here=$(cd "$(dirname "$0")"; pwd)
rom=$(cd "$(dirname "$1")"; pwd)/$(basename "$1"); cfg=$(cd "$2"; pwd)
base=${JIT_TEST_BUILD:-${TMPDIR:-/tmp}/maelle-jit-test}
build=${JIT_TEST_GAME_BUILD:-$base-game}

# game.sh builds the core and Unicorn; only its objects are used here, with this test in place of its main
"$here/game.sh" "$rom" "$cfg" 1 --modes interp > /dev/null
rev=$(sed -n 's/^rev=//p' "$here/game.sh")
uni=${JIT_TEST_UNICORN:-$base-unicorn-${rev:0:7}}
clang++ -std=c++17 -O2 -w $JIT_TEST_CFLAGS -I"$here" -I"$here/shim" -I"$build/src" -I"$build/src/gpu" -I"$build/src/io" \
    -I"$uni/include" -DNO_FDOPEN -DFRAME_LOG -DAUDIO_CAPTURE -c "$here/romload.cpp" -o "$build/romload.o"
clang++ $JIT_TEST_CFLAGS "$build/romload.o" $(ls "$build"/obj/*.o | grep -v '/game\.o$') "$build/slirp.o" -L"$uni/build" -lunicorn \
    -Wl,-rpath,"$uni/build" -o "$build/romload"

rm -rf "$build/run-romload"; mkdir -p "$build/run-romload"/{saves,bios,cheats,states}
for file in "$cfg/nand.bin" "$rom"; do cp -c "$file" "$build/run-romload/" 2>/dev/null || cp "$file" "$build/run-romload/"; done
mv "$build/run-romload/$(basename "$rom")" "$build/run-romload/test.nds"
cd "$build/run-romload"
"$build/romload" "$cfg" "$PWD/test.nds" | LC_ALL=C grep -a 'FAIL\|checks\|error'
exit "${PIPESTATUS[0]}"
