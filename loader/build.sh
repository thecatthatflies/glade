#!/bin/bash
# Build the loader (x86-64, runs under Rosetta).
set -e
cd "$(dirname "$0")/.."
clang -arch x86_64 -O1 -g -Wall -Wno-unused-function \
  loader/main.c loader/pe.c loader/teb.c loader/shims.c loader/sync.c loader/files.c loader/threads.c loader/misc.c loader/net.c -o loader/wisps-loader
