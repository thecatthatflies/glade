#!/bin/bash
# Build a mod for the macOS port: tools/mods/build_mod.sh <mod.c> [more sources...]
# Out: build/mods/<name>.dylib (x86-64: the game runs under Rosetta on Apple silicon).
# Install: copy it into ~/Library/Application Support/Ori WotW/Mods/ (or pass --install).
set -euo pipefail
cd "$(dirname "$0")/../.."
install=0
if [ "${1:-}" = --install ]; then install=1; shift; fi
[ $# -ge 1 ] || { echo "usage: $0 [--install] <mod.c> [more sources...]" >&2; exit 2; }
name=$(basename "${1%.*}")
mkdir -p build/mods
clang -arch x86_64 -O2 -Wall -dynamiclib -undefined dynamic_lookup -Itools/mods "$@" -o "build/mods/$name.dylib"
codesign --force -s - "build/mods/$name.dylib" 2>/dev/null
echo "built build/mods/$name.dylib"
if [ $install = 1 ]; then
  dir="$HOME/Library/Application Support/Ori WotW/Mods"
  mkdir -p "$dir" && cp "build/mods/$name.dylib" "$dir/" && echo "installed into $dir"
fi
