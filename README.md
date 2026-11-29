# glade

*ori and the will of the wisps* on your mac. for real.

glade is an unofficial macos port of the pc version of ori and the will of the wisps. you point it at your own copy of the game and it builds a native mac app out of it: metal graphics, wwise sound through coreaudio, keyboard and controllers, saves, all of it.

**status: playable through the intro, title screen, menus and the prologue**, at about 120 fps on an m3 pro under rosetta. still cooking: recompiling the whole game to native arm64 ([PLAN.md](PLAN.md)).

come hang in the discord: https://discord.gg/nQsUk6chER

you need your own copy of the game. this repo has no game code, executables, art, sound or video in it, none. the tools take the files from your install and build the app on your mac, and nothing they build is meant to be shared.

## how it works

the game's own windows code runs inside unity's macos player. our loader pretends to be windows, and a bridge plugs that code into the mac player, including the extra engine stuff moon studios added to their custom unity. the game's data gets converted to the mac format and its shaders get translated to metal. no wine, no virtual machine. for now the game code runs under rosetta 2, and the recompile to native arm64 is in progress.

the deep dive: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) (every part in detail, plus everything we found along the way) and [PLAN.md](PLAN.md) (roadmap and progress log).

## what works

- graphics on metal: about 47,000 of the game's shader programs translated, moon's render pipeline, culling and all its weird extras.
- sound: the real wwise engine, output through coreaudio.
- input: keyboard, plus controllers through macos's gamecontroller framework (xbox, playstation, switch pro, joy-cons; only tested with a simulated pad so far).
- saves and settings, in `~/Library/Application Support/Glade`.
- the game's own options: frame rate, vsync, resolution (with proper 16:9, 16:10 and 21:9 choices on mac screens), ultrawide with no letterboxing.
- an installer that builds the app from your copy. ~~a release dmg~~ (coming once it's released)
- mods (see below).

not yet: native arm64 (the recompiler already runs real game code, see [PLAN.md](PLAN.md)), and online stuff like leaderboards (it needs an xbox live sign-in we're not faking).

## mods

glade loads native mods: drop a mod's `.dylib` in `~/Library/Application Support/Glade/Mods/` and start the game (`GLADE_NO_MODS=1` starts without them). `tools/mods/glade_mod.h` is the api and `tools/mods/build_mod.sh` builds one. the example, `tools/mods/examples/framecap.c`, caps the frame rate (the game runs uncapped by default):

```sh
tools/mods/build_mod.sh --install tools/mods/examples/framecap.c
echo 60 > ~/Library/Application\ Support/Glade/Mods/framecap.txt     # or: echo vsync
```

## what you need

- a mac with rosetta 2 (apple silicon) or an intel mac (built on macos 27), the command line tools (`xcode-select --install`), python 3, cmake, and about 15 gb free.
- your own copy of the microsoft store / xbox app pc version, 1.0.8978.0: the plain folder the xbox app installs, copied to your mac. `tools/check_game.py` checks it before anything gets built (readable files, sha-256). encrypted or protected installs won't work. steam is untested; `GLADE_ALLOW_UNTESTED=1` tries anyway.
- unity **2018.4.24f1** from [unity's download archive](https://unity.com/releases/editor/archive): the macos editor installer and mac build support (il2cpp). it only gets unpacked, never installed.

## install

~~grab the dmg from the releases page, double-click **install glade.command** and pick your copy of the game.~~ no dmg on the releases page yet, it'll be there once it's released. for now, from a checkout:

```sh
tools/installer/install.sh "/path/to/your/copy"   # the folder with GameAssembly.dll
```

it checks your copy, downloads unity 2018.4.24f1's mac player straight from unity, builds the shader translator and the bridge, translates the shaders and converts the data (about five minutes on an m3 pro), and drops the app in `~/Applications`. saves and settings live in `~/Library/Application Support/Glade`.

<details>
<summary>build it by hand (for devs)</summary>

```sh
# unity 2018.4.24f1, unpacked (not installed)
pkgutil --expand-full Unity-2018.4.24f1.pkg tools/unity/editor/pkg
pkgutil --expand-full UnitySetup-Mac-IL2CPP-Support-for-Editor-2018.4.24f1.pkg tools/unity/mac-il2cpp

# hlslcc and the shader translator
git clone https://github.com/Unity-Technologies/HLSLcc tools/HLSLcc
git -C tools/HLSLcc apply ../patches/hlslcc-metal-matrix-array-index.patch
cmake -S tools/HLSLcc -B tools/HLSLcc/build -DCMAKE_POLICY_VERSION_MINIMUM=3.5 && cmake --build tools/HLSLcc/build
clang++ -std=c++17 -O2 -Itools/HLSLcc/include tools/dxbc2metal/dxbc2metal.cpp \
  -Ltools/HLSLcc/build -lhlslcc -Wl,-rpath,@executable_path/../HLSLcc/build -o tools/dxbc2metal/dxbc2metal

# your copy of the game: the folder with GameAssembly.dll and oriandthewillofthewisps-pc_Data
export GLADE_GAME_DIR="$HOME/Games/Ori-WotW-PC"

# metal shaders for the game's data files (slow, low priority, resumable)
tools/unityshader/addmetal_all.sh "$GLADE_GAME_DIR/oriandthewillofthewisps-pc_Data"

# the app: unity's mac player + the bridge + your GameAssembly.dll + converted data
tools/make_app.sh

# run it headless, with unity's log and the bridge's output in the terminal
build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile -
```

`build/` is generated from your copy of the game and git-ignored. never commit or share it.

</details>

## legal

- no game content: no game code, executables, art, sound, video or data, and nothing extracted, decompiled or converted from them, in the files or the git history.
- bring your own legally obtained copy. what you build is for you alone; never share it.
- nothing is decrypted, cracked or circumvented: the tools read your files as they are, and the xbox services (sign-in, achievements, cloud saves) are reported as unavailable.
- unity's player comes from unity, downloaded by you; it's never redistributed here.
- reverse engineering for interoperability only.
- not affiliated with or endorsed by moon studios, xbox game studios or microsoft. ori and the will of the wisps is a trademark of its owners; no game logos or art are used.

## credits and license

shaders are translated with [HLSLcc](https://github.com/Unity-Technologies/HLSLcc) (mit); [Il2CppDumper](https://github.com/Perfare/Il2CppDumper) (mit) was used during development to read the game's metadata. unity's player and headers come from unity's own installers. licensed under gpl-3.0 ([LICENSE](LICENSE)).
