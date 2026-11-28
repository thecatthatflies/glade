# Plan and findings

Where the port stands, where it is going, and a dated log of what landed. The long-form
reverse-engineering notes (every finding, every debugging switch) are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Game build (2026-11-27)

Microsoft Store / Xbox app PC version, package `Microsoft.Patagonia` 1.0.8978.0: a plain,
unencrypted folder of about 11 GB.

| | |
|---|---|
| engine | Unity 2018.4.24f1, modified by Moon Studios (their changeset 5ebab45375c4; the public build is 3071911a89e9) |
| scripting backend | IL2CPP: `GameAssembly.dll` (77.6 MB, x86-64 PE) + `global-metadata.dat` (20.9 MB, metadata v24) |
| functions | 143,202 `.pdata` unwind entries in `GameAssembly.dll` |
| types | 20,269 (94 assemblies) |
| engine calls | 2,184 `extern` methods; 215 of them exist only in Moon's Unity |
| Windows imports | 173 functions (KERNEL32 150, WS2_32 9, ole32 6, ADVAPI32 4, SHELL32 2, IPHLPAPI 1, USER32 1); no Direct3D, no audio |
| TEB access | 11 `gs:` instructions |
| data | 1,212 files, SerializedFile v17, target StandaloneWindows64 |
| shaders | Direct3D 11 bytecode only, reflection chunk stripped |
| audio | Wwise (`AkSoundEngine.dll` + 10 effect plug-ins), 1.6 GB of banks |
| other plug-ins | Xbox GDK, XInput, embedded Chromium (CEF), Windows spatial audio |

## Probe results

### Probe 1: the Windows code on macOS (2026-11-27)
| | |
|---|---|
| `DllMain` (MSVC C runtime) | returns 1 under Rosetta 2 |
| `il2cpp_init` | returns 1; all 94 assemblies load in under a second |
| `gs:` patches | 11 / 11 (a full disassembly confirms there are no other forms) |

### Probe 2: shaders (2026-11-27)
| | |
|---|---|
| test set (`resources.assets`) | 209 / 209 compile as Metal after rebuilding the stripped reflection chunk |
| whole game | 4,619 shaders, about 47,300 Direct3D 11 programs translated to Metal and added to the data; 2 failures |

### Probe 3: the Mac player on the converted data (2026-11-28)
| | |
|---|---|
| builtin classes Moon serializes differently | 9 (AnimationClip, AvatarMask, GameObject, Renderer, MeshRenderer, Camera, Rigidbody, Animator, ParticleSystem); every object in the game converts |
| generic types Moon serializes | only those marked `[UnityEngine.SerializableGeneric]` (3 in the game) |
| headless run | first scene loads with no serialization errors; game loop runs 5+ minutes without a crash |
| remaining exceptions | Wwise (stand-in plug-in) and Moon's render pipeline (never created without graphics) |

The game's own code already runs. The work left is the platform around it (graphics, audio,
input), packaging, and then replacing the compatibility layer with recompiled native code.

## Roadmap

1. **Graphics.** Run with Metal: the converted shaders in the Mac player, Moon's render
   pipeline, the 4 Moon-only native classes (likely SnakeAnimator and the verlet animators),
   `Renderer.m_OffsetZ` and culling masks brought back. Then HDR output (EDR) on capable displays.
2. **Audio.** Wwise: either the Windows `AkSoundEngine.dll` through the same PE loader with a
   CoreAudio sink, or the matching Wwise SDK version's macOS runtime.
3. **Input and saves.** XInput backed by macOS GameController (Xbox, PlayStation, Switch Pro,
   Joy-Con), keyboard and mouse. Saves in `~/Library/Application Support/Ori and the Will of
   the Wisps`, logs in `~/Library/Logs/Ori and the Will of the Wisps`. Xbox GDK and CEF stubbed.
4. **Installer and releases.** `tools/installer/`: a setup script that checks the player's copy
   with `tools/check_game.py` (readable files, SHA-256 of `GameAssembly.dll` and
   `global-metadata.dat` for 1.0.8978.0), gets Unity 2018.4.24f1's Mac player (the player's own
   download, or fetched straight from Unity's servers on their Mac, never rehosted by this
   project), converts the data and shaders and builds the app into `~/Applications`; a SwiftUI
   installer app and an `Install ... .command` around it. `tools/release/` makes the versioned
   DMG that GitHub releases ship. The DMG holds no game files and no Unity binaries.
