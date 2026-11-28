#!/bin/bash
# Build GameAssembly.dylib (x86-64; the 2018.4 Mac player is Intel-only and runs under Rosetta).
set -e
cd "$(dirname "$0")/.."
L=tools/unity/editor/pkg/Unity.pkg.tmp/Unity/Unity.app/Contents/il2cpp/libil2cpp
python3 bridge/gen_bridge.py "$L" bridge/il2cpp_forward.c >/dev/null
[ -f bridge/icall_thunks.c ] || python3 bridge/gen_icall_thunks.py
# Exact thunks for icalls with float/double parameters (needs the icall list captured with
# WISPS_ICALL_LOG=build/icalls.txt and the Il2CppDumper dump).
[ -f bridge/typed_icalls.c ] || python3 bridge/gen_typed_icalls.py analysis/il2cppdumper/dump.cs build/icalls.txt bridge/typed_icalls.c
clang -arch x86_64 -O1 -g -dynamiclib -fvisibility=hidden -Wall -Wno-unused-function \
  -I"$L" -Ibridge \
  -install_name @rpath/GameAssembly.dylib \
  bridge/bridge.c bridge/callbacks.c bridge/il2cpp_forward.c bridge/icall_thunks.c bridge/typed_icalls.c bridge/moon_icalls.c bridge/watch.c bridge/rtdump.c bridge/mtltrace.m bridge/keys.m \
  loader/pe.c loader/teb.c loader/shims.c loader/sync.c loader/files.c loader/threads.c loader/misc.c loader/net.c loader/seh.c loader/seh_asm.S loader/plugins.c loader/wasapi.c \
  -fobjc-arc -framework Foundation -framework Metal -framework AppKit -framework AudioToolbox -framework CoreAudio -lz -o bridge/GameAssembly.dylib
echo "built bridge/GameAssembly.dylib ($(nm -gU bridge/GameAssembly.dylib | grep -c ' _il2cpp_') il2cpp exports)"
