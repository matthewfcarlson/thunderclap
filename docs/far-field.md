# The far-field layer (wr2, D236 item 4: design and prototype)

remaster.md 3.3 (4): beyond the rooms the game keeps loaded, the renderer draws the rest of the location itself,
straight from the player's disc, without the game knowing. This note is the design and the state of the prototype in
the macOS app (run/app/farfield.cpp, Video Options > Far Field: Off / On (Experimental); remastered default Off).

## Why it has to be the renderer's

- The game's streaming (`CWorldStreamManager`, remaster.md 3.4) decides which rooms are resident from the anchor's
  position and fires room load / unload events into ambients, trigger volumes and smart props. Loading more rooms
  through the game changes the simulation, so the far field never goes through it.
- World::Render 0x1c88f0 skips resident rooms beyond the draw distance (fade start 270, band 25; the app's Draw
  Distance sets 400 or 700 while it runs, wvid1), and the game keeps rooms resident only to about 390 units. Beyond
  that, today, there is sky.

## Data (counts from the player's disc; nothing is committed)

| location | rooms | triangles | room files |
|---|---|---|---|
| outskirts_dusk / _day | 188 / 181 | 300k / 295k | 29 MB |
| downtown_dusk / _night / _day | 128 / 128 / 56 | 209k / 187k / 99k | 25 / 25 / 12 MB |
| desert_tutorial_dusk | 27 | 44k | 4.5 MB |
| the other 9 | 3..18 | 2k..30k | < 3 MB |

Locations are 1,400 to 4,000 units across. Every room file (rooms.rcf `art\locations\<loc>\<prefix>_rNNN.p3d`) is in
world space; base textures are in districts.rcf (`<prefix>_district_N.p3d`), the rooms carry their own lightmaps
(docs/formats/p3d.md "Locations"). A whole location is at most 300k triangles: one draw of everything is cheap on
any target GPU; the cost is the number of draws (below).

## How the prototype works

All of it is an rm pass (rm_pass.h); the module's memory is never read or written.
1. **Index** (a worker thread, when the option is first turned on): every room file of rooms.rcf (read straight from
   the archive by its name table, docs/formats/rcf.md), every vertex position on a quarter-unit grid, hashed ->
   (location, room), sorted (all locations: 1.3 M positions, 0.2 s). Three findings shaped it:
   - the game splits a prim group into several prim buffers (33 to 139 vertices each in downtown), so whole groups
     cannot be keyed by their vertex count: 7 of 8 buffers never matched;
   - the positions the game hands the sink differ from the file's in the last bits ((x, 4.8e-06, z) for (x, 0, z)),
     hence the grid;
   - downtown day, dusk and night (and the tutorial and the outskirts) share most of their geometry, so a position
     names every location that has it, and the location is decided by votes.
2. **Match**: every prim buffer the game writes (`Pass::vertices`) is looked up by up to 8 of its vertices spread over
   the buffer; per location, the room at least half of them name is the buffer's. The location is the one most live
   room buffers belong to. In downtown about 1,600 of the game's buffers are rooms', and ~15% of its buffer draws a
   frame; the rest are props, cars, characters and effects. This answers remaster.md's open measurement (which rooms
   are resident and drawn) without reading game memory: the game draws 2 to 8 rooms a frame in downtown.
3. **Load** (a worker, per location): every room's prim groups (positions, vertex colours = the baked lighting, uv
   sets 0 and 1, strips turned into lists) and the textures their shaders name (TEX, TTEX). Most shaders are defined
   in the location's district files, not the rooms: those are read too. DDS payloads are uploaded as the game would
   upload them (rows as stored). Then merged (wperf3, "Draws" below): one vertex buffer, one 32-bit index buffer and
   texture arrays for the whole location, made between frames (downtown_night: 128 rooms, 187k triangles, 910
   textures, ~20 ms to parse and merge).
4. **Draw**: at the frame's first room draw in the world pass (the scene pass with the most room draws last frame:
   another scene pass draws rooms for the map), the far rooms are submitted just before it (`Pass::draw`, so it works
   for interpolated presents too) as copies of that draw's packet: the same constants, which for a room draw are the
   camera's transforms (rooms are in world space) and the fog, and the same combiner stages (frag[6..13]), drawn by
   the far field's program (vs_rm_far / fs_rm_far: the fixed-function vertex path and the faithful generic combiner,
   sampling texture arrays at stages 0 and 1). A far room is one none of whose buffers the game drew in the last two
   frames, with its bounds beyond (draw distance + 25) x 1.3 horizontally from the camera (1.3: downtown's height
   scaling of the distance).
- **bgfx's handle pools** (wlinux2): vertex buffers, index buffers and textures are 4,096 each and shared with the
  game (~1,000 of each at its peak). Downtown has ~6,750 prim groups: when each was a buffer pair, the far field took
  the rest of the pools and the game's later buffers were never made (the held car, the HUD's models, the minimap's
  disc, props and cars missing, on every renderer); wlinux2 then kept 1,536 of each pool for the game and made only the
  biggest groups (downtown ~1,500 of them), so most of the far city was missing. Merged (wperf3), a location takes one
  vertex buffer, one index buffer and its arrays (downtown ~31 textures): all of it is drawn, and the reserve stays.
