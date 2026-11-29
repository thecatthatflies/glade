# plan and findings

where the port stands, where it is going, and a dated log of what landed. the long-form
reverse-engineering notes (every finding, every debugging switch) are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## game build (2026-11-27)

microsoft store / xbox app pc version, package `Microsoft.Patagonia` 1.0.8978.0: a plain,
unencrypted folder of about 11 gb.

| | |
|---|---|
| engine | unity 2018.4.24f1, modified by moon studios (their changeset 5ebab45375c4; the public build is 3071911a89e9) |
| scripting backend | il2cpp: `GameAssembly.dll` (77.6 mb, x86-64 pe) + `global-metadata.dat` (20.9 mb, metadata v24) |
| functions | 143,202 `.pdata` unwind entries in `GameAssembly.dll` |
| types | 20,269 (94 assemblies) |
| engine calls | 2,184 `extern` methods; 215 of them exist only in moon's unity |
| windows imports | 173 functions (kernel32 150, WS2_32 9, ole32 6, advapi32 4, shell32 2, iphlpapi 1, user32 1); no direct3d, no audio |
| teb access | 11 `gs:` instructions |
| data | 1,212 files, SerializedFile v17, target StandaloneWindows64 |
| shaders | direct3d 11 bytecode only, reflection chunk stripped |
| audio | wwise (`AkSoundEngine.dll` + 10 effect plug-ins), 1.6 gb of banks |
| other plug-ins | xbox gdk, XInput, embedded chromium (cef), windows spatial audio |

## probe results

### probe 1: the windows code on macos (2026-11-27)
| | |
|---|---|
| `DllMain` (msvc c runtime) | returns 1 under rosetta 2 |
| `il2cpp_init` | returns 1; all 94 assemblies load in under a second |
| `gs:` patches | 11 / 11 (a full disassembly confirms there are no other forms) |

### probe 2: shaders (2026-11-27)
| | |
|---|---|
| test set (`resources.assets`) | 209 / 209 compile as metal after rebuilding the stripped reflection chunk |
| whole game | 4,619 shaders, about 47,300 direct3d 11 programs translated to metal and added to the data; 2 failures |

### probe 3: the mac player on the converted data (2026-11-28)
| | |
|---|---|
| builtin classes moon serializes differently | 9 (AnimationClip, AvatarMask, GameObject, renderer, MeshRenderer, camera, rigidbody, animator, ParticleSystem); every object in the game converts |
| generic types moon serializes | only those marked `[UnityEngine.SerializableGeneric]` (3 in the game) |
| headless run | first scene loads with no serialization errors; game loop runs 5+ minutes without a crash |
| remaining exceptions | wwise (stand-in plug-in) and moon's render pipeline (never created without graphics) |

the game's own code already runs. the work left is the platform around it (graphics, audio,
input), packaging, and then replacing the compatibility layer with recompiled native code.

## roadmap

1. **graphics.** run with metal: the converted shaders in the mac player, moon's render
   pipeline, the 4 moon-only native classes (likely SnakeAnimator and the verlet animators),
   `Renderer.m_OffsetZ` and culling masks brought back. then hdr output (edr) on capable displays.
2. **audio.** wwise: either the windows `AkSoundEngine.dll` through the same pe loader with a
   coreaudio sink, or the matching wwise sdk version's macos runtime.
3. **input and saves.** XInput backed by macos gamecontroller (xbox, playstation, switch pro,
   joy-con), keyboard and mouse. saves in
   `~/Library/Application Support/Glade`, logs in `~/Library/Logs/Glade`. xbox gdk and cef stubbed.
4. **installer and releases.** `tools/installer/`: a setup script that checks the player's copy
   with `tools/check_game.py` (readable files, sha-256 of `GameAssembly.dll` and
   `global-metadata.dat` for 1.0.8978.0), gets unity 2018.4.24f1's mac player (the player's own
   download, or fetched straight from unity's servers on their mac, never rehosted by this
   project), converts the data and shaders and builds the app into `~/Applications`; a swiftui
   installer app and an `Install ... .command` around it. `tools/release/` makes the versioned
   dmg that github releases ship. the dmg holds no game files and no unity binaries.
5. **static recompilation to arm64.** `tools/recomp/` translates `GameAssembly.dll`'s 143,202
   functions from x86-64 to c ahead of time (ms x64 abi and seh unwinding kept explicit), with a
   runtime fallback that translates and caches any code the aot pass missed (indirect calls,
   jump tables). `runtime/` becomes the native platform layer the recompiled code links against,
   replacing the pe loader. unity 2018.4's mac player is x86-64 only, so `UnityPlayer.dylib`
   needs the same treatment (it ships with full debug symbols, which helps). both are recompiled
   on the player's mac from their own copies at install time. verified by running the same inputs
   through the rosetta build and the recompiled one and comparing state.
6. **ports and extras.** frame rate and resolution options, ultrawide, mod support, as separate
   tool scripts.

## progress log

### 2026-11-27: the il2cpp runtime boots on macos
pe loader (`loader/`): maps `GameAssembly.dll` at its preferred base, binds its imports to win32
shims (heap, sync, threads, files, mappings, virtual memory, locale, com, crypto, winsock stubs),
patches the 11 `gs:` reads to a per-thread fake teb. `DllMain` and `il2cpp_init` succeed and all
94 assemblies load. shader tools (`tools/unityshader/`): parse unity's d3d11 subprograms, rebuild
the stripped reflection chunk, translate with HLSLcc (with a fix for its metal matrix-array
indexing), verify with the metal compiler: 209 / 209 on the test set.

### 2026-11-27: the game loop runs in the mac unity player
`bridge/` builds `GameAssembly.dylib`: the `il2cpp_*` api forwarded to the dll, engine calls
thunked between the windows and mac conventions. windows x64 exception handling over `.pdata`
(raise, dispatch, unwind, msvc catch blocks), stepping through mac frames with libunwind. data
converter for the 9 builtin classes moon changed, metal programs injected next to the d3d11 ones,
`tools/make_app.sh` assembles the app. result: the engine starts, loads `level0` and keeps running
the game's scripts headless (tens of thousands of managed exceptions thrown and caught correctly).

