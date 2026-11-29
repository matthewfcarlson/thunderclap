# Foliage wind (the app's Foliage Wind option)

wsway1, 2026-11-28 (D255 item 6: "trees and foliage sway in the wind, using the same approach as the grass"). A
remastered-edition picture option of the wasm app's runner (run/app/foliage.cpp, shaders rm_wind.sh with the _wind
vertex shaders), an rm pass (rm_pass.h, wr2). Output only: nothing reads or writes the module's memory, and play3's
checkpoint records are the same with the row on or off.

| row | values (faithful first) | remastered default | Quality index |
|---|---|---|---|
| `foliage_wind` Foliage Wind | Off (Original), On | On | rm::kFoliageWind = 36 |

The row borrows hdr's choice strings (fe_options.c `k_borrow`): it adds one string, its label. Quality presets
(docs/performance.md 3.1): off in Handheld Battery, on in Performance, Quality and Desktop.

## 1. The game's trees and bushes

- **Trees** are fixed-function draws with two-sided lighting (vertex program 6, `vs_vp_ff2s`; whulk1): opaque,
  alpha-tested buffer draws of the world pass. A tree is several prim buffers under one modelview: play3's park trees
  (f24,000, f36,000) are three draws each (a crown 3.3..9.0 units up, a trunk -0.2..8.3, the tree grate at 0), the same
  three buffers for every tree of that model and one texture atlas for all three (green 0.11 / 0.15 / 0.08 with 33%
  holes, or the red-leaved variant 0.20 / 0.11 / 0.11); the big olive trees (0.20 / 0.19 / 0.11, up to 13.8 units) and
  teal shrubs (0.09 / 0.22 / 0.18, 60% holes) likewise.
- **Vertex program 6 is not only foliage.** Most of play3's two-sided draws are fences, wire, poles, scaffolds, signs, a
  green traffic-signal arm and a green dumpster (`HULK_WIND_LOG=3` lists every candidate buffer with its texture's
  colour, holes and box). A model sways only when one of its draws' stage-0 texture is **leafy**: at least 10% of its
  texels cut out by the alpha test (alpha < 128) and, over the kept texels' mean colour, green (g >= 0.9 r, g > 1.08 b,
  saturation > 0.12) or a red crown (r > 1.6 g, r > 1.4 b, saturation > 0.35). Grey, blue and brown textures (fences,
  metal, a brown lattice at 1.4 r/g) and solid ones (the signal arm and dumpster have no holes) stay still. The colour
  is sampled from each texture's level 0 as the game writes it (a 32 x 32 grid of texels or decoded BC blocks), on the
  runner's thread at upload. A trunk takes its crown's verdict (one model).
- **Bushes baked into the world.** The desert's sagebrush (dry olive 0.40 / 0.38 / 0.18, 44% holes) is plain fixed
  function (vertex program 0, shader kind 0) in **world-space buffers** that hold many bushes across a hillside (boxes
  ~100 units wide, 30 high): there is no foot to bend from. Such buffers (drawn with the frame's view as their modelview,
  or a box centred more than 64 units from its origin or larger than 40 units) only **rustle**: every vertex takes the
  flutter and 0.4 of a small sway (a centimetre or two), each by its own world place. Rooms' own world shaders (kinds
  1/2) are never candidates.

## 2. The bend