5. **Static recompilation to arm64.** `tools/recomp/` translates `GameAssembly.dll`'s 143,202
   functions from x86-64 to C ahead of time (MS x64 ABI and SEH unwinding kept explicit), with a
   runtime fallback that translates and caches any code the AOT pass missed (indirect calls,
   jump tables). `runtime/` becomes the native platform layer the recompiled code links against,
   replacing the PE loader. Unity 2018.4's Mac player is x86-64 only, so `UnityPlayer.dylib`
   needs the same treatment (it ships with full debug symbols, which helps). Both are recompiled
   on the player's Mac from their own copies at install time. Verified by running the same inputs
   through the Rosetta build and the recompiled one and comparing state.
6. **Ports and extras.** Frame rate and resolution options, ultrawide, mod support, as separate
   tool scripts.

## Progress log

### 2026-11-27: the IL2CPP runtime boots on macOS
PE loader (`loader/`): maps `GameAssembly.dll` at its preferred base, binds its imports to Win32
shims (heap, sync, threads, files, mappings, virtual memory, locale, COM, crypto, Winsock stubs),
patches the 11 `gs:` reads to a per-thread fake TEB. `DllMain` and `il2cpp_init` succeed and all
94 assemblies load. Shader tools (`tools/unityshader/`): parse Unity's D3D11 subprograms, rebuild
the stripped reflection chunk, translate with HLSLcc (with a fix for its Metal matrix-array
indexing), verify with the Metal compiler: 209 / 209 on the test set.

### 2026-11-27: the game loop runs in the Mac Unity player
`bridge/` builds `GameAssembly.dylib`: the `il2cpp_*` API forwarded to the DLL, engine calls
thunked between the Windows and Mac conventions. Windows x64 exception handling over `.pdata`
(raise, dispatch, unwind, MSVC catch blocks), stepping through Mac frames with libunwind. Data
converter for the 9 builtin classes Moon changed, Metal programs injected next to the D3D11 ones,
`tools/make_app.sh` assembles the app. Result: the engine starts, loads `level0` and keeps running
the game's scripts headless (tens of thousands of managed exceptions thrown and caught correctly).

### 2026-11-27: Moon's engine API
The 214 engine calls that only exist in Moon's Unity, implemented in `bridge/moon_icalls.c`
(aliases to stock calls, batched Transform/Rigidbody/Collider calls, Moon object flags in a side
table). Exact thunks for the 367 engine calls with float parameters. The NullReferenceException
flood from missing calls is gone.

### 2026-11-28: SeinCharacter loads (Moon's rule for generic types)
The Mac player read past the end of the player character's 716-byte object. Dumping the
player's serialization command queue showed why: it expected 67 `CharacterStateWrapper<T>`
fields that Moon's engine never wrote. Moon serializes a generic type only if its definition
carries `[UnityEngine.SerializableGeneric]`; the bridge now patches the player's serializer to
check exactly that. Result: no serialization layout errors anywhere, the first scene loads.

### 2026-11-28: no crash for 5+ minutes headless
Moon looks shader keywords up by int (`Shader.KeywordToID` and int overloads of the keyword
calls); the bridge keeps a keyword table and maps them to the stock string calls.
`FrameTimingManager` reports no timings (no Metal backend in 2018.4). `RtlCaptureStackBackTrace`
walks the DLL's frames, so every managed exception has a stack trace. The remaining exceptions are
Wwise and the render pipeline, both expected without graphics and audio.

### 2026-11-28: bring your own game, checked
`tools/check_game.py` runs before any conversion or build: the game code must be readable as
plain files (nothing is decrypted or worked around) and match 1.0.8978.0 by SHA-256, with a clear
error otherwise. README: a Legal section.

### 2026-11-28: repository ready to publish
README, GPL-3.0, this plan. No game content in the tree or its history; `.gitignore` blocks
game data, binaries, audio banks and dumps.

### 2026-11-28: a Metal device and a window
Windows data lists only D3D11 in `BuildSettings.m_GraphicsAPIs`, so the Mac player fell back to
its null graphics device. The converter now lists Metal: the player opens a Metal device on the
GPU, shows a window and runs the game loop. The window stays black: compute
shaders (`Kernel 'CullLights' not found`, about 35,000 times a minute) still have only D3D11
kernels, and Unity's built-in shaders in `Resources/unity_builtin_extra` (`Sprites/Default`...)
have no Metal programs yet. Next: Metal kernels for compute shaders, then the built-in shaders.
(Screenshots: Stage Manager parks the window in its side strip, so capture it in front.)

