#!/bin/bash
# Assemble build/WotW.app: Unity 2018.4 Mac IL2CPP player + our GameAssembly.dylib bridge +
# the Windows GameAssembly.dll + Wisps' data (symlinked, not copied).
# usage: tools/make_app.sh [development|nondevelopment]   (WISPS_APP: where to build it)
set -e
cd "$(dirname "$0")/.."
FLAVOR="${1:-development}"
V="tools/unity/mac-il2cpp/TargetSupport.pkg.tmp/Payload/Variations/macosx64_${FLAVOR}_il2cpp"
GAME="${WISPS_GAME_DIR:-$HOME/Games/Ori-WotW-PC}"
python3 tools/check_game.py "$GAME"       # supported, readable copy of the game, or stop
APP="${WISPS_APP:-build/WotW.app}"
rm -rf "$APP"; mkdir -p build "$(dirname "$APP")"
ditto "$V/UnityPlayer.app" "$APP"
plutil -replace CFBundleExecutable -string UnityPlayer "$APP/Contents/Info.plist"
plutil -replace CFBundleIdentifier -string local.wisps-port.wotw "$APP/Contents/Info.plist"
plutil -replace CFBundleName -string "Ori and the Will of the Wisps" "$APP/Contents/Info.plist"
bridge/build.sh >/dev/null
cp bridge/GameAssembly.dylib "$APP/Contents/Frameworks/"
cp -c "$GAME/GameAssembly.dll" "$APP/Contents/Frameworks/GameAssembly.dll" 2>/dev/null || cp "$GAME/GameAssembly.dll" "$APP/Contents/Frameworks/GameAssembly.dll"
# Data goes straight into the bundle as APFS clones (no symlinks: Unity doesn't follow them).
python3 tools/convert_data.py "$GAME/oriandthewillofthewisps-pc_Data" "$APP/Contents/Resources/Data" | grep -vE "^Mac data folder|converted [0-9]+ object|transform paths unknown"
codesign --force --deep -s - "$APP" 2>/dev/null
echo "built $APP ($FLAVOR player)"