### 2026-11-27: moon's engine api
the 214 engine calls that only exist in moon's unity, implemented in `bridge/moon_icalls.c`
(aliases to stock calls, batched Transform/Rigidbody/Collider calls, moon object flags in a side
table). exact thunks for the 367 engine calls with float parameters. the NullReferenceException
flood from missing calls is gone.

### 2026-11-28: SeinCharacter loads (moon's rule for generic types)
the mac player read past the end of the player character's 716-byte object. dumping the
player's serialization command queue showed why: it expected 67 `CharacterStateWrapper<T>`
fields that moon's engine never wrote. moon serializes a generic type only if its definition
carries `[UnityEngine.SerializableGeneric]`; the bridge now patches the player's serializer to
check exactly that. result: no serialization layout errors anywhere, the first scene loads.

### 2026-11-28: no crash for 5+ minutes headless
moon looks shader keywords up by int (`Shader.KeywordToID` and int overloads of the keyword
calls); the bridge keeps a keyword table and maps them to the stock string calls.
`FrameTimingManager` reports no timings (no metal backend in 2018.4). `RtlCaptureStackBackTrace`
walks the dll's frames, so every managed exception has a stack trace. the remaining exceptions are
wwise and the render pipeline, both expected without graphics and audio.

### 2026-11-28: bring your own game, checked
`tools/check_game.py` runs before any conversion or build: the game code must be readable as
plain files (nothing is decrypted or worked around) and match 1.0.8978.0 by sha-256, with a clear
error otherwise. readme: a legal section.

### 2026-11-28: repository ready to publish
readme, gpl-3.0, this plan. no game content in the tree or its history; `.gitignore` blocks
game data, binaries, audio banks and dumps.

### 2026-11-28: a metal device and a window
windows data lists only d3d11 in `BuildSettings.m_GraphicsAPIs`, so the mac player fell back to
its null graphics device. the converter now lists metal: the player opens a metal device on the
gpu, shows a window and runs the game loop. the window stays black: compute
shaders (`Kernel 'CullLights' not found`, about 35,000 times a minute) still have only d3d11
kernels, and unity's built-in shaders in `Resources/unity_builtin_extra` (`Sprites/Default`...)
have no metal programs yet. next: metal kernels for compute shaders, then the built-in shaders.
(screenshots: stage manager parks the window in its side strip, so capture it in front.)

### 2026-11-28: compute shaders on metal; moon's culling is next
`tools/unityshader/addmetal_compute.py` gives the compute shaders metal kernels (rdef rebuilt from
unity's tables and the shex declarations, HLSLcc, checked with the metal compiler): 15 of the
game's 16 kernels, including the tiled light culling and the gpu mesh trails (ImageComparison, a
qa tool, needs an append counter HLSLcc's metal backend doesn't declare). unity's built-in shaders
in `Resources/unity_builtin_extra` get metal programs too (286 / 286). R32_UInt render textures
are allowed on metal. `GLADE_SCREENSHOT=<png>@<frame>` saves a frame from inside the game.

moon's render pipeline now runs, and stops at culling: moon changed `CullResults` (two fields,
`visibleRendererCategories` and `onRendererCategoriesReady`, before `visibleRenderers`) and
`ScriptableCullingParameters` (`m_NoCullingMask`, `rendererCulling`), so the stock player writes
its culling results over moon's fields (IndexOutOfRange in `OnRenderImage`, then a crash in
`Array.Copy`). next: shim `GetCullingParameters_Internal` and `Internal_Cull_Injected` between the
two layouts, and rebuild moon's renderer culling categories from `Renderer.m_CullingCategoryMask`
(kept in a side table instead of dropped during conversion).

### 2026-11-28: culling through the stock player; the screen turns white
`GetCullingParameters_Internal` and `Internal_Cull_Injected` go through stock-layout copies of
moon's culling structs. moon's render pipeline now renders every frame without an error (the only
exceptions left are wwise). frames 1-1200 are black, then from about frame 1500 the image is solid
white. suspects: the final post-process/tonemapping getting bad values, or constant-buffer layouts
of the converted metal shaders. moon's renderer culling categories are still empty.

### 2026-11-28: no metal draw errors
with `MTL_DEBUG_LAYER=1`, the only draw error was a fragment shader sampling through a sampler
nobody bound: unity strips inline sampler names from player data. the converters now name inline
samplers from their packed state (`sampler_point_clamp_s1`), which HLSLcc emits as `constexpr`
samplers. all 47,613 shader programs reconverted (2 failures), no draw errors left. the screen is
still black for about 1,400 frames and then solid white (every pixel 255) after the game logs
"[loading bootstrap] disabled bootstrap". next: look inside a frame (metal gpu capture or reading
back render targets) to see whether the white comes from a full-screen overlay or the final
post-process.

### 2026-11-28: where the white comes from
a trace of one frame (`GLADE_TRACE_FRAME`) shows moon's pipeline in full: per depth slice an
EarlyZ pass and `DrawRenderers` into `[Moon] sliceAlphaMaskRT0..6` (argb32) with
`[Moon] sliceDepthRT`; `Uber/ComposeSliceFullPS` composes the slices into `[Moon] scene RT2`
(rgb111110float); bloom; `Hidden/Uber Sein Post Processing`; ui; `Hidden/BlitCopyTriFinal` to the
screen. skipping passes and showing render textures on screen: the slice textures are empty
(black), compose turns empty slices into solid red, and the uber post-process turns that into
white. so the scene draws find nothing to draw. slice draws filter with layers `0xf7fffeff` and
renderingLayerMask `0x91` (renderers mostly carry `0x1`/`0x5`); opening both filters changes the
result (black instead of white) but still shows no scene. next: check whether the stock culling
returns visible renderers at all (moon's culling also keeps renderers in its own categories, and
its FilterRenderersSettings adds bounds/Z filtering per slice that the stock player ignores).

