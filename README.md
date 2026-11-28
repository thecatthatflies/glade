# Glade

*Ori and the Will of the Wisps* on the Mac.

Glade is an unofficial macOS port of the PC version of *Ori and the Will of the Wisps*: it builds a
native Mac app from your own copy of the game, with Metal graphics, Wwise sound through CoreAudio,
keyboard and controllers, and saves.

**Status: playable through the intro, title screen, menus and the prologue**, at about 120 fps on
an M3 Pro under Rosetta. Work in progress: recompiling the game to native arm64 code
([PLAN.md](PLAN.md)).

You need your own copy of the game. This repository contains no game code, executables,
artwork, sound or video. The tools take the files from your install and build the app on your
Mac. Nothing it builds is meant to be shared.

## How it works

The game's own Windows code runs inside Unity's macOS player: our loader stands in for Windows,
and a bridge connects that code to the Mac player, including the extra engine features Moon
Studios added to their version of Unity. The game's data is converted to the Mac format and its
shaders are translated to Metal. There is no Wine and no virtual machine; for now the game code
runs under Rosetta 2, and a recompile to native arm64 is planned.

More: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) (each part in detail, and everything found
along the way) and [PLAN.md](PLAN.md) (roadmap and progress log).

## What works

- The game's IL2CPP runtime boots: all 94 game assemblies load, and Windows exceptions are
  caught and unwound, with stack traces.
- About 215 engine calls that only exist in Moon's Unity are implemented.
- Every data object converts to the stock Unity 2018.4 layout.
- About 47,000 shader programs are translated to Metal (2 failures).
- The first scene loads with no serialization errors, and the game loop keeps running.

Since then: Metal graphics, Wwise sound through CoreAudio, keyboard input and saves work through
the intro, title screen, menus and the prologue, and an installer builds the app from your copy.
Controllers go through macOS's GameController framework (tested with a simulated pad only).
Ultrawide fills the window with no letterboxing, and the game runs at about 120 fps on an M3 Pro
under Rosetta. Not yet: the arm64 recompilation.

## Mods

The game loads native mods: put a mod's `.dylib` in
`~/Library/Application Support/Glade/Mods/` and start it (`GLADE_NO_MODS=1` starts without
them). `tools/mods/glade_mod.h` is the API and `tools/mods/build_mod.sh` builds one. The example,
`tools/mods/examples/framecap.c`, caps the frame rate (the game runs uncapped by default):

```sh
tools/mods/build_mod.sh --install tools/mods/examples/framecap.c
echo 60 > ~/Library/Application\ Support/Ori\ WotW/Mods/framecap.txt     # or: echo vsync
```

## What you need

- A Mac with Rosetta 2 (Apple Silicon) or an Intel Mac (developed on macOS 27), the Command Line
  Tools (`xcode-select --install`), Python 3, CMake, and about 15 GB free.
- Your own copy of the Microsoft Store / Xbox app PC version, 1.0.8978.0: the plain folder the
  Xbox app installs, copied to your Mac. `tools/check_game.py` checks it before anything is built
  (readable files, SHA-256). Encrypted or protected installs aren't supported. Steam is untested;
  `GLADE_ALLOW_UNTESTED=1` tries anyway.
- Unity **2018.4.24f1** from [Unity's download archive](https://unity.com/releases/editor/archive):
  the macOS editor installer and Mac Build Support (IL2CPP). Only unpacked, never installed.

## Install

Get the DMG from the releases page, double-click **Install Glade.command**
and choose your copy of the game. Or from a checkout:

```sh
tools/installer/install.sh "/path/to/your/copy"   # the folder with GameAssembly.dll
```

It checks your copy, downloads Unity 2018.4.24f1's Mac player from Unity, builds the shader
translator and the bridge, translates the shaders and converts the data (about five minutes on an
M3 Pro), and puts the app in `~/Applications`. Saves and settings live in
`~/Library/Application Support/Glade`.

<details>
<summary>Build it by hand (for developers)</summary>

```sh
# Unity 2018.4.24f1, unpacked (not installed)
pkgutil --expand-full Unity-2018.4.24f1.pkg tools/unity/editor/pkg
pkgutil --expand-full UnitySetup-Mac-IL2CPP-Support-for-Editor-2018.4.24f1.pkg tools/unity/mac-il2cpp

# HLSLcc and the shader translator
git clone https://github.com/Unity-Technologies/HLSLcc tools/HLSLcc
git -C tools/HLSLcc apply ../patches/hlslcc-metal-matrix-array-index.patch
cmake -S tools/HLSLcc -B tools/HLSLcc/build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 && cmake --build tools/HLSLcc/build
clang++ -std=c++17 -O2 -Itools/HLSLcc/include tools/dxbc2metal/dxbc2metal.cpp \
  -Ltools/HLSLcc/build -lhlslcc -Wl,-rpath,@executable_path/../HLSLcc/build -o tools/dxbc2metal/dxbc2metal

# Your copy of the game: the folder with GameAssembly.dll and oriandthewillofthewisps-pc_Data
export GLADE_GAME_DIR="$HOME/Games/Ori-WotW-PC"

# Metal shaders for the game's data files (slow, low priority, resumable)
tools/unityshader/addmetal_all.sh "$GLADE_GAME_DIR/oriandthewillofthewisps-pc_Data"

# The app: Unity's Mac player + the bridge + your GameAssembly.dll + converted data
tools/make_app.sh

# Run it headless, with Unity's log and the bridge's output in the terminal
build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile -
```

`build/` is generated from your copy of the game and git-ignored. Never commit or share it.

</details>

## Legal

- No game content: no game code, executables, artwork, sound, video or data, and nothing
  extracted, decompiled or converted from them, in the files or the git history.
- Bring your own legally obtained copy. What you build is for you alone; never share it.
- Nothing is decrypted, cracked or circumvented: the tools read your files as they are, and the
  Xbox services (sign-in, achievements, cloud saves) are reported as unavailable.
- Unity's player comes from Unity, downloaded by you; it is never redistributed here.
- Reverse engineering for interoperability only.
- Not affiliated with or endorsed by Moon Studios, Xbox Game Studios or Microsoft. Ori and the
  Will of the Wisps is a trademark of its owners; no game logos or art are used.

## Credits and license

Shaders are translated with [HLSLcc](https://github.com/Unity-Technologies/HLSLcc) (MIT);
[Il2CppDumper](https://github.com/Perfare/Il2CppDumper) (MIT) was used during development to read
the game's metadata. Unity's player and headers come from Unity's own installers. Licensed under
GPL-3.0 ([LICENSE](LICENSE)).
