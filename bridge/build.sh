#!/bin/bash
# Build GameAssembly.dylib (x86-64; the 2018.4 Mac player is Intel-only and runs under Rosetta).
set -e
cd "$(dirname "$0")/.."
L=tools/unity/editor/pkg/Unity.pkg.tmp/Unity/Unity.app/Contents/il2cpp/libil2cpp
python3 bridge/gen_bridge.py "$L" bridge/il2cpp_forward.c >/dev/null
[ -f bridge/icall_thunks.c ] || python3 bridge/gen_icall_thunks.py
# Exact thunks for icalls with float/double parameters. Generated from the icall signatures the
# bridge reads from the game's own metadata (run the player once with
# GLADE_ICALL_SIGS=build/icall_sigs.txt; the installer does this), else from an Il2CppDumper dump,
# else empty (enough for that first run).
if [ ! -f bridge/typed_icalls.c ]; then
  if [ -f build/icall_sigs.txt ]; then
    python3 bridge/gen_typed_icalls.py build/icall_sigs.txt bridge/typed_icalls.c
  elif [ -f analysis/il2cppdumper/dump.cs ] && [ -f build/icalls.txt ]; then
    python3 bridge/gen_typed_icalls.py analysis/il2cppdumper/dump.cs build/icalls.txt bridge/typed_icalls.c
  else
    printf '%s\n' '// Bootstrap: no icall signatures yet (see bridge/build.sh).' '#include <stddef.h>' \
      'typedef struct { const char *name; void *thunk; void **target; } typed_icall;' \
      'const typed_icall typed_icalls[] = {{0}};' 'const char *const unsupported_icalls[] = {0};' > bridge/typed_icalls.c
  fi
fi
# -march=core2: SSSE3 at most, as the arm64 player's lifted copy of the bridge supports (clang's
# x86_64 default, penryn, has SSE4.1: blendvps in the controller code trapped there).
clang -arch x86_64 -march=core2 -O1 -g -dynamiclib -fvisibility=hidden -Wall -Wno-unused-function \
  -I"$L" -Ibridge \
  -install_name @rpath/GameAssembly.dylib \
  bridge/bridge.c bridge/callbacks.c bridge/il2cpp_forward.c bridge/icall_thunks.c bridge/typed_icalls.c bridge/moon_icalls.c bridge/watch.c bridge/rtdump.c bridge/mtltrace.m bridge/keys.m bridge/mods.c bridge/appnap.m bridge/display.m \
  loader/pe.c loader/teb.c loader/shims.c loader/sync.c loader/files.c loader/threads.c loader/misc.c loader/net.c loader/seh.c loader/seh_asm.S loader/plugins.c loader/wasapi.c loader/xinput.m \
  -fobjc-arc -framework Foundation -framework Metal -framework AppKit -framework AudioToolbox -framework CoreAudio -framework GameController -framework ApplicationServices -lz -o bridge/GameAssembly.dylib
echo "built bridge/GameAssembly.dylib ($(nm -gU bridge/GameAssembly.dylib | grep -c ' _il2cpp_') il2cpp exports)"