### 2026-11-28: the intro is stuck on audio, not graphics
at the white frames the loaded scenes are `[Runtime]`, `atlasPrewarm`, `introLogos`,
`wotwTitleScreen`, `prologueMaster` and `kuFlyAway`, and culling (normal flags, no occlusion)
finds 0 static and 5 dynamic renderers: the game is still in its logo intro, with no 3d world in
front of the camera, so empty slices are expected there. what keeps it from moving on is most
likely audio: the AkSoundEngine stand-in returns null from `new_AkInitializationSettings`, wwise
never initializes, and the sound system throws every frame (`WwiseEventSystem.GetFreeSoundHandle`,
`GameplaySoundManager.FixedUpdate`). the game also probes steam (`SteamAPI_Init` fails) and the
xbox gdk (`IsGRDKCompatible` = 0).

plan for audio (roadmap 2): load the game's own `AkSoundEngine.dll` (wwise 2019.1, x86-64) through
the pe loader like `GameAssembly.dll`; its c# bindings (`CSharp_*`) are called from windows code,
so no thunks are needed. it imports 92 kernel32 functions, a few USER32/ole32 ones (device
notifications, com), setupapi (device enumeration), and loads XAudio2 at runtime. steps: make the
loader multi-module (tls slot per module, `gs:` patching, seh `.pdata` lookup across modules,
LoadLibrary of real plugin DLLs), let XAudio2 fail at first so wwise runs silent, then emulate
XAudio2 on coreaudio for sound.

### 2026-11-28: wwise runs (silent)
the game's own `AkSoundEngine.dll` (wwise 2019.1.7) now loads through the pe loader, which became
multi-module (per-module tls, gs patching, seh lookup, module handles). DllMain succeeds, wwise
initialises without an output device (XAudio2 reported as absent), and all wwise exceptions are
gone. the game runs at about 240 fps on an m3 pro (rosetta), but it stays in the logo intro:
from frame 1,600 to 12,000 the same scenes are loaded (`introLogos`, `wotwTitleScreen`,
`prologueMaster`, `kuFlyAway`), 5 renderers are visible, no exceptions, white screen. candidates:
a moon timeline that never advances (the intro is `IntroLogosSkip.MoonStudiosLogoTimeline`), or
the title screen waiting on xbox saves / sign-in (`TitleScreenManager.WaitingForSaveGameScreen`,
`LiveSignInScreen`). next: a watcher that prints managed state (static fields, the title screen's
current screen, timeline times) through the il2cpp api.

### 2026-11-28: the intro plays
`GLADE_WATCH` prints managed state while the game runs. it showed the intro's action sequence
parked on a 0.5 s `WaitAction` whose remaining time never dropped, although Time.deltaTime was
fine: moon's `UpdateManager` only updates behaviours whose `moonReady` is set, and our emulation
started every object as not ready. with objects ready by default the intro sequence runs, the
moon studios logo timeline plays (9.5 s in by frame 4,500 with graphics), and headless the title
screen manager comes up. the screen is still white: culling sees 0 static and 5 dynamic
renderers during the logo, although `introLogos` has 21 mesh renderers. next: why the logo
renderers are not visible to the stock culling (enabled state, bounds, layers, which camera).

### 2026-11-28: the logo renderers are visible, but nothing reaches the slices
the renderers missing earlier were a timing artefact: the intro first plays the xbox game studios
timeline (`msLogoTimeline`, 7 s) and then the moon logo video timeline, and moon's
`ActivateAnimatorSystem` switches each logo's parent on only while its timeline runs. during the
xbox logo (frame 1,000 with graphics) its three mesh renderers are active, culled in
(`isVisible`), on layer 11 with moon uber-shader materials in queue 2000. those shaders carry
`LIGHTMODE = [Moon] Object` (pass name id 38, the one the slice draws ask for) and have metal
programs, yet the screen is black and the slice render targets stay empty. during the moon logo
the screen is white; that part is a video. next: read back the slice render targets to see
whether `DrawRenderers` draws anything at all, then look at the video player. a later run hit a
metal assertion (`vertex attribute index (18446744073709551615) must be < 31`) after the
title-screen scenes loaded; that is a vertex layout with an unmapped attribute.

### 2026-11-28: the draws happen; the uber shaders draw nothing
`GLADE_DUMP_RT` reads render textures back to png. all seven slice colour targets are empty during
the xbox logo. with `GLADE_OVERRIDE_SHADER=Hidden/Internal-Colored` the same `DrawRenderers`
calls fill the slices (particles, full-screen quads), so culling, filtering, pass matching and
render-target setup work; what fails is moon's uber shaders producing no pixels. ruled out so
far: the srp batcher (off), colour write masks (`_UberShaderColorMask` 15), material constants
(atlas rect 0,0,1,1, colour 2, alpha cutoff 0.05), texture format (rgba32), vertex channel
mapping, discards (cutoff forced to -1 changes nothing) and the early-z pre-pass (skipping it
changes nothing). the uber vertex shaders do moon's slice selection in clip space with
`_LayeredRender` = (zFar - zNear, zNear, zFar, expand), which `setSlicingParams` sets per slice;
the logo (z = -6.0) falls inside slice 2 (-10.2..10.5). next: find whether the logo's draw
reaches the gpu at all (a gpu capture or a per-draw counter), then which uber variant it uses.

### 2026-11-28: the intro and the title screen render
four bugs stood between the culled-in logo and the screen, found with a metal-level tracer
(`GLADE_MTL_TRACE`: draws, pipelines, render passes, bound buffers and textures, metal sources):
- constant buffers: unity's reflection lists only used variables, at their offsets in a buffer
  with unused ones in between; the rebuilt rdef gave HLSLcc just those, so metal structs were
  packed tight and read the wrong bytes. moon's uber shaders saw a zero atlas rect, colour and
  alpha cutoff and discarded everything. the rdef now pads the gaps.
- `CommandBuffer.ClearRenderTarget_Injected` takes moon's `ClearFlags`, not the stock pair of
  bools; forwarded unchanged, the depth-only clear before the overlay pass wiped the frame. a
  shim translates the flags.
- the metal `sourceMap` kept vertex channels HLSLcc had dropped (texcoord4 on uber shaders), so
  the engine built a vertex descriptor with attribute -1 and metal asserted when the title screen
  loaded. it is now derived from the mapped channels.
- smaller converter fixes metal validation flagged: structured buffer element sizes, integer
  texture return types, and texture dimensions in unity's numbering.
