# Photo Mode (wcam1)

The remastered edition's photo mode: from the pause menu, the picture freezes on a free camera flown with the pad,
the HUD and menus go, and the player sets the lens (field of view, roll, focus and blur, exposure, a filter, vignette,
grain) and takes pictures. It never touches the game: leaving it puts everything back as it was, and the game's
checkpoint records and game hash go on as in a run that stayed in the pause menu.

Code: the module's side is `src/platform/wasm/gfx/camera.c` (the camera, the controls, the pad filter; with the Field of
View and Camera Shake rows, docs/look.md section 8), the runner's `src/platform/wasm/run/app/photo.cpp` (the help, the
photo) and `lens.cpp` (the lens). Remastered sessions only; never in a replay, a playthrough's replay or an online
co-op session.

## Using it

Pause (START), then click the right stick (R3). While the pause menu is up a hint at the top right says so.

| control | what it does |
| --- | --- |
| left stick | move along the view (forward / back, sideways) |
| right stick | look (slower when zoomed in) |
| LT / RT | down / up |
| LB / RB (held) | slower / faster |
| d-pad up / down | choose a setting |
| d-pad left / right | change it (held: repeats) |
| A | take a photo |
| X | the camera back where photo mode started (field of view and roll too) |
| Y | hide / show the help (a photo never shows it) |
| B | back to the pause menu |

The camera starts as the picture was (with the Field of View and Camera Shake rows applied) and stays within 25 units
of the Hulk's chest; it flies through walls.