### 2026-11-28: compute shaders on Metal; Moon's culling is next
`tools/unityshader/addmetal_compute.py` gives the compute shaders Metal kernels (RDEF rebuilt from
Unity's tables and the SHEX declarations, HLSLcc, checked with the Metal compiler): 15 of the
game's 16 kernels, including the tiled light culling and the GPU mesh trails (ImageComparison, a
QA tool, needs an append counter HLSLcc's Metal backend doesn't declare). Unity's built-in shaders
in `Resources/unity_builtin_extra` get Metal programs too (286 / 286). R32_UInt render textures
are allowed on Metal. `GLADE_SCREENSHOT=<png>@<frame>` saves a frame from inside the game.

Moon's render pipeline now runs, and stops at culling: Moon changed `CullResults` (two fields,
`visibleRendererCategories` and `onRendererCategoriesReady`, before `visibleRenderers`) and
`ScriptableCullingParameters` (`m_NoCullingMask`, `rendererCulling`), so the stock player writes
its culling results over Moon's fields (IndexOutOfRange in `OnRenderImage`, then a crash in
`Array.Copy`). Next: shim `GetCullingParameters_Internal` and `Internal_Cull_Injected` between the
two layouts, and rebuild Moon's renderer culling categories from `Renderer.m_CullingCategoryMask`
(kept in a side table instead of dropped during conversion).

### 2026-11-28: culling through the stock player; the screen turns white
`GetCullingParameters_Internal` and `Internal_Cull_Injected` go through stock-layout copies of
Moon's culling structs. Moon's render pipeline now renders every frame without an error (the only
exceptions left are Wwise). Frames 1-1200 are black, then from about frame 1500 the image is solid
white. Suspects: the final post-process/tonemapping getting bad values, or constant-buffer layouts
of the converted Metal shaders. Moon's renderer culling categories are still empty.

### 2026-11-28: no Metal draw errors
With `MTL_DEBUG_LAYER=1`, the only draw error was a fragment shader sampling through a sampler
nobody bound: Unity strips inline sampler names from player data. The converters now name inline
samplers from their packed state (`sampler_point_clamp_s1`), which HLSLcc emits as `constexpr`
samplers. All 47,613 shader programs reconverted (2 failures), no draw errors left. The screen is
still black for about 1,400 frames and then solid white (every pixel 255) after the game logs
"[Loading Bootstrap] Disabled Bootstrap". Next: look inside a frame (Metal GPU capture or reading
back render targets) to see whether the white comes from a full-screen overlay or the final
post-process.

### 2026-11-28: where the white comes from
A trace of one frame (`GLADE_TRACE_FRAME`) shows Moon's pipeline in full: per depth slice an
EarlyZ pass and `DrawRenderers` into `[Moon] sliceAlphaMaskRT0..6` (ARGB32) with
`[Moon] sliceDepthRT`; `Uber/ComposeSliceFullPS` composes the slices into `[Moon] scene RT2`
(RGB111110Float); bloom; `Hidden/Uber Sein Post Processing`; UI; `Hidden/BlitCopyTriFinal` to the
screen. Skipping passes and showing render textures on screen: the slice textures are empty
(black), compose turns empty slices into solid red, and the uber post-process turns that into
white. So the scene draws find nothing to draw. Slice draws filter with layers `0xf7fffeff` and
renderingLayerMask `0x91` (renderers mostly carry `0x1`/`0x5`); opening both filters changes the
result (black instead of white) but still shows no scene. Next: check whether the stock culling
returns visible renderers at all (Moon's culling also keeps renderers in its own categories, and
its FilterRenderersSettings adds bounds/Z filtering per slice that the stock player ignores).

### 2026-11-28: the intro is stuck on audio, not graphics
At the white frames the loaded scenes are `[Runtime]`, `atlasPrewarm`, `introLogos`,
`wotwTitleScreen`, `prologueMaster` and `kuFlyAway`, and culling (normal flags, no occlusion)
finds 0 static and 5 dynamic renderers: the game is still in its logo intro, with no 3D world in
front of the camera, so empty slices are expected there. What keeps it from moving on is most
likely audio: the AkSoundEngine stand-in returns NULL from `new_AkInitializationSettings`, Wwise
never initializes, and the sound system throws every frame (`WwiseEventSystem.GetFreeSoundHandle`,
`GameplaySoundManager.FixedUpdate`). The game also probes Steam (`SteamAPI_Init` fails) and the
Xbox GDK (`IsGRDKCompatible` = 0).

