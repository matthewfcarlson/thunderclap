# Light shafts (the app's Light Shafts option)

wrays1, 2026-11-28 (D249/D250: the user's visual pick #5). A remastered-edition picture option of the wasm app's runner
(run/app/rays.cpp, shaders fs_rm_rays.sc / fs_rm_raysapply.sc), an rm pass (rm_pass.h, wr2). Output only: nothing
reads or writes the module's memory, and play3's checkpoint records are the same with the row on or off.

| row | values (faithful first) | remastered default | Quality index |
|---|---|---|---|
| `light_shafts` Light Shafts | Off (Original), On | On | rm::kLightShafts = 32 |

The row borrows hdr's choice strings (fe_options.c `k_borrow`): it adds one string, its label.

## 1. Which approach

Two common ways to draw light shafts:

- **Screen-space radial blur** from the sun's position on screen (occluders from the depth buffer). Cheap, but it shows
  only while the sun is on or near the screen. In play3 the key light is high (the desert's and the city's travel
  direction (-0.58, -0.81, 0.07): ~54 degrees up) and the game's camera looks roughly level, so the sun is almost never
  on screen; this would draw nothing most of the time.
- **Ray-marched in-scattering through the shadow map.** Each view ray is walked from the camera to the surface (or to
  the shadows' reach for the sky), and at each step the sun shadows' atlas (shadows.cpp) says whether that bit of air is
  lit. Shafts come from any occluder in the shadows' range, the sun on screen or off it, and the Hulk, cars and props
  cast volumetric shadows too. This is the one used.

## 2. The pass (rays.cpp)

- **Where.** In the world's pass, once its opaque draws are done, at its first translucent / stencil / 2D draw (the
  point where the ambient occlusion and the atmosphere run; after both), else at the frame's first effect. The shafts
  are under the particles, glows, explosions and the HUD: a flash adds nothing to them and they add nothing to a
  flash (no part in white-outs).
- **The march** (fs_rm_rays.sc, half size, RGBA16F): 24 steps along the view ray, closer together near the camera
  (t ~ s^2), to the surface or the shadows' reach (30/150 units High, 60 Low, in view depth); each step takes one
  compare tap in the atlas's characters/objects row and one in the world's row (both cascades, chosen by view depth as
  the receivers do). The air's density falls off with height above the camera (e^(-0.012 h)) and is zero in the first
  6 units (the Hulk stays crisp). A Henyey-Greenstein lobe (g 0.7, capped at 5x the side-on value) makes it strongest
  looking towards the sun.
- **Only the difference shows.** The atmosphere (and the game's fog) already put the sun's light into the air
  uniformly. The pass takes a share of each ray's air as already lit (`base`, 0.85) and draws only the difference: air
  lit more than that adds the key light's colour, air shadowed more dims what is behind it (at most 30%). An open,
  fully lit view gets a faint lift; the contrast is where light and shadow meet in the air.
- **Steady without TAA.** The march starts at a 4x4 Bayer offset per pixel; the apply (fs_rm_raysapply.sc, full size)
  gathers the 4x4 half-size texels around each pixel, each offset once, with depth weights (edges stay sharp), so the
  noise cancels in every frame and nothing accumulates over time (wlook3's rule). The shadow cascades are texel-snapped,
  so the shafts do not shimmer as the camera moves.
- **Night: lamp cones.** Each street lamp of the Night Lights' list (rm_city.sh kind 1, light mostly downwards) gets a
  soft cone of light in the mist below its head, per pixel in closed form from the tile lists (the ray's nearest
  approach to the cone's axis, a gaussian across it widening downwards, fading to its end, clipped at the surface): the
  same form as the headlight beams of rm_city.sh, pointed down. The atmosphere's spherical glow around each lamp head
  stays as it was. The mission beacons are left alone: Night Lights skips beam-like glows (wfx1: the beacon flooded a
  rooftop), so they are not in the list. The sun part takes the night's key light at 0.15 (play3's night key light is a
  warm street rig, (0.52, 0.55, 0.33): stronger, it washed the night city yellow).
  Near a lamp (wrays2): play3 passes within 2-4 units of a street lamp hundreds of times at night (`HULK_RAYS_LOG=2`
  names the presents), and there the cones washed the whole frame in the lamp's colour (f36975: +28 levels mean over
  the frame against Light Shafts off, f15524 +24, f38685 +21; lamps 0.5 made it +33..41): with the camera in or
  beside a cone, every view ray passes the axis. Two changes: the mist within 1.5-6 units of the camera is clear for
  the cones too (as for the sun part), and the cones' sum takes a soft limit per channel, x / (1 + x / 0.03), so a
  pixel looking up through a lamp's cone or down a row of lamps keeps a glow and never a wash. The strength (0.2) is
  unchanged: distant cones stay under the limit and look as before.
- **Needs.** The sun part needs Shadows (Low or High: the atlas); the lamp cones need Night Lights. With neither, the
  pass draws nothing.
- **Past the shadows' reach** (wrays2). While the shafts are on, the shadow pass draws one more depth map, coarse
  (1024 square, ~0.8 unit texels), of the world's casters only (the rooms: `shadowWorldDraw`), over the view from the
  cascades' reach to 400 units (the game streams rooms to ~390); rooms wholly nearer than half the reach are culled
  (shadows.cpp `castFar`, `rm::shadowFarConstants`). The march's visibility fades from the cascades to that map over
  the last fifth of the reach (it used to fade to lit), and 8 more steps, one tap each, walk the ray from the reach to
  400 units. That far air only dims (its lit share is the atmosphere's haze already: counting it too lifted every far
  view), at 0.35 of a near shadowed step, at most 10% (both x0.3 at night), and the map fades to lit over its last
  quarter. So a canyon rim's or a tower's shadow in the distant air reads as a faint darker band instead of stopping
  at 150 units (60 on Low).
- **The far map is kept** (wbatt1, docs/performance.md section 12). It is drawn in world space (a 1152 square of the
  same ~0.8 unit texels, so the far slice of the view can move ~12% of its radius and turn ~10 degrees inside it) and
  kept from frame to frame: only a room not yet in it is drawn into it (no clear), and its rows are taken to camera
  space every frame. It is drawn anew when the slice leaves the square, the sun turns more than ~0.25 degrees, a room
  in it is re-written or dropped, or after 900 frames. play3 at 1920x1200: the far casters fell from ~125 to ~5 a
  frame (anew 5-50 times in 300 frames while the Hulk runs through the city). `HULK_RAYS_FARCACHE=0` draws it anew every
  frame (as before); `HULK_FARMAP_AB=N` times the two in turns; `HULK_SHADOW_LOG=1` counts redraws by cause.

## 2a. Smoke and dust in the light (wrays2)

The shafts are drawn under the particles, so smoke never caught them. With Light Shafts on, the soft particles
(particles.cpp, fs_px_soft.sc; wfx1) light smoke and dust as part of the same air:

- **The sun through the sprite.** The shadow is taken at three points along the view ray (1.5 units before, at and
  behind the card), two taps each turned against the other pairs, both atlas rows (six taps as wide as wfx1's five, so
  the cloud still takes the shadow as a soft gradient: the "wide, weak lookup" rule). Shadowed smoke darkens as before
  (at most 30%); lit smoke adds the key light's colour x 0.12 x a forward lobe (Henyey-Greenstein, g 0.55: 1 side-on,
  up to 2.8 looking towards the sun), the moon's share (0.15) at night. Only blended smoke and dust: additive fire,
  flashes and glows are untouched (no part in white-outs), and the result is clamped as the combiner's is.
- **Fire through its smoke.** The Night Lights' list (fires from wfire1, lamps, signs) already lit smoke as a volume;
  each light that reaches the point is now stronger where the camera looks through the smoke into it (the same lobe,
  g 0.5, x0.5, at most +100%): a fire's own smoke glows on the side facing the camera.
- Off: wfx1's lighting exactly (the shadow at the card, no scattering). Knobs `HULK_RAYS_SMOKE=sun,g`,
  `HULK_SOFT_RAYS=fireForward,depth`.

## 3. Water

Water (wwater1) copies the scene's colour before the first blended water draw (in `late`, before any draw hook), and
the shafts are drawn at the first translucent draw: when that draw is the sea, the shafts land under the water surface
(its 80-94% opacity covers most of them) and the refraction copy is taken before them, so nothing is counted twice; the
air above the sea gets less of the shafts than the air over land. Elsewhere the water draws over the shafts like any
translucent draw.

## 4. Linux and Android

- Every sampler the programs declare is bound on every submit: the depth (stage 0), the shadow atlas (stage 4; the
  shadow pass's 1x1 dummy when there is no sun part) and the night lights' list (stage 5; a 1x1 empty list of its own
  when there are none), and the apply's depth and half-size target. After its submits the pass re-binds the lighting
  pass's samplers for the draw being handed over (`rm::lightingRebind`; Vulkan drops texture bindings at each submit).
- Handles: one half-size RGBA16F target (a texture and a frame buffer), one frame buffer over the scene's colour, one
  1x1 texture: three textures/frame buffers in all, made once and remade only when the scene target changes. wrays2:
  the far map (shadows.cpp: one 1024 D16 texture and its frame buffer, one view) and the march's `s_rmRaysFar`
  (stage 6, a compare sampler; the shadow pass's 1x1 dummy when there is no far map; rm_bind.cpp's table).
- The shaders build for metal, spirv and essl (tools/rm_shaders.py). Not run on a Linux or Android device in this lane.
- Untested on OpenGL (origin bottom-left): the tile lookup scales gl_FragCoord to the full size and rm_city.sh's flip
  takes the full height, as the atmosphere's does.

## 5. Results, checks and cost

- **Defaults** (`HULK_RAYS=strength,density,falloff,dim,g,lamps,steps,moon,base` tunes them): 1, 0.0015, 0.012, 2,
  0.7, 0.2, 24, 0.15, 0.85. Earlier tries: the plain in-scattering (no `base`) was a uniform haze of +8 levels over the
  desert with no visible structure; base 0.7 kept most of it; lamps 0.3 and the moon at 0.35 lifted the night city by
  +5.5 levels (a wash). `HULK_RAYS_SHOW=1` shows the half-size result alone (rgb x 4, the dimming in red);
  `HULK_RAYS_LOG=1` counts runs; `HULK_RAYS_AB=N` times the pass.
- **What it looks like** (play3 on Metal, mac2, 1280x960, every remastered default pinned plus hud_res, particles,
  char_light, text_spacing, move_prompts, contact, bounce, decals, dof, lens_flare, aberration, water, aspect 4:3; app
  112407, tests 112410 on / 112411 off; build/wrays1/crops, never committed): by day the air gains a faint warm depth
  towards the sun and the far canyon (+4..7 levels over the desert, f2500 / f7000), the alley's shadowed air beside the
  wall stays darker than the lit street; at night the lamp heads' glow in the mist is stronger and wider (f36000,
  f42000; the cones are faint at play3's distances), the smoke alley (f54000) gains a little depth and no brightening of
  the cloud itself (the shafts are under the particles). The city dusk/day frame f30000 barely changes (-0.05 mean).
  play3's sun is high (~54 degrees), so true shafts (light between occluders against shadowed air) are rare in its
  frames; they show where a tall wall or the Hulk shadows the air near the camera.
- **Game state**: play3's checkpoint records with the row on (112410) and off (112411) are byte-identical over the
  common 54,120 frames (the same three known transients against the reference, first 5,880). The faithful edition is
  untouched: the row's faithful value is Off, which makes the pass idle (no views, `midFrame` false).
- **Cost** (metal-ab 112412, studio M2 Ultra, play3 to 40,000, `HULK_RAYS_AB=30`, the same pinned settings): bgfx's
  frame GPU timer 2.20 -> 2.40 ms (+0.20 ms; it reads ~1.8x high, so ~0.11 ms real), render thread +0.02 ms. On the
  M3 Air at 1280x960 that is ~0.2-0.3 ms; Steam Deck (800p, ~0.45x the M3) ~0.3 ms; an Android handheld ~0.4-0.6 ms.
  Within the 0.5 ms a new full-screen pass may take (docs/performance.md section 3).

- **wrays2** (D255 item 3; play3 on Metal, 1280x960, the player's settings pinned (build/wfire1/settings.txt); app
  112873 against HEAD 112835 in test 112875 (and 112834 / 112836 before the smoke's last cost trim), Light Shafts off
  112837; crops in build/wrays2/crops, never committed):
  - Near lamps: HEAD's frames with a lamp within a few units washed in its colour; now f36975 -26.7 levels mean
    against HEAD (+1.9 against shafts off), f15524 -22.4 (+1.5), f37006 -21.5 (+0.7), f38685 -21.9 (-0.7), f45001
    -17.3 (+0.4). A lamp's cone still shows as a soft glow under its head.
  - Smoke and dust: f54000's cloud is a little brighter where the sun reaches it and darker in shadow (+0.4 mean
    against HEAD, the cloud's edges as before); the f35000 cutscene's dust and f2500's car dust catch the light (+0.4,
    lit side brighter); explosions (f38685, f41022, f45001) keep their flashes, their smoke warmer on the fire's side.
  - Past the reach: f34000's far canyon wall reads with a little less haze (-2.4 mean, at most -21 levels, the far
    map's 10% cap); f2500 -0.3; f7000 unchanged.
  - Night dimming: the near part's shadowed air dims x0.3 at night (it darkened f38685's street by ~5 levels against
    shafts off; now -0.7).
- **wrays2 checks**: play3's records identical to HEAD with the row on (Metal pairs 112836 and 112875; null pair 112839
  to 60,000); `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2` over play3 to 56,100: 0 unbound in all 188 windows (112838, 112876).
