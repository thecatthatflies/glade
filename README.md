# wisps-port

An unofficial native macOS port engine for **Ori and the Will of the Wisps** (PC). It runs
the game's own Windows code inside Unity's macOS player, with no Wine and no virtual machine.

**This repository contains no game content.** No game binaries, assets, extracted code or
data are included, in the tree or in its history. To use it you need your own legally
obtained copy of the PC game, and the tools read it from your install at build time.

> Not affiliated with, endorsed by or connected to Moon Studios, Xbox Game Studios or
> Microsoft. "Ori and the Will of the Wisps" is a trademark of its owners and is used here
> only to say which game this works with.

## How it works

The game is built with Unity 2018.4 (IL2CPP), so its C# code is compiled into a Windows DLL,
`GameAssembly.dll`. The port pairs that DLL with the stock Unity 2018.4 player for macOS:

- **PE loader + Win32 shims** (`loader/`): maps the Windows DLL into a macOS process,
  emulates the 173 Windows functions it imports (files, threads, sync, memory, SEH
  exceptions...) and gives every thread a fake Windows TEB.
- **IL2CPP bridge** (`bridge/`): builds `GameAssembly.dylib`, which the Mac player loads
  like native game code. It forwards the `il2cpp_*` API to the Windows DLL, converts calling
  conventions in both directions, and implements the extra engine API that Moon Studios
  added to their customised Unity.
- **Data and shader converter** (`tools/`): rewrites the Windows data files to the stock
  2018.4 macOS format (Moon changed the layout of several built-in classes) and translates
  the Direct3D 11 shaders to Metal with Unity's HLSLcc.

The game's code still runs as x86-64 under Rosetta 2. A static recompiler to native arm64 is
planned (see "Static recomp" in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)).

## Status

Work in progress, not playable yet. Headless (`-batchmode -nographics`), the player loads the
first scene and runs the game loop without crashing. Not done yet: a run with graphics,
audio (Wwise), controller input, saves and packaging. Details and notes on every finding are
in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Tested only with the Microsoft Store / Xbox app PC version, package 1.0.8978.0.

## What you need

- A Mac with Rosetta 2 (Apple Silicon) or an Intel Mac, Xcode command line tools, Python 3,
  CMake.
- Your own installed copy of the PC game. The Xbox app installs it as a plain folder; copy
  that folder to your Mac.
- From [Unity's download archive](https://unity.com/releases/editor/archive), version
  **2018.4.24f1**: the macOS editor installer and "Mac Build Support (IL2CPP)". Nothing needs
  to be installed; both packages are only unpacked.
- [HLSLcc](https://github.com/Unity-Technologies/HLSLcc), built from source.

## Building

```sh
# Unity 2018.4.24f1 packages, unpacked (not installed)
pkgutil --expand-full Unity-2018.4.24f1.pkg tools/unity/editor/pkg
pkgutil --expand-full UnitySetup-Mac-IL2CPP-Support-for-Editor-2018.4.24f1.pkg tools/unity/mac-il2cpp

# HLSLcc and the shader translator
git clone https://github.com/Unity-Technologies/HLSLcc tools/HLSLcc
git -C tools/HLSLcc apply ../patches/hlslcc-metal-matrix-array-index.patch
cmake -S tools/HLSLcc -B tools/HLSLcc/build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 && cmake --build tools/HLSLcc/build
clang++ -std=c++17 -O2 -Itools/HLSLcc/include tools/dxbc2metal/dxbc2metal.cpp \
  -Ltools/HLSLcc/build -lhlslcc -Wl,-rpath,@executable_path/../HLSLcc/build -o tools/dxbc2metal/dxbc2metal

# Metal shaders for the game's data files (slow; resumable; writes build/metal-data)
tools/unityshader/addmetal_all.sh "/path/to/your/game/oriandthewillofthewisps-pc_Data"

# The app: Unity's Mac player + the bridge + your GameAssembly.dll + converted data
WISPS_GAME_DIR="/path/to/your/game" tools/make_app.sh
```

`WISPS_GAME_DIR` is the folder that contains `GameAssembly.dll` and
`oriandthewillofthewisps-pc_Data`. Everything generated goes to `build/`, which git ignores.

Run it headless with logging to the terminal:

```sh
build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile -
```

The analysis tools (`tools/fieldorder.py`, `tools/windis.py`, `loader/wisps-loader`) look for
copies of the game's `GameAssembly.dll` and `UnityPlayer.dll` in `game-files/`, which git
ignores. Diagnostics switches (`WISPS_HOOK`, `WISPS_EXC_TRACE`, `WISPS_TRACE_GENERICS`...) are
described in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Rules

- Never commit or upload game files, converted data or anything extracted from the game.
  `.gitignore` blocks the usual ones; check `git status` before every commit anyway.
- Don't share builds: `build/WotW.app` contains converted game data and Unity's player.
  Everyone builds from their own copy.
