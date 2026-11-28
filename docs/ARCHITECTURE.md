# architecture and reverse-engineering notes

how the port works, what was found about the game's build and moon studios' modified engine,
and where it stands. working notes, kept in the order the work happened. the current roadmap
and progress log are in [PLAN.md](../PLAN.md).

goal: run your own pc copy of the game on a mac without wine, as a normal mac app.
game files are copyrighted: never commit them or share them. keep your install outside the
repository; `game-files/` (ignored by git) may hold copies of `GameAssembly.dll`,
`global-metadata.dat` and `UnityPlayer.dll` for the analysis tools.

## repository layout

- `loader/`: a pe loader for the windows `GameAssembly.dll` and the win32 shims it imports
  (files, threads, sync objects, virtual memory, locale, winsock stubs), a per-thread fake teb,
  and windows x64 exception handling over the dll's `.pdata` unwind tables.
- `bridge/`: `GameAssembly.dylib`, which the mac player loads as if it were native game code.
  it forwards the `il2cpp_*` api to the dll, converts calls between the windows and mac calling
  conventions in both directions, implements moon's extra engine api (`moon_icalls.c`) and patches
  the player's serializer for moon's generic types.
- `tools/`: the install check (`check_game.py`), the data converter (`convert_data.py` and a fixer
  per changed class), the shader pipeline (`unityshader/`, `dxbc2metal/`), `make_app.sh`, and
  analysis helpers.
- [PLAN.md](../PLAN.md): build facts, probe results, the roadmap (toward a static arm64
  recompilation and a dmg installer) and a dated progress log.

the analysis tools (`tools/fieldorder.py`, `tools/windis.py`, `loader/glade-loader`) look for
copies of the game's `GameAssembly.dll` and `UnityPlayer.dll` in `game-files/`, which git
ignores.

## supported build

- microsoft store / xbox app pc build, package `Microsoft.Patagonia` 1.0.8978.0. its files are
  a plain, unencrypted folder (`...\XboxGames\Ori And The Will Of The Wisps\Content`).
  other versions are untested.
- the full install is about 12 gb (1,212 data files).

## what the build is (verified 2026-11-27)

| item | value |
|---|---|
| engine | unity **2018.4.24f1** (changeset 5ebab45375c4) |
| scripting backend | **il2cpp**: `GameAssembly.dll` (77.6 mb, x86-64 pe) + `global-metadata.dat` (20.9 mb) |
| il2cpp metadata version | **24** (magic `0xFAB11BAF`) |
| data target platform | **19 = StandaloneWindows64** (`level0`, SerializedFile format v17) |
| data files | 1,212 files in `_Data` (`levelN` + `.resS`, `sharedassetsN`, `resources.assets`, ...) |
| StreamingAssets | 1.6 gb: `Audio` (wwise banks), `presetRaces`, `rumble`, `switchConverted`, `wwise_guid_map.bin` |
| graphics | direct3d 11 (shaders in the data files are dxbc only) |

### GameAssembly.dll's windows dependencies (the code side)

only **173 imported windows functions**, all low-level os services:

- `KERNEL32` 150: files, threads, sync, memory, time, tls, module loading
- `WS2_32` 9: sockets (`getaddrinfo`, `WSASend`, `WSARecv`, `WSAPoll`, ...)
- `ole32` 6: com init and task memory
- `ADVAPI32` 4: `GetUserNameW`, `CryptGenRandom` + context
- `SHELL32` 2: known folder paths
- `IPHLPAPI` 1: `GetNetworkParams`
- `USER32` 1: `MessageBoxA`

no direct3d, no xbox sdk, no audio. it exports the standard **210 `il2cpp_*` api
functions** (`il2cpp_init`, `il2cpp_runtime_invoke`, ...), which is what UnityPlayer calls.

### native plugins (`_Data/Plugins`): what each needs on mac

