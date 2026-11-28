# Per-pixel lighting and dynamic lights (the app's Lighting and Dynamic Lights options)

wlight1, 2026-11-22 (user: "per-pixel lighting as well as the health orbs giving off light and making the ground
glow"). Remastered-edition picture options of the wasm app's runner (docs/wasm-port.md "The macOS app",
docs/remaster.md 2.5 and 5.3): output only, so game state is the same with them on or off.

## How the game lights things

- **Baked world.** Rooms and the location's static geometry are drawn unlit (`LIT` 0 in 3,368 of 3,390 world shaders):
  their light is in the vertex colours, often with a second modulated texture layer (remaster.md 2.3). 70% of room prim
  groups carry no normals.
- **Fixed-function lights** (vertex program 0, `vs_vp_ff.sh`): characters' props, pickups and the lit shaders. Up to
  four Direct3D lights (directional, point; spots lit as points), in camera space, with the D3D material, the ambient
  light and Blinn specular with a local viewer, evaluated per vertex. The game never sets NORMALIZENORMALS, so a scaled
  model's normals keep their length.
- **The skin programs** (`skin`, `skin_onebone`): four directional lights, specular from the first (half vector with
  the view axis), evaluated per vertex. The Hulk is drawn with `skin` (whulk1: 4 meshes, texture ordinal 1209, the
  first three twice, in the world's pass, at play3's 7,000 and 36,000 alike; hiding the texture with HULK_LIGHT_HIDE
  removes him). The fixed-function path with two-sided lighting (vertex program 6, `vs_vp_ff2s`) draws foliage (the
  city's trees and bushes at 36,000), lit by four directional lights (a key, a fill and two weak ones from the side),
  and props come through vertex program 0 lit. (wlight1 took the vp6 draws for the characters.)
- **Lights the game chooses** per object (`LightsChooser`, remaster.md 2.5). Nothing lights the world dynamically.

## Per-pixel lighting (Lighting: Per-Vertex (Original) / Per-Pixel)

A lit draw (vertex program 0 with LIGHTING on, or a skin program) is drawn with a per-pixel program of the runner's
(`src/platform/wasm/run/app/shaders`, compiled by `tools/rm_shaders.py` into the app; the faithful shaders under
`src/platform/sdl/pddi/shaders` and the Wine image are unchanged):

- the vertex shader is the faithful transform (same constants, bones, texture coordinates, HUD shift) that outputs the
  camera-space position and normal (direction plus the faithful length) and the colour without the lights;
- the fragment shader evaluates exactly the faithful light model per pixel (the same functions, constants and clamps),
  then includes the faithful combiner (`shaders/vp/fs_vp_stage.sh`) with its two vertex colours replaced by the lit
  ones: every combiner key gets a generated per-pixel program `fs_pxcmb_<hash>` beside `fs_cmb_<hash>`, and draws the
  faithful sink combines generically use the generic per-pixel combiner.

At a vertex both give the same colour; between vertices the per-pixel light is smooth (no Gouraud banding on low-poly
characters, round specular highlights). Draws the game counts pixels of (occlusion queries), 2D and orthographic views
and the other vertex programs (refraction, proximity, two-sided) keep the faithful programs.

## Dynamic lights (Dynamic Lights: Off (Original) / Orbs and Fire)

Health orbs and the other glowing pickups become point lights for the draws around them, and fires and explosions
cast a fire-coloured light ("Fire" below; wfire1):

- **Finding them** (identification): in the draw stream, no game state read. An orb is drawn as a pair, twice a frame
  (two passes): a camera-facing sprite (6 transient vertices, already in camera space) and then a 14-vertex mesh with
  no vertex colours and the same texture, both additive (one, one), unlit, fixed function. The mesh's content key
  differs between locations (the tutorial's and the city's), the pair's shape does not, so the pair is the signature
  (found with `HULK_LIGHT_DUMP=a:b:file`, a list of a frame's draws, and `HULK_LIGHT_HIDE=ordinal,...`, which hides the
  draws of a texture). The textures are grey and the draws carry no colour of their own, so the light is the orbs'
  green. The other glowing pickups and effects (the red and blue pickups in the city) are a follow-up.
  The game sorts its blended draws back to front, so the sprite and the mesh are adjacent only in some frames, and
  in either order: an adjacent pair names the mesh (its prim buffer and texture), and a named mesh is an orb by itself
  from then on (wpol1). Counting only adjacent pairs found each orb in some frames and not the next: the flicker.
  The position is the draw's camera-space translation, read from its vertex constants (so the interpolated position
  under the 60/120 fps display rates, which re-draw recorded streams with blended constants).