the xbox game studios logo, the moon studios logo video and the title screen's spirit tree scene
now render with lighting, bloom and depth of field, at about 240 fps through the logos. still
missing on the title screen: its logo text and menu, and a dark band along the bottom. next:
the title screen ui, then input to get past it.

### 2026-11-28: the full title screen
the title screen's logo and "press any key" prompt live on the gui layer (8) near the world
origin, far from the game camera. moon's cameras have a `noCullingMask` (the game camera's is
0x100) for layers its culling never frustum-culls; the overlay pass after post-processing then
draws them with the gui camera's matrices. stock culling dropped them. the culling shim now
culls those layers a second time inside a huge frustum and hands that result to DrawRenderers
calls limited to them. the title screen is complete except for a dark band along the bottom,
running at about 65 fps under rosetta. next: input, to get past "press any key".

### 2026-11-28: keyboard input, menus and the prologue
keyboard input works as it is: the game reads unity's `Input`, which the mac player provides.
`GLADE_PRESS_KEY` posts key presses into the player's own event queue at chosen frames, so
automated runs can drive the menus. return goes from "press any key" to the main menu, the save
slot screen (three empty slots, keyboard prompts), difficulty select and on into the prologue
cutscene, which plays with water reflections. a crash on entering the prologue came from the
no-cull pairing outliving its frame; fixed. open: the dark band (now a slab across the water),
probably one of moon's culling categories (water, darkening) that are not emulated yet;
frame rate drops to 35-65 fps in the prologue under rosetta; saves not tried yet.

### 2026-11-28: the dark band is water without its reflection
bisecting layers with `GLADE_SKIP_LAYERS` found the band: `Top plane` on layer 4, the river's
surface (`SeinWater/Top`), which samples `_ReflectionTex`. that texture stays empty because
moon's `UberWaterReflectionView` only renders reflections for water groups it finds visible in
`OnPostCull`, from moon's per-category culling output, which the culling shim does not produce.
that output is `CullResults.visibleRendererCategories`: one `RendererCullingCategoryResults`
per requested category (`rendererCulling.categories`: masks, needsLists, perSlices,
sliceCounts), each with per-slice arrays of renderer instance ids, delivered through
`onRendererCategoriesReady`. emulating it needs each renderer's `m_CullingCategoryMask`, which
the data converter currently drops. next: keep the masks (side data keyed by renderer), fill
the category results from the stock cull's visible renderers, and call the callback. this also
covers god rays, mesh trails, emissives, lights and masking, which use the same categories.

### 2026-11-28: culling categories, and ori on screen
moon's culling categories are emulated. the data converter keeps each renderer's
`m_CullingCategoryMask` and `m_OffsetZ` in its unused dynamic lightmap scale/offset (marked by
w = 1234.5); the bridge reads them into the side table. after the stock cull, renderers with a
category mask that are enabled, on a culled layer and inside the frustum are sorted into the
requested categories (14 on the title screen, half of them split into 6 depth slices) and
handed to `onRendererCategoriesReady`. the river reflects, lights and god rays render, and the
dark band is gone. the prologue plays with ori on screen. frame rate: ~240 fps through the logos,
~40 on the title screen, ~25 in the prologue under rosetta; the category pass runs
`FindObjectsOfType` every frame and is a first suspect, the static arm64 recompilation (roadmap
step 5) the big lever. next: frame time profile, then saves.

### 2026-11-28: frame rate, 25 -> 75 fps in the prologue
two fixes, both found by measuring. the culling category pass scanned every renderer each cull
(18 ms); it now rescans every 60 frames and tracks the 55 candidates by instance id (0.9 ms).
`GLADE_SAMPLE_AT` runs macos `sample` on the player: the main thread spent its time waiting in
`GfxDeviceClient::BeginFrame` on the render thread, which was busy encoding metal draws. moon's
depth slices filter renderers by depth band, which stock ignores, so every slice drew every
renderer. each slice's DrawRenderers now gets a cull of only its band (frustum plus two z
planes). title screen ~66 -> ~96 fps, prologue ~25 -> ~75 fps, under rosetta on an m3 pro, with
the same image. next: saves, then audio output.

### 2026-11-28: saves path, wwise banks, input in gameplay, audio output started
- settings, key bindings and (later) saves go to `~/Library/Application Support/Glade/AppData/Local/Ori and the Will of The Wisps/` (localappdata was missing, so they landed next to the app).
- wwise now finds its SoundBanks (its unity code trimmed the root off "/Users/...") and loads
  its effect plug-ins.
- keyboard input reaches gameplay (`Core.Input` axes follow held keys). the prologue's opening
  stays on ori sitting on the log: the narration timelines wait for wwise voice lines to end,
  and wwise renders nothing without an output device.
- a wasapi device on coreaudio is in place (`loader/wasapi.c`). wwise enumerates it, asks for
  the default endpoint, its id and its friendly name, and then stops without activating the
  audio client. next: find in wwise's wasapi sink what it checks after the name, so it opens
  the client; then sound plays and the prologue should advance (and saves can be tested).

### 2026-11-28: the prologue is playable; saves work
correction to the previous entry: the prologue was never stuck on audio. its first gameplay
section waits on a `WaitForTriggerEntity`, i.e. for the player to walk there, and the automated
runs had only pushed ori right, into the end of the log. held left, ori runs off the log into the
forest with the camera following. saving works end to end: `GLADE_INVOKE` called
`SaveGameController.PerformSave`, which wrote `saveFile0.uberstate` (12.5 kb) under application
support; the save slot screen lists it ("inkwater marsh - 0%, 00:01:17, normal") and loads it.
audio is still silent: wwise enumerates the wasapi device but never creates its output (no sink
creation runs at all; its init returns success and the game asks for the default shareset).
next: find why wwise's output manager never instantiates the system sink, then real sound.