Plan for audio (roadmap 2): load the game's own `AkSoundEngine.dll` (Wwise 2019.1, x86-64) through
the PE loader like `GameAssembly.dll`; its C# bindings (`CSharp_*`) are called from Windows code,
so no thunks are needed. It imports 92 KERNEL32 functions, a few USER32/ole32 ones (device
notifications, COM), SETUPAPI (device enumeration), and loads XAudio2 at runtime. Steps: make the
loader multi-module (TLS slot per module, `gs:` patching, SEH `.pdata` lookup across modules,
LoadLibrary of real plugin DLLs), let XAudio2 fail at first so Wwise runs silent, then emulate
XAudio2 on CoreAudio for sound.

### 2026-11-28: Wwise runs (silent)
The game's own `AkSoundEngine.dll` (Wwise 2019.1.7) now loads through the PE loader, which became
multi-module (per-module TLS, gs patching, SEH lookup, module handles). DllMain succeeds, Wwise
initialises without an output device (XAudio2 reported as absent), and all Wwise exceptions are
gone. The game runs at about 240 fps on an M3 Pro (Rosetta), but it stays in the logo intro:
from frame 1,600 to 12,000 the same scenes are loaded (`introLogos`, `wotwTitleScreen`,
`prologueMaster`, `kuFlyAway`), 5 renderers are visible, no exceptions, white screen. Candidates:
a Moon timeline that never advances (the intro is `IntroLogosSkip.MoonStudiosLogoTimeline`), or
the title screen waiting on Xbox saves / sign-in (`TitleScreenManager.WaitingForSaveGameScreen`,
`LiveSignInScreen`). Next: a watcher that prints managed state (static fields, the title screen's
current screen, timeline times) through the IL2CPP API.

### 2026-11-28: the intro plays
`GLADE_WATCH` prints managed state while the game runs. It showed the intro's action sequence
parked on a 0.5 s `WaitAction` whose remaining time never dropped, although Time.deltaTime was
fine: Moon's `UpdateManager` only updates behaviours whose `moonReady` is set, and our emulation
started every object as not ready. With objects ready by default the intro sequence runs, the
Moon Studios logo timeline plays (9.5 s in by frame 4,500 with graphics), and headless the title
screen manager comes up. The screen is still white: culling sees 0 static and 5 dynamic
renderers during the logo, although `introLogos` has 21 mesh renderers. Next: why the logo
renderers are not visible to the stock culling (enabled state, bounds, layers, which camera).

### 2026-11-28: the logo renderers are visible, but nothing reaches the slices
The renderers missing earlier were a timing artefact: the intro first plays the Xbox Game Studios
timeline (`msLogoTimeline`, 7 s) and then the Moon logo video timeline, and Moon's
`ActivateAnimatorSystem` switches each logo's parent on only while its timeline runs. During the
Xbox logo (frame 1,000 with graphics) its three mesh renderers are active, culled in
(`isVisible`), on layer 11 with Moon uber-shader materials in queue 2000. Those shaders carry
`LIGHTMODE = [Moon] Object` (pass name id 38, the one the slice draws ask for) and have Metal
programs, yet the screen is black and the slice render targets stay empty. During the Moon logo
the screen is white; that part is a video. Next: read back the slice render targets to see
whether `DrawRenderers` draws anything at all, then look at the video player. A later run hit a
Metal assertion (`vertex attribute index (18446744073709551615) must be < 31`) after the
title-screen scenes loaded; that is a vertex layout with an unmapped attribute.

