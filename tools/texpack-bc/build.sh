#!/usr/bin/env bash
# Builds texpack-bc.exe into tools/texpack-bc/build. Needs LLVM_MINGW.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CXX="${LLVM_MINGW:?set LLVM_MINGW}/bin/x86_64-w64-mingw32-clang++"
FLAGS=(-std=c++20 -O2 -g0 -DNOMINMAX -DWIN32_LEAN_AND_MEAN)
mkdir -p "$HERE/build"
"$CXX" "${FLAGS[@]}" -w -c "$HERE/../../third_party/rgbcx/rgbcx.cpp" -o "$HERE/build/rgbcx.o"
"$CXX" "${FLAGS[@]}" -Wall -Wno-unused-function -fms-extensions -c "$HERE/texpack_bc.cpp" -o "$HERE/build/texpack_bc.o"
"$CXX" -static -s -o "$HERE/build/texpack-bc.exe" "$HERE/build/rgbcx.o" "$HERE/build/texpack_bc.o"
echo "built $HERE/build/texpack-bc.exe"
