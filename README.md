# The Incredible Hulk: Ultimate Destruction, decompiled and remastered

This project rebuilds *The Incredible Hulk: Ultimate Destruction* (Xbox, 2005) from source and runs it natively on
**arm64 macOS**, **x86-64 Linux (SteamOS and other Linux handhelds)** and **arm64 Android handhelds**. One source tree
gives two editions of the game:

- **The faithful edition** is the 2005 game as it shipped. Every one of the game's 27,436 functions has C++ source that
  either compiles to the original's exact bytes with the original compiler, or is proven to behave the same.
- **The remastered edition** asks what the game would be if it were made today: modern lighting and rendering,
  60 and 120 fps, widescreen, online co-op for up to three Hulks, new moves, more life in the city, and more. Every
  addition is an option, and switching the remaster off gives back the original game.

**This repository contains no game code, data or assets.** You need your own copy of the game disc: every build step
reads the game's files from your disc, and everything generated from them stays on your machine. The repository holds
source only, never built programs: you build each platform yourself from this source and your own disc
([Building it yourself](#building-it-yourself)).

> **About screenshots.** There are no screenshots or videos in this repository, because it never carries anything
> derived from the game. Places where before/after pictures would go are marked in this file; how to show them is
> still being decided.

<!-- media: hero.png (faithful | remastered, night downtown street, side by side) -->

## Contents

- [Two editions](#two-editions)
- [What the remaster adds](#what-the-remaster-adds)
- [How the game is kept honest](#how-the-game-is-kept-honest)
- [How it runs](#how-it-runs)
- [Status](#status)
- [Building it yourself](#building-it-yourself)
- [Working on the code](#working-on-the-code)
- [Clean room](#clean-room)

## Two editions

**Faithful.** The game as it shipped, from verified source. "Verified" means one of two things for each function:

- *Matched*: compiled with the original compiler (Microsoft Visual C++ 7.1, run through
  [wibo](https://github.com/decompals/wibo)), it gives the original's bytes, and every reference points at the right
  symbol.
- *Proven equivalent*: the bytes differ, but the function was run side by side with the original on thousands of
  generated inputs and behaved the same every time ([`docs/equivalence.md`](docs/equivalence.md)).

The faithful edition is not an emulation: it is the game's own logic compiled for a new machine, with the Xbox's
platform (graphics, sound, input, files, movies) reimplemented underneath it.

**Remastered.** One switch in the game's own options menu (*Gameplay Options > Remastered Edition*) turns the remaster
on; each feature then has its own row in *Video Options* or *Gameplay Options*, so it can be tuned or turned off. Most
picture features change only what is drawn: the game underneath runs exactly as the faithful edition does. A few
(widescreen, field of view, draw distance) touch what the game computes and are fixed for a session, so co-op players
agree. Gameplay features (co-op, moves, density, breakable buildings) change the game on purpose and are tested on
their own terms.

## What the remaster adds

Each row links to the design note that explains how it works, what it costs and how it was checked.

<!-- media: compare-grid.png (six faithful | remastered pairs: desert, night street, rain, harbour, fire, park) -->

### Picture

| Feature | What it does | Notes |
|---|---|---|
| Per-pixel lighting and dynamic lights | Smooth lighting instead of per-vertex; health orbs, fires and explosions light their surroundings | [`lighting.md`](docs/lighting.md) |
| Character lighting | Key light, rim and sky light on the Hulk and other characters | [`lighting.md`](docs/lighting.md) |
| Sun shadows, contact shadows, bounce light | Real shadows from the sun or the night's key light; small-scale contact darkening and coloured bounce | [`hdr-shadows.md`](docs/hdr-shadows.md) |
| Ambient occlusion | Soft darkening in corners and where objects meet the ground | [`hdr-shadows.md`](docs/hdr-shadows.md) |
| HDR, colour grade, HDR output | High dynamic range lighting with a tone map, Natural or Cinematic grades, and extended-range output on HDR displays (macOS) | [`hdr-shadows.md`](docs/hdr-shadows.md), [`look.md`](docs/look.md) |
| Reflections | Screen-space reflections on wet streets, water and glass | [`reflections.md`](docs/reflections.md) |
| Window interiors | Building windows show rooms behind the glass, some lit at night | [`look.md`](docs/look.md) |
| Night lights and atmosphere | Street lamps, shop fronts and car headlights light the city at night; sky and aerial haze | [`night.md`](docs/night.md) |
| Light shafts | Sunlight and lamp light scattered through the air, with shadowed shafts | [`light-shafts.md`](docs/light-shafts.md) |
| Weather | Occasional rain, wet streets and puddles that build up and dry over minutes | [`weather.md`](docs/weather.md) |
| Water | A reworked sea surface over the game's own reflection layer | [`water.md`](docs/water.md) |
| Grass and foliage wind | Grass blades on grassy ground; trees and plants sway in the wind | [`grass.md`](docs/grass.md), [`foliage.md`](docs/foliage.md) |
| Soft particles | Smoke and dust that blend into the scene instead of cutting through it, lit by the sun and nearby lights | [`particles.md`](docs/particles.md) |
| Extra debris and lasting decals | Chunks and dust where the Hulk smashes things; cracks and scorch marks that stay until the mission ends instead of being recycled | [`destruction.md`](docs/destruction.md) |
| Draw distance, fog and far field | The city drawn further out with less fog; an experimental layer draws unloaded districts in the distance | [`far-field.md`](docs/far-field.md), [`wasm-port.md`](docs/wasm-port.md#aspect-ratio-hud-frame-draw-distance-and-fog-wvid1-d234--d235) |
| Lens effects and motion blur | Cutscene depth of field, lens flare, subtle motion blur; optional vignette, film grain and chromatic aberration | [`hdr-shadows.md`](docs/hdr-shadows.md#lens-effects-lenscpp) |
| Resolution, anti-aliasing, upscaling | Render resolutions up to 4K, full mip chains and 16x anisotropic filtering, TAA or MSAA, FSR 1 or MetalFX upscaling, the HUD drawn at display resolution | [`performance.md`](docs/performance.md) |
| 60 and 120 fps | Extra frames drawn between the game's updates, so the game itself plays exactly as at 30 | [`wasm-port.md`](docs/wasm-port.md#display-rates-by-interpolation-fps2-d228a) |
| Widescreen | 16:9, 16:10, 21:9 or the display's shape, with the HUD at the screen's edges | [`wasm-port.md`](docs/wasm-port.md#aspect-ratio-hud-frame-draw-distance-and-fog-wvid1-d234--d235) |
| Texture packs | Higher-resolution textures from community packs you supply | [`texture-packs.md`](docs/texture-packs.md) |

<!-- media: police-street.png (faithful | remastered: lighting, window interiors, reflections) -->
<!-- media: rain-street.mp4 (faithful | remastered in the rain, night street, 4 s) -->
<!-- media: harbour-water.png (faithful | remastered) -->
<!-- media: widescreen-desert.png (the remaster at 16:9) -->

### Play

| Feature | What it does | Notes |
|---|---|---|
| Online co-op | Up to three Hulks in one game: the host's world, friends join it live from the menu with a room code; rollback netcode keeps local play responsive | [`multiplayer.md`](docs/multiplayer.md) |
| Skins | Each co-op player picks a skin; the comic books you collect unlock skins that apply at once | [`multiplayer.md`](docs/multiplayer.md#20-skins-each-players-own-and-comic-skins-wskin1-d248--d250-2026-11-27) |
| Traversal moves | New store moves to cross the city faster: Charge Sprint, Mega Leap, Wall Fling, Air Control | [`traversal.md`](docs/traversal.md) |
| Density and military response | More cars, pedestrians and soldiers in the city | [`density.md`](docs/density.md) |
| Breakable buildings (experimental) | Buildings take holes and collapse into rubble; missions protect the buildings they need. A developer option for now | [`destructible-buildings.md`](docs/destructible-buildings.md) |
| Tutorial skip | A marked spot at the start of each tutorial mission finishes it | [`wasm-port.md`](docs/wasm-port.md#tutorial-skip-wskip1) |

<!-- media: fight-debris.mp4 (faithful | remastered: a street fight with fire, debris and dust, 4 s) -->
<!-- media: building-collapse.mp4 (the remaster with Breakable Buildings, 4 s; no faithful twin: the option changes the game) -->

### Feel and comfort

| Feature | What it does | Notes |
|---|---|---|
| Photo mode | Freeze the game, fly a free camera, set the lens and filters, and take pictures | [`photo-mode.md`](docs/photo-mode.md) |
| Field of view and camera shake | A wider view in play; shake reduced or off | [`look.md`](docs/look.md#8-field-of-view-and-camera-shake-wcam1-video-options--field-of-view-camera-shake) |
| Rumble | The game's own rumble, or Enhanced with effects for what the Hulk does and feels | [`rumble.md`](docs/rumble.md) |
| Spatial audio | Binaural sound for headphones, or distance and behind filtering for speakers | [`audio.md`](docs/audio.md) |
| Interface | Tighter text spacing, brief button prompts, held-button movie skipping | [`wasm-port.md`](docs/wasm-port.md) |
| Quality presets | Handheld Battery, Handheld Performance, Handheld Quality and Desktop, chosen for the platform on first run | [`performance.md`](docs/performance.md#31-quality-presets-wperf3-d255) |

<!-- media: photo-mode.png (the photo mode's help and a photo) -->

The Desktop preset is budgeted at 12 ms of GPU time a frame at 1280x960 (60 fps) on an Apple M3 MacBook Air; what each
option costs on each preset is measured in [`performance.md`](docs/performance.md).

## How the game is kept honest

Every change, faithful or remastered, is checked against the original game.

- **Reference recordings.** *play3* is a recorded play session of the original game, made in the
  [xemu](https://xemu.app) emulator: about 56,500 frames through the desert tutorial and the first city missions at
  night. Replayed in the original, it gives checkpoint records: hashes of the game's state (random number generator,
  camera, clock, actors, particles and more) every 30 frames. Our builds replay the same input and are compared with
  those records; the faithful edition matches them at every checkpoint apart from a few short, known transients
  ([`docs/checkpoints.md`](docs/checkpoints.md), [`docs/wine-replay.md`](docs/wine-replay.md)).
- **Picture features change pictures only.** A renderer option is checked by replaying play3 with it on: the
  checkpoint records must stay byte-identical to a run with it off.
- **Gameplay features are tested on their own terms**: with them off, play3's records are unchanged; with them on,
  determinism and rollback tests and longer recorded sessions past play3 ([`docs/playthrough.md`](docs/playthrough.md)).
- **Same results on every platform.** The macOS, Linux and Android builds give byte-identical play3 records, which is
  what lets players on different platforms share a co-op game.
- **Rollback is tested.** Co-op rewinds and replays frames when a remote player's input arrives late. Tests roll back
  and resimulate at every frame of long stretches and require identical game state each time
  ([`docs/multiplayer.md`](docs/multiplayer.md#21-a-30-frame-rollback-ring-wroll2-d253-2026-11-28)).
- **Source proofs.** Every matched function still compiles to the original bytes, and an edited equivalent function
  needs a fresh proof before it lands ([`docs/equivalence.md`](docs/equivalence.md), [`CLAUDE.md`](CLAUDE.md)).

## How it runs

The game's source is compiled to a 32-bit WebAssembly module, which keeps every structure at its original 32-bit
layout, then translated to C with [wasm2c](https://github.com/WebAssembly/wabt) and compiled natively for each
platform. It does not run in a browser. Around it, a native *runner* provides the window, graphics (bgfx on Metal or
Vulkan), sound, controllers, movies (decoded by FFmpeg, loaded at run time) and the remaster's renderer passes
([`docs/wasm-port.md`](docs/wasm-port.md)).

| Platform | Graphics | Notes |
|---|---|---|
| macOS (Apple silicon) | Metal | The main development target; an app bundle ([`wasm-port.md`](docs/wasm-port.md#the-macos-app-wapp1-d190-design)) |
| Linux x86-64 (SteamOS and other Linux handhelds) | Vulkan | One self-contained folder ([`wasm-port.md`](docs/wasm-port.md#the-linux-app-wlinux1)) |
| Android (arm64 handhelds with built-in controls) | Vulkan, OpenGL ES fallback | Gamepad only ([`wasm-port.md`](docs/wasm-port.md#the-android-app-wand1)) |

The game reads your disc as a folder, an `.iso` or a compressed disc pack; saves and settings live in the app's own
folder. Windows is not a target. Two other builds exist for development: the *Wine build* (the source compiled as a
32-bit Windows program and run under Wine, used to verify shared changes,
[`docs/wine-build.md`](docs/wine-build.md)) and the 64-bit native builds, which compile and link for all three
targets but are shelved in favour of the WebAssembly route ([`docs/native-build.md`](docs/native-build.md)).

## Status

<!-- status -->
| | Functions | Bytes |
|---|---|---|
| Game code (`.text`, excluding XDK/CRT/Bink) | 27,437 | 2.73 MB |
| Byte-matched (`: matches` blocks) | 22,743 (82.9%) | 1018 KB (37.3%) |
| Proven equivalent (`: equivalent` blocks) | 4,693 (17.1%) | 1709 KB (62.7%) |
| **Verified source, total** | 27,436 (100.0%) | 2727 KB (**100.0%**) |
<!-- /status -->

![Treemap of game code in address order, one box per function sized by its bytes: blue is byte-matched, green is proven equivalent, grey is not yet verified](docs/progress-map.svg)

Bytes are the honest metric (most matches are small functions). The one address without a block, 0x0035c5b0, is 304
bytes of data, not a function. XDK, CRT, D3D and Bink library code is not counted: it is reimplemented, not
decompiled.

- **Source:** one merged tree (`src/`) holds every game function, one translation unit per recovered object file
  ([`docs/merge-once.md`](docs/merge-once.md)). Data is inventoried and regenerated from your XBE
  ([`docs/data.md`](docs/data.md)); class headers come from RTTI ([`docs/headers.md`](docs/headers.md)).
- **The apps** play the game on macOS, Linux and Android, faithful or remastered
  ([`docs/wasm-port.md`](docs/wasm-port.md)).
- **The remaster** is under active development; the design notes linked above say what is done and what is open.
  The overall design is in [`docs/remaster.md`](docs/remaster.md); the original plan is
  [`docs/roadmap.md`](docs/roadmap.md).

## Building it yourself

Nothing built is ever committed or offered for download: every program is built from this source on your own machine,
and it reads the game from your own disc. The build needs macOS on Apple silicon (the Linux and Android apps are
cross-built from the same module), Python 3.12+ (a venv at `build/venv`), Node 22+, Homebrew LLVM, Emscripten and
wabt; details in [`docs/toolchain.md`](docs/toolchain.md) and [`docs/wasm-port.md`](docs/wasm-port.md).

**1. Your disc and the verification tools.**

```sh
xdvdfs unpack <your-iso> isos/extracted                     # your own disc (cargo install xdvdfs-cli)
tools/pull_compiler.py win32/msvc7.1 build/compilers/msvc7.1  # MSVC 7.1, run through wibo
tools/setup_ghidra.sh                                       # Ghidra, the XBE loader, RTTI import
build/venv/bin/python tools/data_inventory.py && build/venv/bin/python tools/data_gen.py   # data TUs from your XBE
build/venv/bin/python tools/compare.py src/game/hulkfight/unk_0185f0.cpp 0x18b40         # smoke test: prints MATCH
```

**2. The apps.** Run Python tools with `build/venv/bin/python` from the repo root.

| Target | Steps | Docs |
|---|---|---|
| Third-party libraries | `tools/wine_gfx.py fetch` / `build` / `shaderc` / `shaders` (bgfx and the renderer's shaders), `tools/wasm_app.py sdl` (SDL3) | [`graphics-backend.md`](docs/graphics-backend.md), [`wasm-port.md`](docs/wasm-port.md) |
| The module's inputs (a tree snapshot and binding map of one commit) | `tools/wasm_inputs.py local --rev HEAD`, then export the `HULK_WASM_SNAP` / `HULK_WASM_BINDINGS` it prints | [`wasm-port.md`](docs/wasm-port.md) |
| macOS app | `tools/wasm_app.py build`, then `bundle --out build/<you>/Hulk.app` | [`wasm-port.md`](docs/wasm-port.md#the-macos-app-wapp1-d190-design) |
| Linux app | `tools/wasm_linux.py prep` / `pack` on the Mac; `sdl` / `bgfx` / `build` in a Linux container; `bundle` | [`wasm-port.md`](docs/wasm-port.md#the-linux-app-wlinux1) |
| Android app | `tools/wasm_android.py bgfx` / `build --wasm-dir DIR` / `apk` | [`wasm-port.md`](docs/wasm-port.md#the-android-app-wand1) |
| Your disc as one file (optional) | `tools/disc_pack.py build SRC OUT` | [`wasm-port.md`](docs/wasm-port.md#disc-sources-folder-iso-disc-pack-wpkg1-d237) |

The first launch asks where your disc is (an extracted folder, an `.iso` or a disc pack) and remembers it.

**3. Checking a build.**

| What | How | Docs |
|---|---|---|
| Replay play3 and compare its checkpoint records | `tools/native_replay.py run` / `check` | [`wasm-port.md`](docs/wasm-port.md#replays-play3-against-the-reference-checkpoints) |
| App builds and tests on the shared job queue | `tools/wasm_build_job.py submit` / `test` | [`compute.md`](docs/compute.md) |
| The Wine build (verification) | `tools/wine_build_job.py submit` / `wait` | [`wine-build.md`](docs/wine-build.md) |
| Unpack RCF archives, read P3D files | `tools/rcf.py`, `tools/p3d.py` | [`docs/formats/`](docs/formats/) |

Heavy jobs go through a shared queue (`tools/jobq.py`, [`docs/compute.md`](docs/compute.md)).

## Working on the code

```sh
tools/packet.py show 0xADDR                                    # asm, Ghidra hint, referenced data
tools/compare.py src/.../TU.cpp 0xADDR                         # MATCH, or an aligned diff against the XBE
tools/verify_relocs.py src/.../TU.cpp --addr 0xADDR --json     # every reference hits the right symbol
tools/equiv.py src/.../TU.cpp 0xADDR --json [--wine | --x64]   # differential execution (proofs: --inputs 3000)
tools/tree_tu.py check src/.../TU.cpp --relocs                 # every function of a TU
tools/progress.py --readme                                     # regenerate the status table above
```

A function is a block `// 0xADDR NAME (SIZE B): matches|equivalent` in its TU. A `matches` block must still compile to
the original's bytes with correct references; an edited `equivalent` block needs a fresh proof
([`docs/equivalence.md`](docs/equivalence.md)). Remaster code lives mostly in the port's platform layer
(`src/platform/wasm/`), behind settings rows and hooks; where it changes game source, it does so only in the port
builds, so the original compiler still sees the verified source
([`docs/remaster.md`](docs/remaster.md)). Contributor and agent rules are in [`CLAUDE.md`](CLAUDE.md).

| Path | What |
|---|---|
| `src/game/`, `src/engine/`, `src/platform/xbox/` | the game: one TU per recovered object, a block per function |
| `src/platform/wasm/` | the port's host: the module's platform code (`host/`), the remaster's game-side features (`gfx/`), the native runner and renderer passes (`run/`), Android (`android/`) |
| `src/platform/sdl/` | the SDL3 platform layer: XDK/CRT shims, audio, input, files, movies, the pddi graphics front end |
| `include/` | shared headers: `gen/` (classes from RTTI), `decls/` (addresses, data), tree headers |
| `config/` | object splits and the data inventory (addresses and names only, no game bytes) |
| `tools/` | checkers, builds, the job queue, asset tools |
| `tests/` | checker regression cases, platform-layer and network tests |
| `hybrid/` | hooks for recording sessions in xemu |
| `net/worker/` | the co-op lobby service |
| `docs/` | design notes; [`docs/journal.md`](docs/journal.md) is the findings log |
| `build/`, `isos/` | local only, never committed: compilers, venv, your extracted disc, generated data |

More background:

- How it was done: recon from RTTI and link order, matching small functions at scale, proving the large ones
  equivalent, then merging everything into one tree ([`docs/journal.md`](docs/journal.md),
  [`docs/toolchain.md`](docs/toolchain.md), [`docs/prior-art.md`](docs/prior-art.md)).
- Platform boundary: what the game calls in the Xbox and how the port replaces it
  ([`docs/platform-boundary.md`](docs/platform-boundary.md), [`docs/graphics-backend.md`](docs/graphics-backend.md)).
- MSVC 7.1 matching recipes: [`docs/msvc71-pitfalls.md`](docs/msvc71-pitfalls.md).

## Clean room

No leaked source (e.g. the *Simpsons: Hit & Run* leak, which shares this engine) or leaked XDK material is used or
accepted. Microsoft and RAD library code (XDK, CRT, D3D, Bink) is reimplemented from its interfaces and the game's call
sites, never decompiled; Bink movies play through FFmpeg loaded at runtime. Remaster features use general techniques
only, never another game's or film's assets, shaders or art.
