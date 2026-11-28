# wisps-port: Ori and the Will of the Wisps, native on macOS

<!-- Screenshots go here once the game renders on Metal. -->

A native macOS port engine for *Ori and the Will of the Wisps* (PC, Microsoft Store / Xbox app
version 1.0.8978.0). The game's own Windows code (`GameAssembly.dll`, Unity 2018.4 IL2CPP) runs
inside Unity's stock macOS player: our PE loader maps it, Win32 shims stand in for Windows, and
an IL2CPP bridge connects it to the Mac player, including the engine API that Moon Studios added
to their customised Unity. The game's data is converted to the Mac player's format and its
Direct3D 11 shaders are translated to Metal. There is no Wine and no virtual machine. The game
code still runs as x86-64 under Rosetta 2; static recompilation to native arm64 is planned.

You need your own copy of the game. This repository contains no game code, executables,
artwork, sound or video. The tools take the files from your install and build the app on your
Mac. Nothing it builds is meant to be shared.

This project is not affiliated with or endorsed by Moon Studios, Xbox Game Studios or
Microsoft. Ori and the Will of the Wisps is a trademark of its owners.

**Status: not playable yet.** Headless (no window, no sound), the player loads the first scene
and runs the game loop for minutes without crashing. Next: rendering on Metal, then audio,
controllers and saves. See [PLAN.md](PLAN.md).

## Play it on your Mac

Not yet. The goal is a release DMG with an installer app: point it at your copy of the game, it
checks the files and builds the game on your Mac. Until then, developers can build it by hand
(below).

## What works

- Wisps' IL2CPP runtime boots on macOS: the C runtime inside `GameAssembly.dll` starts, all 94
  game assemblies load, and Windows x64 exceptions (SEH and C++ throws) are raised, caught and
  unwound, with managed stack traces.
- The Mac Unity player runs the game's scripts through the bridge, including about 215 engine
  calls that only exist in Moon's Unity and its rules for serialized generic types.
- Data conversion: Moon changed the stored layout of several built-in classes (AnimationClip,
  AvatarMask, Renderer, ParticleSystem and more); every object in the game converts to the stock
  2018.4 layout.
- Shaders: about 47,000 Direct3D 11 shader programs translated to Metal with Unity's HLSLcc and
  added to the data (2 failures, in shaders that need special handling).
- The first scene loads with no serialization errors, and the game loop keeps running.

Not working yet: graphics output, audio (Wwise), controllers, saves, the installer.

## What you need

- A Mac with Rosetta 2 (Apple Silicon) or an Intel Mac. Developed on macOS 27.
- Apple's Command Line Tools (`xcode-select --install`), Python 3 and CMake.
- About 15 GB free: 11 GB for the game, 1.2 GB for the unpacked Unity packages, about 1 GB
  for the Metal shader data. The converted data is APFS-cloned from your install, so it takes
  almost no extra space.
- Your own copy of the game: the Microsoft Store / Xbox app PC version, package
  `Microsoft.Patagonia` 1.0.8978.0. The Xbox app installs it as a plain folder of readable files
  (with `GameAssembly.dll` and `oriandthewillofthewisps-pc_Data`); copy that folder to your Mac.
  Before anything is built, `tools/check_game.py` checks your copy: the game code
  (`GameAssembly.dll`, `global-metadata.dat`) must be readable as it is on disk and match the
  supported version by SHA-256. Encrypted or protected installs are not
  supported, and nothing here decrypts or works around copy protection. Other versions (such as
  Steam) are untested; `WISPS_ALLOW_UNTESTED=1` lets you try one anyway.
- From [Unity's download archive](https://unity.com/releases/editor/archive), version
  **2018.4.24f1**: the macOS editor installer (`Unity-2018.4.24f1.pkg`) and Mac Build Support
  (IL2CPP) (`UnitySetup-Mac-IL2CPP-Support-for-Editor-2018.4.24f1.pkg`). They are only unpacked,
  never installed.

## Build it by hand (for development)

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
export WISPS_GAME_DIR="$HOME/Games/Ori-WotW-PC"

# Metal shaders for the game's data files (slow, low priority, resumable)
tools/unityshader/addmetal_all.sh "$WISPS_GAME_DIR/oriandthewillofthewisps-pc_Data"

# The app: Unity's Mac player + the bridge + your GameAssembly.dll + converted data
tools/make_app.sh

# Run it headless, with Unity's log and the bridge's output in the terminal
build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile -
```

`build/` is generated from your copy of the game and git-ignored; never commit it, and never
share `build/WotW.app` (it holds converted game data and Unity's player).

## How it works

- `loader/`: a PE loader for the Windows `GameAssembly.dll` and the Win32 shims it imports
  (files, threads, sync objects, virtual memory, locale, Winsock stubs), a per-thread fake TEB,
  and Windows x64 exception handling over the DLL's `.pdata` unwind tables.
- `bridge/`: `GameAssembly.dylib`, which the Mac player loads as if it were native game code.
  It forwards the `il2cpp_*` API to the DLL, converts calls between the Windows and Mac calling
  conventions in both directions, implements Moon's extra engine API (`moon_icalls.c`) and patches
  the player's serializer for Moon's generic types.
- `tools/`: the data converter (`convert_data.py` and a fixer per changed class), the shader
  pipeline (`unityshader/`, `dxbc2metal/`), `make_app.sh`, and analysis helpers.
- [PLAN.md](PLAN.md): build facts, probe results, the roadmap (toward a static arm64
  recompilation and a DMG installer) and a dated progress log.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): the long-form bring-up notes, what was found about
  the game's build and Moon's engine, and the debugging switches.

The analysis tools (`tools/fieldorder.py`, `tools/windis.py`, `loader/wisps-loader`) look for
copies of the game's `GameAssembly.dll` and `UnityPlayer.dll` in `game-files/`, which git
ignores.

## Legal

- This repository contains no game content: no game code, executables, artwork, sound, video or
  data, and nothing extracted, decompiled or converted from them, in the files or in the git
  history. Everything made from your copy (converted data, Metal shaders, the app) is generated on
  your Mac into `build/`, which git ignores.
- Bring your own legally obtained copy of the PC game. What you build is for you alone: never
  share or upload it.
- No copy protection is circumvented. The tools read your installed files as they are; they don't
  decrypt, crack or patch any protection or license check. The Xbox services the Windows version
  uses (sign-in, achievements, cloud saves) are simply reported as unavailable.
- Unity's macOS player is Unity's software: you download it from Unity yourself, and this project
  never redistributes it.
- The reverse engineering here is for interoperability: making the game you own run on another
  operating system.
- Not affiliated with or endorsed by Moon Studios, Xbox Game Studios or Microsoft. Ori and the
  Will of the Wisps is a trademark of its owners; no logos or art from the game are used.

## Credits

- [HLSLcc](https://github.com/Unity-Technologies/HLSLcc) (MIT): Unity's shader cross-compiler,
  used to translate the game's Direct3D 11 shaders to Metal.
- [Il2CppDumper](https://github.com/Perfare/Il2CppDumper) (MIT): used during development to read
  the game's IL2CPP metadata; not needed to build.
- Unity 2018.4's macOS player and libil2cpp headers come from Unity's own installers, which
  each user downloads; none of it is in this repository.

License: GPL-3.0 (see [LICENSE](LICENSE)).
