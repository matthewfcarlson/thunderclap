# Playthroughs: play on from play3 and record (wplay4, D244)

A *playthrough* is play3 followed by your own sessions, recorded so the whole thing replays as one recording. You
play in the macOS app as usual (Metal, your controller, sound); the app starts where the last session ended, records
your pad, and when you quit it saves the session and the game's state so the next session starts there at once.

Everything lives in `build/playthrough/NAME/` (game-derived local data: never committed, never in the player's folder
~/Library/Application Support/HulkUD). The first playthrough is **play4**.

## Commands

```sh
P=build/venv/bin/python
# play (and record) from the end of play4 so far, or from the end of play3 for a new playthrough
$P tools/playthrough.py record --name play4                     # the app: build/Hulk.app (--app PATH / --exe PATH)
#   end the session with the menu's Quit Game, Cmd+Q or the window's close button: the app saves and exits
$P tools/playthrough.py list                                    # playthroughs, their segments and frame counts
$P tools/playthrough.py replay --name play4                     # replay it all headless and check (a few minutes)
$P tools/native_replay.py run --exe build/wasm/hulk-aot --rec play4 --out build/ME/run --frames N -- $PWD/isos/extracted/default.xbe
$P tools/playthrough.py check --name play4 RUN.ckref            # a run's records against play4's
$P tools/wasm_build_job.py submit --name ME --target aot --test play4:N [--control JOB]   # on the queue
```

Starting from a game save (v2):

```sh
cp -R "$HOME/Library/Application Support/HulkUD/save" build/playthrough/mysave     # a copy of your save folder
$P tools/playthrough.py record --name day1 --from-save build/playthrough/mysave [--parent play4]
#   the game boots with that save (load it from the main menu: Load Game); the session records from boot
$P tools/playthrough.py record --name day1                      # later sessions continue day1 as above
```

A save-start playthrough is its own recording: it keeps a copy of the save (`seed/save`: the game's T, U and Z
drives; port_settings.txt is not taken) and the inputs from boot, so it replays from that save on any build
(`native_replay.py run --rec day1` seeds the run's save folder from it; `wasm_build_job --test day1:N` ships it).
Its recording (`boot.hrp`) has play3's header (the virtual clock and generators, skip-intro, no-fmv) and no inputs of
its own: the player has the pad from the first frame end. `--parent` only notes where the save came from. `--from-save`
copies the folder you name and never writes to it.

`record` options: `--settings remastered=1,frame_rate=60,...` sets renderer-only settings for every session of the
playthrough (given at the first session; the rows that change the game, aspect / HUD frame / draw distance / tutorial
skip / traversal moves / developer, are refused). Renderer options you change in the game's own Video Options menu
during a session are fine too: the presses are recorded and replay the same.

## What happens

1. **Reaching the start.** For the first session with a given app build, the app replays the playthrough so far
   (play3, then your earlier sessions) in a hidden window as fast as it runs (play3 to its end, GameClock frame 56,564
   where its last input takes effect: ~70 s headless on mac2, a few minutes with Metal), keeps
   the game's state there (`snapshots/<build>/<frame>.snap`, with the save folders as they were), and exits. Then it
   starts again in a window from that state. While it catches up, `record` prints `frame X of Y (N%, ~M s left)`
   every 5 seconds (Y: play3's end plus the earlier sessions; X from the replay's trace). Later sessions of the same build start from the last session's own
   snapshot within a second. Another build (a new app) makes its own snapshot the first time.
2. **Playing.** The window is the normal app: paced, sound on, your controller and the keyboard as pad 0. The game
   still runs under replay rules: the recording's virtual clock, the sound code's own generators, lockstep loading, the
   simulation's settings pinned to the original's. Nothing real-time reaches the game.
3. **Quitting** (menu Quit Game, Cmd+Q, close button) writes the session's state at the next frame end and exits; the
   tool appends the segment, rebuilds `play4.hrp` and the references, and keeps the state for the next session. If the
   app crashes, the segment ends at its last mark (written every second) and the next session replays to it.

## Determinism: what is and isn't the same

- **The same in every replay:** everything the game simulates. A session's checkpoint records are identical when the
  playthrough is replayed headless (null renderer or `hulk-aot`), and identical again when a session starts from a
  snapshot instead of replaying from frame 0 (tested: below).
- **Movies (FMV) are skipped**, as in play3 (its no-fmv rule: the game never queues an FMV). In-engine cutscenes play.
- **Sound** is the deterministic model (D222). Replays advance the voices 800 output frames a DoWork, which is ~1.5x
  the console's rate (the Wine mixer's clock play3 was checked with); from the first session on, a playthrough
  advances them 533 a DoWork (the game calls DoWork 3.01 times an update: 1,600 frames, real time at 30 updates a
  second), recorded in the recording's SEG1 trailer so replays do the same. Sounds a session hears follow the
  model; the mixer only listens.
