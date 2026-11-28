# Architecture and reverse-engineering notes

How the port works, what was found about the game's build and Moon Studios' modified engine,
and where it stands. Working notes, kept in the order the work happened. The current roadmap
and progress log are in [PLAN.md](../PLAN.md).

Goal: run your own PC copy of the game on a Mac without Wine, as a normal Mac app.
Game files are copyrighted: never commit them or share them. Keep your install outside the
repository; `game-files/` (ignored by git) may hold copies of `GameAssembly.dll`,
`global-metadata.dat` and `UnityPlayer.dll` for the analysis tools.

## Repository layout

- `loader/`: a PE loader for the Windows `GameAssembly.dll` and the Win32 shims it imports
  (files, threads, sync objects, virtual memory, locale, Winsock stubs), a per-thread fake TEB,
  and Windows x64 exception handling over the DLL's `.pdata` unwind tables.
- `bridge/`: `GameAssembly.dylib`, which the Mac player loads as if it were native game code.
  It forwards the `il2cpp_*` API to the DLL, converts calls between the Windows and Mac calling
  conventions in both directions, implements Moon's extra engine API (`moon_icalls.c`) and patches
  the player's serializer for Moon's generic types.
- `tools/`: the install check (`check_game.py`), the data converter (`convert_data.py` and a fixer
  per changed class), the shader pipeline (`unityshader/`, `dxbc2metal/`), `make_app.sh`, and
  analysis helpers.
- [PLAN.md](../PLAN.md): build facts, probe results, the roadmap (toward a static arm64
  recompilation and a DMG installer) and a dated progress log.

The analysis tools (`tools/fieldorder.py`, `tools/windis.py`, `loader/glade-loader`) look for
copies of the game's `GameAssembly.dll` and `UnityPlayer.dll` in `game-files/`, which git
ignores.

## Supported build

- Microsoft Store / Xbox app PC build, package `Microsoft.Patagonia` 1.0.8978.0. Its files are
  a plain, unencrypted folder (`...\XboxGames\Ori And The Will Of The Wisps\Content`).
  Other versions are untested.
- The full install is about 12 GB (1,212 data files).

## What the build is (verified 2026-11-27)

| Item | Value |
|---|---|
| Engine | Unity **2018.4.24f1** (changeset 5ebab45375c4) |
| Scripting backend | **IL2CPP**: `GameAssembly.dll` (77.6 MB, x86-64 PE) + `global-metadata.dat` (20.9 MB) |
| IL2CPP metadata version | **24** (magic `0xFAB11BAF`) |
| Data target platform | **19 = StandaloneWindows64** (`level0`, SerializedFile format v17) |
| Data files | 1,212 files in `_Data` (`levelN` + `.resS`, `sharedassetsN`, `resources.assets`, ...) |
| StreamingAssets | 1.6 GB: `Audio` (Wwise banks), `presetRaces`, `rumble`, `switchConverted`, `wwise_guid_map.bin` |
| Graphics | Direct3D 11 (shaders in the data files are DXBC only) |

### GameAssembly.dll's Windows dependencies (the code side)

Only **173 imported Windows functions**, all low-level OS services:

- `KERNEL32` 150: files, threads, sync, memory, time, TLS, module loading
- `WS2_32` 9: sockets (`getaddrinfo`, `WSASend`, `WSARecv`, `WSAPoll`, ...)
- `ole32` 6: COM init and task memory
- `ADVAPI32` 4: `GetUserNameW`, `CryptGenRandom` + context
- `SHELL32` 2: known folder paths
- `IPHLPAPI` 1: `GetNetworkParams`
- `USER32` 1: `MessageBoxA`

No Direct3D, no Xbox SDK, no audio. It exports the standard **210 `il2cpp_*` API
functions** (`il2cpp_init`, `il2cpp_runtime_invoke`, ...), which is what UnityPlayer calls.

### Native plugins (`_Data/Plugins`): what each needs on Mac

