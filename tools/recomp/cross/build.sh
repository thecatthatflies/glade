#!/bin/bash
# Compiles lifted chunk files into x86_64 macOS objects on any machine with clang (tested on
# Debian with clang-19), for linking on the Mac. Lifted code is derived from the game: run this
# only on your own machines, and keep the files out of git.
#
# usage: build.sh <dir with lifted_*.c and recomp.h> <object dir> [jobs]
# TARGET=arm64-apple-macos11 builds for arm64 (stage 4), with exact float semantics (no fused
# multiply-adds); the default is x86_64-apple-macos11.
# Skips chunks that already have an object, largest first. Each clang is capped at CAP_KB
# (default 3.5 GB) of address space, so an oversized one fails and is retried alone at the end
# instead of pushing the machine into swap.
set -u
src=$(cd "$1" && pwd); obj=$(mkdir -p "$2" && cd "$2" && pwd); jobs=${3:-$(( $(nproc) ))}
inc=$(cd "$(dirname "$0")/include" && pwd)
target=${TARGET:-x86_64-apple-macos11}
extra=""; case $target in arm64*) extra="-ffp-contract=off";; esac
export src obj inc target extra CAP_KB=${CAP_KB:-3500000}
cc=${CC:-$(command -v clang-19 || command -v clang)}; export cc
one() {
  o=$obj/$(basename "$1").o; [ -s "$o" ] && return 0
  s=$(date +%s)
  if (ulimit -v "$CAP_KB"; nice -n 15 "$cc" -target "$target" $extra -nostdinc -I"$inc" -I"$src" -O1 -w -c "$1" -o "$o.tmp"); then
    mv "$o.tmp" "$o"; echo "$(date +%T) done $(basename "$1") in $(( $(date +%s) - s ))s"
  else rm -f "$o.tmp"; echo "$(date +%T) failed $(basename "$1")"; fi
}
export -f one
ls -S "$src"/lifted_*.c | grep -v lifted_table | xargs -P"$jobs" -I{} bash -c 'one {}'
ls -S "$src"/lifted_*.c | grep -v lifted_table | CAP_KB=unlimited xargs -P1 -I{} bash -c 'one {}'
echo "$(ls "$obj"/*.o | wc -l) objects"
