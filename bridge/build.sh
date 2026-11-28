#!/bin/bash
# Build GameAssembly.dylib (x86-64; the 2018.4 Mac player is Intel-only and runs under Rosetta).
set -e
cd "$(dirname "$0")/.."
L=tools/unity/editor/pkg/Unity.pkg.tmp/Unity/Unity.app/Contents/il2cpp/libil2cpp
python3 bridge/gen_bridge.py "$L" bridge/il2cpp_forward.c >/dev/null
[ -f bridge/icall_thunks.c ] || python3 bridge/gen_icall_thunks.py
clang -arch x86_64 -O1 -g -dynamiclib -fvisibility=hidden -Wall -Wno-unused-function \
  -I"$L" -Ibridge \
  -install_name @rpath/GameAssembly.dylib \
  bridge/bridge.c bridge/callbacks.c bridge/il2cpp_forward.c bridge/icall_thunks.c \
  loader/pe.c loader/teb.c loader/shims.c loader/sync.c loader/files.c loader/threads.c loader/misc.c loader/net.c loader/seh.c loader/seh_asm.S \
  -o bridge/GameAssembly.dylib
echo "built bridge/GameAssembly.dylib ($(nm -gU bridge/GameAssembly.dylib | grep -c ' _il2cpp_') il2cpp exports)"