- **wrays2 cost** (studio, `--control` HEAD in the same job, the player's settings): Light Shafts (`HULK_RAYS_AB=30`,
  112803) bgfx GPU timer +0.46 ms against HEAD's +0.30 (+0.15 ms, ~0.09 real: the far march), render thread +0.115
  against +0.026 ms (+0.09 ms: the far map's casters, ~60-280 room draws a frame again); the soft particles
  (`HULK_SOFT_AB=30`, play3 to 56,000) +0.84 ms bgfx timer against HEAD's +0.47 on mac2 (112874; +0.37 ms, ~0.2 ms
  real, averaged over the replay, more in smoke-heavy frames). Turning off the smoke's key light or its fire lobe alone
  (112847 / 112848) and going from twelve shadow taps to eight (112853 -> 112874) each moved it little: the cost is
  spread over the extra light terms, not the taps.

## 6. Not done yet

- The smoke scatters the key light and the city/fire lights at the card (three points along the ray for the shadow),
  not the shafts' march itself: a cloud does not cast a shaft of its own or shadow the air behind it.
- The far map holds the world's rooms only (no characters, props or cars past the reach); since wbatt1 it is kept in
  world space and holds every room drawn into it since it was last drawn anew (a room behind the camera still shadows
  the air in front of it).
- Not run on Linux (Vulkan) or Android; the shaders build for spirv and essl.
