# Rumble (wrumble1, D257c)

The app's Gameplay Options have two rows:

- **Rumble**: Off / Original / Enhanced. Original is the game's own rumble (the two motors it sets through
  `XInputSetState`); it is the faithful value. Enhanced, the remastered default and remastered only, adds short effects on
  top of the game's for the things the Hulk does and feels.
- **Rumble Strength**: Low (50%) / Normal / High (150%), every mode.

Both are feel only: nothing in the game changes, play3's records are the same with either, and neither is per session.
They are each player's own: `hulk_settings_line` leaves them out of the settings a co-op host hands its guests.

Before wrumble1 the wasm app dropped the game's rumble (`XInputSetState` in `host/input.c` returned at once), so
Original is new in the app too.

## Pieces

| Where | What |
| --- | --- |
| `src/platform/wasm/host/input.c` | `XInputSetState` keeps the feedback's motor words (+0x42 left / large, +0x44 right / small) per port in `ff_xinput_motor` (host state). It still writes nothing back. |
| `src/platform/wasm/gfx/rumble.c` | The module side: the event hooks, the polled history, the de-duplication and the words to the runner. |
| `src/platform/wasm/run/app/rumble.cpp` | The runner's mixer: envelopes per event, the game's motors, the sprint hum, the strength. |
| `src/platform/wasm/run/app/input.cpp` | Plays the mix on each pad: on macOS from the "hulk-pad" thread (wpad1: no SDL gamepad call on the main thread), on Linux and Android from the main thread at each pad read and pace. |

## Events (Enhanced)

Read in the module after the original code runs (entry hooks, `wasm_port.GFX_APP_HOOKS`, or the existing hooks of
traversal.c and debris.c):