| plugin | what it is | mac plan |
|---|---|---|
| `AkSoundEngine.dll` + 10 `Ak*.dll` effects | wwise audio | hardest non-graphics item. try the windows DLLs through the same pe loader with an audio shim, or match the wwise sdk version's macos runtime |
| `grdkWrapper`, `XGamingRuntimeThunks`, `Microsoft_Xbox_Services_141_GSDK_C_Thunks`, `Xal.Unity` | xbox gdk: sign-in, achievements, cloud saves | stub out; saves go to local files |
| `XInputInterface.dll` | controller input | replace with a GameController-backed stub (joy-con / pro / xbox pads) |
| `zf_cef.dll` (94 mb), `ZFGameBrowser.exe`, `ZFProxyWeb`, cef `.pak`/`.bin`, `libEGL`/`libGLESv2`, `widevinecdmadapter` | embedded chromium for an in-game web view | stub out (probably sign-in or news ui) |
| `MSSpatial.dll` | windows spatial audio | stub |
| `d3dcompiler_43/47.dll` | runtime d3d shader compiler | not needed on mac |
| `NintendoSDKPlugin.dll` | switch leftover | ignore |
| `il2cppExecute.dll` | small helper (10 kb) | inspect |

## architecture of the hybrid port

```
Mac UnityPlayer (2018.4.24f1, macOS, x86-64, runs under Rosetta 2)
        |  calls il2cpp_* API (SysV ABI)
        v
GameAssembly.dylib  (our shim: 210 exports, SysV -> MS x64 thunks)
        |
        v
GameAssembly.dll    (the real game code, loaded by our own PE loader)
        |  imports 173 Win32 functions -> our kernel32/ws2_32/... shims on POSIX
        |  calls Unity engine "icalls" (registered by the Mac player) -> MS x64 -> SysV reverse thunks
        |  P/Invokes plugins by name (LoadLibrary/GetProcAddress) -> stubs or loaded PE DLLs
```

why this is tractable on the code side:
- same unity version on both sides, so the il2cpp api and the engine icall set match exactly.
- `Il2CppChar` is explicitly 16-bit and il2cpp structs use fixed-width types, so the
  llp64 (windows) vs lp64 (mac) difference mostly doesn't hit shared structures. audit anyway.
