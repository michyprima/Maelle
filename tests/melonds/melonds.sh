#!/bin/bash
# Plays on from a Maelle state in melonDS as well as in Maelle, saving both's screens to compare, see README.md
# Usage: melonds.sh <DS ROM> <folder with the system files> <state> <frames> [press=N] [keys=frame:key,...] [from=N] [to=N] [boot=N]
set -e
here=$(cd "$(dirname "$0")"; pwd)
[ $# -ge 4 ] || { sed -n 3p "$0"; exit 1; }
rom=$(cd "$(dirname "$1")"; pwd)/$(basename "$1"); sys=$(cd "$2"; pwd); state=$(cd "$(dirname "$3")"; pwd)/$(basename "$3")
frames=$4; shift 4
input=(); range=(); boot=()
for arg in "$@"; do
    case $arg in
        press=*|keys=*) input+=("$arg") ;;
        from=*|to=*) range+=("$arg") ;;
        boot=*) boot+=("$arg") ;;
        *) echo "unknown option $arg"; exit 1 ;;
    esac
done
from=$(printf '%s\n' "${range[@]}" | sed -n 's/^from=//p'); to=$(printf '%s\n' "${range[@]}" | sed -n 's/^to=//p')
from=${from:-1}; to=${to:-$frames}

# Build melonDS's core once, from a fixed commit, without its frontend or JIT
rev=7a2b31790f2d42010a21953e2d8762e9dbbf8f14
base=${MELONDS_TEST_BUILD:-${TMPDIR:-/tmp}/maelle-melonds}
src=$base-${rev:0:7}
# A header too, since macOS deletes files in $TMPDIR that haven't been used for a few days
if [ ! -f "$src/build/src/libcore.a" ] || [ ! -f "$src/src/NDS.h" ]; then
    echo "Building melonDS's core, once"
    rm -rf "$src.new"; mkdir -p "$src.new"
    curl -sfL "https://github.com/melonDS-emu/melonDS/archive/$rev.tar.gz" | tar -xz -C "$src.new" --strip-components 1
    cmake -S "$src.new" -B "$src.new/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_QT_SDL=OFF -DENABLE_JIT=OFF \
        -DENABLE_OGLRENDERER=OFF -DENABLE_GDBSTUB=OFF > "$src.new/build.log" 2>&1 &&
        ninja -C "$src.new/build" core >> "$src.new/build.log" 2>&1 ||
        { echo "couldn't build melonDS, see $src.new/build.log"; exit 1; }
    rm -rf "$src"; mv "$src.new" "$src"
fi
clang++ -std=c++20 -O2 -w -I"$src/src" -I"$src/build/src" -I"$src/src/teakra/include" "$here/driver.cpp" \
    "$src/build/src/libcore.a" "$src/build/src/teakra/src/libteakra.a" -o "$base-driver"

# Maelle loads the state and saves the machine for melonDS, then both play on with the same inputs
out=$base-run
rm -rf "$out"; mkdir -p "$out/maelle" "$out/melonds"
"$here/../jit/game.sh" "$rom" "$sys" "$frames" --modes interp state=-1:1 statefile="$state" melondump="$out/dump.bin" \
    ppm="$out/maelle/f.ppm" shots=1 "${input[@]}" > "$out/maelle.log" 2>&1 || { cat "$out/maelle.log"; exit 1; }
grep 'frames in' "$out/maelle.log" | sed 's/,.*//'
for f in "$out"/maelle/f.ppm.*.ppm; do
    n=${f##*/f.ppm.}; n=${n%.ppm}
    if [ "$n" -ge "$from" ] && [ "$n" -le "$to" ]; then mv "$f" "$out/maelle/$n.ppm"; else rm "$f"; fi
done
rm -f "$out/maelle/f.ppm"
"$base-driver" "$sys" "$rom" "$out/dump.bin" "$frames" "${boot[@]}" "${input[@]}" ppm="$out/melonds" from="$from" to="$to"
echo "Screens of frames $from to $to are in $out/maelle and $out/melonds"