| Kind | Source | Strength |
| --- | --- | --- |
| hit | the collision damage formula 0x00013f20 (traversal.c's hook, after its charge scaling); the action's owner (+0x1c) is a Hulk | 0.3 + damage / 60 |
| smash | the world-hit dispatcher 0x001f6cd0 (debris.c's hook): Crush / Crack hits within 25 units of a Hulk, at most one a Hulk per 4 frames (a stomp is a ring of hits) | by the hit's scale and distance |
| step | the same dispatcher's Footprint hits within 4 units of a Hulk that is wall running (motion state 4) or sprinting | 0.45 on a wall, 0.15 + 0.3 x sprint |
| land | a Hulk's motion state (+0x140) leaving Air (3) after at least 0.2 s in the air, falling faster than 8 units/s | (fall - 8) / 45 + 0.15 |
| pickup | `CSmartPropAttachAction::vfunc_6` 0x0001ead0 for a Hulk | 0.55 |
| throw | the fight script's `PropThrowAction::vfunc_3` 0x00182490 (sets the character's +0x1f51 throw flag; owner +0x20) and `CSmartPropThrowAction::vfunc_6` 0x00016120 (owner +0x1c; not reached in play3) | 0.75 / 0.7 |
| break | a CSPHulkPropInstance transition 0x0027d4f0 that changes its state (debris.c's hook) within 12 units of a Hulk | by distance |
| blast | the explosion pool's start FUN_001b4620 (cars, barrels, tank shells, CExplosionAction) within 60 units of a Hulk, when it started | by distance (squared falloff past 6 units) |
| hurt | a Hulk's health (+0x1b0c) falling between two updates | 0.25 + drop / 120 |

Continuous, per pad: the sprint (horizontal speed over 14 units/s while standing) gives a low hum; the charging sprint's
charge (traversal.c) a pulsing low motor, a pulsing right impulse trigger and, on a DualSense, the right trigger's
resistance.

The runner's shapes (rumble.cpp `kShapes`): each kind has low / high motor and left / right trigger levels and an attack,
hold and decay; strong events last longer (`stretch`). The motors take the larger of the game's own value and the
effects' sum, then the strength.

Camera shake is not an input: the Camera Shake option (wcam1) can turn the picture's shake down without touching rumble.

## Whose pad

Every event names its Hulk k (wcoop1's players; Hulk 0 is the main actor). In an online session (`hulk_net_mask`) only the
local view's Hulk (`hulk_wasm_coop_local_view`) reaches this peer's pad 0; with local co-op (`dev_coop_local`) Hulk k is
pad k; alone, Hulk 0 is pad 0. A blast reaches each local Hulk's pad by its own distance. The game's own motor words
follow the same rule by port (so a guest does not feel the host's game rumble).

## Rollback

Resimulated frames run the hooks again. rumble.c keys every event by (frame, kind, identity) and keeps the last 2,048 keys
outside the game state: a key already seen is dropped ("again (a frame played twice)" in the log), whether it was played
or not. The queue goes to the runner only at a frame end that is not a resimulation (`ff_frame_checkpoint`, also with the
null renderer), and an event more than 6 frames older than the newest frame delivered is dropped rather than felt late.
The polled history (each Hulk's health, motion state, fall speed, air time) is in `hulk_game_state`, updated every update
whatever the setting, so a restore puts it back with the game and a rollback never reads a stale health as a hit. The
hooks call game getters (an action's owner to its character, 0x000592a0 / 0x00059a30, as traversal.c does) only with
Enhanced on; nothing writes game memory.

## Controllers

At each pad's connection input.cpp logs what SDL reports:
`input: pad N: NAME (TYPE, vendor 0x...., product 0x....): rumble yes|no, trigger rumble yes|no[, adaptive triggers (DualSense)]`.
That line is the answer for a given pad and platform; what follows is what SDL 3's drivers lead us to expect, not yet
felt on every device.

- Xbox One / Series pads: two motors. Impulse triggers only where SDL reports
  `SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN` (SDL's HIDAPI Xbox drivers, and GameController on macOS for pads that
  expose them); otherwise the trigger part of each effect is simply not sent.
- DualSense: two motors (SDL emulates them), no trigger motors. The right trigger's resistance follows the charging
  sprint's charge through `SDL_SendGamepadEffect` with SDL's PS5 output layout (byte 0 the enable bits, 0x04 the right
  trigger; its effect at byte 10: mode 0x01 continuous resistance (start, force), 0x05 off), sent only to a pad SDL
  types `SDL_GAMEPAD_TYPE_PS5`, reset when the charge ends and when the pad thread closes the pad. Holding a car does not
  stiffen the triggers (there is no clean "holding" state to follow: pickups and throws are events).
- ROG Ally X built-in pad (Linux): an Xbox-style pad; expect two motors through the kernel's force feedback, trigger
  rumble only if its SDL driver reports it (the caps line says).
- Android pads: motors through SDL's Android joystick vibration where the device has them.

On Linux and Android the pads live on the main thread, so the mix is sent at each pad read and pace (about every
33 ms in gameplay); on macOS the pad thread sends it every 4 ms. Every SDL rumble call lasts 160 ms and is renewed every
100 ms while it runs, so a stalled app goes quiet by itself.

## Knobs

- `HULK_RUMBLE_LOG=1`: module: each event queued (hulk, pad, strength, resimulated or not) and each duplicate dropped;
  runner: each effect played and the setting. `=2`: also landings, attach / throw / explosion calls and the continuous
  words and the game's motor changes. `=3`: every damage formula call and footprint; the SDL calls.
- Tests pin the rows like any other: `HULK_SETTINGS=remastered=1,rumble=2,rumble_strength=100`.

## Tests (wrumble1)

- play3 to 60,000, null renderer, `HULK_SETTINGS=remastered=1,rumble=2`: checkpoint records identical to a HEAD
  control (candidate 113189, control 113170; also the first build 113173).
- The same run's log (`HULK_RUMBLE_LOG=2`): 648 hits, 570 smashes, 458 steps, 364 breaks, 291 hurts, 202 landings,
  132 blasts, 40 pickups, 32 throws over the run (pickup at 2,026, its throw at 2,078; a car's explosion 6.7 units away
  at 1,367 plays a 0.98 blast). The game's own motors pulse at 38/255 from frame 844 (Original).
- `HULK_ROLLDEEP=1000-2700:7` over play3 to 3,000 (113208): 1,701 rollbacks of 7 frames, all identical; 575 events
  seen again were dropped, and the 92 effects played up to frame 2,990 are exactly the no-rollback run's.
- Online co-op `coop:9000:2` with `HULK_COOP_MISPREDICT=5` (113209): ok, no desync, 390 rollbacks; the host felt only
  Hulk 0 and the guest only Hulk 1, each on its pad 0; every repeated event was dropped (none played twice).
