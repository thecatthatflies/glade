#!/bin/bash
# Build "Ori and the Will of the Wisps" for macOS from your own copy of the game.
#
# usage: tools/installer/install.sh [game folder]
#
# The game folder is the Microsoft Store / Xbox app PC version (1.0.8978.0) copied to this Mac:
# the folder with GameAssembly.dll and oriandthewillofthewisps-pc_Data. Nothing from it leaves
# this Mac, and the app is built for you alone.
#
# What it does, all on this Mac:
#   1. checks the tools it needs (Command Line Tools: clang, git, python3; Rosetta on Apple silicon)
#   2. checks your copy of the game (tools/check_game.py: readable files, SHA-256)
#   3. gets Unity 2018.4.24f1's Mac player from Unity's own servers (checksums verified); it is
#      never redistributed by this project
#   4. builds Unity's HLSLcc shader translator (MIT, from GitHub) and this project's bridge
#   5. translates the game's shaders to Metal and converts its data for the Mac player
#   6. builds the app into ~/Applications
#
# Environment:
#   WISPS_APP_DIR      where the app goes (default ~/Applications)
#   WISPS_WORK         working folder (default ~/Library/Application Support/Ori WotW/Build, ~12 GB
#                      while building; the converted data is cloned, not copied, on APFS)
#   WISPS_UNITY_PKGS   a folder that already holds the two Unity installers (skips the download)
#   WISPS_HLSLCC_SRC   an HLSLcc source folder to use instead of cloning it
set -euo pipefail

UNITY_VERSION=2018.4.24f1
UNITY_CHANGESET=3071911a89e9
EDITOR_PKG=Unity-$UNITY_VERSION.pkg
EDITOR_SHA256=f5c01eda20b081425f7ca4b8a308399387b810979d03012546e0c8fd765a559e
IL2CPP_PKG=UnitySetup-Mac-IL2CPP-Support-for-Editor-$UNITY_VERSION.pkg
IL2CPP_SHA256=1071866084d7b196fda2cb03ffc2e88928c1fa0bb4f81ed75cad1356d80db38c
UNITY_BASE=https://download.unity3d.com/download_unity/$UNITY_CHANGESET
HLSLCC_REPO=https://github.com/Unity-Technologies/HLSLcc
HLSLCC_COMMIT=3ea1fcd
APP_NAME="Ori and the Will of the Wisps.app"

SRC="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="${WISPS_WORK:-$HOME/Library/Application Support/Ori WotW/Build}"
APP_DIR="${WISPS_APP_DIR:-$HOME/Applications}"
LOG="$WORK/install.log"

step() { printf '\n==> %s\n' "$*"; }
fail() { printf '\nInstall stopped: %s\n' "$*" >&2; exit 1; }

# ---- 1. tools -----------------------------------------------------------------------------
step "Checking the tools this needs"
xcode-select -p >/dev/null 2>&1 || fail "the Command Line Tools are missing. Run: xcode-select --install"
for t in clang clang++ git python3 pkgutil cpio shasum curl codesign; do
  command -v "$t" >/dev/null || fail "$t is missing (it comes with macOS or the Command Line Tools)"
done
if [ "$(uname -m)" = arm64 ] && ! arch -x86_64 /usr/bin/true 2>/dev/null; then
  fail "Rosetta 2 is needed. Run: softwareupdate --install-rosetta"
fi

# ---- 2. the game --------------------------------------------------------------------------
GAME="${1:-${WISPS_GAME_DIR:-}}"
if [ -z "$GAME" ]; then
  for g in "$HOME/Games/Ori-WotW-PC" "$HOME/Games/Ori and the Will of the Wisps" "/Applications/Ori and the Will of the Wisps PC"; do
    [ -f "$g/GameAssembly.dll" ] && GAME="$g" && break
  done
fi
[ -n "$GAME" ] || fail "where is your copy of the game? Pass its folder: install.sh /path/to/game"
step "Checking your copy of the game in $GAME"
python3 "$SRC/tools/check_game.py" "$GAME" || fail "this copy of the game isn't supported (see above)"