### 2026-11-28: the draws happen; the uber shaders draw nothing
`GLADE_DUMP_RT` reads render textures back to PNG. All seven slice colour targets are empty during
the Xbox logo. With `GLADE_OVERRIDE_SHADER=Hidden/Internal-Colored` the same `DrawRenderers`
calls fill the slices (particles, full-screen quads), so culling, filtering, pass matching and
render-target setup work; what fails is Moon's uber shaders producing no pixels. Ruled out so
far: the SRP batcher (off), colour write masks (`_UberShaderColorMask` 15), material constants
(atlas rect 0,0,1,1, colour 2, alpha cutoff 0.05), texture format (RGBA32), vertex channel
mapping, discards (cutoff forced to -1 changes nothing) and the early-Z pre-pass (skipping it
changes nothing). The uber vertex shaders do Moon's slice selection in clip space with
`_LayeredRender` = (zFar - zNear, zNear, zFar, expand), which `setSlicingParams` sets per slice;
the logo (z = -6.0) falls inside slice 2 (-10.2..10.5). Next: find whether the logo's draw
reaches the GPU at all (a GPU capture or a per-draw counter), then which uber variant it uses.

### 2026-11-28: the intro and the title screen render
Four bugs stood between the culled-in logo and the screen, found with a Metal-level tracer
(`GLADE_MTL_TRACE`: draws, pipelines, render passes, bound buffers and textures, Metal sources):
- Constant buffers: Unity's reflection lists only used variables, at their offsets in a buffer
  with unused ones in between; the rebuilt RDEF gave HLSLcc just those, so Metal structs were
  packed tight and read the wrong bytes. Moon's uber shaders saw a zero atlas rect, colour and
  alpha cutoff and discarded everything. The RDEF now pads the gaps.
- `CommandBuffer.ClearRenderTarget_Injected` takes Moon's `ClearFlags`, not the stock pair of
  bools; forwarded unchanged, the depth-only clear before the overlay pass wiped the frame. A
  shim translates the flags.
- The Metal `sourceMap` kept vertex channels HLSLcc had dropped (TEXCOORD4 on uber shaders), so
  the engine built a vertex descriptor with attribute -1 and Metal asserted when the title screen
  loaded. It is now derived from the mapped channels.
- Smaller converter fixes Metal validation flagged: structured buffer element sizes, integer
  texture return types, and texture dimensions in Unity's numbering.
The Xbox Game Studios logo, the Moon Studios logo video and the title screen's Spirit Tree scene
now render with lighting, bloom and depth of field, at about 240 fps through the logos. Still
missing on the title screen: its logo text and menu, and a dark band along the bottom. Next:
the title screen UI, then input to get past it.

### 2026-11-28: the full title screen
The title screen's logo and "Press any key" prompt live on the GUI layer (8) near the world
origin, far from the game camera. Moon's cameras have a `noCullingMask` (the game camera's is
0x100) for layers its culling never frustum-culls; the overlay pass after post-processing then
draws them with the GUI camera's matrices. Stock culling dropped them. The culling shim now
culls those layers a second time inside a huge frustum and hands that result to DrawRenderers
calls limited to them. The title screen is complete except for a dark band along the bottom,
running at about 65 fps under Rosetta. Next: input, to get past "Press any key".

### 2026-11-28: keyboard input, menus and the prologue
Keyboard input works as it is: the game reads Unity's `Input`, which the Mac player provides.
`GLADE_PRESS_KEY` posts key presses into the player's own event queue at chosen frames, so
automated runs can drive the menus. Return goes from "Press any key" to the main menu, the save
slot screen (three empty slots, keyboard prompts), difficulty select and on into the prologue
cutscene, which plays with water reflections. A crash on entering the prologue came from the
no-cull pairing outliving its frame; fixed. Open: the dark band (now a slab across the water),
probably one of Moon's culling categories (water, darkening) that are not emulated yet;
frame rate drops to 35-65 fps in the prologue under Rosetta; saves not tried yet.

### 2026-11-28: the dark band is water without its reflection
Bisecting layers with `GLADE_SKIP_LAYERS` found the band: `Top plane` on layer 4, the river's
surface (`SeinWater/Top`), which samples `_ReflectionTex`. That texture stays empty because
Moon's `UberWaterReflectionView` only renders reflections for water groups it finds visible in
`OnPostCull`, from Moon's per-category culling output, which the culling shim does not produce.
That output is `CullResults.visibleRendererCategories`: one `RendererCullingCategoryResults`
per requested category (`rendererCulling.categories`: masks, needsLists, perSlices,
sliceCounts), each with per-slice arrays of renderer instance ids, delivered through
`onRendererCategoriesReady`. Emulating it needs each renderer's `m_CullingCategoryMask`, which
the data converter currently drops. Next: keep the masks (side data keyed by renderer), fill
the category results from the stock cull's visible renderers, and call the callback. This also
covers god rays, mesh trails, emissives, lights and masking, which use the same categories.