- **Applying them:** a draw receives the lights through its per-pixel program: a smooth falloff to zero at the
  light's radius (8 units) and a wrapped N.L. For the baked world (unlit draws) the light adds to the vertex colour (the baked
  irradiance) before the combiner's texture modulation, so the ground under an orb glows in its texture's colour.
  Surfaces without normals use the face normal from screen-space derivatives.
- **Colour and day** (wsweep2): the light is the faithful sprite's mint green (0.4 / 1 / 0.5; it was 0.45 / 1 / 0.3,
  which read lime on the sand and the city's greenish streets), at full strength at night and 0.3 of it by day
  (rm::nightAmount: the sun's baked light already fills the ground; play3 f10000 showed a lime pool 8 units wide).
  The Night Lights skip an orb's glow (rm::orbAt): they took an orb's sprite for a glow and lit it a second time, lime
  and over 10-18 units (f41000). wfire1: by the texture *and* the place (within 2 units of an orb found this frame or
  the last): play3's yellow pickups use the grey glow texture 1205 that every fire's halo sprite uses too, so the
  texture alone (wsweep2's rule) kept all fire halos out of the lights. A pickup whose sprite has a tint of its own
  (vertex colours, saturation over 0.35: the yellow pickups' 0.67 / 0.55 / 0.09) lights in that hue; untinted sprites
  (the health orbs: a green texture, white vertices) keep the orbs' mint (they lit the yellow pickups mint before).
  `HULK_LIGHT_ORB=strength,radius,day,r,g,b` tunes them.
- **Sizes** (wfire2, D254: "dim the orb light slightly if they're the small orbs"): the game's collectables are three
  templates (smart_props/collectibles: powerMinor, powerMedium, powerMajor; Lua `collectables_on_enemy_death` spews
  small / medium / large by worth, and `collectable_spawn_power_minor/medium/major/full` by the Hulk's health). Each is
  its own mesh (prim buffer) per location, drawn with the same 14-vertex pair. Their sprites' half-spans in play3
  (camera space, world units): powerMinor 0.98 (the small green orbs: the desert tutorial, the five beside the fire at
  f41000), powerMedium 2.05 (green), and 2.81-2.84 for powerMajor (green, untinted) and the yellow pickups (tinted
  1 / 0.82 / 0.14, glow texture 1205). Every adjacent pair votes on its mesh's size (small below 1.5 units); the
  majority decides, since a mesh is sometimes adjacent to another orb's sprite of the same texture (a medium mesh
  beside a small sprite). A small orb lights at 0.65 of the strength over 0.8 of the radius (6.4 units); the others
  keep 1 and 8. `HULK_LIGHT_ORB_SMALL=strength,radiusShare,largestSprite` tunes it; `HULK_ORB_LOG=N` prints each orb
  light every N frames with its size votes. At f41000 the wet street's G-R (box 640,620-1000,760) went +7 -> +4
  (faithful -5, orbs off +2).
- **Order within a frame:** the world is drawn before the effects, so a frame's orbs are known only after the ground
  is drawn. The lights are kept in world space and applied the next presented frame: each frame's camera (the view
  matrix) is taken from the first static world draw, whose modelview is the view. One presented frame of latency in
  world space is invisible for a pickup (they hardly move); the camera's own motion is exact. The draws before the
  frame's first world draw (the Hulk, ~6 a frame) take the lights placed by the last frame's camera (wpol1).
- **Which draws take them** is decided as each presented frame is drawn (`rm::Pass::late`), never when an interpolated
  update's draws are recorded (`packet`), when no frame's lights are known yet: before wpol1, at 60/120 fps with
  Shadows off the ground never took an orb's light.
- Lights are render-only state, rebuilt every presented frame from the stream (nothing to snapshot or restore:
  rollback and HULK_ROLLTEST are unaffected), at most 8 per frame (the nearest to the camera). Only opaque draws of
  the world's pass receive them (not the glows themselves, nor the HUD's models, which have a camera of their own).
- `HULK_LIGHT_LOG=1`: per-pixel draws and lights a frame, and some orb positions;
  `HULK_LIGHT_ORB=strength,radius,day,r,g,b` and `HULK_LIGHT_ORB_SMALL=strength,radiusShare,largestSprite` tune the
  lights (development); `HULK_ORB_LOG=N` each orb light every N frames, with its kind. `HULK_LIGHT_TRACE=a:b`: one line for each presented frame a..b (counted from the
  start): the camera, the draws that took the lights, the orbs found (camera space) and the lights applied
  (build/wpol1/scripts/lt.py, lt2.py count the frames where a light goes off and on again).


## Fire (wfire1; part of Dynamic Lights)

Fires and explosions light the world around them in a fire's colour, flickering, for as long as their glows last.
The lights go into the Night Lights' tiled list (nightlights.cpp, kind 0 points, rm_city.sh), so every per-pixel
program takes them (the baked world, characters, cars) and the soft particles' smoke (fs_px_soft.sc) and the
atmosphere's mist are lit by them; they are placed whenever Dynamic Lights is on, with Night Lights on or off, by day
and at night. No shader changed.

- **Finding them** (draw stream only): the game draws fire as additive particles of the world pass (transient
  camera-facing quads, fixed function, unlit, one / one): in play3 flame batches (texture 1156, 60-100 quads a draw,
  vertex colour ~0.4 / 0.3 / 0.2), a halo sprite over each fire (1205, ~14 units, 1 / 0.81 / 0.66), fireball and
  flash sprites (1186, 1 / 0.86 / 0.49), embers and sparks (1193, 9490, 1196, 1182). A glow's emitted light is, per
  triangle, the texture's mean (premultiplied) x its vertex colours (x their alpha when blended src-alpha / one) x its
  area. A draw is a fire's when that light's hue is warm: red the largest, green 0.3-0.92 of it, blue at most 0.7 of
  it and not above green. The city's lamps (1 / 0.98 / 0.89), tail lights (red), the orbs (green) and the smoke's
  big warm-grey blobs (1174, blue 0.73-0.8 of red) are not. Glows within 2 units plus half their extent are one fire;
  its power is the sum (luminance), its place the power-weighted centre (`HULK_FIRE_LOG=2:A:B` prints each glow).
- **Life:** a fire is matched to last frame's within 3 units plus half its extent; its power follows the glows' up
  fast (0.6 a frame) and down a little slower (0.4), and once its glows are gone it falls by 0.55 a frame (gone in a
  few frames: a flash lives as long as its sprites). A lone warm sprite of constant power seen for a second (a sodium
  lamp's glow, not a fire) is left to the Night Lights (`steady` in the log).
- **Its light:** the colour is a flame's (1 / 0.48 / 0.15), towards an ember's (1 / 0.30 / 0.07) as the power falls
  below its recent peak and towards a flash's (1 / 0.68 / 0.38) while it rises: the glows' own hue (yellow-white) is
  not the light's. Strength 2 x sqrt(power / 30), at most 3x, and radius 10 x sqrt(power / 30) (4..36 units): a
  burning car (power ~70) lights the street 18 units around, a helicopter exploding 25 units up (~1,000) still
  reaches the ground. A flicker of +-18% (three sines, 7-18 Hz, a phase per fire) runs on render time
  (interp_display_time: the same picture at any display rate). Same by day and at night (`HULK_FIRE=strength,
  dayShare,radius,maxRadius,power,flicker`). The fires come first in the list (never crowded out by lamps).
- Render-only: no game state is read or written; lights are rebuilt from the stream every presented frame.

## Characters (Character Lighting: Original / Enhanced)

whulk1, 2026-11-25 (D249, the user's visual pick 4: "the Hulk reads flat and dark at night"). The game draws the Hulk
(and so every co-op Hulk) with the skin vertex program, four directional lights a vertex. His light is mostly the
material's ambient and the key, and in most of play3 it reaches the vertex colour's clamp at 1 over much of his body:
a flat, saturated green that a rim or a normal change added under the clamp does not alter (whulk1's first builds
changed at most 5 of 255 levels). With the row on (remastered default) every skin draw takes the per-pixel program
`fs_px_char` (the generic combiner; with Lighting off too), whose character path (`PX_CHAR` in fs_px_stage.sh, uniform
`u_rmChar[3]`, set by lighting.cpp for each draw; all zero is the faithful per-pixel light) changes the skin model:

- **detail normals** from the base texture: its luminance (stage 0 as the combiner samples it) read at the pixel and one
  screen pixel across and down, as a height, perturbs the normal (Mikkelsen's bump mapping of unparametrised surfaces:
  no tangents, no generated textures or handles, three texture reads). The painted muscle lines and creases read as
  dents under every light. Depth 0.1 camera units for a luminance step of 1 (0.2 looked embossed, 0.04 invisible).
- **wrapped diffuse**: each of the four lights reaches past the terminator ((N.L + w) / (1 + w), w = 0.25, the faithful
  term at full facing), the wrapped part a little warm (1, 0.8, 0.65): a softer, skin-like falloff.
- **a soft shoulder** instead of the clamp: the light is the faithful one up to 0.4, then rolls off exponentially
  towards 1, so the shape of the light stays where the faithful clamp made a flat area (a light of 1 ends at 0.78,
  1.5 at 0.90).
- **a rim** along the silhouette ((1 - N.V)^3), added after the shoulder (up to 2 before the combiner's texture
  modulation, which clamps; so the rim takes the skin's own colour, no white glow): the key light's (the first light, the sun
  or the moon; stronger when it is behind the figure, and only on its side; 0.8 x 0.35 by day, 0.8 at night), the
  night lights' (rm_city.sh's `cityLight` with the normal bent away from the camera: the lamps and signs behind the
  figure, soft-limited c / (1 + max(c)) so that a big glow such as play3's 30,000 mission beacon is not a floodlight;
  0.8) and the night sky's (the rooms' fog colour lifted to a luminance of 1.4 x 0.25 = 0.35, times the night amount:
  0 by day).

Identification is the draw class (the skin programs), not a texture or buffer key: it holds for every location, every
Hulk skin and every co-op Hulk, and any other skinned character gets the same treatment. Output only (no module memory
is read or written); play3's records are identical with the row on or off. `HULK_CHAR_LOOK=key,night,wrap,detail,sky,
knee` tunes the terms (development); `HULK_CHAR_AB=N` times the look off and on in turns (`hulk-app: character
lighting cost:`).

**Co-op tints (wskin2).** A skin draw the module tags as an extra co-op Hulk wearing player 0's skin (a mission's
forced skin; `DrawPacket::instance` = "HULK" << 32 | k, gfx/skins.c, docs/multiplayer.md section 20) takes
`fs_px_chartint`, fs_px_char's program with `PX_TINT`: the combiner's output (its final `saturate(c)`, redefined as
fs_px_soft.sc does) keeps its luminance and moves 60% towards player k's tint (`u_rmTint`; player 1 red, player 2
blue; `HULK_SKIN_TINT=r,g,b,s;r,g,b,s`). It applies whatever Character Lighting is (off: u_rmChar zero, the faithful
per-pixel light). The other programs are unchanged (`PX_TINT` is defined only there).

## Settings and cost

Rows in `port_settings.c` (faithful value off, remastered default on): `lighting` 0/1, `dyn_lights` 0/1/2,
`char_light` 0/1 (rm::kCharLight). With
Shadows on (docs/hdr-shadows.md) every opaque draw of the world pass takes a per-pixel program too, which samples the
sun's shadow atlas (fs_px_stage.sh `pxShadow`); the world pass is identified by the game's pass id
(`rm::currentGamePass`), since the runner's views may split it. Costs are
in docs/wasm-port.md's renderer options table (measured with HULK_RM_LOG / HULK_LIGHT_LOG).
