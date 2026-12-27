#!/bin/sh
# Builds hdr-output. The compilers of llvm-mingw must be in PATH.
set -e
cd "$(dirname "$0")"
i686-w64-mingw32-clang++ -std=c++17 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -shared -s -static hdr.cpp -o AppRecipes.HdrOutput.asi -ld3d9 -ld3d11 -ldxgi