A swaying draw takes the lighting pass's per-pixel program with the `_wind` vertex shader (`vs_px_ff_wind`: vs_px_ff.sh
with `PX_WIND`), whatever the Lighting and Shadows rows say (the faithful vertex shader cannot bend it; with Lighting
Per-Vertex the tree is lit per pixel, which at its vertices is the same light). rm_wind.sh bends the vertex in the draw's
**object space** before the faithful transform:

    h    = clamp((p . up - foot) / height, 0, 1)              (0 at the trunk's foot, 1 at the crown's top)
    p   += top * h^2 * (1 + branch * sin(1.9 t + place . k))  (a stiff trunk, a supple top; the crown's parts lag)
         + flutter * h * (sin(6.7 t + ph), 0.6 sin(8.3 t + ...), sin(5.9 t + ...))   (ph by the vertex's world place)

`up` (the world's up in object space), `foot` and `height` come from the model's box: the union of the boxes of the
buffers drawn under one modelview in a row (foliage.cpp `member`; learnt as frames are drawn, a buffer keeps the union of
every group it was in), projected on `up`, so a trunk and its crown bend about one foot. Working in object space means
every pass that draws the same draw with the same constants puts the vertex in the same place.

## 3. The wind (per draw, on the CPU)

From the display clock (`interp_display_time()`: a still picture is the same at 30, 60 and 120 fps) and the tree's
world place (its modelview's origin through the inverse of the frame's view, taken from a room draw):

- a steady direction (35 degrees from +x towards +z) that wanders +-9 degrees over minutes;
- gusts that run along it across the city: `g = 0.5 + 0.3 sin(0.045 along - 0.55 t) + 0.2 sin(0.11 along + 0.07 across
  - 1.3 t + 1.7)`, smoothed to 0..1, so neighbouring trees lean together as a gust passes;
- each tree's sway: `k = 0.025 x height (clamped to 2..14 units: bushes sway as a 2-unit plant) x (0.35 + 0.65 g)` in the wind's direction times
  `0.6 + 0.4 sin(w t + phase)` plus a third of that across it at 1.31 w; `w = 2.2 / sqrt(height / 3)` rad/s (0.8..3: tall
  trees sway slower), `phase` a smooth function of the place (never a hash of a rounded place: the place moves a
  little with the frame's view);
- the leaves' flutter: 0.02 x (0.5 + g) world units at the top;
- blasts: when the camera's heavy shake rises (lens.cpp's impact from gfx/lens.c's shake word: heavy landings, throws,
  explosions), a blast at the Hulk's place (his skin draw, texture ordinal 1209, its first bone, into world space): each
  tree within 32 units (full within 6) is pushed away from him by `0.08 x height (at most 8) x impact x e^(-1.5 age) x
  sin(5 age)` (out in ~0.3 s, springing back over ~2 s) and flutters harder. Up to 4 blasts, each for 5 s.

The result goes to the shader as three vec4s (`u_rmWind`): the up and foot, the top's displacement and 1/height (object
units), and the flutter, the time, the scale and the branch share. A draw that does not sway (row off, A/B off turn,
unknown bounds) binds zeros, which leave the vertex where it was.

## 4. Passes that see the same tree

- **Shadows** (shadows.cpp): a swaying caster takes `vs_rm_cast_ff_wind` (PX_CAST + PX_WIND) and the same uniforms:
  the shadows stay attached.
- **Reflections' G-buffer** (ssr.cpp): `vs_px_ff_wind` with fs_rm_ssrmask.
- **TAA's motion vectors** (taa.cpp): `vs_rm_vel_ff_wind` bends the vertex with this frame's uniforms and, for the last
  presented frame's position, with `u_rmWindPrev` (the same tree at the last frame's display time), so a swaying crown
  carries its own motion and TAA does not smear it.
- Ambient occlusion, contact shadows, light shafts and the reflections' trace read the scene's depth, which is already
  bent. The HUD tail (whud1) binds through the lighting pass's draw hook as before.
- Not bent: the far field's copies (beyond the draw distance, where the sway is under a pixel).

## 5. Checks, cost, not done

All on the queue, app 112959 (mac2) at 517105de1 + this, every remastered default pinned (`quality_preset=4`), 4:3:

- **Game state.** play3 to 60,000 (null renderer), candidate 112959 against control 112960 (HEAD): records identical
  (112967). The Metal runs with the row on (112959) and off (112965) have byte-identical records over their common
  9,568 lines.
- **Pictures** (1280x960, build/wsway1/png, never committed): before/after at f9,600 (desert), f24,000 (city trees) and
  f36,000 (park), with |on - off| x4: the crowns move by up to 4 px at 1280x960 (a block match of the f36,000 crown),
  the trunks' feet and the tree grates by 0, and the lamp posts, fences, poles and signs not at all. Runs with the
  sway exaggerated (`HULK_WIND=0.25,0.15,35,0.3`, 112944) show the crowns' shadows on the lawn moving with them, the
  desert's bushes (rustle) moving and the fences still (before the leaves' test, 112903, the desert's fence posts swayed).
- **Display rates.** The sway is a function of `interp_display_time()` and the tree's place only: consecutive presents
  at 60 fps (`HULK_DISPLAY_FPS=60`, 112905, f36,000-36,008) are continuous, no jumps or tearing.
- **Bindings.** `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2` over play3 to 36,100: 0 unbound samplers in 242 reports (~61 M
  runner draws); the _wind shaders declare no samplers. tests/test_rm_bind.py passes.
- **Cost** (`HULK_WIND_AB=6`, metal-ab 112976, 1280x960, bgfx timer): GPU 2.651 -> 2.654 ms, render thread 0.846 ->
  0.854 ms over play3 to 36,100; on the windows with trees drawn (> 20 swaying binds a frame) +0.008 ms GPU and +0.012
  ms render thread, the A/B noise. The per-draw CPU work is a 3x3 inverse and a few sines.

Not done:

- Bushes baked into world-space buffers (the desert's sagebrush) only rustle: bending them about their own feet needs
  a per-vertex anchor (a runner copy of the buffer with each card's foot), which the sink's buffers do not carry.
- Room geometry drawn by the rooms' world shaders (kinds 1/2) never sways.
- The grass's pushers (grass.cpp) were the vertex program 6 draws' origins, trees and fences (whulk1); since wpol2
  they are the skinned characters and cars (docs/grass.md), and trees push nothing.
- The blasts follow lens.cpp's heavy-shake level (> 0.4 units of camera shake); a landing with a light shake moves no
  tree.

Knobs: `HULK_WIND=bendShare,flutter,directionDeg,blastShare,leafSaturation` (0.025, 0.02, 35, 0.08, 0.12),
`HULK_WIND_LOG=1` (every 300 presented frames: swaying binds, buffers known, blasts), `2` (each blast), `3` (each
candidate buffer with its texture's colour, holes, box and verdict), `HULK_WIND_AB=N` (cost turns).
