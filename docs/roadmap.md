# Roadmap

**Where things stand (2026-11-29).** Steps 1-4 are done, and step 6 took a different route from the one below: the
port that plays is the wasm32 build run through wasm2c ([wasm-port.md](wasm-port.md)), with apps for macOS, Linux and
Android; the 64-bit native builds are shelved (D221). Step 5's recording and replay harness is still in use (the hooks
for recording sessions in xemu); patching our functions into the XBE is retired. Step 7 grew into the remastered
edition, summarised in the [README](../README.md#what-the-remaster-adds). Step 8 (Ship) won't happen as written:
nothing built is published or attached to the repository, and people build from source and their own disc. The rest of
this page is the plan as written, kept for its reasoning.

**Goal: a native port.** Source we can build for the supported targets, SteamOS (x86-64 Linux), arm64 macOS and arm64 Android handhelds (`docs/native-android.md`), with quality-of-life improvements. Byte-matching is a tool for proving correctness cheaply, not the destination. A SHA-1-identical `default.xbe` is optional and off the critical path.

Concrete task briefs are in [`docs/tasks/`](tasks/README.md) (mostly historical now). **Since the merge-once flip (2026-11-10, F = `e68debc9d`, [merge-once.md](merge-once.md))** the merged tree under `src/{game,engine,platform/xbox}` is the source of truth; `matches/` and `equivalent/` were frozen at F and removed on 2026-11-13 (merge-once step (d)). Where the steps below say "goes to `matches/`", read "a `matches` block in its TU".

## Why a source port, not a static recompiler

A recompiler (XBE x86 → C, e.g. `xboxrecomp`) boots sooner. But it leaves machine-translated code running in an emulated 32-bit address space with x87 quirks, and every QoL change is a hook into translated code. This engine makes a source port unusually cheap: Pure3D/radcore was a multi-platform engine, and the Xbox-specific code sits behind a few seams the RTTI already shows:

| Seam | Classes (RTTI) | Port replacement |
|---|---|---|
| Rendering | `pure3d::pddiDevice`, `pddiDisplay`, `pddiRenderContext`, `pddiBaseContext` (111 virtuals), `pddiExt*` | a `pddi` backend on Vulkan/Metal (SDL_gpu or similar) |
| Input | `core::ControllerXBox`, `ControllerInputPointXBox`, `ControllerOutputPointXBox` | SDL3 gamepad |
| Audio | `audio::Hal*`, `audio::ListenerEffectXBox` | SDL3 audio / miniaudio |
| Movies | `movie::PlayerBink`, `RenderStrategyBink` | Bink transcoded at asset-prep time, or a modern decoder |
| OS | XAPI/kernel calls (files, threads, timers, memory) | a thin shim over SDL3 / the C++ standard library |

XDK, CRT and Bink library code is **replaced, never decompiled**. Everything else needs source.

## The plan

### 1. Map the platform boundary *(done)*
- Every call from game code into XDK/kernel/D3D8/DirectSound (XbSymbolDatabase already identifies these): that list is the port's shim surface.
- Subsystem map for render setup, camera, HUD, game loop and timestep ([task 07](tasks/07-subsystem-map.md)). It sets the farm's priority order.
- *Done:* [`platform-boundary.md`](platform-boundary.md) (182 platform functions; four seams plus 8 leak functions contain every platform call), [`subsystems.md`](subsystems.md) (QoL locations), and the port priority list (2,011 functions, seams first; `tools/platform_map.py --priority` writes `build/farm/priority.txt`).

### 2. Shared headers and real types *(highest leverage)*
- One definition per class, replacing per-function stubs ([task 02](tasks/02-rtti-headers.md)). RTTI gives names, inheritance and vtables; field layouts come from usage across functions.
- Recompile every match against the shared headers; it must still match. This catches field-offset disagreements.
- This is a prerequisite for both the port (64-bit layouts depend on real types) and for large functions (they fail on layout far more than on logic).

### 3. Complete source coverage *(done 2026-10-19)*
Every game function (all but 0x0035c5b0, which is data) has a verified source: a `matches` or `equivalent` block in the merged tree (until the flip, a file in `matches/` or `equivalent/`). What remains is upgrading equivalents to matches where cheap and readability rewrites.

Every game function gets compilable C++ at one of three levels:

| Level | Meaning | How it's proven | Where it goes |
|---|---|---|---|
| **matched** | byte-identical codegen, references verified | `compare.py` + `verify_relocs.py` | a `: matches` block in its TU (until the flip, `matches/`) |
| **equivalent** | different bytes, same behaviour | differential execution against the original (see [task 09](tasks/09-equivalent-decomp.md)) | an `: equivalent` block (until the flip, `equivalent/`) |
| **draft** | compiles against shared headers, not yet proven | — | (none left: every function is proven; drafts were `equivalent/` files with `// STATUS: draft`) |

- Small functions: keep matching. It's cheap (under a cent each) and the proof is free.
- Large functions: stop paying for byte-matches. The farm writes equivalent code and checks behaviour instead ([task 09](tasks/09-equivalent-decomp.md)). A later pass can still upgrade them to matched.
- Order by subsystem, not size: the seams in the table above, then the step-1 priority list, then everything else.

### 4. Data and the source tree
- Globals, constant tables, float pools, vtables and strings (`.rdata`/`.data`/`.bss`) as source. *Started 2026-10-16:* every byte inventoried in `config/data.json`, 18,832 items emitted as per-object data TUs and byte-verified, vtables/RTTI left to the compiler; *Wired 2026-10-16:* 2,417 sources (861 matches/, 1,556 equivalent/) include `include/decls/data/` instead of declaring `DAT_` globals, each rewrite verified; 4,028 tree references to data resolve by name (was 260). See [data.md](data.md).
- Translation-unit recovery ([task 05](tasks/05-split-recovery.md)) turns per-function files into a real source tree. Link order survives: the classes RTTI names form only 1.74 contiguous runs each in address order. Files are named after their dominant class, with one directory per namespace. The tree gets two builds: MSVC under wibo re-verifying every function, and clang for the port. See [shipping.md §1](shipping.md#1-the-source-tree-roadmap-steps-2-and-4) for the scaffold.

### 5. Hybrid build in xemu: the integration test *(test harness done; function patching retired 2026-11-10)*
*Historical.* Recording sessions on the hook-only XBE, deterministic replay, checkpoints against the original and trace replay are done and still used. Patching our functions into the XBE (and its bisect) was retired at the merge-once flip; the Wine build's replay gate (`tools/ckpt_gate.py`, play3 to 60,000 frames) is the end-to-end check now. The plan as written:
- Patch our compiled functions into the original XBE and run it in xemu ([task 06](tasks/06-hybrid-patch-build.md)).
- It's the end-to-end check for equivalent code (play, or replay recorded input, and compare against the original) and the first place QoL patches ship: widescreen, FOV, 60 fps.
- Test plan ([task 10](tasks/10-hybrid-test-plan.md)): deterministic input replays compared checkpoint by checkpoint against the original, automatic bisection to the guilty function, and real captured inputs fed back to `tools/equiv.py`. The same suite later checks the native builds.
- The hybrid ISO is an internal test vehicle, never a release: players can already run the original in xemu. Only the native port (step 8) ships.

### 6. Wine build, then native builds *(Wine build done; 64-bit native shelved 2026-11-22, D221; the wasm32 build took its place)*
Status 2026-11-11: the Wine build is the development and verification build: it plays into the first mission ([wine-play.md](wine-play.md)) and every change to shared code is proven by a control/proof pair replaying play3 to frame 60,000 ([compute.md](compute.md#wine-builds)). The 64-bit builds (steps 2-3 below) compile every tree and data TU and link for arm64 macOS, x86-64 Linux and arm64 Android with about 22,100 names still stubbed per target; start-up is being brought up batch by batch ([native-build.md](native-build.md), [native-unbound-plan.md](native-unbound-plan.md), [native-mac.md](native-mac.md)). Earlier status, 2026-10-21: the tree compiles and strict-links under clang as an i686 image that runs under Wine through start-up, the boot movies, the front end and the first level, on the SDL3 platform layer (`src/platform/sdl/`) and the pddi/bgfx backend. The hybrid's recorded session replays natively with checkpoints matching the original's through frame 840 at the last write-up (deterministic with lockstep drive I/O; replays run as queue jobs on three machines), and the renderer draws the sky and scene, still unlike the original's frames. Not yet playable. x87-to-SSE/NEON float drift is studied in [wine-float.md](wine-float.md); the 64-bit probe is in wine-build.md. See [wine-build.md](wine-build.md), [wine-float.md](wine-float.md), [graphics-backend.md](graphics-backend.md), [wine-movies.md](wine-movies.md), [wine-audio-input.md](wine-audio-input.md), [wine-files-saves.md](wine-files-saves.md), [wine-replay.md](wine-replay.md).

1. **x86-32 host build first** (Linux or Windows, clang): same pointer size and calling conventions as the Xbox, so the only new variable is the platform layer. Shim XAPI/kernel, implement the `pddi`, input, audio and movie backends. The radcore file shim reads loose files from `mods/` before the RCFs. Prior art for the input and audio backends: [jsrf-recomp](platform-boundary.md#prior-art-for-the-backends-jsrf-recomp-reviewed-2026-10-12).
2. **64-bit clean-up**: pointer-size assumptions in structs, especially anything loaded from disk (`.p3d` chunk loaders, save data) and any code that stores pointers in `int`s.
3. **x86-64 (SteamOS), arm64 (macOS) and arm64 (Android handhelds)** builds. Watch x87 → SSE/NEON float differences in physics and animation; replays from step 5 catch drift.

### 7. Make it better
*In the apps' remastered mode since 2026-11 (widescreen, 60/120 fps display, renderer options, texture packs, co-op; [wasm-port.md](wasm-port.md) "The macOS app").* The original list:
- Widescreen (projection and HUD layout), FOV slider, camera options.
- Unlocked frame rate: needs the game loop and timestep code (physics and animation are usually tied to frame time).
- Native high resolution, MSAA, anisotropic filtering, draw distance and LOD bias.
- Skip intros, faster loading, controller remapping, rumble options.
- Assets: `.rcf` and `.p3d` tools are done ([task 03](tasks/03-rcf-tool.md), [task 04](tasks/04-p3d-reader.md)). HD texture packs go through texture replacement by hash in the renderer (`mods/textures/<hash>.png`, as in Dolphin); models need a `.p3d` writer and a Blender export path. See [shipping.md §5](shipping.md#5-modding-textures-models-levels-roadmap-steps-6-and-7).

### 8. Ship
*The apps are built under build/, unsigned and never published (user, D190); the items below are the plan.*
- Code only, never game data. On first run the app asks for the player's ISO or folder, checks the XBE hash, and extracts the data locally.
- macOS: an arm64 `.app`, signed and notarized (Developer ID) to avoid Gatekeeper warnings.
- Linux / Steam Deck: an AppImage or Flatpak; "Add to Steam" for Game Mode, with SDL input so Steam Input works. Windows is not a supported target (decided 2026-10-24); the 32-bit Wine build stays as a development and verification vehicle.
- Details: [shipping.md](shipping.md).

## Status of the old plan
The previous roadmap ended in a SHA-1-identical relink before any port work. That's now optional: matching continues where it's cheap, reference verification ([task 01](tasks/01-reference-verification.md)) is done, and the relink can happen later if anyone wants it.
