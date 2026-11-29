# Weather (wrain1, D255 item 8)

Rain, wet streets and puddles that build up and dry over minutes. Video Options > **Weather**: Off (Original) /
Occasional / Always Rain (`rm::kWeather` = 37, remastered default Occasional; Quality Preset: Handheld Battery Off,
Handheld Performance and Quality Occasional, Desktop Occasional). Picture only: the game has no weather, and none of
this is game state. Code: run/app/weather.cpp (the model, the wet look and the rain), shaders/rm_weather.sh (the
puddles, ripples and splashes, keyed to world x/z), fs_rm_wet.sc, fs_rm_rain.sc, the reflections' G-buffer (ssr.cpp,
fs_rm_ssrmask.sc), and gfx/weather.c (the location, in the module).

## When it rains

- **Where.** gfx/weather.c reads the loaded location's name (CWorldStreamManager: CGame's +0x28, CGame the World's
  +0x54; its char[32] at +4: `downtown_night`, `outskirts_day`, ...) at each present and sends the runner a word
  (gfx_quality what 0x10e, caught in app.cpp like lens.c's 0x101..0x104): a 24-bit FNV-1a of the name and a class. Open
  skies (downtown in every light, the outskirts, the church, the crossroads, the dam, Banner's cabin) may rain; the
  desert tutorial, the proving ground and the interiors and facilities never do, nor does the front end (no World).
- **When.** Occasional cuts the clock into 4-minute slots; a slot rains when a hash of the session's seed, the
  location and the slot says so (about one in three), at its own strength (0.4 .. 1). Always Rain rains in every slot
  (0.55 .. 1). The seed is drawn at launch (`HULK_WEATHER_SEED` pins it), so the weather differs between sessions; a
  co-op guest takes its host's (below). The clouds gather ~50 s before a rainy slot (overcast ramps over ~40 s); the
  rain follows them in and out over ~25 s.
- **The clock** (wweather2) is the game's virtual clock, `SIM->clock` (the 733 MHz counter the game's
  QueryPerformanceCounter reads, paced to real time in free play), which gfx/weather.c sends at each present as
  gfx_quality word 0x10f (its milliseconds, low 32 bits; the runner unwraps it by the signed difference). It is game
  state the runner only reads: every co-op peer has the same value at the same frame, a rollback's resimulated frames
  present nothing (a present always sees the frontier's clock), and a restore puts it back with the game. Between the
  game's updates the model's time follows the display clock (`interp_display_time()`), pulled 5% a present toward the
  game's and set to it when they differ by more than a second (a join, a restore, a load's jump), so 60/120 fps move
  smoothly and take the same weather at a game frame as 30. Without the word (no world yet) the display clock alone.
- **The state is a function of the clock.** The model steps on a quarter-second grid of the clock with exact float
  steps only (+, *, fmin, fmax: x86-64 and arm64 agree), from a grid point where its state is known exactly: Occasional
  starts at the 430th second of the latest pair of dry slots (by then any earlier rain has ramped out in 25 s and the
  puddles dried in 400 s: all zero; searched back up to 40 slots), Always Rain two slots back from zero (every run
  saturates within 360 s: wet, puddles and overcast 1, the rain at its slot's strength). A new location, setting or
  seed, a restore or a jump of over an hour starts it again there, and between grid points the state is interpolated.
  So a peer that joins late, a run after a restore and a run that has played all along show the same rain, wetness,
  puddles and clouds at the same frame, and a location loaded mid-rain is already wet.
- **Co-op** (wweather2, docs/multiplayer.md §24): the Weather row travels with the host's settings; the host's seed
  travels in the join package (an `HKW1` block after the snapshot, read only when present: no protocol change); the
  location and the clock are game state. Peers' weather agrees at a frame whatever their display rates or join times.
  The rain's streak animation runs on the same time, so even the streaks fall in step (within the display clock's
  pull, a few ms).
- **Wetness** builds while it rains (~90 s of heavy rain soaks the streets) and dries over ~4 minutes; the puddles
  spread after it (~150 s) and go slower still (~400 s).
- **Lightning** in heavy rain (> 0.65): a rare, subtle flash of two pulses, mostly on the sky.
- The model advances once a presented frame (above): a pause or a hitch over 0.25 s of display time adds nothing, a
  60/120 fps display neither repeats nor skips time, nothing doubles after a rollback (no draw writes module memory,
  and resimulated frames present nothing), and a restore (`HULK_ROLLTEST`, a ring restore) takes the weather back to
  the restored frame's, as the game's picture goes back.

## How it looks

- **Reflections' G-buffer** (ssr.cpp), built whenever the weather shows (clouds, rain or wetness), with Reflections Off
  too (then it is only the wet look's mask; no trace): a room's ground is wet ground at a strength that grows with the
  wetness (0.15 .. 0.7, never less than the night's), smoother as it soaks; puddles (rm_weather.sh `wxPuddle`: two
  octaves of value noise in world x/z, the spread lowering the threshold) are standing water at full strength, roughness
  0.02, their normal rippled by the rain's rings (`wxRipple`); grass stays matte. Lit fixed-function props and cars take
  a wet sheen (0.3 x wetness). A room's surfaces carry class + 4 while the weather shows (the composite reads the class
  mod 4).
- **The wet look** (fs_rm_wet.sc: scene x a + rgb), once the world pass's opaque draws are done (its first translucent,
  stencil or 2D draw; else the frame's first effect): the ground darker as it soaks (x 0.68 at full wetness), puddles
  and their damp rims darker (x 0.45: their light is the reflection), walls a little (x 0.88), faded out by 160 units
  (the fog). The overcast dims the picture (x 0.76 by day, x 0.93 at night) and adds a grey cloud light from the fog's
  colour.
- **The rain** (fs_rm_rain.sc: added; and the overcast's sky, dimmer and greyer), at the frame's first effect (after the
  reflections' composite, before HDR's tone map, never over the HUD): streaks on four cylinders around the camera (1.3,
  2.7, 5.7, 12 units), in a grid of the cylinder's arc length and world height that falls at 9 units/s with a slight
  wind; hidden behind nearer scene depth; about a pixel wide at any distance and fading when thinner. Lit by the sky
  (the rooms' fog colour) and by the Night Lights' list (lamps, shop fronts, cars, fires: rm_city.sh) at each streak's
  point. Splashes: small crowns on the ground within 30 units (none where a pixel covers more than a crown: they would
  sparkle). A faint mist with distance, and the lightning. The overcast's sky is dimmed more (x 0.55 by day) and greyed
  here, at the first effect, because some locations draw sky layers after the world's first translucent draw; the sky is
  a G-buffer pixel with no opaque world draw or a far one that is not a room's (a depth threshold cut outskirts_day's
  sky in two). Letterbox rows (black across three blitted columns of the scene) take no rain.
- **Sun behind clouds**: `rm::weatherSun()` (1 .. 0.35 with the overcast) scales the sun shadows' darkening
  (shadows.cpp) and the light shafts (rays.cpp).
- Not done: droplets on the Hulk, the sky dome's own clouds (atmosphere.cpp belongs to
  wfix1's sky work).

## Cover (wpol2)

Rain stops under overhangs, bridges and awnings, and the ground under them stays dry. run/app/raincover.cpp keeps a
top-down depth map of the world's rooms around the camera (512 x 512 D16 over 256 x 256 units: half a unit a
texel; orthographic from straight above, depth the height below the map's top, 200 units over its centre, 400 deep):
each texel holds the highest room surface over it. shaders/rm_cover.sh `rmRainOpen(world point)` is 0 where a room
surface lies more than 0.7 units above the point (kerbs, slopes and steps are not cover), 1 open, filtered over a texel
(s_rmCover, stage 7, a compare sampler); off the map, open.
- The rain's streaks (each streak's point on its cylinder) and splashes (fs_rm_rain.sc), the ground's darkening and its
  puddles in the wet look (fs_rm_wet.sc) and the puddles, their ripples and the wet ground's stronger, smoother
  reflection in the G-buffer (fs_rm_ssrmask.sc: under cover the ground takes its dry strength and roughness,
  `u_rmSsrDry`) take it. Walls keep their (wind-driven) wetness, and the mist and the overcast are everywhere.
- The rooms are static and in world space, so the map persists. A room draw (an unlit opaque fixed-function draw of the
  world pass whose modelview is the view, shader kind <= 2) is drawn into it once, the first time it is seen, with its
  own constants (vs_rm_cast_ff + fs_rm_covercast, no textures: a railing's holes are cover too). Every room draw seen
  is kept (packet and constants) while its buffers live; when the camera is more than 64 units (or 60 in height) from
  the map's centre the map is centred again (on a 16-unit grid), cleared, and the kept rooms are drawn back in, 256 a
  frame, whether they are on screen or not. In steady play nothing is drawn, and the map's view is set up only in a
  frame that draws into it (an empty view touched every frame cost ~0.3 ms of GPU on studio). A buffer written in
  consecutive frames is dynamic and never kept (it was drawn into the map again every frame).
- The program pairs vs_rm_cast_ff with fs_rm_covercast, whose inputs repeat vs_rm_cast_ff's outputs: bgfx refuses to
  link a program whose fragment inputs differ from its vertex outputs (rm::program returns kNoHandle).
- The sun's shadow atlas is no stand-in: play3's sun is ~54 degrees up, so an overpass's shadow lies 0.73 x its height
  away from what it covers. Trees (vertex program 6), glass canopies (blended) and props do not cover.
- Only while the weather shows (rain or wetness); off with the Weather row. `HULK_COVER=0` turns it off,
  `HULK_COVER_LOG=1` logs the rooms kept, drawn and the centre every 300 presents (and each recentre),
  `HULK_COVER_AB=N` times the lookups in turns (the map is kept up in both), `-N` the whole pass (an upper bound:
  each on turn first draws in what the off turn missed); `HULK_COVER_SHOW=1` paints the ground under cover red (the
  wet look, fs_rm_wet.sc).

## Knobs

`HULK_WEATHER=RAIN:WET[:PUDDLES]` forces the state wherever it may rain, whatever the row (tests: `1:1` raining and
soaked, `0:0.7` drying); `HULK_WEATHER_ANY=1` rains anywhere (the desert too); `HULK_WEATHER_SEED=N`;
`HULK_WEATHER_LOG=1` (the module's location lines, the runner's state every 300 frames, each grid restart, and the
grid's exact state every 30 s of the clock: `weather: at T s: ...`, the same on every peer);
`HULK_WEATHER_SHOT=S,...` (tests: a screenshot `weather-S.tga` in `HULK_GFX_SHOT_DIR` at the first present whose game
clock reaches S seconds, the same frame on every co-op peer, with a log line of the state); `HULK_COOP_TEST_VIEW=k`
(netplay.c, tests: a guest follows Hulk k, so two peers' shots show one place);
`HULK_WEATHER_LOOK=ground,walls,puddles,streaks,splashes,mist,cityShare,overcast`; `HULK_WEATHER_AB=N` (cost turns).

## Verification

Metal runs with the player's settings pinned (build/wfire1/settings.txt + weather) at 1280x960: play3 and play4 with
`HULK_WEATHER=1:1` against a HEAD control keep their records identical (`records_ok`); the desert stays dry; drying
(`0:0.6`) and the unforced schedule (`HULK_WEATHER_SEED`) behave as above; `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2` reports
0 unbound samplers. Cost while raining: ~0.23 ms GPU on studio at 1280x960 (Reflections Low or Off). Job numbers in
docs/journal.md (wrain1).
