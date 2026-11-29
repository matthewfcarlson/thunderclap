# Destructible buildings (wbreak1, D258 stage 1: feasibility and a prototype; wbreak2: stage 2a/2b; wbreak3: 2c/2d/2f; wbreak4: 3a; wbreak5: the player row)

The user's goal (D258): ideally every building in the city can be destroyed. Sections 1-8 are stage 1: how the game
represents buildings and how its collision is queried, what can be hooked to cut and replace geometry and collision,
a working prototype (developer mode > Gameplay Options > Breakable Buildings, `dev_break`), what it costs, and a costed
plan for stage 2 (every building, persistence) and stage 3 (polish, mission protection). The background on how the
original breaks things (smart props, decals) is [destruction.md](destruction.md) 1.1-1.6; this page does not repeat it.
Section 9 is stage 2a/2b (wbreak2): a building index per location and storage for any number of damaged buildings; it
replaces the prototype's flood fill and two slots (sections 3.1, 3.9 and 7.1-7.2 describe what it replaced). Section 10
is stage 2c/2d/2f (wbreak3): everything drawn follows the damage, props on a broken part break, and the tuning. Section 11
is stage 3a (wbreak4): missions stay finishable (a running mission's buildings are protected, restored at its start;
no collapse onto spawns and mission markers or onto a mission's characters). Section 12 is the player row (wbreak5):
Gameplay Options > Breakable Buildings (Experimental), session-only damage, missions protected.

**Status (wbreak5):** players turn it on in Gameplay Options > Breakable Buildings (Experimental) (`breakable`, Off /
On, remastered-only, default Off, in no Quality Preset). The damage lasts the session only (the user's choice, 11-29):
it is forgotten when the game enters its front end and is never written to a save; stage 2e (persistence) is closed
off. A running mission's own buildings are always protected on the player row (the user: "that would be wild if a
building you needed got destroyed"); only the developer twin `dev_break` (developer mode: Off / On / Missions Too)
lets missions break theirs. Both change the game, so they are per session (a co-op guest takes the host's values), and
with them off play3's records are unchanged (sections 6, 11.4, 12.4).

## 1. How buildings are represented

- **No building objects.** A room file (`rooms.rcf art/locations/<loc>/<prefix>_rNNN.p3d`) holds one render Geometry
  (prim groups by material) and one `WorldCollisionObject`. Downtown has 128 rooms; a room holds a few city blocks. A
  building is only a region of the room's two meshes; ~30 special buildings are smart props with authored break states
  (destruction.md 1.1), and the rest never break.
- **Collision mesh** (`CollisionMesh`, 0xd4 bytes, loader 0x003078a0): +0x40 a key (the edge neighbours' key), +0x44 its
  **SharedData** (refcounted, shared by copies), +0x8c a transform and +0xcc its flag (rooms: none), +0xd0 a version
  stamp from the counter DAT_00555448 (+0x3d70000 a mesh). SharedData: +0x08 vertices (float3), +0x14 the kd-tree's u16
  stream, +0x18 faces (24 bytes, after a count word), +0x1c / +0x20 the vertex / face counts (u16), +0x24 the bounds' low
  corner, +0x30 the high corner, +0x3c 65535 / extent (the quantiser). A face: three neighbour pairs (u16 face, u16 key;
  0xffff none) at 0x0, three per-edge bytes at 0xc, a byte at 0xf, three u16 vertex indices at 0x10, flags at 0x16 (bits
  0..2 edge flags, 5..9 the material, `unclimbable`, `ignoredByNPCs`). Downtown's rooms have 527 faces (median) to
  1,692; a building's walls and roof are some tens to a few hundred faces, many of them large (a whole facade can be two
  triangles).
- **Every collision test of a mesh goes through two queries**, both filling the shared u16 buffer DAT_00555440 (0x400
  face indices, the count at *DAT_0055543c):
  - the **box query** `Range::FUN_002fa1f0(box, mesh)` (unk_2f90c0.cpp), from `CollisionMesh::vfunc_17` (the point-down
    ground query: `FUN_00202560` / `FUN_00201f20`, the characters' ground and their cached results at +0x1EA8),
    `FUN_002f47b0` (a collision volume against the mesh: spheres, capsules, boxes: the characters' and props' contacts,
    cars, thrown objects, the physics bodies) and the per-object cache `VisCache::FUN_002fa290`, which reuses a face list
    while the object stays in a cached box and the mesh's +0xd0 stamp is the same;
  - the **segment query** `FUN_00307240` (CollisionObjectLoader.cpp; recursive inside its TU), from `FUN_002f47b0`'s
    ray case (kind 6): rays and line of sight. `CWorldCollisionManager` (World +0x24) issues the rays: `FUN_00201e00`,
    `FUN_002027c0` (from/to, hit point, normal, object: the climb and wall-run probe `FUN_0003f7b0`, CCharacter.cpp),
    the camera's collision, the AI's sight and `WorldDamageTrack` / `WorldConeDamageTrack` (the world hits, then the
    dispatcher `FUN_001f6cd0`).
  No query, ray or contact reads a room's faces by any other path (FUN_00307060, the kd box walk, is only called from
  FUN_002fa1f0; FUN_00307240 only from FUN_002f47b0). The decals' flood fill (`FUN_002809b0`) walks the faces' edge
  neighbours directly, and only for decals.
- **Climbing and wall running** find walls with rays (`FUN_002027c0`) and accept a face unless `unclimbable` (or a
  smart prop not `climbable`); **the camera** pulls in on a ray hit; **the AI** has no navmesh (rays for avoidance,
  `FUN_00202560` for height). So whatever the two queries return is the world for all of them.
- **Streaming** (wstream1): 20 room slots; a room loaded again is read from the disc again (a new CollisionMesh and
  SharedData; the old SharedData's arrays are freed by its deleting destructor `SharedData::vfunc_2` 0x002f3be0, body
  0x002f3c00). Prop damage is forgotten then (destruction.md 1.5); room geometry has none to forget.
- **The render mesh** reaches the runner as prim buffers in world space (unlit fixed-function room draws, vertex colours
  holding the baked light), drawn per prim group; the far field (farfield.cpp) draws rooms beyond the loaded ones from
  rooms.rcf itself.

## 2. What can be hooked (what the prototype does)

| need | hook | how |
|---|---|---|
| hits and their damage | `FUN_001f6cd0` (debris.c's entry hook, chained) | face, mesh, point, normal, damage type, scale; queued, applied at the update's end |
| remove collision | `Range::FUN_002fa1f0` and `FUN_00307240` (entry hooks, after the original) | drop the building's own faces from the result |
| add collision | the same two | append our faces (indices n20.. of the same mesh) meeting the box / the segment |
| storage for new faces | SharedData +0x08 / +0x18 | point at copies in `hulk_game_state` (the room's faces and vertices, then ours) |
| lifetime | `SharedData::vfunc_2` 0x002f3be0 (entry hook) | the game's own pointers back before its destructor frees them |
| stale query caches | the mesh's +0xd0 stamp | a fresh stamp (as the constructor makes one) at every rebuild |
| per update | UpdateSimulation 0x00088c30 (tutorial_skip.c's hook, chained) | damage, support, collapse, rebuild |
| the picture | the runner's room draws (`rm::Pass::late`) | the room's triangles cut by the same grid, swapped buffers |

Not needed: no tree TU changes (no `HULK_PORT_ABI` edits), so every MSVC block is untouched. The collision change is
total: characters, the camera, climbing, rays, cars and physics bodies all see the same faces, because they all go
through the two queries. Ground caches (+0x1EA8) are reused only within 0.4 units, so they follow at the next step.

## 3. The prototype

Files: src/platform/wasm/gfx/breakable.c (module, game state), gfx/break_geom.h (the shared grid and rule),
run/app/breakable.cpp (runner, picture). Row `dev_break` (developer mode), off by default.

1. **Finding the building.** The first hard world hit (punch, stomp, thrown prop; not bullets) on a wall of a room
   with no building yet takes the faces joined to the hit face through edge neighbours: first walls only (their lowest
   point is the building's foot, the street), then anything above the foot (roofs, ledges), within 45 units, at most
   1,500 faces. It is a building when it is at least 6 units high and 4 wide; at most two at a time (one per room).
2. **Cells.** A grid of at most 16 x 24 x 16 cells of ~3 units over the faces' bounds (the foot at the bottom).
   A cell is solid when at least two of four vertical rays through its column cross an odd number of the building's
   faces above its centre. Each building face is cut by the grid into pieces once (in `hulk_game_state`).
3. **The rule** (break_geom.h, the same in the module and the runner): a piece is dropped when any of four points along
   its normal (0.3 and 0.8 of a cell, both sides) lies in a broken solid cell; pieces of the street at the foot never
   are; in rubble every piece goes.
4. **Collision** (rebuilt at the end of an update that changed the masks): the room's own building faces are dropped
   from every query; the pieces still standing, the walls of each broken cell towards standing cells (the inside, so
   the Hulk can climb into a hole and stand on its floor) and the rubble's heightfield are our faces, binned by cell.
   The Hulk can no longer stand on, climb or bump into what broke, and the rubble is solid ground.
5. **Damage.** Per update each cell takes the largest hit aimed at it (a cone of rays of one punch counts once):
   Crack (punch) 1.0, Crush (stomp, landing) 1.6, PropImpact (a thrown car) 1.5, Debris 0.3, Fire 0.1, Bullet 0.05,
   times the hit's scale (0.25..4); its six neighbours take 0.3 of it; a cell has 3. A broken cell's standing cells that
   are no longer joined to the ground through standing cells fall at once.
6. **Collapse.** When 35% of the solid cells of the two ground layers are broken, or half the building, it collapses:
   the layers go from the top over 3 s while a rubble mound grows over the footprint (0.2 of the height, 1.5..6 units,
   tapering at the edges; per-column noise from the building's own hash); then it is rubble.
7. **Picture** (runner): the room draws reaching a building's box are drawn from our buffers (the room's vertices plus
   the pieces; the index buffer made again when the masks change), so the shadows, reflections, TAA and the lighting
   pass draw the cut room too. The inside walls are drawn in the building's own shade (darker), floors a little lighter,
   with the debris program (key light, sun shadows, city lights, fog). Each cell that breaks throws a cell-sized lump
   and a few smaller ones, and dust; the rubble is the module's heightfield strewn with resting lumps.
8. **State and determinism.** Everything that touches the game (the building records, cells, hit points, pieces, the
   copied arrays, our faces and their bins, the knob flags) is in `hulk_game_state`; only wasm IEEE arithmetic, the
   game's dt and game state feed it. A rollback, HULK_ROLLTEST and every co-op peer therefore have the same collision.
   The runner only mirrors the masks it gets at a present (gfx_quality 0x110: a block of words in module memory).
9. **Unload and reload.** When the room unloads the game's own arrays go back before its destructor; the record (cells,
   damage) stays. When the same room loads again (its face and vertex counts and first vertices match) its new SharedData
   is pointed at the copy again at its first query: a broken building stays broken while the session lasts.

Knobs: `HULK_BREAK_LOG=1` (activations, cells broken, collapses, rebuilds; the state hash every 300 updates), `2` (also
query counts), `HULK_BREAK_TEST=F[:G]` (tests: at update F the wall nearest the main actor becomes a building and takes
a hole; at G it collapses), `HULK_BREAK_AB=N` (runner: our drawing and the cut off and on in turns).

## 4. Results

Tested on play3 (Metal, the row pinned on; the replay diverges from the reference once collision changes, so these
are play3's inputs in a changed world) and on free runs (`HULK_INPUT`, null renderer). Shots are local only
(build/wbreak1/crops, never committed).

- **The building.** In the proving ground (c00m01) the Hulk's first punch on the grey tower at about present 2,466
  makes it a building: 62 collision faces, 31 x 23 x 29 units, 11 x 8 x 10 cells (253 solid), 739 pieces; our faces
  1,416 (2,894 vertices). Its room draws are cut into 24 of our buffer pairs (about 15-19 cut draws a frame); unbroken,
  the picture is the original's (job 113120, present 3,000).
- **Hits.** With the knob seeding the tower at update 1,700, the Hulk's own punches then break cells (updates 1,748,
  1,800): a doorway-sized hole at his height with the dark inside, lumps and dust (job 113203, present 2,380); he walks
  into the hole (collision follows: he stands where the wall was).
- **Collapse.** At update 1,760 the knob collapses it: layers from the top for 3 s (cells falling as lumps, dust), then
  a rubble mound over the footprint (update 1,850). At presents 2,480-2,520 the Hulk runs up and stands on the mound
  between the parked cars; behind it the cliff shows where the tower was (job 113203; with every remastered pass on,
  job 113240).
- **Collision.** Over 300 updates around the tower: ~1,800 box and ~1,700 segment queries reached the mesh, 4,032 of the
  room's own building faces were dropped from results and 608 of ours added (HULK_BREAK_LOG=2, job 113120). Rays
  (climbing, the camera) and contacts (the Hulk, cars) both go through them; no crash or fall-through was seen in any run.
- **Not seen yet:** a room unloading and coming back with a broken building (the rebind path is written but no run
  reached it); natural play without the knob takes many punches per cell (3 hit points, a punch 1), which felt right in
  play3's short contact but is untuned.

Crops (build/wbreak1/crops): 1-before-2300, 2-hole-2380, 3-collapsing-2460, 4-rubble-2480, 5-on-rubble-2520,
7-rubble-allfx-2480.

## 5. Cost

- **GPU / render thread** (studio, 640x480 queue window, every remastered pass on, `HULK_BREAK_AB=30` over the rubble
  with 400 lumps): 1.088 ms on vs 1.101 ms off GPU, 0.654 / 0.659 ms render thread: below the noise (job 113240). The cut
  room draws replace the originals one for one (no extra draws); our own geometry is three static meshes plus one
  instanced draw of lumps and one of dust.
- **Module CPU:** per query the hooks cost a pointer compare when the mesh has no building; on the building's mesh a
  compaction of the result and a scan of the cells the box covers (tens of faces). A rebuild (a few thousand faces, the
  bins) runs once per update that changed the masks: during a collapse every 0.2 s. Activation (flood fill, the column
  rays, cutting ~60-180 faces into ~750-1,050 pieces) is once per building. Not timed separately; play3 updates with the
  row on stayed at 1.2-1.8 ms wall per update like the faithful runs on the same host.
- **Memory:** `hulk_game_state` grows by ~2.25 MB (two building slots of ~1.1 MB: the room's face and vertex copies with
  room for 10,000 of our faces and 24,000 vertices, pieces, bins); zero pages until used, so snapshots and joins pack it
  to nothing while no building exists. The runner keeps copies of the room buffers while the row is on (a few MB) and
  ours per cut draw.

## 6. Checks

| check | result | job |
|---|---|---|
| play3 to 60,000, null renderer, row off, against a HEAD control | records identical ("no divergence") | 113246 vs control 113243 (at a7c8a70ef; also 113222 vs 113218 earlier) |
| MSVC blocks | untouched: no tree TU changed | |
| `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`, Metal, every pass on, through a collapse | 0 unbound samplers | 113240 |
| HULK_ROLLTEST 1,890..2,150 across a building's seeding (1,902), collapse (2,002) and rubble | identical game hash | 113234 |
| co-op, `coop:3000`, `HULK_COOP_MISPREDICT=5`, the knob seeding and collapsing at 600 / 700 | no desync; 81 / 80 rollbacks; both peers' building state hash `b97e95f1` from update 879 on (and `2b7162ff` at 600) | 113239 |
| Metal shots: before, hole, collapsing, rubble | build/wbreak1/crops | 113203, 113240; the landed build 113248 |

## 7. What blocks stage 2

(Items 1 and 2 are stage 2a/2b, done in §9; 3 and 7 are stage 2c/2d, done in §10; 4-6 stand.)

1. **No building segmentation.** Stage 1 finds a building by flood-filling collision faces from a hit. It works on
   free-standing blocks; it merges row buildings that share walls, takes in sunken yards (a 15-unit pit by the proving
   ground's start was "a building") and cannot see a building split across two rooms' meshes (each room is its own
   mesh; a building on a room boundary breaks only on one side). Stage 2 needs an offline building index per location
   (render and collision triangles grouped by footprint across rooms, from rooms.rcf, kept in build/ like the far
   field's).
2. **Two slots, one per mesh.** The copy-and-extend storage is per room mesh (its own copy of the room's arrays). Many
   buildings means one copy per room with every building of that room in it, sized from the index.
3. **Picture sources outside the loaded rooms.** The far field (farfield.cpp) draws rooms beyond the 20 loaded ones
   from rooms.rcf, so a destroyed building comes back in the distance; Lasting Decals and the game's own decals on a
   removed wall stay in the air; the windows pass's interiors are drawn from the original draws. Each needs the
   building's mask.
4. **Persistence.** Damage lives in the session (`hulk_game_state`, rebound when the same room loads again); nothing
   is saved; leaving the location clears nothing but a world reset would leave records pointing at nothing (they are
   rebound only by signature). The save has no room for it (destruction.md 1.5): a port-side file beside the save.
5. **Missions.** A mission's building (an objective, a spawn point, a script's trigger volume, a scripted climb) can
   fall; streaming, AI patrol paths and script triggers still assume it stands. Needs a protection list.
6. **Look.** Cells are boxes: holes are rectangular, the inside is flat-shaded concrete without floors' detail, and the
   collapse is a top-down layer removal. Fine for a prototype, not for players.
7. **Smart props on the building** (water towers, AC units, signs) float when it goes: they are separate objects.

## 8. Plan

Estimates are one lane, as wdest0's table (destruction.md 6) counts them.

**Stage 2: every building, persistence (6-9 weeks).**

| step | content | size |
|---|---|---|
| 2a | **done (wbreak2, §9.1: computed in the module from the disc at run time, collision only, no cache)** the building index: per location, render + collision triangles grouped into buildings by footprint and connectivity across rooms; per building its rooms, faces, box and cell grid; built offline from the player's rooms.rcf into build/ (as the far field's index), loaded by the module at location load (a host file read into the arena, so peers with the same disc agree) | 2-3 weeks |
| 2b | **done (wbreak2, §9.2)** storage per room mesh instead of per building: one copy of a room's arrays holding every building of that room; slots for the 20 loaded rooms; cells and damage per building in a table keyed by (location, building), independent of rooms | 1-2 weeks |
| 2c | **done (wbreak3, §10.1)** the far field, decals and window interiors follow the masks (the far field drops a destroyed building's triangles from its location buffer by the same rule; decals on removed faces fade) | 1 week |
| 2d | **done (wbreak3, §10.2)** props on a building: the smart props whose base lies in broken cells take the game's own damage (`FUN_001d6ec0`) and fall | 1 week |
| 2e | **closed (wbreak5, §12: the user chose session-only damage)** persistence: the damage table written beside the save (`HULK_SAVE_DIR`, a port file named after the slot) and in the co-op join package (already, being game state) | 1 week |
| 2f | **done (wbreak3, §10.3; first pass)** tuning: hit points by building size and material, the Hulk's attacks (charged hits, thrown cars, landings) scaled, cells sized for picture and collision cost | 1 week |

**Stage 3: polish and mission protection (6-8 weeks).**

| step | content | size |
|---|---|---|
| 3a | **done (wbreak4, §11: from the mission's data handler file at run time, no list)** mission protection: a list per mission of buildings that must stand (objectives, trigger volumes `<prop>_tv`, scripted climbs, spawn points), from the missions' scripts and data handlers (names and volumes, paraphrased into build/ data); protected buildings take decals only | 1-2 weeks |
| 3b | the look: Voronoi-cut cells (the cell boundaries jittered per building, the same in module and runner), textured insides (floors, rebar, ceiling slabs), broken edges taking the facade's texture | 2-3 weeks |
| 3c | the collapse: structural (a floor without support below falls as a slab and breaks on landing), lumps as simulated bodies in the game's own physics through the smart-prop spawner (wdest0 B2), dust clouds and camera shake by the game's own effects | 2-3 weeks |
| 3d | AI and streaming: patrol paths across rubble (ray checks), the despawn and streaming budgets with rubble, clean-up crews (destruction.md 4.4) | 1 week (crews 3-4 more) |

The decisions taken with the user (11-29): missions never break their own buildings on the player row (3a: the switch
stays the developer row's Missions Too, §11); broken buildings last only for a session (2e is not built, §12).

## 9. Stage 2a/2b: the building index and the damage table (wbreak2)

Files: src/platform/wasm/gfx/break_index.c / .h (the index, module), gfx/breakable.c (rewritten: the table, the room
slots, the queries), gfx/break_geom.h (the ownership test, the export block), run/app/breakable.cpp (records by key,
ownership, the index view). Still the developer row `dev_break`, off by default.

### 9.1 The index (2a)

**Where it comes from.** Nothing is committed and nothing is precomputed: the module reads the player's rooms.rcf
itself (`ff_host_path("D:\rooms.rcf")` through `hio_*`, so folders, isos and .hulkdisc packs alike) the first time the
row needs it, and keeps the result in host memory (malloc: never in a snapshot or a join package; a restore or a guest
finds the same index because it is a function of the disc). Wasm arithmetic, integer heights and ordered sorts make it
the same on every machine and build; the harness build (native clang, build/wbreak2/harness) gives the same hashes as
the module. No cache is needed: downtown takes 0.26 s in the app (wasm2c), the desert 0.06 s (the outskirts 0.30 s in the native
harness, so ~0.4 s), at
the first query of a location's room with the row on; up to four locations are kept (downtown's day, dusk and night
are three).

1. **Catalog.** Every room file's collision mesh (WorldCollisionObject 0x7010025 > 0x7010001 > 0x701000a; vertices
   0x7000003, faces 0x7000006, bounds in the 0x701000a header): 732 meshes of 15 locations in ~7 ms (chunk headers only).
   A loaded room is identified by its signature (face and vertex counts, an FNV of its first 24 vertex words) **within
   the location the game plays** (CWorldStreamManager's name, weather.c's read): downtown's day, dusk and night rooms
   share their collision bit for bit, so the signature alone named downtown_dusk's room while play3 was in
   downtown_night.
2. **Height map.** 1-unit columns over the location (downtown 3,009 x 2,157), the highest non-wall surface over each
   column's centre, in sixteenths of a unit (int16; 8 bytes a column with the labels: 52 MB downtown, 72 MB the
   outskirts, freed at once).
3. **Ground.** A grey opening (min, then max, over an 81-unit square, van Herk; uncovered columns don't pull it down):
   everything narrower than 81 units that stands above its surroundings is lifted off the ground.
4. **Regions.** Columns more than 4 units above the ground, joined where neighbours differ by less than a unit; then
   merged (union-find, candidates sorted, up to 20 passes): a region whose boundary touches another for at least half
   its perimeter (parapet rings, the roof inside them, penthouses on setbacks), slivers under 12 columns, and neighbours
   whose shared boundary is a small step on average (< 1.25 units: one sloped roof). Row buildings, which share one
   side, stay apart.
5. **Buildings.** A region is a building when it has 16+ columns, stands 5+ units high, fits 4..128 units in x and z
   (the cell grid's reach), is walled (half its edge to the street drops >= 70% of its height within one column, with
   60% of its roof flat; or 85% walled: domes), is compact (perimeter^2 <= 50 x area) and fills a quarter of its box.
   Hills, cliffs, embankments, bridges and the outskirts' rock edges fail it; pits and sunken yards are never above the
   ground. Buildings are numbered in scan order (z, then x) of their first column.
6. **Per building:** footprint bitmap, ground (lowest) and roof (highest), the cell grid (~3-unit cells, <= 16 x 24 x
   16, origin at the footprint's corner and the ground), the solid cells (a cell is solid when at least half of the
   columns in it are the building's and taller than the cell's centre), its rooms, and a hash.
7. **Face owners.** Every collision face of every room of the location is the building's when `bk_owns` says so
   (break_geom.h): the point half a unit behind the face (along its normal: the game's normals point out) lies in the
   footprint, and the face is above the street at the foot (up-facing faces 1.5 units above it) and below the roof + 2.
   The runner decides render triangles by the same test, so a party wall belongs to the building behind it and the
   street never belongs to any. A building over two rooms owns faces in both: 92 downtown buildings span two or more
   rooms.
8. **Hash.** FNV-1a over every building's hash (grid, footprint, ground, roof, solid cells, rooms) and every room's
   owner array: peers compare it (`HULK_BREAK_LOG=1` state lines print it next to the damage state).

| location | buildings | over 2+ rooms | faces owned | index hash | wasm time |
|---|---|---|---|---|---|
| downtown_night | 1,270 | 92 | 24,529 of 67,518 | 2dcd0e5b | 0.26 s |
| downtown_dusk | 1,270 | 92 | 24,506 | 433e57b7 | 0.26 s |
| downtown_day | 536 | 44 | 12,075 | 5a9f9617 | 0.10 s |
| outskirts_day | 374 | 14 | 7,906 | 2ede3496 | (harness 0.30 s) |
| desert_tutorial_dusk | 29 | 0 | 693 | 0fd6dde1 | 0.06 s |
| proving_ground_night | 6 (cliff slivers) | 0 | 28 | 78b6364a | (harness) |
| church_night | 13 | 1 | 364 | 8a29fa06 | 0.01 s |

Downtown's index is the city as seen from above: every block's towers, row houses split at their roof steps, round and
domed buildings whole (a stepped pyramid roof can still come out as wedges). The outskirts keep their town and the
farm buildings; a few rock edges remain. The proving ground has no buildings in its collision at all (a bowl of cliffs):
stage 1's "grey tower in the proving ground" was a cliff of desert_tutorial_dusk's (c00m01 is the desert tutorial); the
desert's buildings are the base's 20-odd sheds and hangars. Known limits: row buildings of exactly one roof height merge
(no collision tells them apart), a building larger than 128 units or 81 units in both directions (the opening's reach)
is not a building, and buildings sitting on another's roof are separate.

### 9.2 Storage and damage (2b)

- **The damage table** (hulk_game_state): 256 entries, one per damaged building, keyed by (location, building number),
  made by the building's first hit (bullets never start one): the damage each cell took (sixty-fourths, 3 hit points =
  192, so zero is full health), the removed cells, the state (standing, collapsing, rubble), the collapse's time, the
  rubble's heights and a version. Grids and solid cells come from the index, not the table. Entries are never dropped
  in a session (2e saves them); another location's entries wait while it isn't played.
- **Room slots** (hulk_game_state): 20, one per loaded room mesh holding a damaged building (the streaming manager's 20
  room slots). A slot copies the room's faces and vertices with room for 12,000 faces and 24,000 vertices of ours,
  points SharedData at the copy and puts the game's pointers back before the SharedData's destructor (as stage 1). A
  rebuild (whenever a version of one of its entries moved) re-copies the room's faces, drops every face a damaged
  building owns (a bit per face, the decals' neighbour links cut), cuts each such face by its building's grid and
  appends the pieces still standing, then the inside walls and the rubble of the cells whose centre lies in this room
  (`bki_home_room`: the first of the building's rooms whose bounds hold it), so a building over two rooms gets its inside
  and its mound once. Our faces are binned in a 32 x 16 x 32 grid over their bounds by centroid (the query widened by the
  largest half extent); the query hooks drop the owned faces and append ours exactly as in stage 1.
- **Binding.** A room is bound when a damaged building reaches it: at once for the room a hit lands in, at their next
  query for the building's other rooms (the table's change clears the list of meshes already checked), and when a room
  that unloaded comes back (a new SharedData: its signature names it, the table names its buildings). Nothing else is
  per room: the state lives in the table, so a room that unloads and loads again shows the same damage.
- **Hits.** A world hit names a face; the face's owner (the index, or for one of our faces the slot's entry) is the
  building; its entry takes the damage as stage 1 described (the first standing solid cell behind the hit, a little to
  the six neighbours, the largest per cell per update, support, collapse).
- **Export.** The damaged buildings of the location being played (bound or not; up to 255) go to the runner as records of
  variable length: grid, footprint, solid, removed, rubble (break_geom.h). The runner keeps records by key (up to 255),
  decides each room triangle's building by `bk_owns` and cuts only the triangles a building owns. `HULK_BREAK_SHOW=1`
  adds every indexed building of the rooms in use as a show record: the runner draws each owned triangle in its
  building's colour (its baked light kept); picture only, and with `HULK_BREAK_FROM` past the run the replay keeps its
  records.

**Memory.** hulk_game_state grows by 16.7 MB worst case (sizeof G: the table 256 x 7,200 B = 1.8 MB, 20 room slots x
744 KB = 14.9 MB), zero pages until used: an entry is 7 KB; a bound room touches its own arrays' copy (~45 KB for a
1,300-face room), the bins (32 KB) and 24 B a face plus 12 B a vertex of ours (a 104-face building cut and holed: 1,984
faces and ~4,000 vertices, ~100 KB). play3's hub test (two damaged buildings, three rooms) touches well under 1 MB. Stage 1 reserved 2.25 MB for two buildings. Host memory: the catalog (~60 KB) and up to four
indexes (downtown ~0.5 MB each: the pool's 63K words and the owner arrays), plus the height map's scratch during a build
(52-72 MB, freed).

**Knobs (tests).** `HULK_BREAK_FROM=F`: the row takes hold from present F (a replay keeps its path to a place);
`HULK_BREAK_NATURAL=0`: the game's own world hits break nothing; `HULK_BREAK_HITS=F:X:Y:Z[:C],...`: from present F the
building whose footprint holds (X, Z) takes a hole (C=1: and collapses), each in turn, retried for 300 presents while its
rooms come into use; `HULK_BREAK_TEST=F[:G[:X:Y:Z]]` now counts presents; `HULK_BREAK_SHOW=1`; `HULK_BREAK_LOG=2` before
`HULK_BREAK_FROM` prints the location and the main actor's place every 300 presents (`watch:`). play3's places: the desert
to ~9,000, banners_cabin_day from 9,000, downtown_night 13,315..33,213 (the church hub at (-2714, 3, -94) at 13,565 and
again at 30,000-30,381; the Hulk is ~1,000 units away in between), the desert again, downtown_night from 34,910.

### 9.3 Checks (wbreak2)

| check | result | job |
|---|---|---|
| play3 to 60,000, null renderer, row off, against a HEAD control (b48a5c2dd) | records identical ("no divergence") | 113277 vs control 113261 (the final code; also 113270, 113264) |
| play3 to 60,000 with the row pinned on but `HULK_BREAK_FROM=999999` | same records as the reference's known transients (5,875 camera, 14,584 particle, 34,240 hulk) | 113263 |
| the index in the module = the native harness | identical hashes (desert 0fd6dde1, downtown_night 2dcd0e5b) | 113262, 113268 |
| two buildings in different rooms, one over two rooms, rooms unloading and back: play3 from 13,600 (`HULK_BREAK_NATURAL=0`, hits at 13,700 on b1251 in r542 and 13,760 on b1265 over r512 + r541, which collapses) | r542, r512 and r541 bound; at update 270 (present ~13,900) all three unload as the Hulk leaves; at ~30,000 (the hub again) and again after a reload all three bind again with the same faces of ours (1,984 / 64 / 0) as before the unload (the table's state hash 2c5c44d2 unchanged while away); records as the reference (only its known transients) | 113271 (also 113268) |
| HULK_ROLLTEST 1,890..2,150 across a building's damage (1,900), collapse (2,000) and rubble (~2,090), gameplay input | identical game hash | 113273 |
| co-op `coop:3200`, `HULK_COOP_MISPREDICT=5`, the same knob | no desync, 112 / 108 rollbacks; both peers' index hash 0fd6dde1 and building state 3d17d441 (600), 68bc7e0c (900 on) | 113272 |
| `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`, Metal, remastered passes on, through two buildings' damage and a collapse (the hub; and b477 by the Hulk at 15,900, collapsing at 16,000) | 0 unbound samplers in every 300-present window | 113275, 113276 |
| Metal, `HULK_BREAK_SHOW=1`: the index in the picture (each building in its own colour) | the desert base's sheds (2,400), downtown's towers and roofs (14,700, 17,100, 21,900) coloured building by building; streets, the sea wall and cliffs left alone | 113274 |

Crops (build/wbreak2/crops, local only): show-game-2000/2400 (desert), show-game-14700/17100/19500/21900 (downtown),
hub-game-13650..14000 (the church hub: the damaged buildings are out of the camera's view there), dmg2-game-15890..16150
(b477 by the Hulk: hole, the collapse's dust and lumps at 16,060, rubble).

### 9.4 Next (2c-2f; done in §10; 2e closed in §12)

- 2e: closed (wbreak5): the user chose session-only damage, so no port file beside the save; the table is in the co-op
  join package only because it is game state.
- The index: roof-step splits of one building, merged same-height row buildings, a few rock edges in the outskirts.

## 10. Stage 2c/2d/2f (wbreak3)

Files: run/app/break_view.h (new: the runner's view of the damaged buildings), run/app/breakable.cpp (it), farfield.cpp,
decals.cpp, nightlights.cpp, shadows.cpp (2c); gfx/breakable.c (2d, 2f, test knobs), gfx/rumble.c (explosions forwarded).
Still the developer row `dev_break`, off by default; with it off nothing here runs (every hook returns at a pointer
compare or a serial of zero) and play3's records are unchanged.

### 10.1 Everything drawn follows the damage (2c)

**The view.** breakable.cpp keeps the module's records (§9.2 "Export") per slot; `break_view.h` hands them to the other
passes: per damaged building its state, grid, footprint and masks (show records left out), two serials (`breakSerial`
moves when any mask, state or the set changes, never with the collapse's progress, which moves every update;
`breakSetSerial` when a building comes, goes or its grid changes), `breakSurfaceGone(centroid, normal)` (owned by
`bk_owns` and dropped by `bk_piece_dropped`: the same test the room cut and the collision use) and
`breakPointGone(p, r)` (in a broken solid cell, within r horizontally, or above a rubble footprint). Each consumer
decides once per serial, never per present (winterp1).

| what | where | how |
|---|---|---|
| near room draws (shadows' casters, reflections' G-buffer, AO, TAA, contact shadows, window interiors) | breakable.cpp `late()` (stage 1) | they all take the packet after `late()`, which already swaps in the cut buffers; windows.cpp keys its interiors on the packet's buffer owner, which the cut keeps, so a removed wall's windows go with it and the standing part keeps its interiors (verified in the crops) |
| the far field | farfield.cpp | with the row on the location's vertices and indices stay in host memory (downtown night: 313k vertices, 12 MB + 2 MB; only while Far Field is on, which no preset turns on); at a set change every far triangle a damaged building owns is made degenerate in a copy of the index buffer and cut by its grid into pieces (its own vertex buffer); at a mask change the pieces the rule keeps become index ranges per bucket and room, drawn after each bucket's own runs for the far rooms only. A building that is rubble when cut keeps only its street triangles. Insides and rubble are breakable.cpp's meshes, drawn at any distance. If the row comes on after the location was made, the location is made again keeping its geometry |
| the game's live decals | decals.cpp `late()` | a decal (the 66-vertex slot) more than half of whose area is on gone surfaces is drawn as ever (the fit's program and bindings unchanged for the draws after it) with its colour, alpha and depth writes masked off; whether Lasting Decals is on or not |
| Lasting Decals' copies | decals.cpp `frame()` / `keep()` | at a serial change every copy on a gone surface is dropped; a fallen decal on one is never copied |
| Night Lights | nightlights.cpp `place()` | a static lamp within 0.75 units of a broken cell, or a shop front within 1.5, is not placed (moving glows and cars are left alone: they belong to props and vehicles) |
| the light shafts' kept far map | shadows.cpp `frame()` | redrawn at a serial change (the cut rooms are new buffers; the kept map still held the whole room) |

**Cost of the far cut** (studio): one building, 82 far triangles into 989 pieces, 0.6 ms once; twelve, 842 triangles
into 11,685 pieces, 3.9 ms; the test's 150 collapsed buildings, 15,163 triangles into 177k pieces (692k vertices,
25 MB), 87 ms once (a hitch, at a set change only; a player breaks buildings one at a time). Draws: one more per
bucket that holds pieces of a far room (a few).

### 10.2 Props on a broken part (2d)

The module walks the CSPManager's instantiated props (the World's +0x0c; FUN_001e6f10 walks the same list: +0x1e620
pointers, +0x1e820 count) every third update while the location has a damaged building. A `CSPHulkPropInstance` (vftable
0x00422f3c) not carried (+0x148), not thrown or flying (+0xfc mode 2/3) and not indestructible (+0x194: mission props,
killBuild's) is unsupported when its pivot (its physics instance's translation, +0xa0 > +0x10 > +0x40) lies in a broken
solid cell, or 0.8 units below it does (it stood on what went), or, hung outside a wall above the street, the cell 1.2
units behind it went; over a rubble footprint everything above the street is. Such a prop takes the game's own break
path: `FUN_001d6ec0(1000000, 0, forced)` (beyond any hit points; the CSPManager's next update fires its transition 13
through FUN_001d7d50, with its debris bodies, effects, sounds and score, as when the Hulk breaks it). A prop without hit
points, or still unsupported after the grace (1.5 s), is taken to the end of its transition-13 chain (`FUN_001d6770`,
PropDestroyTrack's walk: destroyed / gone); a prop that streams in over rubble that settled long ago (300 updates) goes
straight there, quietly. The 64-entry table of props in progress is game state (rollbacks and peers agree; the state
hash counts the broken and ended props). The game's own debris bodies fall in its physics; the prop itself does not
tumble off the roof (a falling body of the whole prop is stage 3c).

Seen in play3: the null natural run (113281) broke a prop on building 386 (it exploded: two size-0 explosions at its
place, then fell 2.3 units before it was taken to its end); the near Metal run (113293) a roof prop of b477 as it
collapsed; the far run (113294) eight roof props of collapsed towers as they streamed in (water towers and AC units at
78-96 units up), all quietly to their ends.

### 10.3 Tuning (2f)

play3's own world hits (null run 113279, HULK_BREAK_LOG=3, 8,853 hits to 34,000; most on faces a building owns):

| type | hits (owned / other) | scale |
|---|---|---|
| Crack (punches, the cone of rays of one punch) | 778 / 67 | 0.5-1.4 (mostly 0.7, 1.0, 1.2) |
| Crush (landings, stomps) | 363 / 37 | 1.0-2.0 |
| PropImpact (thrown props, cars) | 436 / 81 | 0.5-2.0 |
| Bullet | 121 / 175 | 1.0 |
| Footprint, Rain | 363, 6,242 / 190 | 1.0 (no damage) |
| explosions (the pool, FUN_001b4620; new: they damage buildings) | 49 | sizes 0 (24), 1 (19), 2 (2), 3 (4) |

The values (gfx/breakable.c `bk_tune`; a cell has 3 hit points; each cell takes the largest hit aimed at it in an
update; `HULK_BREAK_TUNE=key=value,...` overrides any of them in tuning runs, the same on every peer):

| key | value | what it gives |
|---|---|---|
| `crack` | 1.6 (was 1.0) | a plain punch (scale 1.0) breaks a cell in two; a heavy combo hit (1.2-1.4) in two with more spill; a weak jab (0.5-0.7) in three or four |
| `crush` | 2.0 (was 1.6) | a landing or ground pound (1.0-2.0) breaks the cell under it at 1.5+, and with `face` its neighbours crack |
| `prop` | 2.2 (was 1.5) | a thrown car (2.0) breaks its cell at once and cracks the six around it |
| `debris`, `fire`, `bullet` | 0.3, 0.15, 0.05 | debris chips; fire and bullets mark (bullets never start a building's damage) |
| `smin`, `smax` | 0.25, 4 | the scale's clamp |
| `face`, `edge` | 0.35, 0.12 (was 0.3, 0) | the share of the six face and twelve edge neighbours: a strong hit opens a hole of 1-3 cells, a weak one cracks one |
| `expd`, `expdk` | 3.5, 0.7 | an explosion of size k does 3.5 + 0.7k hit points at its centre ... |
| `expr`, `exprk` | 4, 1.5 | ... falling off as 1 - (d/r)^2 to nothing at 4 + 1.5k units: a size-0 barrel breaks the cell it is in, a size-2 car a ball of about three cells, size 3 more |
| `base`, `all` | 0.35, 0.5 | the collapse: 35% of the two ground layers or half of the building gone |
| `fall`, `fallk` | 2.0 s, 0.03 s a unit (was 3 s flat) | a small house falls in ~2.5 s, a 70-unit tower in ~4 s (layers from the top, the mound growing) |
| `grace` | 1.5 s | 2d's wait before a broken prop is taken to its end |

In play3 with the row on from 13,300 (null run 113281, natural hits), the Hulk damaged 13 buildings by 34,000 and
collapsed one (35 of 96 ground cells gone, at update 17,831 after a long fight beside it); in the Metal run from 15,800
(113285) four buildings took holes within the first 600 updates of his fight. The picture's chunks and dust follow
Extra Debris (off, as on Handheld Battery: 2 chunks and 1 puff a cell instead of 5 and 3; caps 200 / 80 instead of 600
/ 240).

**Cost.** Module: a room rebuild (copy, cut, bins) takes 0.05-0.55 ms (studio, wasm2c; 231 rebuilds over 20,000 updates
in the natural run); the props walk is ~128 pointer reads every third update. The cut far field only matters with
Far Field on (no preset). GPU on Handheld Quality at 1920x1200 (studio, `HULK_BREAK_AB=30`, b477 and twelve buildings
round the Hulk collapsed: 2,960 resting lumps, the inside walls and mounds): 5.06 / 4.88 ms off against 5.43 / 5.27 ms on
(+0.37-0.39 ms by bgfx's frame timer, which reads ~1.8x high: ~0.2 ms), render thread 1.82 / 1.77 against 1.88 / 1.84
ms (+0.06-0.08) (job 113308). The lumps are most of it; Extra Debris off (Handheld Battery) throws fewer.

### 10.4 Checks (wbreak3)

| check | result | job |
|---|---|---|
| play3 to 60,000, null renderer, row off, against a HEAD control (c389afbc3, job 113278) | records identical ("no divergence") | 113314, the landed tree (also 113304, 113297, 113280) |
| HULK_ROLLTEST 1,890..2,150 (gameplay input) across three desert buildings' holes (1,900, `HULK_BREAK_MANY`) and their collapse (2,000) | identical game hash | 113298 |
| co-op `coop:3200`, `HULK_COOP_MISPREDICT=5`, the same holes at 1,700 and collapse at 1,900 | no desync, 103 / 103 rollbacks; both peers' building state 415f5027 and index 0fd6dde1 from update 900 on | 113299 |
| `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`, Metal, Desktop preset with Far Field, through a hole, b477's collapse, twelve collapses round the Hulk and a wall broken under his decals | 0 unbound samplers in all 113 windows | 113305 |
| (found and fixed on the way) breakable.cpp cut the game's decal draws too (they are world-space 66-vertex buffers): the cut swapped a decal's buffer under the Lasting Decals fit, which then never bound its depth copy (up to 8,755 unbound a window) | decals are left to decals.cpp | 113300 -> 113305 |
| Metal: a wall the Hulk is punching (decals, lit window interiors above) broken under him (`HULK_BREAK_WALL=16452`) | the decals on the removed part go, those on the standing part stay; the windows above keep their interiors; the hole shows the inside and lumps | 113305; crop wall-decals-16448-before-16456-hole |
| Metal: the far field, 240 buildings 150-2,500 units behind the camera's way turned to rubble at 17,095 (`HULK_BREAK_PROPS=0`, so the path is the control's) against the same run without | the far shoreline's blocks across the harbour are gone (rubble mounds), the rest of the picture identical; with the sector the other way, the picture is identical | 113312 vs 113313 (113311); crops far-17100/17110 |
| props on broken parts | b477's roof prop broken as it collapsed (113305), b213's water tower at 78 units broken then taken to its end (113309), eight streamed-in roof props of rubble towers taken quietly to their ends (113294), a prop that exploded and fell 2.3 units (null natural run 113281) | logs; no shot caught one in view |
| natural play with the row on (null, from 13,300 to 34,000) | 13 buildings damaged, one collapsed, 1 prop broken; 231 room rebuilds at 0.55 ms each | 113281 |

Crops (build/wbreak3/crops, local only): near-15880 (before), near-15960 (b477's hole), near-16300 (rubble of the twelve),
near-16500, wall-decals-16448-before-16456-hole, far-17100/17110-base-top-broken-bottom.

Night Lights' lamps and shop fronts on broken parts were not caught in a shot (the code path is break_view.h's point
test, decided once per change).

### 10.5 Ready for players?

Not yet at wbreak3 (the row came with wbreak5, §12). The picture now follows the damage everywhere and natural play breaks buildings at a pace that feels like the
Hulk (a punch or two a cell, a thrown car or a landing a hole, a fight beside a small block brings it down), and the
cost is low. What a player row still needs: mission protection (3a: play3's natural run damaged 13 buildings, any of
which could be an objective, a trigger volume or a scripted climb), the 2e decision (session-only damage would surprise
a player who saves), and the look of the cut (3b: box-shaped holes, the rubble's flat slabs at a footprint's edge). Props
break but do not tumble off a roof (3c). The proposal: after 3a, a remastered-only Gameplay row "Breakable Buildings
(Experimental)", off by default.

## 11. Stage 3a: missions stay finishable (wbreak4)

Files: src/platform/wasm/gfx/break_mission.c / .h (new: the mission's sets), gfx/breakable.c (the rules applied, the
restore, the policy), port_settings.c (`dev_break`'s third choice), tools/wasm_port.py (one more entry hook),
run/app/breakable.cpp (the protected buildings' tint). The policy is a switch (D258 leaves it open): **protect** (the
default: `dev_break` On) or **Missions Too** (`dev_break` 2: missions break theirs as well; `HULK_BREAK_MISSIONS=0|1`
overrides in tests). The native harness build/wbreak4/harness (break_index.c + break_mission.c with `BKM_TEST`, stubs
in bkm_test_stubs.h) prints any mission's sets from the disc.

### 11.1 What a mission depends on

Every mission has a data handler file, `art/missions/<id>/<id>.dh` (text: `object TYPE NAME` and `attr` lines), which
the game's level load hands the data-handler manager (FUN_00088940 -> World +0x48 FUN_001faf70; a retry or a mission
swap in place reloads it through FUN_001cd410). It places everything the mission's scripts name by place: locators
(the Hulk's spawn, enemy and vehicle spawns, cameras, objective and checkpoint spots, landing pads), state props
(objectives to break or defend, health pickups, generators, cargo), patrol paths (control points), volumes (trigger
volumes and whole sub-mission areas) and effects. The location's own file (`art/locations/<loc>/<stem>.dh`) holds the
city's mission start markers (`cNmN_mission_start`, many on roofs), jump spots and hint volumes. Nothing is committed:
the module reads the player's art.rcf (the RCF directory, the name hash FUN_002673d0), parses the file in host memory
(a function of the disc) and keeps the result in game state. The files' z runs the other way (game z = -file z).

| item | protects (policy protect, while the mission runs) | never collapses (every policy) |
|---|---|---|
| locator, state prop, effect | above the street (1.5 units over the foot): over the footprint within 2 units, from the ground - 2 to the roof + 6; at the street: inside the footprint itself | a spawn, checkpoint, mission start or respawn (by its name) within 3 units of the footprint |
| patrol path point | as a locator, within 1 unit | - |
| volume | one of at most 40 x 40 units meeting the footprint above the street (a sub-mission's area volume, up to 330 units, protects nothing) | - |

Sets found (native harness build/wbreak4/harness = the module's numbers): c00m01 1 building, c01m00 1, c01m01 8
(electric fences' compounds, a landing pad, a trigger volume's two blocks), c01m02 17 (the Division HQ tower and its
neighbours with the map icon and enemy spawns, roof props: AC units, generators, flood lights; the roof the Hulk spawns
on), c01m03 5 (the heli landing roof, the ending spot, a roof health pickup, the bio building), c01m04 15 (the roofs the
soldiers stand on), c10m21 2, c02m01 (outskirts) 17. Downtown's location file keeps 14 buildings from collapsing (the
roofs with side-mission start markers, the hub spawns).

### 11.2 When a mission runs

play3's timeline (`HULK_BREAK_LOG=1`, the row off: `hulk: break: mission: present N: cNNmNN state S progress "..."`):
every mission starts with a level load of its data (the scenario manager's state, World +0x2c +0x0c, goes 2 then 0);
it ends with state 3 (success), 5 (a hand-over to an interlude such as c00m10) or 1 (failed: a retry reloads the data,
state 2 then 0). After a story mission's success the city is free roam **with that mission's data still loaded**: the
game-flow manager (*0x004dd6ec +0x38: +0x80 chapter, +0x84 mission) keeps its number, the state goes back to 0 and its
progress (the manager's table at +0x158: 100 entries of a FUN_002672f0 name hash and a 16-byte text) says "complete";
a save loaded into free roam loads the last mission's data with its progress already "complete". So a mission runs
from the load of its data (the entry hook on FUN_001faf70 records which, game state) while the game flow's mission is
that one, its state is 0 or 2, its progress was not "complete" when it loaded and its state has not reached 1, 3 or 5
since (c00m01's progress turns "complete" one update after its start, so the progress at load time is the test).

| play3 (null presents) | mission | runs |
|---|---|---|
| 570 - 8,717 | c00m01 desert tutorial | success |
| 8,878 - 13,018 | c00m02 | (hand-over) |
| 13,023 - 13,088 | c01m10 church interlude | success |
| 13,320 - 17,372 | c01m00 | |
| 17,377 - 22,688 | c01m01 | success; free roam to 26,652 (c10m21 23,347 - 24,564 with a retry at 23,634) |
| 26,657 - 30,600 | c01m02 | success; c00m10 interlude 33,213 - 34,545 |
| 36,071 - 50,680 | c01m03 | a retry at 43,016; success |
| 52,177 - | c01m04 | (play4: success at Metal present 63,731; c01m05 66,606 - 76,097 with a retry; c02m00; c02m01 77,485 - 89,589) |

### 11.3 The rules

- **Protected** (policy protect, a running mission): a hit or an explosion never starts or adds to a protected
  building's damage (the damage entry is refused, `building ... is protected: the mission needs it`); the game's own
  hit effects (decals, debris, sounds) still happen.
- **Restored at the mission's start:** a protected building with a damage entry (damaged in free roam or by an earlier
  mission) loses it when the set is made: the entry is dropped, its rooms are rebuilt without it (or given back their
  own arrays, with a fresh query-cache stamp), so the mission finds the building whole; the runner drops its record and
  draws the original. A start is a level load, so the change is hidden by the load. Smart props that 2d broke on it stay
  broken (the game's own prop state).
- **Never collapse:** a building beside a spawn, checkpoint or mission marker keeps standing whatever it took (holes,
  floors falling, but no collapse and no rubble mound over the marker); its collapse stays due.
- **Characters:** while a mission runs a due collapse waits while a character of the actor manager (World +0x20: +0x0c
  count, +0x10 ids, the registry World +0x44, FUN_00059c10) other than a Hulk stands in or on the building (footprint +
  1.5 units, ground - 1 to roof + 3); it starts the update the building is clear. Holes still open under them (they fall,
  as the Hulk does), which traps nobody: only the rubble mound encloses.
- **Free roam:** nothing is protected; the no-collapse set stays (the loaded mission's spawns and the location's
  mission markers).
- **State:** the mission's key, the policy, whether it runs, the two bit sets (4,096 buildings each) and their hash are
  in hulk_game_state, made again when the mission, the location, the policy or "runs" changes (`hulk: break: mission
  ...: N buildings protected ..., M never collapse, K restored; ... set H`); the set's hash is part of the state lines'
  hash that peers and rollbacks compare. `HULK_BREAK_LOG=2` names each protected building's item; `HULK_BREAK_SHOW=2`
  sends the protected buildings (red) and the never-collapsing ones (orange) to the runner as show records.
- **Never call the game from a per-update check:** a call from the update's hook (ff_call_this) writes the game's dead
  stack, which code reading uninitialised locals then sees; a call made only when a host-side static says so (a log on a
  change) differs between co-op peers and desynced them. The progress is read from the table, not through
  gfm_GetMissionProgressSimple.

### 11.4 Checks (wbreak4)

| check | result | job |
|---|---|---|
| play3 to 60,000, null renderer, row off, `HULK_BREAK_LOG=1`, against a HEAD control (15969ce96, job 113315) | records identical ("no divergence", 0 diverged tags) | 113371, the landed code (also 113363, 113336, 113325, 113319) |
| the mission timeline, row off: play3 (null) and play4 to 91,500 (Metal) | §11.2's table; play4's own records `records_ok` | 113336, 113347 |
| restore across a mission start: play3 from 26,600 (`HULK_BREAK_NATURAL=0`), at the last free-roam update (present 26,652) b217 takes a hole, b195 starts to collapse, b143 takes a hole; c01m02's data loads at 26,654 | at 26,657 c01m02 runs with 17 protected, **3 restored** (states 0, 1, 0); the records match the reference to 27,600 (only its known transients): the restored world is the original | 113372, the landed code (also 113359) |
| the same with Missions Too (`dev_break=2`) | c01m02 runs with 0 protected, 0 restored; the damage stays and the Hulk's path leaves the recording at 26,832 | 113374 |
| rollbacks across that start: `HULK_ROLLDEEP=26625-26720:10` in the same run | 96 rollbacks of 10 frames, 96 identical (the damage, the load, the set and the restore replay exactly) | 113372, 113359 |
| HULK_ROLLTEST 250..2,150 across the PRESSSTART->GAME load (c00m01's set made at 1,303) and three holes and collapses (1,900 / 2,000) | identical game hash | 113342 |
| co-op `coop:3200`, `HULK_COOP_MISPREDICT=5`, holes at 1,700 and collapses at 1,900 (studio) | no desync, 32 checks agreed, 118 / 119 rollbacks; both peers made c00m01's set (1 protected, set 46422d84) and agree on every state line (8f7b4401, 95e55e9d, d66cc799: the set's hash is in them) | 113373, the landed code (also 113357) |
| (found) co-op tests on **mac2** desync at 1,680 / 1,860 whatever the row: HEAD's build with the row off too (113362), on (113355, 113358), this lane's build with its mission code switched off (113354); on studio the same tests agree (113357, 113352, 113350) | a mac2-only co-op desync in HEAD, not breakable's: open (for the lead) | |
| Metal, `HULK_BREAK_SHOW=2`, play3 from 13,300 without natural damage | the protected buildings red in c01m01 (21,500) and c01m02 (27,500: the Division HQ tower with its targets; 29,000: the roof the cutscene plays on); records as the reference's known transients | 113361; crops build/wbreak4/crops |
| natural play (the row on, `HULK_BREAK_FROM` at each mission's start: play3 0, 13,300, 26,600, 36,000; play4 Metal from 57,000) | the recording's inputs leave its path within a few hundred updates of the first damage near the Hulk (a broken wall he would have hit, a building he would have climbed) and the recorded missions are not completed by those inputs; the game kept updating (missions failed and retried: state 1 / 2 and a data reload) except the 36,000 run (below); protected buildings refused 25-40 hits a run and took none (c01m02's HQ neighbours b45 / b69, c01m03's heli roof b601 and bio building b661, c01m04's soldier roofs b1133 / b1159) | 113337-113340, 113360 |
| pre-damaged world, the next mission played without damage: 30 buildings collapsed 700-1,500 units away (35,000), or 30 holes 0-300 units round the Hulk | the recording keeps its path (only the reference's transients) to 52,000: c01m03 is played and completed as recorded | 113368, 113370 |
| ... one building collapsed beside the Hulk at 35,000 (or 30 round him, 24,800 / 35,000) | his walk to the next marker leaves the recording's path | 113369, 113345, 113344 |
| (found, fixed by wcrash1) two runs on such a path crash later: "arena free of 0x028e5830, not an allocation" at present 50,310 (one or 30 collapses at 35,000, the world handed over at state 5, 47,721) and "game arena corrupt ... size 0x3e99999a" at 51,660 (natural from 36,000, handed over at 44,467) | not breakable's: the inputs took the game to the front end's Movie Gallery, where a replay's no-fmv lets movies' rumble events pile up past CFMVManager's 80-event buffer (0x001b7290; docs/journal.md wcrash1); the port builds now grow it, and the runs complete | 113345, 113340, 113364-113369; fixed 113401-113403 |

A replay cannot judge "finishable" once anything near the Hulk is damaged: its inputs are the original world's. What the
checks show is that nothing a mission's data places can be damaged while it runs, that damage from before is undone
exactly at its start, that damage away from the mission's path leaves the recorded mission playable to its end, and that
the sets are deterministic (rollbacks, a free-run snapshot round trip, co-op peers). Missions finished by hand with the
row on are the remaining check (a player).

### 11.5 The player row (done in §12)

The protection is in. The arena corruption two diverged natural runs hit (11.4) was not a stage 2 bug: it was the Movie Gallery under a replay's no-fmv overflowing the FMV manager's rumble buffer (docs/journal.md wcrash1, fixed in the port builds), so nothing found blocks the player row. For the player row: Gameplay Options > Breakable Buildings (Experimental) (`breakable`, Off / On with
the game's own strings, remastered default Off, remastered-only, per session: port_settings.c changes_game and
playthrough.py SIM_KEYS; one new string, the label), `dev_break` kept as its developer twin with Missions Too. Caveats a
player would meet: damage lasts the session only (2e), holes are boxes (3b), props break but don't tumble (3c).

## 12. The player row (wbreak5)

Files: src/platform/wasm/gfx/port_settings.c (the `breakable` row, `apply_break`), fe_options.c (its choices are the
game's On / Off), breakable.c (the session's end), tools/wasm_port.py (one more entry hook), tools/playthrough.py
(SIM_KEYS).

### 12.1 The row

Gameplay Options > **Breakable Buildings (Experimental)** (`breakable`): Off / On with the game's own strings
(`TBS_MENU_ITEM_CHOICE_OFF/ON`), so the label is the one new string. Remastered-only, remastered default Off, in no
Quality Preset (k_presets); faithful sessions, replays and scripted tests take Off unless pinned
(`HULK_SETTINGS=remastered=1,breakable=1`). It changes the game: port_settings.c `changes_game` (a recording's run
keeps it at its pinned value) and playthrough.py `SIM_KEYS` (a playthrough refuses it in `--settings`). Co-op guests
take the host's value with the rest of the host's settings line (hulk_settings_line / hulk_settings_session).

**The two rows.** `dev_break` stays as the developer twin (developer mode only; outside it it is Off): Off / On /
Missions Too. One value reaches breakable.c (`apply_break`, called by either row and by the remastered and developer
switches): the developer row's when it is not Off, else 1 when the player's row is On, else 0. So the player row is
always "On, missions protected"; Missions Too exists only in developer mode; turning the developer row Off hands control
back to the player's row (the damage stays when the value stays non-zero, and goes when it drops to 0, as before).

### 12.2 Session only

The user chose session-only damage (11-29). A session is one game from the front end to the front end:

- **Cleared at the front end.** An entry hook on FUN_000865d0 (GS_FRONTEND's entry in the game flow's state machine
  0x000873a0: the boot's first front end, the pause menu's Exit (`ExitSim "main"`, through GS_POSTGAME's FUN_000872a0 ->
  FUN_00086980, which unloads the world and its rooms) and a finished game) forgets every damage entry, room slot,
  pending hit, blast and prop record (`hulk: break: present N: the front end: the session's K damaged buildings
  forgotten`). A save is loaded (Continue Game, Load Game) and a new game started only from the front end (the pause
  menu has Save but no Load: Continue, Map, Objectives, Options, Move Gallery, Save, Abort Mission, Restart, Exit), so
  every game a player loads or starts finds the city whole. Abort Mission, Restart and a mission's retry stay in the
  session (a running mission's buildings are restored at its start anyway, §11.3).
- **Never saved.** Nothing of breakable.c reaches the game's save or a port file beside it; the table lives in
  hulk_game_state, so rollback snapshots, a co-op join package and a playthrough session's snapshot (the running
  session itself, not a save) carry it.
- By the front end the world is gone and SharedData::vfunc_2's hook has given every bound room its own arrays back, so
  the clear only forgets slots (it writes nothing into game memory). Game code calls the hook, so rollbacks and co-op
  peers clear at the same update. With the row off there is nothing to clear and nothing runs.

### 12.3 Missions

The player row only ever sends 1 (protect, §11.3): a running mission's own buildings take no damage and are restored at
its start. Missions Too is the developer row's alone; outside developer mode that row is Off. `HULK_BREAK_MISSIONS=0|1`
(tests) still overrides the policy.

### 12.4 Checks (wbreak5)

| check | result | job |
|---|---|---|

| play3 to 60,000, null renderer, the row at its default (Off), against a HEAD control | records identical ("no divergence"); the menus parsed again at 26,654 with the new label (strings 2,276 of 2,300 in a faithful session) | 113470 vs control 113467 (also 113426 vs 113414) |
| HULK_ROLLTEST 1,890..2,150, the row On (`remastered=1,breakable=1`), gameplay input, three holes at 1,900 and their collapse at 2,000 (`HULK_BREAK_MANY`) | identical game hash; building state 315c4509 after the holes | 113454 |
| co-op `coop:3200`, `HULK_COOP_MISPREDICT=5`, the row On, holes at 1,700 and collapses at 2,300 (the guest joins at 1,800) | no desync, 23 state hash checks agreed; both peers' building state 315c4509 (1,902) and d66cc799 (2,502 on), the guest with the host's settings | 113442 |
| save, then load: from play3's save (c01m03 free roam, downtown_night), three holes and a collapse at the church hub (2,000 / 2,100), pause > Save (overwrite), Exit to Main Menu, Story Mode > Continue Game | the front end forgets the 3 damaged buildings at its entry (3,608: "0 room slots still in use": the rooms were already given back); the game loads the save just made with 0 damaged buildings and building state 94f92f23, the state of the first load before any damage; the save written with the damage is byte-identical to one written by the same play with the row Off | local null runs of 113415's app (build/wbreak5/run6, run7); the menu path from Metal shots 113436, 113453, 113461, 113465, 113468 |
| Metal, Gameplay Options in the pause menu (the row On) | "Breakable Buildings (Experimental): On" in the screen's eighth place, the label fits | 113435 (build/wbreak5/out/113435/tests/menu/cand/shots/game-3100.png) |
| `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`, Metal, Desktop preset, the row On, three holes and a collapse beside the Hulk | 0 unbound samplers in every 300-present window | 113456 |