| Plugin | What it is | Mac plan |
|---|---|---|
| `AkSoundEngine.dll` + 10 `Ak*.dll` effects | Wwise audio | Hardest non-graphics item. Try the Windows DLLs through the same PE loader with an audio shim, or match the Wwise SDK version's macOS runtime |
| `grdkWrapper`, `XGamingRuntimeThunks`, `Microsoft_Xbox_Services_141_GSDK_C_Thunks`, `Xal.Unity` | Xbox GDK: sign-in, achievements, cloud saves | Stub out; saves go to local files |
| `XInputInterface.dll` | Controller input | Replace with a GameController-backed stub (Joy-Con / Pro / Xbox pads) |
| `zf_cef.dll` (94 MB), `ZFGameBrowser.exe`, `ZFProxyWeb`, CEF `.pak`/`.bin`, `libEGL`/`libGLESv2`, `widevinecdmadapter` | Embedded Chromium for an in-game web view | Stub out (probably sign-in or news UI) |
| `MSSpatial.dll` | Windows spatial audio | Stub |
| `d3dcompiler_43/47.dll` | Runtime D3D shader compiler | Not needed on Mac |
| `NintendoSDKPlugin.dll` | Switch leftover | Ignore |
| `il2cppExecute.dll` | Small helper (10 KB) | Inspect |

## Architecture of the hybrid port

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

Why this is tractable on the code side:
- Same Unity version on both sides, so the il2cpp API and the engine icall set match exactly.
- `Il2CppChar` is explicitly 16-bit and il2cpp structs use fixed-width types, so the
  LLP64 (Windows) vs LP64 (Mac) difference mostly doesn't hit shared structures. Audit anyway.