### 2026-11-28: sound
wwise plays through coreaudio. the cause of the silence: the game's main output used `Init.bnk`'s
default audio device, which is built on windows sonic (`MSSpatial.dll`, no macos version), so
wwise silently created no output (its release build has no error messages). the output now uses
the bank's system-sink device (0xE611314A), which wwise drives through wasapi; `loader/wasapi.c`
implements the endpoint on a coreaudio output unit (48 kHz float stereo, event-driven, 10 ms
periods). rendered peaks sit around 0.03-0.1 on the title screen and in the prologue; with sound
running the prologue goes on to the hud and the first creature. `GLADE_MUTE` keeps automated runs
quiet.

roadmap status: 1 graphics, 2 audio, 3 input (keyboard) and saves work in the intro, title
screen, menus and prologue. open: controllers (XInput) untested, step 4 installer/DMG, step 5
static arm64 recompilation, step 6 extras.

### 2026-11-28: installer and release dmg (roadmap step 4)
`tools/installer/install.sh` builds the app from the player's own copy, no developer setup: it
checks the tools and the copy, downloads unity 2018.4.24f1's mac player from unity with sha-256
checks (the il2cpp module plus 8 mb of il2cpp headers unpacked from the editor), builds HLSLcc
and the shader translator without CMake, translates the shaders, builds the bridge and the app,
and installs it into `~/Applications`. the float-icall thunks no longer need a decompiler dump:
the bridge reads the engine calls' signatures from the game's own metadata in a first headless
run (`GLADE_ICALL_SIGS`), which also found 12 thunks the dump had missed. `tools/release/make_dmg.sh`
packs head's tracked sources (256 kb, no game or unity files) with a double-clickable installer.
tested end to end from the mounted dmg: about 5 minutes to a working app (graphics, sound,
menus, prologue). not done: a swiftui installer front end, code signing/notarization of the dmg.

### 2026-11-28: controllers (rest of roadmap step 3)
XInput is backed by GameController.framework (`loader/xinput.m`): up to four extended-gamepad
controllers, buttons by position, triggers, sticks, background monitoring. verified with a fake
pad (`GLADE_FAKE_PAD`): the game's analog input follows it and ori moves. untested on real
hardware; rumble is dropped for now.

### 2026-11-28: frame rate and resolution (roadmap step 6)
the game's own settings cover these on macos: `GameSettings` holds a target frame rate (201 by
default), vsync, dynamic resolution with a target of 62 fps, a pc quality/performance mode and a
display scale, and the mac player honours them. a plain launch (no arguments) goes fullscreen at
the display's native resolution, no unity resolution dialog; the title screen runs at about
180 fps there with dynamic resolution on. still open in step 6: checking every option in the
game's menus on macos, ultrawide, and mod support.

### 2026-11-28: ultrawide, mods, app nap, real frame rates (roadmap step 6)
- ultrawide: a 2560x1080 window renders the title screen edge to edge at 21:9, no letterboxing.
- mods: the bridge loads native dylibs from `~/Library/Application Support/Glade/Mods`
  (`tools/mods/`: api header, build script, an example that caps the frame rate or turns vsync
  on). tested: a 45 and a 60 fps cap hold, vsync locks to the display's 120 hz.
- the frame-rate readout was wrong: moon's profiler hook, the bridge's per-frame tick, runs
  twice a frame once the title screen is up. it now counts `Time.frameCount`. measured again
  (uncapped, m3 pro, rosetta, 1280x720 window): the title screen and the prologue run at a
  steady ~119 fps, the display's 120 hz. the earlier figures in this log were hook counts.
- app nap: with a frame cap, after ~30 s without focus macos coalesced the player's frame timer
  and a 60 fps cap fell to ~17 fps. the bridge now holds a latency-critical activity.
step 6 left: going through every option in the game's own menus on macos.

### 2026-11-28: the game's display settings on macos (roadmap step 6)
driven at runtime through the game's own `GameSettings` setters (GLADE_INVOKE) and read back from
the engine with a probe mod:
- frame rate (`TargetFramerate`): applies live, 30 and 60 fps held.
- vsync: reaches `QualitySettings.vSyncCount` (1, then 0). a window is already held to the
  display's refresh by the compositor, so it only changes anything in fullscreen.
- resolution: applies live (the window resized from 1280x720 to 1600x900).
- fullscreen / windowed: not verified. the mac player uses a native fullscreen space, and macos
  only runs that transition for the active app; the tests ran with the mac locked, so unity set
  its fullscreen flag but the window never moved, and it ignored the switch back. needs a check
  with the game in front, by hand.
- exclusive fullscreen does not exist on macos; unity maps it to fullscreen window.

### 2026-11-28: static recompilation, the plan (roadmap step 5)
`tools/recomp/survey.py` on GameAssembly.dll: 13.6m instructions in 143,202 functions with
unwind info plus 3,529 leaf functions; 190k indirect calls, 12k indirect jumps; 404 distinct
mnemonics, but the 60 most widely used cover 93% of functions whole and the top 100 cover 98.5%.

how it gets to a native arm64 game, each stage verified before the next:
1. **lifter, inside today's process.** x86-64 to c, a function at a time. the cpu state is a
   per-thread struct; the c keeps registers in locals between calls so the compiler allocates
   them. memory stays where it is (the image at its preferred base, the real stack), and direct
   calls push the return address so the stack looks the same as the original's (seh unwinding,
   stack arguments). flags come from the instruction that set them when it is in the same block
   (`cmp` + `jb` becomes `<`), materialised otherwise. indirect calls and jumps go through a
   lookup from address to lifted function. the lifted c is first compiled for x86-64 and patched
   over the original functions in the running game, so every function is checked against the
   real one: differential tests on random inputs, then the game itself.
2. **all of GameAssembly.** functions the lifter can't take (rare instructions) stay on the
   original code at first; the goal is none. exceptions: il2cpp throws through `RaiseException`
   and unwinds with `.pdata`; the lifted code gets resume points for catch blocks.
3. **UnityPlayer.dylib.** same lifter with a mach-o front end and the SysV calling convention.
   it has symbols, which gives exact function bounds and names.