Settings (the help's bottom line, the chosen one marked `<...>` in yellow):

| setting | values |
| --- | --- |
| FOV | 10 .. 130 degrees (horizontal), steps of 5; starts at the picture's |
| ROLL | -45 .. 45 degrees, steps of 5 |
| FOCUS | AUTO (the Hulk's chest, followed as the camera moves; when he is not in the picture, the nearest subject in the middle of the frame) or 1 .. 100 units |
| BLUR | OFF, 1 .. 8 (the depth of field's aperture: 0.6 x the value in lens.cpp's thin-lens model) |
| EXPOSURE | -2 .. +2 stops, quarter stops |
| FILTER | NONE, BLACK & WHITE, SEPIA, WARM, COOL, VIVID, NOIR |
| VIGNETTE | OFF, LOW, HIGH |
| GRAIN | OFF, ON |

Photos are PNGs at the present's size (the game's picture in the window, without the window's bars), written to
`<app dir>/photos/hulk-YYYYMMDD-HHMMSS.png` (macOS `~/Library/Application Support/HulkUD/photos`, Linux
`~/.local/share/HulkUD/photos`, Android the app's own files folder). The help says where for a few seconds.

## How it works

**The camera.** The game draws each frame in its render function 0x001c3e10 (the world through World::Render, its
display lists, the letterbox bars), with the logic view at 0x004e231c (0x7c bytes: the camera-to-world matrix at +0x1c,
rows right / up / forward / position; the horizontal field of view at +0x5c in radians; a "derived values stale" flag
at +0x6c, 0 = recompute). An entry hook on 0x001c3e10 (a vftable slot; tools/wasm_port.py GFX_APP_HOOKS) keeps the
view's 0x7c bytes, writes photo mode's camera in, runs the original and puts the bytes back exactly (unless someone else
already did: coop.c's local view restores its own copy when World::Render returns). The render function runs while the
game is paused (it skips only the particles' draw in GS_PAUSE), so photo mode needs no update. Nothing between two
render functions sees the photo camera: the simulation, the camera manager, the audio listener, ambient despawn and
streaming read the game's.

**The controls** are read at the render function's entry from the sim block's pad 0 (the frame's input, whatever its
source: the player's pad, `HULK_INPUT`). The game reads its pads through XInputGetState (host/input.c), which calls
camera.c's `ff_pad_filter` (a weak hook: headless builds have none): while photo mode is on, and after it until every
button is let go and the sticks are centred, the game reads a neutral pad; while the game is paused in a remastered
session, R3 is taken out of what it reads. So the pause menu sees exactly what it would see if the player had left the
pad alone, and B (photo mode's "back") never closes the pause menu.

**The HUD and menus.** Draws submitted from the render function's exit to the present are the front end's (HUD, pause
menu, subtitles): while photo mode is on they stay in the module (gfx.c `hulk_gfx_photo_drop`, like Brief Move Prompts'
`hulk_gfx_drop_draws`); the front end does all its work. The game's own effects (bloom, colour) still run, but not
the pause menu's motion blur of the world: em_SetMotionBlur (Lua) sets the renderer's +0xd0 / +0xd4 through 0x001c16e0,
which hands them to the framebuffer effects (DAT_004e2318), and 0x001c22f0 hands them again each frame while +0xd0 is
not 0; the effects keep them for the present's trail. A photo frame calls 0x001c16e0(0, 0) on the renderer (the render
function's `this` +0) before its render, as em_SetMotionBlur(0, 0) would; the hidden replay has the game's own back. The
pause menu's grey, blurred wash is the game's glow and colour effect with other words: CRenderManager keeps them at
0x4e2254..0x4e2260 and 0x4c3bf0..0x4c3c0c (set by 0x001b98e0; play: 0.4, 10, 5, 40 and warm colours; pause: 1.0, 12,
-24, 0 and white) and 0x001b93a0 hands them to the effects when 0x4e2264 is set. camera.c keeps a copy of them from
the last frame in play (GS_GAME) and writes it back with the flag set in each photo frame, so a photo has play's glow.

**The runner.** camera.c hands four words over at each present (gfx_quality what 0x130 .. 0x133, app.cpp): the state
(on, help, the pause hint, the chosen setting, the photo count), the settings and the focus distance (Auto: the Hulk's
distance along the view). photo.cpp draws the help in the sink's fourth overlay slot (bgfx_sink.cpp; slot 3), and on a
new photo hides every overlay for four presented frames (`hulk_gfx_sink_overlays_hidden`) and asks bgfx for a
screenshot named `.png`; app.cpp's screenshot callback hands it to photo.cpp, which crops it to the present's rectangle
and writes it with SDL_SavePNG on a thread of its own. lens.cpp runs whenever photo mode is on: its depth of field takes
the photo focus (fs_rm_dfocus.sc: `u_rmDof[2].w = 2`, no easing) and aperture, its vignette and grain the photo's, and its
composite applies the exposure's gain and the filter (fs_rm_lens.sc `u_rmPhoto`); the other lens rows keep theirs.

**Leaving no trace: every photo frame is played twice.** The render function writes render bookkeeping for the camera
it draws with (the rooms and objects drawn, transforms the null D3D keeps, display lists, particle systems updated for
what is drawn), and some of it outlives the frame: with the photo camera simply swapped in, the game hash differed for
as long as the run went on (build/wcam1 ph1: from frame 3,100 to the end). So each photo frame is played as the online
co-op rollback plays frames again (host/ring.c's keyframes at sched.c's frame-end switch, where every fiber is
suspended; camera.c `ff_photo_switch`, a weak hook next to netplay's `ff_coop_switch`): first as shown (the photo
camera, its draws, passes and present to the runner), then, from a keyframe of the state before it, again hidden
(`ff_ring_resim`: no passes, draws, presents or paces; the game's own camera; the pad neutral both times), and that
pass's end state is kept and keyframed for the next frame. The game state therefore moves exactly as in a pause where
nobody touched the pad. The frame in which R3 is read is played once (photo mode is on from the next; its end is the
first keyframe), as is the one in which B is read (B is read before the camera would be set). The ring holds two
keyframes while photo mode is on (`ff_ring_config(2)`) and none after. netplay.c's frame end ignores these replays
(`hulk_wasm_photo_replaying`): photo mode is never on in a session. A photo frame costs a page compare, a restore of
the whole state and a second, drawless frame: headless on the loaded laptop the paused game ran 115 frames a second in
photo mode against 171 without.

**State.** Photo mode's own state is host state (camera.c and photo.cpp statics, never `hulk_game_state`): the
keyframes never hold it, a restore never touches it, and it never reaches the game.

## Knobs

- `HULK_CAM_LOG=1` photo mode's enter / leave / photos (2: the camera every frame); also the Camera Shake row's matches.
- `HULK_PHOTO=0` photo mode's camera off (its input handling stays): a test that compares the picture's effect alone.
- `HULK_LENS_LOG=4` each copy / effect hook of the lens pass and each photo frame's post-scene lens (the lens never
  draws in the pause menu's frames: its views before the first effect are refused there, so photo frames draw it over
  the finished scene in post views instead, with the frame's camera kept from its draws).
- `HULK_PHOTO_DIR=DIR` where photos go (else `HULK_GFX_SHOT_DIR` when set, as in the queue's Metal tests, else
  `<app dir>/photos`).

## Tests (wcam1)

- **No trace.** build/wcam1/scripts/photo_hash.sh: two null-renderer free runs of one app in one directory, remastered
  pinned: A pauses at 3,000, presses R3 at 3,100, flies (left stick, RT, strafe), takes a photo at 3,450, leaves with B at
  3,600 and resumes at 3,800; B pauses and resumes at the same frames and leaves the pad alone. Their game hashes (every
  10 frames) differ only at 3,110 .. 3,600 (the photo frames' shown passes, which the hidden replays undo) and agree
  from 3,610 to 4,600, and HULK_GAMEDUMP's game state at 4,600 is byte-identical. With the camera swapped in but every
  frame played once (the first build) the hashes differed to the end.
- **Records.** play3 to 60,000 with the rows at their defaults: byte-identical to HEAD's (113258).
- **Pictures** (Metal, studio, 1280x960, the Desktop preset, build/wcam1/scripts/photo_metal.sh): the pause hint, the
  help, a plain photo and one with blur 3, +0.25 EV, sepia and a low vignette (PNGs in the shot folder), back to the
  pause menu (its wash again) and play resumed (HUD back). `HULK_RM_BIND_CHECK=1 HULK_HUD_RES=2`: 0 unbound samplers.