- **Draws** (wperf3, D255; plan item 1). Each prim group was a draw (downtown night: ~370 a frame of the ~1,500 made).
  Now every texture a room group names is a layer of its (format, size, levels) class's texture array (at most 256
  layers, the minimum every renderer has; downtown_night: 910 textures in 31 arrays, all one level), each vertex
  carries its stage 0 and stage 1 layers (-1: no texture, white, as the sink's empty stage), and the whole location is
  one vertex buffer (40-byte vertices: position, colour, two uv sets, the layers; downtown_night 313k vertices, 12 MB)
  and one 32-bit index buffer. Indices are ordered by bucket (the stage 0 and stage 1 arrays; a group with one stage
  empty joins its other array's biggest bucket), then by room along a Hilbert curve over the location: a room's part
  of a bucket is one index range, and a frame's far rooms (everything outside one compact area around the camera)
  make a few runs in each bucket, one draw each (`DrawPacket::firstIndex`, the sink's app-only index offset). Downtown
  night: 6,706 room groups in 40 buckets, ~85 draws a frame (max ~155) by the loader's own statistics over every room
  as the camera; the outskirts 19 buckets, ~50. The template's other stages (2, 3) keep its 2D textures.
  Measured (metal-ab, mac2, play3 to 17,400, every remastered default pinned with TAA, `HULK_FARFIELD_AB=30`, quiet
  pair 112783, both builds on one host; 640x480): before 428 far draws a frame on average, GPU +0.078 ms, render
  thread +0.418 ms, main thread 0.109 ms; after 38 (95-140 in the night city's frames), GPU +0.021 ms, render thread
  +0.015 ms, main thread 0.008 ms, with the whole location drawn instead of ~1,150 of its 6,706 groups. Pictures
  (112758, Metal, the night city at 15,200-17,300): identical but for the skyline, where groups the pools left out
  before now stand (the bridge and the lit blocks across the water at 17,300); `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`:
  0 unbound in every report.
- `HULK_FARFIELD_DEBUG=1` draws the far field magenta and untextured, to see it in a screenshot.
- The far field's program evaluates the faithful combiner on the rooms' vertex colours (unlit), where the template's
  per-pixel program (Lighting, Shadows) also added the night lights and the sun's shadow: beyond the game's draw
  distance both are nil (the shadows fade out long before, the lamps' radii are a few units), so the picture is the
  same.
- **The template is an opaque room draw of the world's game pass** (wvk2): the game's decals (CDecalQueue's 66-vertex
  copies of the collision triangles around a hit) share the rooms' positions, so their buffers match rooms too. Only
  opaque, depth-writing room draws count towards the world pass and can be the template, and passes are counted by
  the game's id (`rm::currentGamePass`), not the sink view, which a split (the decals' depth copy, AO, contact
  shadows) changes mid-pass. Before, when the post-split view held the most matched draws, a decal became the template
  and the far rooms went through Lasting Decals' fit program with its depth copy unbound (`HULK_RM_BIND_CHECK`: play3
  43,349-43,800) and the decal's blend.
- `HULK_FARFIELD_AB=N`: the far rooms skipped and drawn in turns of N presented frames; `far field cost:` lines give
  GPU and render-thread time off / on, the draw hook's main-thread time and far draws a frame (cumulative).

The game state is unchanged with it on (checkpoint records byte-identical in the scripted run and in play3).

## What the prototype does not do yet (the plan to finish it)

1. **Draw count.** Done (wperf3): texture arrays, one buffer pair per location, runs of far rooms ("Draws" above).
2. **One template.** The copied draw's combiner decides the look: a `simple` far group drawn through a `layered`
   template gets white for the lightmap stage, and the reverse loses the lightmap. Keep one template per shader kind
   (simple / layered / layeredReflect) from the frame's room draws, and use the matching one.
3. **Fog.** The game's fog planes (scripts: 30..900, 30..1200) hide everything beyond ~1,200 units: the far field is
   only visible with Fog Reduced (x2.5) or Off. Give the far field its own fog (the game's colour, planes beyond the
   location's extent) once a template per kind exists.
4. **Handover.** No fade: a room appears at the threshold as the game's own copy fades out (its f58 alpha). Draw the
   far copy with the complementary alpha over the band, or start it at the end of the band only.
5. **Far plane.** The game's projection ends at 3,000 (CGameCamera 0xa9400), which clips the far side of the two big
   locations. The render-side far plane (remaster.md 3.3 (3)) belongs in the sink's projection for the far draws.
6. **Destruction.** The far field draws the intact city; buildings the player destroyed reappear beyond the
   threshold. Read destruction state per room later, or skip rooms the game has drawn damaged this session.
7. **Props and dynamic objects** (cars, people, smart props) are never in the far field.
8. **R1.** Under the RHI the far field is a pass of its own with real instancing and its own fog/LOD; the loader,
   the index and the match carry over as they are.

## Files

- src/platform/wasm/run/app/farfield.cpp: the index, the match, the loader, the pass.
- `HULK_RM_LOG=1` logs the index, the location, the load and the far draws a frame.