4. **arm64.** the lifted code, the bridge and the loader's shims build for arm64. calls out to
   macos frameworks go through thunks generated from their signatures (objective-c methods from
   the runtime's type encodings); callbacks and unity's own objective-c classes get trampolines
   back into lifted code. rosetta is no longer involved.
everything is generated on the player's mac from their own files at install time, into build/.

### 2026-11-28: the lifter's first run (roadmap step 5, stage 1)
`tools/recomp/lift.py` lifts x86-64 functions to c; `tools/recomp/difftest.py` checks lifted
functions against the original code on random inputs (registers, scratch memory, the caller's
stack and the dll's globals must match). on a random sample of 300 functions: 199 lift (66%),
every one that could run matched (15), none differed. not lifted yet: sse (most of the rest),
switch tables, lock/rep prefixes. most functions can't run in the bare harness because il2cpp's
globals are null there. next: run the differential test in a forked copy of the running game,
where the runtime is set up, and add sse.

### 2026-11-28: the lifter in the running game (roadmap step 5, stage 1)
the differential test now also runs inside the game (`difftest.py --in-game <frame>`): it forks
the running game and tests in the copy, each side of each trial in its own fork of the same
state, comparing what the windows x64 convention promises (rax, xmm0, callee-saved registers,
memory). the lifter gained sse (moves, scalar and packed math, compares, shuffles, conversions),
atomics (lock prefixes, cmpxchg, xadd), div/mul, bit tests, switch tables and tail calls
through registers. on a 1,500-function sample 95.5% lift; in the game 377 ran and matched. the
three that didn't were malloc picking a different per-core magazine in each forked copy, not
the lifter: with one magazine they pass.

next for stage 1: patch lifted functions over the originals in the running game. that needs an
entry stub from original code into lifted code, a separate stack for the lifted c (the x86
stack it emulates is the real one), and per-thread, reentrant state for calls back out.

open issue (seen once in about a dozen runs on 2026-11-28): a startup hang. the main thread
waited in `WaitForSingleObject` for wwise (AkSoundEngine.dll), one wwise thread waited on a
critical section, and another sat in a signal handler (`_sigtramp` into address 0), so a fault
on a wwise thread during init deadlocked the rest. six startups right after were fine. next time
it happens: sample it and get the faulting thread's state.

### 2026-11-28: glade, and fixes from playing it
the project is now called glade (environment switches `GLADE_*`, settings in
`~/Library/Application Support/Glade`, moved there automatically from the old folder).
from the first real play session:
- the options menu offered three resolutions. the mac player lists only the desktop's current
  mode, and a MacBook display (about 1.54:1) matches none of the ratios the menu allows; the
  bridge now adds the standard 16:9, 16:10, 5:4 and 4:3 sizes that fit.
- quitting hung (any window mode): il2cpp's shutdown waited forever on a wait handle nothing
  set, after every other thread had ended; most likely the game waiting for an online request at
  quit. a 3-second watchdog in `il2cpp_shutdown` ends the process. along the way: APCs
  (`QueueUserAPC`, alertable waits) were a no-op and now work, and `GLADE_TRACE_WAITS` shows what
  a hang waits for.
- leaderboards and other online features don't work: still to look into.

### 2026-11-28: exceptions through lifted code, and the first bug a big patch run found
- exceptions now go through lifted code: `rt_call` records every call out to original code, and
  the loader's unwinder maps `call_native`'s return address back to the original one, so the
  dll's own unwind info walks lifted frames (their stack frames are byte for byte the originals').
  a catch resumes in the original code of the catching function. tested on the game's
  every-frame `ArgumentNullException`, whose throw path runs through two lifted functions: thrown,
  caught and logged every frame, side stack flat at 1 kb.
- patching 8,850 untested functions crashed the game at startup. `find_culprit.py` bisected it
  to one function in 14 launches: the whole-section disassembly had run out of step after the
  previous function's jump table and swallowed its first instruction (`push rdi`), so the lifted
  version popped one slot more than it pushed. fixed: a function is re-disassembled from its own
  start when the sweep missed it, and a jump that lands between decoded instructions rejects the
  function instead of passing for a tail call.
- `call_native` now finds its own frame through its shadow record on the way back, so an
  exception caught by original code between two lifted calls can't leave it reading a dead frame.

### 2026-11-28: 8,851 functions recompiled, in the running game
with the two fixes above plus a third (original code that finishes with a tail jump into a
patched function enters it at exactly the outstanding call's slot; that used to be taken for an
unwind and wiped live frames), a random 10,000-function sample lifts 9,573 functions and patches
8,851 of them over the originals. the game plays through the intro, menus and into the prologue
for 150 s without a crash: 17.4 million entries into lifted code, ~120 fps, the same exception
log as without it. next: all of GameAssembly at once (143k functions), then the switch to arm64.

### 2026-11-28: the whole game through the lifter
`patchrun.py --all`: 137,254 of the dll's functions lift (96%), 126,924 of them can be patched
over the originals (whole functions, long enough for the stub). streaming lift plus 55 C files
compiled in parallel at low priority: 27 minutes, a 1.2 gb recompiled-code module. with all of
them patched the game crashes at startup (a null read in one lifted function); bisecting.
also from playing: the options menu now offers every display mode macos has up to the panel's
native size, plus the fullscreen area's exact size below the notch (3600x2262 on a 14" macbook
pro in "more space"), which renders with no scaling by the player. the bars above and below the
picture on a 16:10 screen are the game's own 16:9 framing (`MaintainAspectRatio`).

### 2026-11-28: 16:10 screens fill
the bars above and below on a 16:10 mac screen came from `MaintainAspectRatio.LateUpdate`, which
clamps the screen's aspect to [16:9, 2.389:1] and boxes its camera to the clamped value. the
bridge nops the jump that applies the 16:9 floor (only if the bytes match 1.0.8978.0), and widens
`Camera.set_fieldOfView` for aspects under 16:9 so the view keeps a 16:9 screen's width and gains
a little height ("vert+"): the menus and hud, which are part of the scene, stay whole. it follows
the window every frame. not yet checked by eye in play (the step before it filled the screen
without stretching, with the menus' sides cut). `GLADE_LETTERBOX=1` brings the bars back. (a first attempt that forced
the cameras' viewports full screen stretched the game's finished 16:9 image instead.)

update: 16:10 is dropped for now. the fill above made the world right but the menus and hud are
laid out for 16:9 and stayed cut off; doing it properly means reworking the game's ui. the
patches are gone and the options menu offers 16:9 sizes only (the widest is the fullscreen
area's own width, 3600x2025 on that macbook, drawn 1:1 with the game's bars above and below).