mkdir -p "$WORK"
: > "$LOG"
echo "log: $LOG"

# ---- work tree: this project's sources ------------------------------------------------------
step "Copying the port's sources into $WORK/src"
mkdir -p "$WORK/src"
rsync -a --delete --exclude .git --exclude build --exclude 'tools/unity' --exclude 'tools/dl' \
  --exclude 'tools/HLSLcc' --exclude analysis --exclude research --exclude game-files \
  --exclude 'bridge/typed_icalls.c' --exclude 'bridge/*.dylib' --exclude 'tools/dxbc2metal/dxbc2metal' \
  --exclude 'loader/wisps-loader' "$SRC/" "$WORK/src/"
cd "$WORK/src"

# ---- 3. Unity's Mac player ----------------------------------------------------------------
fetch_pkg() {   # name sha256 url-path
  local name=$1 sum=$2 path=$3 f="$WORK/dl/$1"
  mkdir -p "$WORK/dl"
  if [ -n "${WISPS_UNITY_PKGS:-}" ] && [ -f "$WISPS_UNITY_PKGS/$name" ]; then f="$WISPS_UNITY_PKGS/$name"; fi
  if [ ! -f "$f" ] || [ "$(shasum -a 256 "$f" | cut -d' ' -f1)" != "$sum" ]; then
    echo "downloading $name from Unity ($UNITY_BASE/$path)"
    curl -fL --progress-bar -o "$WORK/dl/$name.part" "$UNITY_BASE/$path" || fail "could not download $name"
    mv "$WORK/dl/$name.part" "$WORK/dl/$name"; f="$WORK/dl/$name"
  fi
  [ "$(shasum -a 256 "$f" | cut -d' ' -f1)" = "$sum" ] || fail "$name doesn't match Unity's published file"
  PKG_FILE="$f"
}
step "Getting Unity $UNITY_VERSION's Mac player (from Unity's servers)"
if [ ! -d tools/unity/mac-il2cpp/TargetSupport.pkg.tmp ]; then
  fetch_pkg "$IL2CPP_PKG" "$IL2CPP_SHA256" "MacEditorTargetInstaller/$IL2CPP_PKG"
  rm -rf tools/unity/mac-il2cpp; mkdir -p tools/unity
  pkgutil --expand-full "$PKG_FILE" tools/unity/mac-il2cpp >>"$LOG" 2>&1 || fail "could not unpack $IL2CPP_PKG"
fi
LIBIL2CPP=tools/unity/editor/pkg/Unity.pkg.tmp/Unity/Unity.app/Contents/il2cpp/libil2cpp
if [ ! -f "$LIBIL2CPP/il2cpp-api-types.h" ]; then
  fetch_pkg "$EDITOR_PKG" "$EDITOR_SHA256" "MacEditorInstaller/$EDITOR_PKG"
  # Only the IL2CPP runtime headers are needed from the editor (8 MB of a 2.6 GB payload).
  tmp="$WORK/editor-pkg"; rm -rf "$tmp"
  pkgutil --expand "$PKG_FILE" "$tmp" >>"$LOG" 2>&1 || fail "could not unpack $EDITOR_PKG"
  mkdir -p tools/unity/editor/pkg/Unity.pkg.tmp
  (cd tools/unity/editor/pkg/Unity.pkg.tmp && gunzip -dc "$tmp/Unity.pkg.tmp/Payload" | cpio -i -d --quiet '*Unity.app/Contents/il2cpp/libil2cpp/*')
  rm -rf "$tmp"
  [ -f "$LIBIL2CPP/il2cpp-api-types.h" ] || fail "the IL2CPP headers weren't in $EDITOR_PKG"
fi

