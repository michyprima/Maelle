#!/bin/bash
# Checks the timers on a Mac or Linux with the whole core, without a ROM, system files or Unicorn
# Usage: run.sh
set -eu
here=$(cd "$(dirname "$0")"; pwd)
jit=$here/../jit
[[ ${JOBS:-4} =~ ^[1-9][0-9]*$ ]] || { echo "JOBS must be positive" >&2; exit 2; }
build=$(mktemp -d "${TMPDIR:-/tmp}/maelle-timers.XXXXXXXX")
trap 'rm -rf -- "$build"' EXIT
mkdir -p "$build/obj" "$build/shim/malloc" "$build/run"

# Build from a copy of the core changed the way the JIT tests change it, with macOS's malloc_size for other systems
cp -R "$here/../../src/core" "$build/src"
python3 -I "$jit/patch.py" "$build/src" 0
includes=(-I"$jit/shim" -I"$build/src" -I"$build/src/gpu" -I"$build/src/io")
if [ "$(uname)" != Darwin ]; then
    printf '#pragma once\n#include <cstddef>\nextern "C" size_t malloc_usable_size(void*);\n#define malloc_size malloc_usable_size\n' \
        > "$build/shim/malloc/malloc.h"
    includes+=(-I"$build/shim")
fi
faad=(-DHAVE_INTTYPES_H=1 -DHAVE_MEMCPY=1 -DHAVE_STRING_H=1 -DHAVE_STRINGS_H=1 -DHAVE_SYS_STAT_H=1 -DHAVE_SYS_TYPES_H=1
    -DHAVE_LRINTF=1 '-DPACKAGE_VERSION="2.11.4"' -DAPPLY_DRC -DLC_ONLY_DECODER -DDISABLE_SBR -I"$build/src/faad2")

# A file that doesn't compile leaves its object out, which fails the link
while IFS= read -r f; do
    o=$build/obj/$(echo "${f#"$build/src/"}" | tr '/' '_').o
    case $f in
        *.cpp) "${CXX:-c++}" -std=c++17 -O2 -w "${includes[@]}" -DNO_FDOPEN -c "$f" -o "$o" & ;;
        *) "${CC:-cc}" -O2 -w "${faad[@]}" -c "$f" -o "$o" & ;;
    esac
    while [ "$(jobs -r | wc -l)" -ge "${JOBS:-4}" ]; do sleep 0.05; done
done < <(find "$build/src" -name '*.cpp'; printf '%s\n' "$build"/src/faad2/*.c)
"${CXX:-c++}" -std=c++17 -O2 -w "${includes[@]}" -DNO_FDOPEN -c "$here/timers.cpp" -o "$build/obj/timers_test.o" &
"${CC:-cc}" -O2 -w -c "$jit/shim/slirp.c" -o "$build/obj/slirp.o" &
wait
"${CXX:-c++}" "$build"/obj/*.o -pthread -o "$build/timers"

cd "$build/run"
"$build/timers" "$build/run/empty.nds"