- clang supports `__attribute__((ms_abi))`, so thunks are ordinary C, not hand-written assembly.
- icall signatures can be recovered from the metadata (each icall is a C# `extern` method),
  so the reverse thunks can be generated, not written by hand.

## The real wall: graphics data

The data files target Windows and every shader in them is **DXBC (Direct3D 11) only**.
The Mac player needs Metal shader variants, otherwise everything renders pink or blank.

Plan: Unity's own open-source **HLSLcc** converts DXBC to Metal. Write a tool that walks
every `Shader` object in the serialized files, converts each DXBC subprogram, and adds a
Metal subprogram with the binding info Unity expects. Also check whether the Mac player
accepts data files marked StandaloneWindows64 (patch the platform field if not).
Texture formats (BC1-BC7) are supported by Metal on Apple Silicon, so textures should be fine.

## Milestones

0. **Inventory** (done): build facts above.
1. **Tooling** (done):
   - Unity 2018.4.24f1 macOS editor + Mac IL2CPP build support, from Unity's download archive
   - Il2CppDumper or Cpp2IL (open source), to dump types, methods and icall signatures
   - HLSLcc (Unity's open-source shader cross-compiler), built from source
2. **Load the code**: minimal PE loader + Win32 shims, call `il2cpp_init` on the real
   `GameAssembly.dll` from a Mac test program. Success = the runtime starts and lists assemblies.
3. **Shim dylib**: export the 210 `il2cpp_*` functions as `GameAssembly.dylib`, wired into an
   empty Unity 2018.4.24f1 Mac IL2CPP build. Success = Mac UnityPlayer boots the real game code.
4. **Stubs**: Xbox GDK, CEF, XInput, spatial audio. Success = no missing-plugin crashes.
5. **Shaders**: DXBC -> Metal converter over all serialized `Shader` objects.
   Success = the title screen renders correctly.
   **Shader write-back format (learned from the Mac player's `unity default resources`):**
   - Mac shaders carry platforms Metal (14) + OpenGLCore (15); Wisps' carry only D3D11 (4).
     `tools/unityshader/shaderobj.py` finds each Shader's platforms/offsets/lengths/blob tables.
   - A Metal subprogram (format 201802150, programType 23 = vertex; fragment presumably 24)
     stores **Metal source text produced by HLSLcc** (same style as ours: `xlatMtlMain`,
     `hlslcc_mtx4x4…`, `Mtl_VertexOut`), behind a 48-byte header:
     `uint32 0xF00DCAFE, 36 (entry-name offset), 2, 48 (source offset), 5 x 0, "xlatMtlMain\0"`.
   - Its parameter tables use the same grammar `subprogram.py` parses; names/slots are Metal's
     (`$Globals` → `VGlobals`/`FGlobals`, bind points = HLSLcc's buffer/texture/sampler
     indices). Bind-channel targets differ from D3D (e.g. position (0, 13) vs D3D (0, 0)):
     map them before writing.
   - Metal bind channels: `(vertex channel, 13 + Metal attribute index)`; channel numbers are
     the D3D ones (POSITION 0, NORMAL 1, TANGENT 2, COLOR 3, TEXCOORDn 4+n).
   - **Implemented** (`tools/unityshader/`): `parsedform.py` reads a whole Shader object
     (4,644 / 4,644 parse to the exact byte, Mac built-ins + every Wisps file);
     `parsedform_write.py` writes it back (4,627 / 4,627 byte-identical round trips);
     `addmetal.py` adds Metal programs per shader (D3D VS/PS → HLSLcc Metal + reflection from
     `tools/dxbc2metal` (now emits `<out>.metal.json`) → Metal blob in the Mac format,
     LZ4 literal-only block; Metal SerializedSubPrograms (types 23/24) with names added to the
     pass name table). First file (`sharedassets0.assets`): 195 / 195 programs converted, the
     file re-parses exactly, and all 195 embedded Metal programs compile with `xcrun metal`.
     `addmetal_all.sh` does every shader file into `build/metal-data/` (resumable, low
     priority); `tools/convert_data.py` / `make_app.sh` pick those up automatically.
   - To add Metal to a Wisps shader: append a platform-14 section (LZ4 blob of Metal
     subprograms) to the Shader's tables **and** add matching SerializedSubProgram entries
     (with Metal `m_GpuProgramType`) to `m_ParsedForm`, which the player uses to pick programs.
   - Full-game conversion so far: 38,544 D3D11 subprograms, 31,727 compile as Metal; the
     6,749 parse failures were structured-buffer (kind 2) and standalone-sampler (kind 4)
     bindings, now supported. Geometry/tessellation shaders (~27) need special handling
     (Metal has no geometry shaders).
5b. **HDR output on Mac (EDR)**: the target is HDR displays, not SDR only.
   - Wisps supports HDR on Windows/Xbox (PlayerSettings `useHDRDisplay`, Windows-only
     `D3DHDRBitDepth`, dropped during data conversion because the 2018.4 Mac player can't read it).
   - The 2018.4 Mac player has no HDR swapchain support, so: (1) from inside the bridge dylib,
     switch the game's `CAMetalLayer` to EDR (`wantsExtendedDynamicRangeContent`, RGBA16Float,
     extended linear Display P3 / sRGB); (2) during shader conversion, patch Moon's final
     tonemapping / uber post-process shader to output scene-referred values scaled to EDR
     headroom instead of the SDR curve (use the game's own HDR path if its shaders have one);
     (3) make the game's HDR toggle visible (it may key off Windows/Xbox HDR detection).
6. **Audio**: Wwise.
7. **Packaging**: proper `.app`, icon, controller mapping, saves folder, and a release DMG with
   an installer app: the player points it at their own copy of the game, it checks the version
   (package 1.0.8978.0), unpacks Unity's 2018.4.24f1 Mac player, converts the data and shaders
   and builds the app on their Mac. The DMG itself holds no game files and no Unity binaries.
8. **Static recomp to native ARM64**: recompile both `GameAssembly.dll` (x86-64, Windows ABI)
   and the Mac `UnityPlayer.dylib` (x86-64 only for 2018.4) into one arm64 app, so it runs
   without Rosetta. Starts only after milestones 2-7 give a working Rosetta build to diff against.
   - Why: Apple announced macOS 27 is the last release with full Rosetta 2; later releases keep
     only a limited form aimed at older games, which this custom loader may not qualify for.
     A native build is the only future-proof one. CPU gain over Rosetta alone is likely modest
     (~10-30%), since the game is probably GPU/shader-bound.
   - Both binaries must be recompiled: one process can't mix arm64 and x86-64 code.
     UnityPlayer ships with a full dSYM, which makes it the easier half.
   - Function boundaries come for free: 143,202 `.pdata` entries in GameAssembly, DWARF/symbols
     for UnityPlayer.
   - Hard parts:
     - x86 TSO vs ARM weak memory ordering (apps can't use Apple's hardware TSO mode, only
       Rosetta can), so add barriers on shared-memory accesses without killing performance.
     - Indirect calls and jumps (vtables, delegates, IL2CPP method pointers in metadata, switch
       jump tables): need a runtime x86-address → arm64-function map.
     - Exceptions: IL2CPP managed exceptions are MSVC C++ exceptions unwound via `.pdata`;
       recompiled frames need equivalent unwind data.
     - SSE semantics that differ on ARM (NaN propagation in min/max, rounding, denormals).
     - x86 flags (EFLAGS) emulation, including PF/AF where used.
   - Reuses from earlier milestones: Win32 shims, fake TEB/TLS, icall bridge, Metal shaders,
     plugin stubs.
   - Verify by running the same inputs through the Rosetta build and the recomp and comparing
     state (positions, RNG, save data).
   - **Design: ahead-of-time recomp + our own runtime fallback translator** (a "mini Rosetta"
     scoped to these two binaries, not a general x86 emulator):
     - AOT: translate every known function (`.pdata` entries, UnityPlayer symbols) to arm64.
     - Runtime fallback: any branch into code the AOT pass didn't cover (indirect calls, missed
       jump tables) goes through an x86-address → arm64 map; misses get translated on the spot
       (`MAP_JIT` + `pthread_jit_write_protect_np`) and cached, then logged so the next AOT pass
       includes them. This removes the "every function pointer must be known" problem.
     - We can't match Rosetta in general: it uses Apple-only hardware (TSO memory-ordering mode,
       extra flag bits for x86 EFLAGS) that third-party apps can't enable.
     - Reference: FEX-Emu (MIT license) has a production x86-64 → arm64 JIT. It's Linux-only,
       but its translation core and IR are worth studying or borrowing from. Box64 is another.

## Milestone 1 results (2026-11-27)

Tools are in `tools/` (git-ignored downloads in `tools/dl/`):

| Tool | Status |
|---|---|
| Unity 2018.4.24f1 Mac editor + Mac IL2CPP module | Downloaded from Unity's archive, md5 matches Unity's published values. Not installed: the IL2CPP module was unpacked with `pkgutil --expand-full` (editor pkg kept for later) |
| Il2CppDumper v6.7.46 | Works (`DOTNET_ROLL_FORWARD=Major`, .NET 10). Output in `analysis/il2cppdumper/` |
| Cpp2IL 2022.0.7 | Its "OSX" release asset is actually a Linux ELF binary. Not used: Il2CppDumper covers the need |
| HLSLcc (Unity, commit 3ea1fcd) | Built as `tools/HLSLcc/build/libhlslcc.dylib` (needs `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` with current CMake) |
| `tools/dxbc2metal` | Our small driver: one DXBC file in, one `.metal` file out, via HLSLcc |
| `tools/extract_dxbc.py` | Pulls DXBC shaders out of a Unity 2018.4 data file (finds and LZ4-decodes `Shader.compressedBlob`) |

Findings:
- **Il2CppDumper**: IL2CPP 24.1, **20,269 types**, **2,184 `extern` methods** (engine icalls the
  bridge must thunk). `script.json` has every method address and signature and `il2cpp.h` has
  every struct, which is what generates the thunks.
- **Mac IL2CPP player**: `UnityPlayer.app/Contents/Frameworks/UnityPlayer.dylib` (x86-64, runs
  under Rosetta) loads **`GameAssembly.dylib` at runtime and looks up each `il2cpp_*` function by
  name**. That is exactly where our shim plugs in. It ships with a **full dSYM (167 MB of
  debug symbols)**, which makes the player much easier to debug.
- Engine changeset: the game uses **5ebab45375c4**, but the public 2018.4.24f1 build is
  **3071911a89e9**. Moon Studios had a patched engine build, so check icall names and struct
  layouts before trusting a 1:1 match.
- **Shaders** (`resources.assets` test): extracted 209 real DXBC shaders. Unity stores them
  **without the RDEF reflection chunk** (only ISGN, OSGN, SHDR). Unity keeps constant-buffer
  layouts and bindings in the Shader object's own serialized fields instead.
  - HLSLcc translated 2 of 209 (the ones without constant buffers); **Apple's Metal compiler
    accepted both**. The pipeline DXBC → HLSLcc → Metal → `metal -c` works end to end.
  - The other 207 crash in HLSLcc (`GetShaderVarFromOffset`) because there is no RDEF.
  - **Next for shaders**: parse Shader objects properly (type tree), rebuild an RDEF chunk from
    Unity's `m_ConstantBuffers` / `m_VectorParams` / `m_MatrixParams` /
    `m_TextureParams` / `m_BufferParams`, then translate. The same parameter data is needed
    anyway to write the Metal subprograms back.

Next steps (milestone 2):
1. A proper Unity 2018.4 SerializedFile reader (type tree aware) for Shader objects.
2. RDEF rebuilder, then rerun the 209 shaders and aim for 209 of 209.
3. In parallel: PE loader + Win32 shim prototype that calls `il2cpp_init` on `GameAssembly.dll`.

## Milestone 2 progress: running the game code on Mac

### Shaders (milestone 5, pulled forward)
- `tools/unityshader/`: parses Unity's per-subprogram parameter tables (format 201802150,
  documented in `subprogram.py`), rebuilds the stripped **RDEF** chunk (`rdef.py`), splices it
  into the DXBC, translates with HLSLcc, and checks each result with `xcrun metal -c`.
- Gotchas fixed: shader model 4 variable records are 6 dwords (SM5 adds 4); HLSLcc's Metal
  backend wrote `%%` into matrix-array indexing (patch in `tools/patches/`).
- Test set (3 blocks from `resources.assets`): **209 / 209** compile as Metal.
- Full game: `tools/unityshader/convert_all.sh` (low power by default: 1 file at a time,
  2 compiles, `nice 19`; resumes; keeps only failed shaders on disk).
  ⚠️ An unthrottled run (4 files x 11 compiles + a full disassembly) next to a running game
  once froze the Mac (WindowServer watchdog). Keep heavy jobs throttled and off while a game
  is running.

### PE loader (`loader/`)
- `pe.c` maps a PE32+ DLL, applies relocations, binds imports to shims (unknown imports get a
  stub that prints `DLL!name` and aborts), and looks up exports. Built `-arch x86_64`, runs
  under Rosetta.
- `GameAssembly.dll` maps at its preferred base **0x180000000** (no relocation needed),
  **204 imports**, **143,202 unwind entries** (`.pdata`), has a **TLS directory**
  (8 bytes of TLS data + callbacks). All `il2cpp_*` exports resolve.
- **gs-segment use** (Windows TEB access): a byte scan finds only **11 sites**:
  `gs:[0x58]` x6 (TLS array), `gs:[0x30]` x2 (TEB self), `gs:[0x60]` x2 (PEB),
  `gs:[0x10]` x1 (StackLimit, `__chkstk`). On macOS `gs` points at the pthread TSD array,
  so plan: patch each 9-byte `mov reg, gs:[disp32]` into `call thunk` + NOPs, where the thunk
  loads our per-thread fake TEB from a pthread key slot (`mov reg, gs:[key*8]`), then
  `mov reg, [reg+off]`, `ret`. No flags or other registers touched. A full disassembly
  check is queued (`analysis/gs-sites.txt`) to confirm no other gs forms exist.
- Fake TEB per thread: StackBase/StackLimit from the pthread stack, TLS array with this
  module's block at `[_tls_index]`, PEB pointer to a mostly-zero fake PEB.
- Exceptions: the CRT throws C++/SEH exceptions via `RaiseException` and unwinds with
  `RtlUnwindEx` / `RtlVirtualUnwind` / `RtlLookupFunctionEntry` over `.pdata`. Needed once
  managed code throws; not needed for the first `il2cpp_init` test.

### 🎉 First boot (2026-11-27): Wisps' IL2CPP runtime runs on macOS

`loader/build.sh && loader/glade-loader game-files/GameAssembly.dll --dllmain --init <il2cpp_data as Z:\ path>`

- **`DllMain returned 1`**: the MSVC C runtime inside GameAssembly initialized under Rosetta.
- **`il2cpp_init returned 1`**: the runtime loaded the 20.9 MB metadata through our file shims
  and started; **94 assemblies** load (mscorlib, UnityEngine.*Module, Moon Studios' `__*.dll`,
  `Assembly-CSharp`...). Full log: `analysis/first-boot.txt`. Under a second, end to end.
- Fake TEB: the gs patcher found exactly the 11 sites (full disassembly in
  `analysis/gs-sites.txt` confirms: the other 21 gs hits are data misread as code); unit test
  `loader/test_teb.c` passes.

Loader layout:
| File | What |
|---|---|
| `pe.c` | PE32+ mapping, relocations, imports (incl. by-ordinal as `#N`), exports, unimplemented-import stubs |
| `teb.c` | per-thread fake TEB/PEB in a pthread key slot, TLS block + callbacks, gs-load patcher |
| `shims.c` | the shim table; heap, TLS slots, critical sections, modules, code pages, system info |
| `sync.c` | handle table; events, mutexes, semaphores, waits, SRW locks, condition variables, sleep |
| `files.c` | files, attributes, find, temp/current dir, file mappings, VirtualAlloc/Query (`Z:\` = `/`) |
| `threads.c` | CreateThread (TEB + TLS callbacks per thread), suspend/resume, GetThreadContext via Mach |
| `misc.c` | locale (en-US), version (Win10 19045), env, console, COM, crypto, shell folders |
| `seh.c`, `seh_asm.S` | Windows x64 SEH: RaiseException dispatch, RtlVirtualUnwind/LookupFunctionEntry from `.pdata`, RtlUnwindEx (+ unwind-consolidate for MSVC catch blocks), Capture/RestoreContext |
| `net.c` | Winsock: WSAStartup + byte order work, everything else fails like "no network"; BSTR helpers |

Things learned:
- `LoadLibrary("kernel32" / "api-ms-win-*" / "ole32"...)` returns one fake handle;
  `GetProcAddress` on it searches the shim table. The CRT probes lots of optional APIs
  (FlsAlloc, threadpool, `*Ex` locale functions) and falls back fine when told NULL.
- `RaiseException(0x406D1388)` = MSVC "set thread name" (only debuggers catch it). The shim
  names the pthread and returns.
- Shims that need revisiting before real gameplay: `VirtualFree(MEM_RELEASE)` (doesn't unmap
  yet), `QueueUserAPC`, Winsock (all fail). (`RtlCaptureStackBackTrace` returned 0 frames at
  this point; it now walks the DLL's frames, see below.)

Next (milestone 3): the `GameAssembly.dylib` bridge so the Mac UnityPlayer can call these
`il2cpp_*` functions, and engine icalls registered by the player called from Windows code.

### 🎉 The game loop runs (2026-11-27): Mac UnityPlayer + converted data + Windows game code

`bridge/build.sh && tools/make_app.sh development && build/WotW.app/Contents/MacOS/UnityPlayer -batchmode -nographics -logFile build/player.log`

The engine initializes, loads `level0`, and keeps running the game's scripts (5+ minutes,
tens of thousands of managed exceptions thrown and caught correctly). What it took:

**Moon Studios ships a modified Unity engine.** Besides PlayerSettings/GraphicsSettings, these
builtin classes are serialized differently from stock 2018.4. All are converted by
`tools/convert_data.py` (fixers in `tools/animclip.py`, `avatarmask.py`, `moonclasses.py`,
`particlesystem.py`), validated against every object in the game:

| Class | Moon's change | Conversion |
|---|---|---|
| AnimationClip | DenseClip keeps quaternion curves as unorm16 (`v/65535*2-1`, frame-major) in `m_QuaternionArray` + counts `m_QuaternionCurveCount/m_GenericCurveCount`; dense curves ordered [quats][generic] | decode to one float `m_SampleArray`; grow `m_MuscleClipSize` (3,211 clips) |
| AvatarMask | elements carry `m_PathHash` (= crc32(path)), paths stripped | drop hash, restore paths from every Avatar's `m_TOS` (a few unknown, e.g. miner 38/254) |
| GameObject | `u32 m_MoonFlags` after `m_Layer` | drop (value logged) |
| Renderer (all) | `u8 m_Hidden` in the flag block, `f32 m_OffsetZ`, `u32 m_CullingCategoryMask` | drop; `m_Hidden` folded into `m_Enabled` |
| MeshRenderer | `AABB m_CustomBounds` at the end | drop |
| Camera | `BitField m_NoCullingMask` | drop |
| Rigidbody | `u8 m_SimulationDisabled` between IsKinematic and Interpolate | reshuffle bools |
| Animator | `PPtr m_PrecomputedData`, `bool m_FilterJointsOptimizationEnabled` | drop |
| ParticleSystem | a disabled TrailModule / CustomDataModule is written as just its `enabled` flag | write default bodies (93,056 systems) |

Tools that found these: `tools/fieldorder.py` (Mac vs Windows field names), `tools/windis.py`
(annotated disassembly of either player), and the in-process hook (`GLADE_HOOK=7bbd27` on the
nondevelopment player = `CachedReader` out-of-bounds; `5559d0` = allocator size overflow), then
`atos -arch x86_64 -o <dSYM> -l 0 <offsets>`.

**Dropped Moon data that matters later:** `Renderer.m_OffsetZ` is non-zero on ~439k renderers
(Moon's depth nudge for 2.5D layering) and `m_CullingCategoryMask` is used widely; the runtime
shims for Moon's API (next) need to bring these back, or layering/culling may look off.

**Exceptions:** IL2CPP managed exceptions are MSVC C++ throws. `loader/seh.c` implements x64
SEH on the DLL's `.pdata`, and steps through native Mac frames (Unity icalls that raise
managed exceptions) with libunwind, or by hand for our icall thunks (whose xmm6-15 saves
libunwind can't express). `GLADE_EXC_TRACE=1` logs every raise.

**Next: Moon's extra scripting API.** The game calls **215 engine icalls that only exist in
Moon's Unity** (list: `build/missing_icalls.txt`, regenerate by diffing GameAssembly's icall
strings against `build/icalls.txt`). Each currently throws MissingMethodException; several
are on hot paths (`Component::get_gameObjectNative/transformNative`), which is why scripts hit
NullReferenceExceptions every frame. Groups: GameObject/Behaviour/Renderer moon flags and
hidden states, batched Transform/Rigidbody/Collider calls, Animator optimization toggles,
`AnimationVerletPlayable` + `SnakeAnimator` (custom verlet physics: real work), loading time
slicing, memory/GC stats, HDROutputSettings, CommandBuffer extras, GraphicsDeviceSettings.
Also: 3 MonoBehaviours (MoonTimeline, TransparencyAnimator, PlayLoopAnimationWisps) have a
different serialized layout (probably a Moon-modified struct type in their fields), and GPU
particles need Metal compute kernels (`Kernel 'Step1EmitNewParticles' not found` in -nographics).

### Moon's engine API and serialization rules (2026-11-27, continued)

- **Moon's 214 extra icalls** are implemented in `bridge/moon_icalls.c` and registered before
  the player's own (aliases to stock icalls, batched Transform/Rigidbody/Collider/Joint calls,
  moon flags/ready/hidden state in a side table, `moonHidden` applied through a wrapped
  `Renderer.enabled`, global toggles, GC/memory stats). Stubs for now: AnimationVerletPlayable
  and SnakeAnimator (Moon's native verlet physics), HDROutputSettings (values kept for EDR).
  Result: the NullReferenceException flood is gone.
- **Float icalls**: `bridge/typed_icalls.c` (generated by `gen_typed_icalls.py` from dump.cs +
  build/icalls.txt) gives the 367 engine icalls with float/double parameters exact thunks; the
  generic thunks only move integer registers.
- **USER32/XInput**: GetActiveWindow/GetForegroundWindow, Get/SetWindowLong(Ptr), GetWindowRect,
  SetWindowPos, ShowWindow, ShowCursor; XInputGetState/SetState/GetCapabilities report "no
  controller" (TODO: GameController.framework).
- **Generic types in script data.** Moon's engine serializes fields whose type is a generic
  class/struct instance, which stock Unity only does from 2020.1, **but only when the generic
  type definition has Moon's `[UnityEngine.SerializableGeneric]` attribute** (MoonReference<T>,
  NamedValues<T>, and one more; 3 in the whole game). Plain `[Serializable]` generics such as
  `CharacterStateWrapper<T>` are not written at all. `bridge/bridge.c` patches the Mac player in
  memory (pattern-matched, works for both player variants): the field check `cmpl $1 -> $4` in
  EmitSerializationCommandsForField so GENERICINST (0x15) gets through, and the stock "only
  ExposedReference<T>" name match is replaced by a call to `moon_generic_ok()`
  (CanTransferTypeAsNestedObject && has [SerializableGeneric]). `GLADE_NO_GENERIC_FIELDS` /
  `GLADE_NO_GENERIC_ELEMS` turn either off; `GLADE_TRACE_GENERICS=1` logs each decision.
- **Fixed (2026-11-28): SeinCharacter over-read.** The old patch let every [Serializable] generic
  through, so the Mac player expected SeinAbilities' 57 + SeinSpells' 10
  `CharacterStateWrapper<T>` fields (16 bytes each: bool + align + PPtr) that Moon never wrote,
  and ran off the end of the 716-byte object at wrapper #43. With the attribute rule: no
  over-read, no "different serialization layout" messages, no corrupted resources.assets, and
  level0 loads ("Scene Settings: production", game scripts call into Wwise).
- **Shader keywords by ID (fixed):** Moon's engine has `Shader.KeywordToID(string)` plus int
  overloads of Material/Shader `Enable/DisableKeyword`, `Material.IsKeywordEnabled` and
  `CommandBuffer.Enable/DisableShaderKeyword`. IL2CPP looked up `...(System.Int32)`, fell back to
  the bare name the Mac player registered for the string version, and the keyword ID arrived as
  a string pointer (crash in UberPostProcess.Rebind). `moon_icalls.c` now keeps a keyword table
  (KeywordToID pins each string with a GC handle) and registers the int overloads under their
  full signatures, which IL2CPP tries first.
- **FrameTimingManager:** `CaptureFrameTimings` / `GetLatestTimings` are no-ops returning 0 frames
  (no Metal backend in 2018.4; with -nographics the stock calls hit a null device). Moon's
  NanoProfiler calls both every frame.
- **Managed stack traces:** `RtlCaptureStackBackTrace` (loader/seh.c) now walks the DLL's frames
  with the .pdata unwinder, so exceptions in the log carry real `at Class.Method ()` lines.
- **State (2026-11-28):** headless run (`-batchmode -nographics -logFile -`) loads level0 and runs
  the game loop for 5+ minutes with no crash. Remaining exceptions, both expected headless:
  Wwise (`WwiseEventSystem.GetFreeSoundHandle`, `RegisterPositionSync`...: AkSoundEngine is a
  stand-in that returns 0, milestone 6) and `NanoProfiler.EndFrame` (reads
  `MoonRenderPipelineManager.currentPipeline`, which -nographics never creates). Next: a run
  with graphics (Metal shaders in `build/metal-data`), then audio.
- **Logging gotcha:** with `-logFile <path>`, the player swallows our stderr after startup (and
  the file may keep a previous run's contents). Run with `-logFile -` so Unity's log and the
  bridge's output land in one stream.
- Diagnostics added: `GLADE_HOOK_DUMP=1` prints the hooked code's callee-saved registers (via an
  asm entry stub) and 12 qwords behind each; hook `7bbe31` (nondevelopment) = read outside the
  current object: r15 = CachedReader, whose +0x30/+0x38 are the object's file range.
  `GLADE_HOOK_QUEUE=1` (nondevelopment only) also prints the serialization command queue of the
  script object being read (field name, type, transfer function) and marks the commands running
  when the hook hit. That is how the SeinCharacter bug was found.
- 4 objects use Moon-only native classes the Mac player can't create (class IDs 705716577,
  937362698, 1403656975, 1787845865): likely SnakeAnimator / verlet / Moon renderer types.