# ---- 4. HLSLcc and the shader translator ----------------------------------------------------
step "Building the shader translator (Unity's HLSLcc)"
if [ ! -x tools/dxbc2metal/dxbc2metal ]; then
  if [ -n "${WISPS_HLSLCC_SRC:-}" ]; then
    rm -rf tools/HLSLcc; cp -R "$WISPS_HLSLCC_SRC" tools/HLSLcc; rm -rf tools/HLSLcc/build
  else
    rm -rf tools/HLSLcc
    git clone -q "$HLSLCC_REPO" tools/HLSLcc >>"$LOG" 2>&1 || fail "could not get HLSLcc from GitHub"
    git -C tools/HLSLcc checkout -q "$HLSLCC_COMMIT" >>"$LOG" 2>&1 || fail "HLSLcc commit $HLSLCC_COMMIT not found"
    git -C tools/HLSLcc apply ../patches/hlslcc-metal-matrix-array-index.patch || fail "could not patch HLSLcc"
  fi
  H=tools/HLSLcc
  mkdir -p "$WORK/obj"
  rm -f "$WORK"/obj/*.o
  INC=(-I"$H" -I"$H/include" -I"$H/src" -I"$H/src/cbstring" -I"$H/src/internal_includes")
  for c in "$H"/src/cbstring/*.c; do clang -O2 -w -c "$c" -o "$WORK/obj/$(basename "$c").o" "${INC[@]}" >>"$LOG" 2>&1 || fail "could not build HLSLcc (see $LOG)"; done
  for c in "$H"/src/*.cpp; do   # HLSLcc is C++11 (std::auto_ptr)
    clang++ -std=c++11 -O2 -w -c "$c" -o "$WORK/obj/$(basename "$c").o" "${INC[@]}" >>"$LOG" 2>&1 || fail "could not build HLSLcc (see $LOG)"
  done
  clang++ -std=c++17 -O2 -w "${INC[@]}" tools/dxbc2metal/dxbc2metal.cpp "$WORK"/obj/*.o -o tools/dxbc2metal/dxbc2metal >>"$LOG" 2>&1 \
    || fail "could not build the shader translator (see $LOG)"
fi
# It runs (prints its usage), with HLSLcc linked in statically.
{ tools/dxbc2metal/dxbc2metal 2>&1 || true; } | grep -qi "usage" || fail "the shader translator doesn't run (see $LOG)"

# ---- 5. shaders and data --------------------------------------------------------------------
step "Translating the game's shaders to Metal (a few minutes)"
export WISPS_GAME_DIR="$GAME"
tools/unityshader/addmetal_all.sh "$GAME/oriandthewillofthewisps-pc_Data" "$(sysctl -n hw.ncpu)" >>"$LOG" 2>&1 || true
if grep -q "^FAILED" build/metal-data/log.txt 2>/dev/null || [ "$(grep -c "HLSLcc failed" build/metal-data/log.txt 2>/dev/null || true)" -gt 50 ]; then
  fail "shader translation failed (see $WORK/src/build/metal-data/log.txt)"
fi

# ---- 6. the app -----------------------------------------------------------------------------
APP="$APP_DIR/$APP_NAME"
step "Building the app"
export WISPS_APP="$APP"
if [ ! -f build/icall_sigs.txt ]; then
  # First pass: the bridge reads the engine calls' signatures from the game's own metadata.
  tools/make_app.sh nondevelopment >>"$LOG" 2>&1 || fail "could not build the app (see $LOG)"
  WISPS_ICALL_SIGS="$PWD/build/icall_sigs.txt" "$APP/Contents/MacOS/UnityPlayer" -batchmode -nographics -logFile - >>"$LOG" 2>&1 || true
  [ -s build/icall_sigs.txt ] || fail "could not read the engine calls' signatures (see $LOG)"
  rm -f bridge/typed_icalls.c
fi
tools/make_app.sh nondevelopment >>"$LOG" 2>&1 || fail "could not build the app (see $LOG)"

step "Done"
echo "Installed: $APP"
echo "Saves and settings: ~/Library/Application Support/Ori WotW"