- **The clock in waits:** the recording's virtual clock moves only at GameClock updates, and the game's load and save
  waits spin on it (Load Game froze at GS_PREGAME without a rule). In a playthrough's own segments (never play3's
  part) a rule moves it on, recorded per segment in the SEG1 trailer:
  - rule 2 (from 1fe8ebe+ builds): past 200 of the recording's polls without an update, 1 ms a poll (polls are what
    the recording is keyed by, the same with every renderer); a wait that neither polls nor presents: 1 ms a read past
    100,000 reads since the last poll or frame end. Rule-2 segments replay identically with Metal, null and hulk-aot.
  - rule 1 (6b1b2ea4c..1fe8ebe39, play4's first segment): 1 ms a read of the clock past 20,000 reads since the
    update. The game's own d3d layer reads the clock at presents, which the pddi front end replaces, so a rule-1
    segment replays only with the renderer it was recorded with (Metal for play4's).
- **Saves** go to the session's own save folder, seeded from the snapshot's (play3's run-local saves to start with);
  the save files are part of each snapshot. Your own saves in the player's folder are never touched or read.
- **Settings:** every session and replay of a playthrough uses the same `--settings`; the menus refuse the rows that
  change the game during a recording's run.
- The Wine build and the native builds do not read the SEG1 trailer: play4 replays on the wasm builds only.

## Files

- `playthrough.json`: base (play3), settings, every segment's start and end as (present, GameClock frame, poll),
  entries, the build and executable it was recorded with, whether it started from a snapshot.
- `play4.hrp`: play3's header and inputs to the first segment's start, then each segment's (entries keyed by poll, as
  play3's), its checkpoints and particle checkpoints to the first segment, and a trailer:
  `"SEG1", u32 2, u32 n, u32 ds_live_work, n x {u32 start_present, start_frame, start_polls, end_present, end_frame,
  end_polls, clock_rule}` (version 1 had no clock_rule: rule 1). A segment boundary is the first frame end at or after (frame, poll): the number of presents differs
  between renderers (the pddi front end's and d3d_null's during loads), updates and polls don't.
- `play4.ckref` (+ `.json`): the reference: the Xbox's play3 records up to the first session's start (frame 56,563;
  they end at 56,575, but from 56,564 the player's input replaces play3's), our own after them (the sessions'); the
  `.json` says where the Xbox's end
  (`xbox_to_frame`, `self_recorded_from_frame`). `play4.self.ckref`: our own records only, every frame: a replay of the
  playthrough must give exactly these (`playthrough.py check` / `replay` require it, every tag).
- `segments/NNN/`: `seg.inputs` (24-byte .hrp entries), `seg.seg` (start / end, DoWorks per update), the session's
  `trace.txt` / `trace.txt.ckref` / `stdout.txt`, its save folders.
- `snapshots/<sha256 of the hulk-app, 16 hex>/<frame>.snap` and `<frame>/{save,tdata,udata}`.

The app side (src/platform/wasm/host/replay.cpp "Playthroughs", sched.c `ff_snap_write` / `ff_snap_read`):
`HULK_RECORD_BASE=FILE.hrp` (the base, under replay rules), `HULK_RECORD=PREFIX` (a session), `HULK_SNAP_AT_HANDOFF=F`
(replay to the base's end, write the state, exit), `HULK_RESTORE=F`, tests' `HULK_RECORD_FROM=FRAME` /
`HULK_RECORD_UNTIL=FRAME` / `HULK_INPUT` (a scripted stand-in for the player), `HULK_DS_LIVE_WORK`. A snapshot is
rolltest's state (the image's data, the main stack and sim block, the arena to its top, the pddi front end's section,
the tree's `hulk_game_state`) plus the next fiber and the host state the game reads that lives elsewhere in module
data: the replay's position, virtual clock, generators and checkpoint counters (`ff_replay_blob`) and lockstep I/O's
drives (`ff_io_blob`). A restore checks the ranges against the build's own; the tool keys snapshots by executable.

## Reaching the daytime city

Which city you get is the mission's, not the time played: each mission has one location, and the location's name
carries the time of day (`downtown_day`, `downtown_dusk`, `downtown_night`, `outskirts_day`, `outskirts_dusk`, and
one-variant places such as `church_night`). The table pairing missions with locations is game data, `misc/init.lua`'s
`AddValidMission(mission, location)` calls (registered by FUN_000b4b60, looked up by FUN_000b4cf0); every way into a
mission (new game, the next / acquired mission, mission select) looks the location up there and loads it
(FUN_000895e0 -> CWorldStreamManager 0x00206320, `art/locations/<location>/`). Mission scripts name the next mission
(`gfm_SetNextMission`), so the order is the story's.

play3 covers the desert tutorial (c00m01, `desert_tutorial_dusk`, lit like day), then the night city (downtown_night,
frames ~15,000-28,000) and a third mission from ~33,600 to its end (56,575). The first story missions and the Church hub
are all night. Decoded from init.lua's bytecode (wplay5: Lua 5.0-layout chunks, `AddValidMission` called with two
constants), the story's locations are: c00m01 / c00m10 desert_tutorial_dusk, c00m02 banners_cabin_day, c01m00..c01m04,
c01m10, c04m00..c04m04, c04m10/11 downtown_night, c01m05 division_bio_facility_night, c02m00..c02m03 and c05m04
outskirts_day, c02m04 proving_ground_night, c03m00 / c03m02 / c03m03 downtown_dusk, c03m04 nuclear_power_plant_night,
c04m05 turning_point_night, c05m01 vault_interior_night, c06m00 / c06m01 / c07m00..c07m02 outskirts_dusk, c06m02
church_night, c06m03 crossroads_night, c07m03 the_dam_night; the c10 side missions are downtown_night except c10m04,
05, 12, 22, 23, 25, 28, 35, 39, 40, 45 (outskirts_day) and c10m37 (downtown_dusk). No mission uses `downtown_day`
(its rooms are on the disc). So: **play on through the story** (or start from a save further on, `--from-save`):
outskirts by day is chapter 2 (play4 reaches it), the dusk city chapter 3, the dusk outskirts chapters 6-7 and the dam
c07m03.

## Tests (wplay4)

- Full length, headless (`hulk-aot`, queue job 111817 on mac2): play3 replayed to its end and its state kept (frame
  56,564, poll 1,231,391; 46 MB), a scripted session (HULK_INPUT: stick held, A tapped) of 900 frames from that
  snapshot, a second session of 600 from the first one's snapshot, then the whole playthrough (58,064 frames) replayed
  from frame 0: records identical to the sessions', every tag (`playthrough.py replay`). DoWorks per update: 3.000.
- Metal (the app, hidden window, laptop): two scripted sessions recorded under Metal (the first from a Metal snapshot
  handed off inside play3, the second from the first's snapshot), replayed headless on `hulk-aot`: identical.
- From a save, headless (queue job 111863): a save made by play3 to frame 20,000, a scripted session from boot that
  loads it (GS_PREGAME -> GS_GAME), a second session from its snapshot, the replay from boot with the save: identical.
- Rule 2 across renderers (queue job 112012, studio): a save-start playthrough recorded with Metal (two sessions, the
  save loaded, the rule firing at frame 612) replayed by hulk-aot and by the app with the null renderer: identical;
  play4 (rule 1) replayed with Metal on the same build: identical to frame 91,517.
- play3 itself: candidate vs control to 60,000, records identical: hulk-aot (wasm_build_job test 111814) and the app
  with the null renderer (111815).