### 2026-11-28: culling categories, and Ori on screen
Moon's culling categories are emulated. The data converter keeps each renderer's
`m_CullingCategoryMask` and `m_OffsetZ` in its unused dynamic lightmap scale/offset (marked by
w = 1234.5); the bridge reads them into the side table. After the stock cull, renderers with a
category mask that are enabled, on a culled layer and inside the frustum are sorted into the
requested categories (14 on the title screen, half of them split into 6 depth slices) and
handed to `onRendererCategoriesReady`. The river reflects, lights and god rays render, and the
dark band is gone. The prologue plays with Ori on screen. Frame rate: ~240 fps through the logos,
~40 on the title screen, ~25 in the prologue under Rosetta; the category pass runs
`FindObjectsOfType` every frame and is a first suspect, the static arm64 recompilation (roadmap
step 5) the big lever. Next: frame time profile, then saves.

### 2026-11-28: frame rate, 25 -> 75 fps in the prologue
Two fixes, both found by measuring. The culling category pass scanned every renderer each cull
(18 ms); it now rescans every 60 frames and tracks the 55 candidates by instance id (0.9 ms).
`GLADE_SAMPLE_AT` runs macOS `sample` on the player: the main thread spent its time waiting in
`GfxDeviceClient::BeginFrame` on the render thread, which was busy encoding Metal draws. Moon's
depth slices filter renderers by depth band, which stock ignores, so every slice drew every
renderer. Each slice's DrawRenderers now gets a cull of only its band (frustum plus two z
planes). Title screen ~66 -> ~96 fps, prologue ~25 -> ~75 fps, under Rosetta on an M3 Pro, with
the same image. Next: saves, then audio output.

### 2026-11-28: saves path, Wwise banks, input in gameplay, audio output started
- Settings, key bindings and (later) saves go to `~/Library/Application Support/Glade/AppData/
  Local/Ori and the Will of The Wisps/` (LOCALAPPDATA was missing, so they landed next to the app).
- Wwise now finds its SoundBanks (its Unity code trimmed the root off "/Users/...") and loads
  its effect plug-ins.
- Keyboard input reaches gameplay (`Core.Input` axes follow held keys). The prologue's opening
  stays on Ori sitting on the log: the narration timelines wait for Wwise voice lines to end,
  and Wwise renders nothing without an output device.
- A WASAPI device on CoreAudio is in place (`loader/wasapi.c`). Wwise enumerates it, asks for
  the default endpoint, its id and its friendly name, and then stops without activating the
  audio client. Next: find in Wwise's WASAPI sink what it checks after the name, so it opens
  the client; then sound plays and the prologue should advance (and saves can be tested).

### 2026-11-28: the prologue is playable; saves work
Correction to the previous entry: the prologue was never stuck on audio. Its first gameplay
section waits on a `WaitForTriggerEntity`, i.e. for the player to walk there, and the automated
runs had only pushed Ori right, into the end of the log. Held left, Ori runs off the log into the
forest with the camera following. Saving works end to end: `GLADE_INVOKE` called
`SaveGameController.PerformSave`, which wrote `saveFile0.uberstate` (12.5 KB) under Application
Support; the save slot screen lists it ("Inkwater Marsh - 0%, 00:01:17, Normal") and loads it.
Audio is still silent: Wwise enumerates the WASAPI device but never creates its output (no sink
creation runs at all; its Init returns success and the game asks for the default shareset).
Next: find why Wwise's output manager never instantiates the system sink, then real sound.

### 2026-11-28: sound
Wwise plays through CoreAudio. The cause of the silence: the game's main output used `Init.bnk`'s
default audio device, which is built on Windows Sonic (`MSSpatial.dll`, no macOS version), so
Wwise silently created no output (its release build has no error messages). The output now uses
the bank's system-sink device (0xE611314A), which Wwise drives through WASAPI; `loader/wasapi.c`
implements the endpoint on a CoreAudio output unit (48 kHz float stereo, event-driven, 10 ms
periods). Rendered peaks sit around 0.03-0.1 on the title screen and in the prologue; with sound
running the prologue goes on to the HUD and the first creature. `GLADE_MUTE` keeps automated runs
quiet.

Roadmap status: 1 graphics, 2 audio, 3 input (keyboard) and saves work in the intro, title
screen, menus and prologue. Open: controllers (XInput) untested, step 4 installer/DMG, step 5
static arm64 recompilation, step 6 extras.