- clang supports `__attribute__((ms_abi))`, so thunks are ordinary c, not hand-written assembly.
- icall signatures can be recovered from the metadata (each icall is a c# `extern` method),
  so the reverse thunks can be generated, not written by hand.

## the real wall: graphics data

the data files target windows and every shader in them is **dxbc (direct3d 11) only**.
the mac player needs metal shader variants, otherwise everything renders pink or blank.

plan: unity's own open-source **HLSLcc** converts dxbc to metal. write a tool that walks
every `Shader` object in the serialized files, converts each dxbc subprogram, and adds a
metal subprogram with the binding info unity expects. also check whether the mac player
accepts data files marked StandaloneWindows64 (patch the platform field if not).
texture formats (bc1-bc7) are supported by metal on apple silicon, so textures should be fine.

## milestones

0. **inventory** (done): build facts above.
1. **tooling** (done):
   - unity 2018.4.24f1 macos editor + mac il2cpp build support, from unity's download archive
   - Il2CppDumper or cpp2il (open source), to dump types, methods and icall signatures
   - HLSLcc (unity's open-source shader cross-compiler), built from source
2. **load the code**: minimal pe loader + win32 shims, call `il2cpp_init` on the real
   `GameAssembly.dll` from a mac test program. success = the runtime starts and lists assemblies.
3. **shim dylib**: export the 210 `il2cpp_*` functions as `GameAssembly.dylib`, wired into an
   empty unity 2018.4.24f1 mac il2cpp build. success = mac UnityPlayer boots the real game code.
4. **stubs**: xbox gdk, cef, XInput, spatial audio. success = no missing-plugin crashes.
5. **shaders**: dxbc -> metal converter over all serialized `Shader` objects.
   success = the title screen renders correctly.
   **shader write-back format (learned from the mac player's `unity default resources`):**
   - mac shaders carry platforms metal (14) + OpenGLCore (15); wisps' carry only d3d11 (4).
     `tools/unityshader/shaderobj.py` finds each shader's platforms/offsets/lengths/blob tables.
   - a metal subprogram (format 201802150, programType 23 = vertex; fragment presumably 24)
     stores **metal source text produced by HLSLcc** (same style as ours: `xlatMtlMain`,
     `hlslcc_mtx4x4…`, `Mtl_VertexOut`), behind a 48-byte header:
     `uint32 0xF00DCAFE, 36 (entry-name offset), 2, 48 (source offset), 5 x 0, "xlatMtlMain\0"`.
   - its parameter tables use the same grammar `subprogram.py` parses; names/slots are metal's
     (`$Globals` → `VGlobals`/`FGlobals`, bind points = HLSLcc's buffer/texture/sampler
     indices). bind-channel targets differ from d3d (e.g. position (0, 13) vs d3d (0, 0)):
     map them before writing.
   - metal bind channels: `(vertex channel, 13 + Metal attribute index)`; channel numbers are
     the d3d ones (position 0, normal 1, tangent 2, color 3, TEXCOORDn 4+n).
   - **implemented** (`tools/unityshader/`): `parsedform.py` reads a whole shader object
     (4,644 / 4,644 parse to the exact byte, mac built-ins + every wisps file);
     `parsedform_write.py` writes it back (4,627 / 4,627 byte-identical round trips);
     `addmetal.py` adds metal programs per shader (d3d VS/PS → HLSLcc metal + reflection from
     `tools/dxbc2metal` (now emits `<out>.metal.json`) → metal blob in the mac format,
     lz4 literal-only block; metal SerializedSubPrograms (types 23/24) with names added to the
     pass name table). first file (`sharedassets0.assets`): 195 / 195 programs converted, the
     file re-parses exactly, and all 195 embedded metal programs compile with `xcrun metal`.
     `addmetal_all.sh` does every shader file into `build/metal-data/` (resumable, low
     priority); `tools/convert_data.py` / `make_app.sh` pick those up automatically.
   - to add metal to a wisps shader: append a platform-14 section (lz4 blob of metal
     subprograms) to the shader's tables **and** add matching SerializedSubProgram entries
     (with metal `m_GpuProgramType`) to `m_ParsedForm`, which the player uses to pick programs.
   - full-game conversion so far: 38,544 d3d11 subprograms, 31,727 compile as metal; the
     6,749 parse failures were structured-buffer (kind 2) and standalone-sampler (kind 4)
     bindings, now supported. Geometry/tessellation shaders (~27) need special handling
     (metal has no geometry shaders).
5b. **hdr output on mac (edr)**: the target is hdr displays, not sdr only.
   - wisps supports hdr on Windows/Xbox (PlayerSettings `useHDRDisplay`, windows-only
     `D3DHDRBitDepth`, dropped during data conversion because the 2018.4 mac player can't read it).
   - the 2018.4 mac player has no hdr swapchain support, so: (1) from inside the bridge dylib,
     switch the game's `CAMetalLayer` to edr (`wantsExtendedDynamicRangeContent`, rgba16float,
     extended linear display p3 / sRGB); (2) during shader conversion, patch moon's final
     tonemapping / uber post-process shader to output scene-referred values scaled to edr
     headroom instead of the sdr curve (use the game's own hdr path if its shaders have one);
     (3) make the game's hdr toggle visible (it may key off Windows/Xbox hdr detection).
6. **audio**: wwise.
7. **packaging**: proper `.app`, icon, controller mapping, saves folder, and a release dmg with
   an installer app: the player points it at their own copy of the game, it checks the version
   (package 1.0.8978.0), unpacks unity's 2018.4.24f1 mac player, converts the data and shaders
   and builds the app on their mac. the dmg itself holds no game files and no unity binaries.
8. **static recomp to native arm64**: recompile both `GameAssembly.dll` (x86-64, windows abi)
   and the mac `UnityPlayer.dylib` (x86-64 only for 2018.4) into one arm64 app, so it runs
   without rosetta. starts only after milestones 2-7 give a working rosetta build to diff against.
   - why: apple announced macos 27 is the last release with full rosetta 2; later releases keep
     only a limited form aimed at older games, which this custom loader may not qualify for.
     a native build is the only future-proof one. cpu gain over rosetta alone is likely modest
     (~10-30%), since the game is probably GPU/shader-bound.
   - both binaries must be recompiled: one process can't mix arm64 and x86-64 code.
     UnityPlayer ships with a full dSYM, which makes it the easier half.
   - function boundaries come for free: 143,202 `.pdata` entries in GameAssembly, DWARF/symbols
     for UnityPlayer.
   - hard parts:
     - x86 tso vs arm weak memory ordering (apps can't use apple's hardware tso mode, only
       rosetta can), so add barriers on shared-memory accesses without killing performance.
     - indirect calls and jumps (vtables, delegates, il2cpp method pointers in metadata, switch
       jump tables): need a runtime x86-address → arm64-function map.
     - exceptions: il2cpp managed exceptions are msvc c++ exceptions unwound via `.pdata`;
       recompiled frames need equivalent unwind data.
     - sse semantics that differ on arm (NaN propagation in min/max, rounding, denormals).
     - x86 flags (eflags) emulation, including PF/AF where used.
   - reuses from earlier milestones: win32 shims, fake TEB/TLS, icall bridge, metal shaders,
     plugin stubs.
   - verify by running the same inputs through the rosetta build and the recomp and comparing
     state (positions, rng, save data).
   - **design: ahead-of-time recomp + our own runtime fallback translator** (a "mini rosetta"
     scoped to these two binaries, not a general x86 emulator):
     - aot: translate every known function (`.pdata` entries, UnityPlayer symbols) to arm64.
     - runtime fallback: any branch into code the aot pass didn't cover (indirect calls, missed
       jump tables) goes through an x86-address → arm64 map; misses get translated on the spot
       (`MAP_JIT` + `pthread_jit_write_protect_np`) and cached, then logged so the next aot pass
       includes them. this removes the "every function pointer must be known" problem.
     - we can't match rosetta in general: it uses apple-only hardware (tso memory-ordering mode,
       extra flag bits for x86 eflags) that third-party apps can't enable.
     - reference: fex-emu (mit license) has a production x86-64 → arm64 jit. it's linux-only,
       but its translation core and ir are worth studying or borrowing from. box64 is another.

## milestone 1 results (2026-11-27)

tools are in `tools/` (git-ignored downloads in `tools/dl/`):

| tool | status |
|---|---|
| unity 2018.4.24f1 mac editor + mac il2cpp module | downloaded from unity's archive, md5 matches unity's published values. not installed: the il2cpp module was unpacked with `pkgutil --expand-full` (editor pkg kept for later) |
| Il2CppDumper v6.7.46 | works (`DOTNET_ROLL_FORWARD=Major`, .net 10). output in `analysis/il2cppdumper/` |
| cpp2il 2022.0.7 | its "osx" release asset is actually a linux elf binary. not used: Il2CppDumper covers the need |
| HLSLcc (unity, commit 3ea1fcd) | built as `tools/HLSLcc/build/libhlslcc.dylib` (needs `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` with current CMake) |
| `tools/dxbc2metal` | our small driver: one dxbc file in, one `.metal` file out, via HLSLcc |
| `tools/extract_dxbc.py` | pulls dxbc shaders out of a unity 2018.4 data file (finds and lz4-decodes `Shader.compressedBlob`) |

findings:
- **Il2CppDumper**: il2cpp 24.1, **20,269 types**, **2,184 `extern` methods** (engine icalls the
  bridge must thunk). `script.json` has every method address and signature and `il2cpp.h` has
  every struct, which is what generates the thunks.
- **mac il2cpp player**: `UnityPlayer.app/Contents/Frameworks/UnityPlayer.dylib` (x86-64, runs
  under rosetta) loads **`GameAssembly.dylib` at runtime and looks up each `il2cpp_*` function by
  name**. that is exactly where our shim plugs in. it ships with a **full dSYM (167 mb of
  debug symbols)**, which makes the player much easier to debug.
- engine changeset: the game uses **5ebab45375c4**, but the public 2018.4.24f1 build is
  **3071911a89e9**. moon studios had a patched engine build, so check icall names and struct
  layouts before trusting a 1:1 match.
- **shaders** (`resources.assets` test): extracted 209 real dxbc shaders. unity stores them
  **without the rdef reflection chunk** (only isgn, osgn, shdr). unity keeps constant-buffer
  layouts and bindings in the shader object's own serialized fields instead.
  - HLSLcc translated 2 of 209 (the ones without constant buffers); **apple's metal compiler
    accepted both**. the pipeline dxbc → HLSLcc → metal → `metal -c` works end to end.
  - the other 207 crash in HLSLcc (`GetShaderVarFromOffset`) because there is no rdef.
  - **next for shaders**: parse shader objects properly (type tree), rebuild an rdef chunk from
    unity's `m_ConstantBuffers` / `m_VectorParams` / `m_MatrixParams` /
    `m_TextureParams` / `m_BufferParams`, then translate. the same parameter data is needed
    anyway to write the metal subprograms back.

next steps (milestone 2):
1. a proper unity 2018.4 SerializedFile reader (type tree aware) for shader objects.
2. rdef rebuilder, then rerun the 209 shaders and aim for 209 of 209.
3. in parallel: pe loader + win32 shim prototype that calls `il2cpp_init` on `GameAssembly.dll`.

## milestone 2 progress: running the game code on mac

### shaders (milestone 5, pulled forward)
- `tools/unityshader/`: parses unity's per-subprogram parameter tables (format 201802150,
  documented in `subprogram.py`), rebuilds the stripped **rdef** chunk (`rdef.py`), splices it
  into the dxbc, translates with HLSLcc, and checks each result with `xcrun metal -c`.
- gotchas fixed: shader model 4 variable records are 6 dwords (sm5 adds 4); HLSLcc's metal
  backend wrote `%%` into matrix-array indexing (patch in `tools/patches/`).
- test set (3 blocks from `resources.assets`): **209 / 209** compile as metal.
- full game: `tools/unityshader/convert_all.sh` (low power by default: 1 file at a time,
  2 compiles, `nice 19`; resumes; keeps only failed shaders on disk).
  ⚠️ an unthrottled run (4 files x 11 compiles + a full disassembly) next to a running game
  once froze the mac (WindowServer watchdog). keep heavy jobs throttled and off while a game
  is running.

### pe loader (`loader/`)
- `pe.c` maps a pe32+ dll, applies relocations, binds imports to shims (unknown imports get a
  stub that prints `DLL!name` and aborts), and looks up exports. built `-arch x86_64`, runs
  under rosetta.
- `GameAssembly.dll` maps at its preferred base **0x180000000** (no relocation needed),
  **204 imports**, **143,202 unwind entries** (`.pdata`), has a **tls directory**
  (8 bytes of tls data + callbacks). all `il2cpp_*` exports resolve.
- **gs-segment use** (windows teb access): a byte scan finds only **11 sites**:
  `gs:[0x58]` x6 (tls array), `gs:[0x30]` x2 (teb self), `gs:[0x60]` x2 (peb),
  `gs:[0x10]` x1 (StackLimit, `__chkstk`). on macos `gs` points at the pthread tsd array,
  so plan: patch each 9-byte `mov reg, gs:[disp32]` into `call thunk` + NOPs, where the thunk
  loads our per-thread fake teb from a pthread key slot (`mov reg, gs:[key*8]`), then
  `mov reg, [reg+off]`, `ret`. no flags or other registers touched. a full disassembly
  check is queued (`analysis/gs-sites.txt`) to confirm no other gs forms exist.
- fake teb per thread: StackBase/StackLimit from the pthread stack, tls array with this
  module's block at `[_tls_index]`, peb pointer to a mostly-zero fake peb.
- exceptions: the crt throws C++/SEH exceptions via `RaiseException` and unwinds with
  `RtlUnwindEx` / `RtlVirtualUnwind` / `RtlLookupFunctionEntry` over `.pdata`. needed once
  managed code throws; not needed for the first `il2cpp_init` test.

### 🎉 first boot (2026-11-27): wisps' il2cpp runtime runs on macos

`loader/build.sh && loader/glade-loader game-files/GameAssembly.dll --dllmain --init <il2cpp_data as Z:\ path>`

- **`DllMain returned 1`**: the msvc c runtime inside GameAssembly initialized under rosetta.
- **`il2cpp_init returned 1`**: the runtime loaded the 20.9 mb metadata through our file shims
  and started; **94 assemblies** load (mscorlib, UnityEngine.*Module, moon studios' `__*.dll`,
  `Assembly-CSharp`...). full log: `analysis/first-boot.txt`. under a second, end to end.
- fake teb: the gs patcher found exactly the 11 sites (full disassembly in
  `analysis/gs-sites.txt` confirms: the other 21 gs hits are data misread as code); unit test
  `loader/test_teb.c` passes.

loader layout:
| file | what |
|---|---|
| `pe.c` | pe32+ mapping, relocations, imports (incl. by-ordinal as `#N`), exports, unimplemented-import stubs |
| `teb.c` | per-thread fake TEB/PEB in a pthread key slot, tls block + callbacks, gs-load patcher |
| `shims.c` | the shim table; heap, tls slots, critical sections, modules, code pages, system info |
| `sync.c` | handle table; events, mutexes, semaphores, waits, srw locks, condition variables, sleep |
| `files.c` | files, attributes, find, temp/current dir, file mappings, VirtualAlloc/Query (`Z:\` = `/`) |
| `threads.c` | CreateThread (teb + tls callbacks per thread), suspend/resume, GetThreadContext via mach |
| `misc.c` | locale (en-us), version (win10 19045), env, console, com, crypto, shell folders |
| `seh.c`, `seh_asm.S` | windows x64 seh: RaiseException dispatch, RtlVirtualUnwind/LookupFunctionEntry from `.pdata`, RtlUnwindEx (+ unwind-consolidate for msvc catch blocks), Capture/RestoreContext |
| `net.c` | winsock: WSAStartup + byte order work, everything else fails like "no network"; bstr helpers |

things learned:
- `LoadLibrary("kernel32" / "api-ms-win-*" / "ole32"...)` returns one fake handle;
  `GetProcAddress` on it searches the shim table. the crt probes lots of optional APIs
  (FlsAlloc, threadpool, `*Ex` locale functions) and falls back fine when told null.
- `RaiseException(0x406D1388)` = msvc "set thread name" (only debuggers catch it). the shim
  names the pthread and returns.
- shims that need revisiting before real gameplay: `VirtualFree(MEM_RELEASE)` (doesn't unmap
  yet), `QueueUserAPC`, winsock (all fail). (`RtlCaptureStackBackTrace` returned 0 frames at
  this point; it now walks the dll's frames, see below.)

next (milestone 3): the `GameAssembly.dylib` bridge so the mac UnityPlayer can call these
`il2cpp_*` functions, and engine icalls registered by the player called from windows code.

### 🎉 the game loop runs (2026-11-27): mac UnityPlayer + converted data + windows game code

`bridge/build.sh && tools/make_app.sh development && build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile build/player.log`

the engine initializes, loads `level0`, and keeps running the game's scripts (5+ minutes,
tens of thousands of managed exceptions thrown and caught correctly). what it took:

**moon studios ships a modified unity engine.** besides PlayerSettings/GraphicsSettings, these
builtin classes are serialized differently from stock 2018.4. all are converted by
`tools/convert_data.py` (fixers in `tools/animclip.py`, `avatarmask.py`, `moonclasses.py`,
`particlesystem.py`), validated against every object in the game:

| class | moon's change | conversion |
|---|---|---|
| AnimationClip | DenseClip keeps quaternion curves as unorm16 (`v/65535*2-1`, frame-major) in `m_QuaternionArray` + counts `m_QuaternionCurveCount/m_GenericCurveCount`; dense curves ordered [quats][generic] | decode to one float `m_SampleArray`; grow `m_MuscleClipSize` (3,211 clips) |
| AvatarMask | elements carry `m_PathHash` (= crc32(path)), paths stripped | drop hash, restore paths from every avatar's `m_TOS` (a few unknown, e.g. miner 38/254) |
| GameObject | `u32 m_MoonFlags` after `m_Layer` | drop (value logged) |
| renderer (all) | `u8 m_Hidden` in the flag block, `f32 m_OffsetZ`, `u32 m_CullingCategoryMask` | drop; `m_Hidden` folded into `m_Enabled` |
| MeshRenderer | `AABB m_CustomBounds` at the end | drop |
| camera | `BitField m_NoCullingMask` | drop |
| rigidbody | `u8 m_SimulationDisabled` between IsKinematic and interpolate | reshuffle bools |
| animator | `PPtr m_PrecomputedData`, `bool m_FilterJointsOptimizationEnabled` | drop |
| ParticleSystem | a disabled TrailModule / CustomDataModule is written as just its `enabled` flag | write default bodies (93,056 systems) |

tools that found these: `tools/fieldorder.py` (mac vs windows field names), `tools/windis.py`
(annotated disassembly of either player), and the in-process hook (`GLADE_HOOK=7bbd27` on the
nondevelopment player = `CachedReader` out-of-bounds; `5559d0` = allocator size overflow), then
`atos -arch x86_64 -o <dSYM> -l 0 <offsets>`.

**dropped moon data that matters later:** `Renderer.m_OffsetZ` is non-zero on ~439k renderers
(moon's depth nudge for 2.5d layering) and `m_CullingCategoryMask` is used widely; the runtime
shims for moon's api (next) need to bring these back, or layering/culling may look off.

**exceptions:** il2cpp managed exceptions are msvc c++ throws. `loader/seh.c` implements x64
seh on the dll's `.pdata`, and steps through native mac frames (unity icalls that raise
managed exceptions) with libunwind, or by hand for our icall thunks (whose xmm6-15 saves
libunwind can't express). `GLADE_EXC_TRACE=1` logs every raise.

**next: moon's extra scripting api.** the game calls **215 engine icalls that only exist in
moon's unity** (list: `build/missing_icalls.txt`, regenerate by diffing GameAssembly's icall
strings against `build/icalls.txt`). each currently throws MissingMethodException; several
are on hot paths (`Component::get_gameObjectNative/transformNative`), which is why scripts hit
NullReferenceExceptions every frame. groups: GameObject/Behaviour/Renderer moon flags and
hidden states, batched Transform/Rigidbody/Collider calls, animator optimization toggles,
`AnimationVerletPlayable` + `SnakeAnimator` (custom verlet physics: real work), loading time
slicing, memory/GC stats, HDROutputSettings, CommandBuffer extras, GraphicsDeviceSettings.
also: 3 MonoBehaviours (MoonTimeline, TransparencyAnimator, PlayLoopAnimationWisps) have a
different serialized layout (probably a moon-modified struct type in their fields), and gpu
particles need metal compute kernels (`Kernel 'Step1EmitNewParticles' not found` in -nographics).

### moon's engine api and serialization rules (2026-11-27, continued)

- **moon's 214 extra icalls** are implemented in `bridge/moon_icalls.c` and registered before
  the player's own (aliases to stock icalls, batched Transform/Rigidbody/Collider/Joint calls,
  moon flags/ready/hidden state in a side table, `moonHidden` applied through a wrapped
  `Renderer.enabled`, global toggles, GC/memory stats). stubs for now: AnimationVerletPlayable
  and SnakeAnimator (moon's native verlet physics), HDROutputSettings (values kept for edr).
  result: the NullReferenceException flood is gone.
- **float icalls**: `bridge/typed_icalls.c` (generated by `gen_typed_icalls.py` from dump.cs +
  build/icalls.txt) gives the 367 engine icalls with float/double parameters exact thunks; the
  generic thunks only move integer registers.
- **USER32/XInput**: GetActiveWindow/GetForegroundWindow, Get/SetWindowLong(Ptr), GetWindowRect,
  SetWindowPos, ShowWindow, ShowCursor; XInputGetState/SetState/GetCapabilities report "no
  controller" (todo: GameController.framework).
- **generic types in script data.** moon's engine serializes fields whose type is a generic
  class/struct instance, which stock unity only does from 2020.1, **but only when the generic
  type definition has moon's `[UnityEngine.SerializableGeneric]` attribute** (MoonReference<T>,
  NamedValues<T>, and one more; 3 in the whole game). plain `[Serializable]` generics such as
  `CharacterStateWrapper<T>` are not written at all. `bridge/bridge.c` patches the mac player in
  memory (pattern-matched, works for both player variants): the field check `cmpl $1 -> $4` in
  EmitSerializationCommandsForField so genericinst (0x15) gets through, and the stock "only
  ExposedReference<T>" name match is replaced by a call to `moon_generic_ok()`
  (CanTransferTypeAsNestedObject && has [SerializableGeneric]). `GLADE_NO_GENERIC_FIELDS` /
  `GLADE_NO_GENERIC_ELEMS` turn either off; `GLADE_TRACE_GENERICS=1` logs each decision.
- **fixed (2026-11-28): SeinCharacter over-read.** the old patch let every [serializable] generic
  through, so the mac player expected SeinAbilities' 57 + SeinSpells' 10
  `CharacterStateWrapper<T>` fields (16 bytes each: bool + align + PPtr) that moon never wrote,
  and ran off the end of the 716-byte object at wrapper #43. with the attribute rule: no
  over-read, no "different serialization layout" messages, no corrupted resources.assets, and
  level0 loads ("scene settings: production", game scripts call into wwise).
- **shader keywords by id (fixed):** moon's engine has `Shader.KeywordToID(string)` plus int
  overloads of Material/Shader `Enable/DisableKeyword`, `Material.IsKeywordEnabled` and
  `CommandBuffer.Enable/DisableShaderKeyword`. il2cpp looked up `...(System.Int32)`, fell back to
  the bare name the mac player registered for the string version, and the keyword id arrived as
  a string pointer (crash in UberPostProcess.Rebind). `moon_icalls.c` now keeps a keyword table
  (KeywordToID pins each string with a gc handle) and registers the int overloads under their
  full signatures, which il2cpp tries first.
- **FrameTimingManager:** `CaptureFrameTimings` / `GetLatestTimings` are no-ops returning 0 frames
  (no metal backend in 2018.4; with -nographics the stock calls hit a null device). moon's
  NanoProfiler calls both every frame.
- **managed stack traces:** `RtlCaptureStackBackTrace` (loader/seh.c) now walks the dll's frames
  with the .pdata unwinder, so exceptions in the log carry real `at Class.Method ()` lines.
- **state (2026-11-28):** headless run (`-batchmode -nographics -logFile -`) loads level0 and runs
  the game loop for 5+ minutes with no crash. remaining exceptions, both expected headless:
  wwise (`WwiseEventSystem.GetFreeSoundHandle`, `RegisterPositionSync`...: AkSoundEngine is a
  stand-in that returns 0, milestone 6) and `NanoProfiler.EndFrame` (reads
  `MoonRenderPipelineManager.currentPipeline`, which -nographics never creates). next: a run
  with graphics (metal shaders in `build/metal-data`), then audio.
- **logging gotcha:** with `-logFile <path>`, the player swallows our stderr after startup (and
  the file may keep a previous run's contents). run with `-logFile -` so unity's log and the
  bridge's output land in one stream.
- diagnostics added: `GLADE_HOOK_DUMP=1` prints the hooked code's callee-saved registers (via an
  asm entry stub) and 12 qwords behind each; hook `7bbe31` (nondevelopment) = read outside the
  current object: r15 = CachedReader, whose +0x30/+0x38 are the object's file range.
  `GLADE_HOOK_QUEUE=1` (nondevelopment only) also prints the serialization command queue of the
  script object being read (field name, type, transfer function) and marks the commands running
  when the hook hit. that is how the SeinCharacter bug was found.
- 4 objects use moon-only native classes the mac player can't create (class IDs 705716577,
  937362698, 1403656975, 1787845865): likely SnakeAnimator / verlet / moon renderer types.