### 2026-11-28: functions in pieces, and honest bisecting
- the earlier bisects disagreed because a freshly built 1.2 gb patch mod can take minutes to load
  (rosetta translates it ahead of time on first use) and "no crash before the timeout" counted as
  clean. a run now only counts as clean after the mod has patched. patching moved to a new early
  mod hook (`glade_mod_early`, before any game code runs).
- the real bug: msvc splits some functions into several .pdata pieces (10,846 later pieces in
  3,133 functions) and the lifter took a jump into another piece for a tail call, which broke the
  frame whenever that piece was still original code. functions are now lifted whole, with all
  their pieces, and a jump out of a function must land on a function entry. 98.7% of functions
  lift (was 96%).
- whole game now: 130,902 lifted, 129,168 patched. it gets past the old crash and stops at a new
  one at startup (a null read in one lifted function); bisecting.

### 2026-11-28: the whole game boots on recompiled code (headless)
three more lifter/runtime bugs, each found by minimising the whole-game run to one function:
- a test subset only controlled which entry points were patched; calls between lifted functions
  still used every lifted version. a subset now means exactly those functions run lifted.
- r10 and r11: scratch in the windows convention, but msvc's whole-program optimisation keeps
  values in them across calls to its own functions it knows leave them alone. the runtime zeroed
  them, passed its own state pointer in r11, and the patch stub clobbered both. now nothing
  touches them: a 14-byte `jmp [rip]` stub to a per-function trampoline that pushes the lifted
  function, and call_native passes every register through.