### 2026-11-28: installer and release DMG (roadmap step 4)
`tools/installer/install.sh` builds the app from the player's own copy, no developer setup: it
checks the tools and the copy, downloads Unity 2018.4.24f1's Mac player from Unity with SHA-256
checks (the IL2CPP module plus 8 MB of IL2CPP headers unpacked from the editor), builds HLSLcc
and the shader translator without CMake, translates the shaders, builds the bridge and the app,
and installs it into `~/Applications`. The float-icall thunks no longer need a decompiler dump:
the bridge reads the engine calls' signatures from the game's own metadata in a first headless
run (`GLADE_ICALL_SIGS`), which also found 12 thunks the dump had missed. `tools/release/make_dmg.sh`
packs HEAD's tracked sources (256 KB, no game or Unity files) with a double-clickable installer.
Tested end to end from the mounted DMG: about 5 minutes to a working app (graphics, sound,
menus, prologue). Not done: a SwiftUI installer front end, code signing/notarization of the DMG.

### 2026-11-28: controllers (rest of roadmap step 3)
XInput is backed by GameController.framework (`loader/xinput.m`): up to four extended-gamepad
controllers, buttons by position, triggers, sticks, background monitoring. Verified with a fake
pad (`GLADE_FAKE_PAD`): the game's analog input follows it and Ori moves. Untested on real
hardware; rumble is dropped for now.

### 2026-11-28: frame rate and resolution (roadmap step 6)
The game's own settings cover these on macOS: `GameSettings` holds a target frame rate (201 by
default), vsync, dynamic resolution with a target of 62 fps, a PC quality/performance mode and a
display scale, and the Mac player honours them. A plain launch (no arguments) goes fullscreen at
the display's native resolution, no Unity resolution dialog; the title screen runs at about
180 fps there with dynamic resolution on. Still open in step 6: checking every option in the
game's menus on macOS, ultrawide, and mod support.

### 2026-11-28: ultrawide, mods, App Nap, real frame rates (roadmap step 6)
- Ultrawide: a 2560x1080 window renders the title screen edge to edge at 21:9, no letterboxing.
- Mods: the bridge loads native dylibs from `~/Library/Application Support/Glade/Mods`
  (`tools/mods/`: API header, build script, an example that caps the frame rate or turns vsync
  on). Tested: a 45 and a 60 fps cap hold, vsync locks to the display's 120 Hz.
- The frame-rate readout was wrong: Moon's profiler hook, the bridge's per-frame tick, runs
  twice a frame once the title screen is up. It now counts `Time.frameCount`. Measured again
  (uncapped, M3 Pro, Rosetta, 1280x720 window): the title screen and the prologue run at a
  steady ~119 fps, the display's 120 Hz. The earlier figures in this log were hook counts.
- App Nap: with a frame cap, after ~30 s without focus macOS coalesced the player's frame timer
  and a 60 fps cap fell to ~17 fps. The bridge now holds a latency-critical activity.
Step 6 left: going through every option in the game's own menus on macOS.

### 2026-11-28: the game's display settings on macOS (roadmap step 6)
Driven at runtime through the game's own `GameSettings` setters (GLADE_INVOKE) and read back from
the engine with a probe mod:
- Frame rate (`TargetFramerate`): applies live, 30 and 60 fps held.
- Vsync: reaches `QualitySettings.vSyncCount` (1, then 0). A window is already held to the
  display's refresh by the compositor, so it only changes anything in fullscreen.
- Resolution: applies live (the window resized from 1280x720 to 1600x900).
- Fullscreen / windowed: not verified. The mac player uses a native fullscreen Space, and macOS
  only runs that transition for the active app; the tests ran with the Mac locked, so Unity set
  its fullscreen flag but the window never moved, and it ignored the switch back. Needs a check
  with the game in front, by hand.
- Exclusive fullscreen does not exist on macOS; Unity maps it to fullscreen window.

### 2026-11-28: static recompilation, the plan (roadmap step 5)
`tools/recomp/survey.py` on GameAssembly.dll: 13.6M instructions in 143,202 functions with
unwind info plus 3,529 leaf functions; 190k indirect calls, 12k indirect jumps; 404 distinct
mnemonics, but the 60 most widely used cover 93% of functions whole and the top 100 cover 98.5%.

