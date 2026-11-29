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
- **When.** Occasional cuts the display clock into 4-minute slots; a slot rains when a hash of the session's seed, the
  location and the slot says so (about one in three), at its own strength (0.4 .. 1). Always Rain rains in every slot
  (0.55 .. 1). The seed is host-local, drawn at launch (`HULK_WEATHER_SEED` pins it), so the weather differs between
  sessions and between co-op peers: it is never game state, so nothing needs to agree. The clouds gather ~50 s before a
  rainy slot (overcast ramps over ~40 s); the rain follows them in and out over ~25 s.
- **Wetness** builds while it rains (~90 s of heavy rain soaks the streets) and dries over ~4 minutes; the puddles
  spread after it (~150 s) and go slower still (~400 s). A newly loaded location starts in its slot's weather, already
  wet if it is raining.
- **Lightning** in heavy rain (> 0.65): a rare, subtle flash of two pulses, mostly on the sky.
- The model advances once a presented frame by the display clock (`interp_display_time()`): a restore, a pause or a
  60/120 fps display neither repeats nor skips time, and nothing doubles after a rollback (the state is the runner's, no
  draw writes module memory, and resimulated frames present nothing).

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
- Not done: rain stopping under overhangs, droplets on the Hulk, the sky dome's own clouds (atmosphere.cpp belongs to
  wfix1's sky work).

## Knobs

`HULK_WEATHER=RAIN:WET[:PUDDLES]` forces the state wherever it may rain, whatever the row (tests: `1:1` raining and
soaked, `0:0.7` drying); `HULK_WEATHER_ANY=1` rains anywhere (the desert too); `HULK_WEATHER_SEED=N`;
`HULK_WEATHER_LOG=1` (the module's location lines, the runner's state every 300 frames);
`HULK_WEATHER_LOOK=ground,walls,puddles,streaks,splashes,mist,cityShare,overcast`; `HULK_WEATHER_AB=N` (cost turns).

## Verification

Metal runs with the player's settings pinned (build/wfire1/settings.txt + weather) at 1280x960: play3 and play4 with
`HULK_WEATHER=1:1` against a HEAD control keep their records identical (`records_ok`); the desert stays dry; drying
(`0:0.6`) and the unforced schedule (`HULK_WEATHER_SEED`) behave as above; `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2` reports
0 unbound samplers. Cost while raining: ~0.23 ms GPU on studio at 1280x960 (Reflections Low or Off). Job numbers in
docs/journal.md (wrain1).
