# Destructible buildings (wbreak1, D258 stage 1: feasibility and a prototype)

The user's goal (D258): ideally every building in the city can be destroyed. This page is stage 1: how the game
represents buildings and how its collision is queried, what can be hooked to cut and replace geometry and collision,
a working prototype (developer mode > Gameplay Options > Breakable Buildings, `dev_break`), what it costs, and a costed
plan for stage 2 (every building, persistence) and stage 3 (polish, mission protection). The background on how the
original breaks things (smart props, decals) is [destruction.md](destruction.md) 1.1-1.6; this page does not repeat it.

Remastered only: the row is a developer row (off in faithful sessions, replays and tests unless pinned), it changes the
game, so it is per session, and with it off play3's records are unchanged (section 6).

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
| 2a | the building index: per location, render + collision triangles grouped into buildings by footprint and connectivity across rooms; per building its rooms, faces, box and cell grid; built offline from the player's rooms.rcf into build/ (as the far field's index), loaded by the module at location load (a host file read into the arena, so peers with the same disc agree) | 2-3 weeks |
| 2b | storage per room mesh instead of per building: one copy of a room's arrays holding every building of that room; slots for the 20 loaded rooms; cells and damage per building in a table keyed by (location, building), independent of rooms | 1-2 weeks |
| 2c | the far field, decals and window interiors follow the masks (the far field drops a destroyed building's triangles from its location buffer by the same rule; decals on removed faces fade) | 1 week |
| 2d | props on a building: the smart props whose base lies in broken cells take the game's own damage (`FUN_001d6ec0`) and fall | 1 week |
| 2e | persistence: the damage table written beside the save (`HULK_SAVE_DIR`, a port file named after the slot) and in the co-op join package (already, being game state) | 1 week |
| 2f | tuning: hit points by building size and material, the Hulk's attacks (charged hits, thrown cars, landings) scaled, cells sized for picture and collision cost | 1 week |

**Stage 3: polish and mission protection (6-8 weeks).**

| step | content | size |
|---|---|---|
| 3a | mission protection: a list per mission of buildings that must stand (objectives, trigger volumes `<prop>_tv`, scripted climbs, spawn points), from the missions' scripts and data handlers (names and volumes, paraphrased into build/ data); protected buildings take decals only | 1-2 weeks |
| 3b | the look: Voronoi-cut cells (the cell boundaries jittered per building, the same in module and runner), textured insides (floors, rebar, ceiling slabs), broken edges taking the facade's texture | 2-3 weeks |
| 3c | the collapse: structural (a floor without support below falls as a slab and breaks on landing), lumps as simulated bodies in the game's own physics through the smart-prop spawner (wdest0 B2), dust clouds and camera shake by the game's own effects | 2-3 weeks |
| 3d | AI and streaming: patrol paths across rubble (ray checks), the despawn and streaming budgets with rubble, clean-up crews (destruction.md 4.4) | 1 week (crews 3-4 more) |

The decisions to take with the user: whether missions may break their buildings at all (3a), and whether broken
buildings persist across saves (2e) or only for a session.