How it gets to a native arm64 game, each stage verified before the next:
1. **Lifter, inside today's process.** x86-64 to C, a function at a time. The CPU state is a
   per-thread struct; the C keeps registers in locals between calls so the compiler allocates
   them. Memory stays where it is (the image at its preferred base, the real stack), and direct
   calls push the return address so the stack looks the same as the original's (SEH unwinding,
   stack arguments). Flags come from the instruction that set them when it is in the same block
   (`cmp` + `jb` becomes `<`), materialised otherwise. Indirect calls and jumps go through a
   lookup from address to lifted function. The lifted C is first compiled for x86-64 and patched
   over the original functions in the running game, so every function is checked against the
   real one: differential tests on random inputs, then the game itself.
2. **All of GameAssembly.** Functions the lifter can't take (rare instructions) stay on the
   original code at first; the goal is none. Exceptions: IL2CPP throws through `RaiseException`
   and unwinds with `.pdata`; the lifted code gets resume points for catch blocks.
3. **UnityPlayer.dylib.** Same lifter with a Mach-O front end and the SysV calling convention.
   It has symbols, which gives exact function bounds and names.
4. **arm64.** The lifted code, the bridge and the loader's shims build for arm64. Calls out to
   macOS frameworks go through thunks generated from their signatures (Objective-C methods from
   the runtime's type encodings); callbacks and Unity's own Objective-C classes get trampolines
   back into lifted code. Rosetta is no longer involved.
Everything is generated on the player's Mac from their own files at install time, into build/.

### 2026-11-28: the lifter's first run (roadmap step 5, stage 1)
`tools/recomp/lift.py` lifts x86-64 functions to C; `tools/recomp/difftest.py` checks lifted
functions against the original code on random inputs (registers, scratch memory, the caller's
stack and the DLL's globals must match). On a random sample of 300 functions: 199 lift (66%),
every one that could run matched (15), none differed. Not lifted yet: SSE (most of the rest),
switch tables, lock/rep prefixes. Most functions can't run in the bare harness because IL2CPP's
globals are null there. Next: run the differential test in a forked copy of the running game,
where the runtime is set up, and add SSE.

### 2026-11-28: the lifter in the running game (roadmap step 5, stage 1)
The differential test now also runs inside the game (`difftest.py --in-game <frame>`): it forks
the running game and tests in the copy, each side of each trial in its own fork of the same
state, comparing what the Windows x64 convention promises (rax, xmm0, callee-saved registers,
memory). The lifter gained SSE (moves, scalar and packed math, compares, shuffles, conversions),
atomics (lock prefixes, cmpxchg, xadd), div/mul, bit tests, switch tables and tail calls
through registers. On a 1,500-function sample 95.5% lift; in the game 377 ran and matched. The
three that didn't were malloc picking a different per-core magazine in each forked copy, not
the lifter: with one magazine they pass.

Next for stage 1: patch lifted functions over the originals in the running game. That needs an
entry stub from original code into lifted code, a separate stack for the lifted C (the x86
stack it emulates is the real one), and per-thread, reentrant state for calls back out.

Open issue (seen once in about a dozen runs on 2026-11-28): a startup hang. The main thread
waited in `WaitForSingleObject` for Wwise (AkSoundEngine.dll), one Wwise thread waited on a
critical section, and another sat in a signal handler (`_sigtramp` into address 0), so a fault
on a Wwise thread during init deadlocked the rest. Six startups right after were fine. Next time
it happens: sample it and get the faulting thread's state.

### 2026-11-28: Glade, and fixes from playing it
The project is now called Glade (environment switches `GLADE_*`, settings in
`~/Library/Application Support/Glade`, moved there automatically from the old folder).
From the first real play session:
- The options menu offered three resolutions. The Mac player lists only the desktop's current
  mode, and a MacBook display (about 1.54:1) matches none of the ratios the menu allows; the
  bridge now adds the standard 16:9, 16:10, 5:4 and 4:3 sizes that fit.
- Quitting hung (any window mode): IL2CPP's shutdown waited forever on a wait handle nothing
  set, after every other thread had ended; most likely the game waiting for an online request at
  quit. A 3-second watchdog in `il2cpp_shutdown` ends the process. Along the way: APCs
  (`QueueUserAPC`, alertable waits) were a no-op and now work, and `GLADE_TRACE_WAITS` shows what
  a hang waits for.
- Leaderboards and other online features don't work: still to look into.