- a call's return address came from the next kept instruction after dropping int3 padding, so a
  function ending in a call that never returns (il2cpp's throw helper) pushed an address one byte
  past itself, outside its unwind info, and exceptions thrown from it went unhandled.
with all 129,168 patchable functions lifted the game got through startup and scene loading
headless before the last one; rebuilding and rerunning with that fix.

### 2026-11-28: the whole game runs on recompiled code (headless)
with the return-address fix, a headless run with all 129,168 patchable functions running lifted
code (130,902 lifted in all) gets through startup and scene loading and keeps going: 3,600
frames and 19.5 million entries into lifted code in 90 s after patching, one open call into
original code on the main thread and 2 kb of side stack throughout (nothing leaks). the managed
exceptions it logs are the same kinds as an unpatched headless run (no gpu: missing kernels and
shaders) at about the same rate per frame.
- build: the 53 chunk files (4.4 gb of c) are split at function boundaries into 315 pieces of
  ~12 mb, so one clang peaks at ~2 gb instead of several (three whole chunks at once pushed the
  15 gb debian box into swap). pieces compile anywhere: on linux with clang-19
  `-target x86_64-apple-macos11 -nostdinc` and two stub headers (stdint.h, string.h), giving
  mach-o objects that link on the mac. laptop and debian together took ~20 min.
- next: a graphics run (window, rendering, input) on all-lifted code, then stage 3.

### 2026-11-28: the whole game runs on recompiled code with graphics
the first windowed run on all-lifted code froze in two ways, neither in the lifted code itself:
- rt_call checked `getenv("GLADE_RT_CHECK")` after every call out of lifted code. macos's
  getenv takes a process-wide lock, and the gc suspends threads wherever they are: one suspended
  inside getenv blocked every other thread. the flag is read once now.
- rosetta asserted (`instruction_extents_for_arm_address`) when the gc suspended a thread running
  code far into the 1.2 gb lifted dylib; with the lower half of the functions patched it ran,
  with the upper half it asserted. the lifted code is now split over ~300 mb libraries
  (mods/lifted/part_N.dylib, linked against mods/lifted/core.dylib with the runtime), under a
  small mods/lifted.dylib with the table and the patching.
with that, all 129,168 patchable functions run lifted in a 1280x720 window: 2,400 frames at
110-120 fps through the title screen, 14 million entries into lifted code, side stack flat.
next: a long run through the menus into gameplay, then stage 3 (arm64).

### 2026-11-28: UnityPlayer.dylib, first look (roadmap step 5, stage 3)
`tools/recomp/macho.py` reads the image: 19 mb of code, 64,149 functions from
LC_FUNCTION_STARTS (7,509 named). the lifter takes 95.5% of them after two changes: clang pads
functions with multi-byte nops (msvc uses int3), and a batch of instructions it lacked (string
ops, bswap, more sse). `tools/recomp/insn_test.py` checks instructions one at a time against the
cpu on random state, no game code involved: 147 cases pass.
what's different from GameAssembly, to do next:
- aslr: dyld slides the image, so every absolute address in the lifted code (rip-relative
  operands, return addresses, call targets) becomes slide + address, and the runtime keeps one
  table per image.
- clang's jump tables (`lea base, [rip + table]; movsxd r, [base + 4*i]; add r, base; jmp r`).
- thread-locals through gs (macos keeps pthread slots there).
- patching: __TEXT of a dyld-loaded image can't be made writable with mprotect; vm_protect with
  VM_PROT_COPY gives the process its own copy of the page.
- c++ exceptions unwind with libunwind (compact unwind / dwarf), which doesn't know call_native's
  return address; unity is mostly built without exceptions, to be checked.

### 2026-11-28: lifted UnityPlayer code runs; a frame-time benchmark
- `tools/recomp/unityrun.py` builds mods/unity.dylib: the mod finds UnityPlayer.dylib's slide
  through dyld, registers its table with the runtime and patches its code (dyld's code pages are
  patched through a private copy, vm_protect with VM_PROT_COPY). a random 1,415 of its functions
  ran lifted headless for 3,000 frames (20 million entries into lifted code), no crash. the whole
  image builds in 4.5 minutes: 61,586 lifted, 45,007 patchable; not run yet.
- `tools/bench.py`: runs the game from a fresh profile (the prologue), a copy of the player's save
  or a snapshot, in a throwaway home folder, and reports average fps, 1% low and frame-time
  percentiles from per-frame times the bridge records (GLADE_FRAMETIMES).
- moon's verlet playable (cloth, ears, tails) is now a pass-through playable instead of a failed
  creation, which had the game throw "The Playable is null" every frame. the verlet simulation
  itself is still to do.
- gameplay today: 40-50 fps on an m3 pro at 1800x1130, ~32 in particle-heavy scenes.

### 2026-11-28: all of UnityPlayer.dylib runs lifted (headless)
45,006 of its 45,007 patchable functions ran lifted headless for 4 minutes (11,400+ frames, 122
million entries into lifted code), no crash, with the same log lines as the original code. two
bugs on the way, each found by bisecting the patch list (prefix runs end at the first log line
that differs, a few seconds each):
- the bridge rewrites the player's EmitSerializationCommandsForField at startup (moon's generic
  fields); its lifted version came from the file, so it serialized the stock way ("different
  serialization layout" on load). the mod now compares every lifted function's bytes in memory
  with the file before patching, and leaves any function something rewrote as original code
  (not patched, and not called lifted from other lifted code).
- an il2cpp exception thrown from lifted unity code (through the bridge's il2cpp_raise_exception)
  went unhandled: libunwind ends a walk when the pc it steps to has no unwind info, and
  call_native's return address has none. the native unwinder now takes the registers of such a
  step when the recompiled-code fixup knows that return address.

### 2026-11-28: direct calls; lifted code runs on arm64 (roadmap step 5, stage 4 begins)
- a gameplay session with all of unity lifted (x86, under rosetta) ran without crashing but slower
  than the original: lifted x86 code compiled back to x86 is still translated by rosetta. a
  profiler mod (`tools/mods/examples/hitch_profiler.c`: thread_get_state sampling, which works
  under rosetta where `sample` and instruments don't) showed ~12% of busy time in the runtime's
  call dispatch and crossings and ~15% submitting metal command buffers.
- direct calls: calls to a known address whose target was lifted call it directly
  (`lift.resolve_direct`, 200,161 in unity), guarded by the runtime's enabled bitmap. measured
  headless, they don't change the big hitch (bootstrap unload: ~4.5 s lifted vs ~1.7 s original):
  the lifted code itself is the cost. making lifted x86 faster is a dead end; arm64 is the payoff.
- arm64: the lifted c is portable (a 12 mb unity chunk compiles for arm64 as is). mxcsr is now
  emulated on fpcr/fpsr (rounding, flush to zero, sticky flags). `rt/rt_arm64.c` is the native
  runtime (image tables, lookup; calls to code with no lifted version go to a host hook).
  `insn_test.py --arm64` records what the cpu did on x86 and replays the same random states
  through the lifted code built for arm64: all 156 cases pass natively.
- stage 4, what's left (an arm64 process can't run any x86 code, so everything in it is native):
  1. imports: unityplayer calls 791 imported functions (libc, libc++, objc, metal, coreaudio...).
     thunks from lifted x86 state to the arm64 call: both abis assign integer and vector argument
     registers independently, so most are a register copy; struct passing, variadics, stack
     arguments and objc_msgSend_stret need per-signature handling.
  2. code pointers that escape to native code (objc method imps from unity's class list, blocks,
     callbacks, thread entry points) need reverse thunks into lifted code.
  3. every function lifted: unity's last 4%, GameAssembly's, and the pe plugins (wwise dsp).
  4. GameAssembly's calls into the loader's windows shims (our c, built for arm64) through
     win64-to-arm64 thunks; the bridge and loader themselves just build for arm64.
  5. exceptions: il2cpp's seh emulation and unity's c++ exceptions, over lifted frames.
  then one arm64 app: lifted unity + lifted GameAssembly + bridge, no rosetta.

### 2026-11-28: lifted unity code runs natively on arm64
- `a64/`: an x86-64 mach-o loader for arm64 processes (map, rebase, bind: data imports to the native
  symbols, function imports to thunk markers), import thunks (system v -> aapcs64 register copy,
  and a type-encoding marshaller for structs by value and struct results, used for objc_msgSend and
  friends), reverse trampolines (a fixed bank, no jit) for native code calling lifted code, with
  function pointers and blocks found by value in import arguments, and objective-c registration
  of the image's classes, selectors and ivar offsets.
- first light: `a64run.py` runs unity's own openssl bignum code (lifted, built for arm64 on the
  debian box with `cross/build.sh` TARGET=arm64-apple-macos11) to compute 50!, through import
  thunks for malloc, free, bzero and strlen. the digits match.
- the lifter now takes 98.4% of unityplayer (63,152 of 64,149; the rest is mostly data decoded as
  code): mmx, saturating/packing sse, pshufb, palignr, packed shifts, movmsk, bsf/bsr, shld/shrd,
  byte mul/div, gs-relative thread-locals (the tsd array, tpidrro_el0 on arm64), rep ret, ud2, and
  clang switch tables with hoisted bases. a latent bug fixed on the way: shifts by a zero count in
  cl now zero-extend a 32-bit destination. 311 instruction cases pass on x86 and natively on arm64.
- next: a host that boots the player on arm64: run unity's static initializers and objc setup,
  bring up the bridge built for arm64 (and GameAssembly lifted into the same runtime, with
  win64 -> aapcs64 thunks for the loader's shims), then PlayerMain; fix what breaks.

### 2026-11-28: unity's PlayerMain runs on arm64
`a64/host.c` is the app's main executable for arm64: it loads UnityPlayer.dylib for its lifted
code, registers its 45 objective-c classes, runs its 588 static initializers and calls
PlayerMain, all natively. unity's crash reporter initializes and the player gets as far as loading
il2cpp ("Failed to load il2cpp"): GameAssembly.dylib, the bridge, only exists for x86 so far.
on the way: variadic imports (apple passes variadic arguments on the stack; printf/scanf families
ordered by their format, va_list imports rebuilt), x86 symbol variants mapped to the plain arm64
names, cpuid (an emulated ssse3-level cpu, so unity stays on code paths the lifter covers), xgetbv,
rdtsc, lahf/sahf, cmpxchg16b, and switch tables whose bounds check is elsewhere.
next: the bridge built for arm64, with GameAssembly.dll's lifted code in the same runtime and
win64 -> aapcs64 thunks for the loader's windows shims.
