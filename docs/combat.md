# Combat: missiles, juggles and Missile Defense (wmiss1)

The user's feedback of 2026-11-29, remastered only: "It seems really easy to get juggled by missiles, what can we do to
resolve that? Punch back and catch doesn't work well when there are sixty headed your way." This doc says how the
original handles missiles, the punch-back, the air recovery and the Sonic Clap, and what the remastered **Missile
Defense** row (Gameplay Options, `missile_defense`, `src/platform/wasm/gfx/combat.c`) changes. Nothing here changes the
faithful port: with the row off every hook passes straight through.

Sources: the tree (`src/game/hulkfight/motion/ProjectileMissile.cpp`, `src/game/global/CCharacter*.cpp`,
`CInvulnerableAction.cpp`, `AccuracyLatencyAction.cpp`, `WorldConeDamageAction.iso_00143df0.cpp`), the XBE's call sites,
and the player's own `scripts/fight/hulk.fig` read with throw-away scripts (build/wmiss1/scripts/, not committed; the
fig0 layout is docs/traversal.md §1). No script text or game data is reproduced; numbers are tuning values read once.

## 1. Missiles in the original

- **Who fires them.** Every `fireMissile` fight track (FireMissileAction 0x0019e430) makes a
  `hulkfight::motion::ProjectileMissile`: soldiers' rockets, tanks' and Bradleys' shells, helicopters', MLRS', titans',
  destroyers' and hulkbusters' missiles (fireMissile appears in bradley, capture/combat warden, destroyer, devil hulk,
  heli, hulkbuster, mercy, mlrs, soldier, tank and titan .fig files). `fireProjectile` (machine guns) and `fireBeam` are
  other classes and are untouched here.
- **Its update** is ProjectileMissile::vfunc_4 0x0019e910 (9 KB): steer (FUN_00098190: a homing driver with a weave to
  either side and a lock-on, +0x28, after `fd8` seconds or inside `fc8` units of the target), accelerate to cruise
  speed, burn fuel (then gravity bends it), sweep from the last position (world raycast plus the collision world), then
  dispatch the hit: a character gets a CFightParamsCollision (damage `cfg+0xd4`, force along the flight `cfg+0xd8`)
  through its hit queue, so it plays a hit reaction and is pushed; a prop takes damage and an impulse. When it hits or
  its life (+0x0c) runs out it explodes: its prop's state change, the trail's effect, a decal, and **area damage** to
  every character and prop within `cfg+0xfc` (damage `+0x10c`, force `+0x110`, again as a hit reaction) except its own
  shooter (+0x44, an actor id) and, for teams that set it, the shooter's team.
- **Invulnerable characters** (FUN_000360f0: the timer +0x110 > 0 or the count +0x114 > 0) take a hit's or a blast's
  damage only (0x00043350, no hit reaction, no push); **invincible** ones (+0x1b18 / +0x1b1c) lose no health
  (0x0003b1c0). These are the fight script's `invulnerable` / `invincible` tracks (CInvulnerableAction 0x000175c0 /
  0x000175f0: the count while the track runs, its linger added to both timers at the end); the character's update
  0x00040970 counts the timers down by dt.

## 2. Why the Hulk gets juggled

- **Nothing protects a Hulk who is already reacting.** A missile's hit reaction or blast is sent whatever the Hulk is
  doing; there is no hit-stun immunity after a knock-back and no invulnerability on landing or recovering. With several
  missiles in flight every one that arrives during the knock-back starts a new one: in the air the push carries him on,
  so a volley keeps him off the ground.
- **The escape is a bought move.** Air Recovery (move_4, slot 0x269) is the only way out of a knock-back in the air:
  hulk.fig's hit-reaction bank has a node gated on it and a press of Jump that plays the recovery and clears the hit
  record (`clearFightParamsHitRecord`), but gives no invulnerability, so the next missile knocks him back again.
- **Punching back is narrow and bought too.** Missile Punchback (move_84, slot 0x2b9) needs the purchase (or the cheat);
  then a missile meeting the Hulk while his *shield arc* is up and he faces it (0x0003b4f0) is sent back at its shooter
  instead of hitting him (ProjectileMissile::vfunc_4's deflection). The arc is up only during a `missilePunch` window
  (§3.2).
- **Missiles home well.** The homing driver locks on late (`fd8`) or close (`fc8`) and weaves, so side-stepping a volley
  is unreliable at range, and a missile that misses keeps turning back.
- **Heat brings many at once.** The free-roam heat response adds waves of missile soldiers, comanches (up to 7),
  harriers (up to 8), tanks, Bradleys and MLRS (docs/density.md §2), all firing missiles; the character cap (9) bounds
  how many shooters live. **Military Response Lots** doubles the waves and grows the cap (wcrowd1), so it makes juggles
  far likelier; Missile Defense is meant to go with it.
- Catching (`missile_catch`, the grab of a missile in flight) and throwing it back works on one missile at a time.

## 3. What Missile Defense changes

Gameplay Options > **Missile Defense** (`missile_defense`, Off / On with the game's own strings: one new string, the
label), remastered-only, faithful Off, remastered default On, in no preset. It changes the game, so it is per session
(`changes_game`, playthrough.py SIM_KEYS): replays and tests pin it off, an online guest takes the host's value. Every
co-op Hulk (hulk_wasm_coop_player) gets the same rules.

### 3.1 The Sonic Clap clears missiles

- **The original clap.** The ground clap (bank `sonic_clap`: the clap's two-button press, not with a civilian in hand)
  winds up, holds (a charge) and releases into one of three charge levels; each release runs a collision volume (a
  5-unit sphere 1.5 units in front, damage 20, a large push) and a `worldConeDamage` track (a fan of world-damage rays,
  range 5, in front). The air clap and the devastator claps and slams use the same cone track. The fight collision
  volume hits characters and props only: a missile is a projectile, never hit by it.
- **The remaster.** Many charged releases and hard landings run the same cone track (hulk.fig has it in about 45 nodes),
  so the clap is told by its animation: AnimationLinkedAction::vfunc_3 0x0013e070 is hooked, and a Hulk starting the
  clap's animation (one name hash, shared by the ground and air claps' windup, hold and release and the clap
  devastators) is noted. WorldConeDamageAction::vfunc_5 0x00143df0 (event 1) is hooked after the original: when its
  owner is a Hulk whose clap animation began within 3 s, a *clap wave* starts at his position along his facing (one a
  clap). For 0.45 s every live missile in the wave is detonated at
  the start of its own update: all round within 7 units, and in front (a cone of 70 degrees either side of his facing,
  in three dimensions, so missiles coming down from a helicopter count) out to a front moving at 75 units/s, at most 30
  units. A detonated missile becomes the Hulk's (its shooter id +0x44, as the original's deflection does) with life 0,
  so the original's own update explodes it where it is, with its effect, sound and decal, and its blast passes over him;
  soldiers and props inside the blast still take it. A missile in someone's hands (its prop's holder) or already a
  Hulk's (thrown or deflected) is left alone. When another Hulk is inside the blast its damage and force are 0 for that
  call (the shared missile config is put back right after), so no Hulk is hurt by a clap.

### 3.2 A wider punch-back window

- **The original window.** The shield arc is a count (+0x1b58), an arc (+0x1b5c) and a held reference (+0x1b60) on the
  character, raised and dropped by 0x0003b580(on, arc, ref). Its callers: `missilePunch` tracks (MissilePunchAction
  0x00194d90 begin / 0x00194dd0 end) and collision tracks with their missilePunch flag (CCollisionAction 0x0001a150 /
  0x0001a690, CWeaponCollisionAction 0x0001b3a0 / 0x0001cea0). hulk.fig has 31 missilePunch tracks: 23 run for their
  whole node (a punch's release: the length of the animation), the others from the node's start for 0.13, 0.17, 0.2,
  0.3 or 0.43 s; 27 have an arc of 120 degrees and 4 of 360. The arc reaches the character in radians: play3
  raises it at 2.094 (120 degrees) and 3.142 (180, the collision tracks' own).
- **What play3 shows.** Measured with the arc held up the whole time (`HULK_COMBAT_TEST_PUNCH=4`, the replay's
  tank and helicopter fights 38,000-46,000, Missile Punchback forced): not one missile was sent back. Every missile that
  hurt the Hulk went off 0-2 units from his feet (on the ground, or on the wall he climbed) with his arc up and facing
  it: the original's punch-back sees only a missile that strikes his body (vfunc_4's actor hit), and the missiles aimed
  at him mostly strike what he stands on. So a wider window alone does nothing for them.
- **The remaster, part 1: a longer, wider window.** 0x0003b580 is hooked for Hulks: the arc is 1.5 times wider (120
  degrees becomes 180, 180 becomes 270; at most a full turn), and the last drop (count 1 to 0) is held back for as long
  again as the window it closes (at least 0.15 s, at most 0.6 s), then made from the update hook (or first thing at the
  next raise; our own drop passes through the hook flagged so it is not held again). A punch's window is about twice as
  long, all of it after the punch: a punch thrown a little early still counts. play3's windows measured 0.03-0.83 s.
- **The remaster, part 2: punch-back by reach.** While a Hulk's arc is up (the game's window or its held part) and
  Missile Punchback is his (move 0x2b9 through the manager's purchase read 0x00092940: the cheat and the developer force
  count), a missile whose next step passes within 5 units of his chest inside his arc is sent back before it can strike
  the ground at his feet, as the original's deflection does: it becomes his (+0x44), drops its target (+0x50, released),
  turns round (+0x6c) and takes the config's fresh life (+0xb0). It then flies back the way it came and goes off on
  whatever it meets, its blast passing over him.

### 3.3 Air recovery gives brief invulnerability

The air recovery node runs a StatTrack `action_air_recovery`; StatAction::vfunc_3 0x0012f9b0 is hooked after the
original, and its owner, when a Hulk, gets 1.25 s on the game's own timers: the invulnerable one (+0x110: no hit
reaction or push from missiles, blasts or blows) and the invincible one (+0x1b18: no health lost), which his update
counts down. These are the timers the fight script's own invulnerable tracks leave behind, so nothing new is added to
the character. The recovery itself still needs Air Recovery bought, as in the original.

## 4. Determinism, co-op, rollback

State in `hulk_game_state` (combat.c `g_cb`: the clock, a clap per Hulk, a held shield per Hulk, hit history and the log
counters); every input is game state and the game's dt (no RNG, no host time). The hooks write only game memory the
original's own paths write (a missile's owner and life, the character's timers, the shield through its own function).
A resimulated frame does the same again (its log lines are skipped).

## 5. Checks

All on the queue (wasm app builds of the workspace; play3 is the null renderer's replay). Job ids in the commit.

- **Faithful unchanged.** play3 to 60,000 with the row at its faithful Off: records byte-identical to a HEAD control's
  (113899 vs control 113670; also 113718 earlier).
- **The remastered default leaves play3 alone.** play3 to 60,000 pinned `remastered=1,missile_defense=1`: records
  byte-identical to the control (113900). In that run the hooks did act (8 air recoveries got their 1.25 s, 303 punch
  windows were held, 2 claps), but no missile arrived inside those windows and neither clap had a missile in its wave.
- **Clap.** play3 from 28,000 (downtown, helicopters firing at the Hulk on a tower wall) with a test clap every 45
  frames in 28,240-28,560 (`HULK_COMBAT_TEST_CLAP=45:28240:28560`): 4 missiles detonated in the air (22, 2, 2 and 5 units
  out); missile hits on the Hulk in that window 4 -> 2, hits in the air 3 -> 1, juggles 1 -> 0 (113903 vs 113749).
  Metal pair (113757, control 113670): before, the missile bursts on him and his health drops; after, it goes off
  above him and his health stays (crops: build/wmiss1/crops/clap-*-before-after.png, left before, right after).
- **Punch-back.** play3's tank and helicopter fights 38,000-46,200 with Missile Punchback forced (developer
  `dev_moves`) and the arc held up by a test punch every 4 frames (`HULK_COMBAT_TEST_PUNCH=4:38000:46000`): 22 missiles
  sent back, 6 by the original's body hit and 16 by reach, 7 of them in the held part of a window; missile hits on the
  Hulk 24 -> 10 (113906 vs 113897; the original rule alone could only ever catch the 6). The recording's own punches
  never meet a missile, so a plain replay deflects nothing either way.
- **Air recovery.** play3 has the Air Recovery move: 8 recoveries in 60,000 frames, each followed by 1.25 s on both
  timers (`air recovery: invulnerable 1.25 s` lines); no missile reached him inside one, so play3 cannot show a juggle
  broken (the clap and punch-back runs above are where hits fall).
- **Rollback.** `HULK_ROLLDEEP` (8 frames back at every frame end) across the test claps' detonations (28,240-28,560)
  and test punches (38,200-38,560): 682 rollbacks, all identical (113909); across the reach deflections (38,200-38,560, 4 sent back by reach): 361 rollbacks, all identical (113910).
- **Co-op.** `--test coop:5000` with `HULK_COOP_MISPREDICT=7`, the row on and test claps / punches every 30 / 25 frames
  on every peer: no desync, 153 rollbacks, host and guest counters identical (113905).
- Not measured: a free-roam heat wave with Military Response Lots (scripted runs reach no free roam with heat; play3's
  missiles come from missions). The juggle counter (`missile hits ... juggles`) is the measure to read in such a run.

## 6. Trying it

- Remastered on (Missile Defense is on by default). Buy Missile Punchback and Air Recovery in the store (or developer
  mode's Force Original Moves). Raise the heat in free roam (Military Response Lots makes the waves bigger).
- Clap (the two-button clap) as a volley comes in: the missiles in front go off in the air.
- Punch at an incoming missile a little early: it goes back at the shooter.
- Knocked into the air, press Jump to recover: for about a second missiles and blasts don't push him.
- Knobs: `HULK_COMBAT_LOG=1|2` (claps, detonations, recoveries, deflections, missile hits and juggles; 2 also shield
  raises/drops, held windows and each missile that goes off beside a Hulk with his arc and facing),
  `HULK_COMBAT_FROM=F` (off before frame F), `HULK_COMBAT_TEST_CLAP=P[:F0[:F1]]`, `HULK_COMBAT_TEST_PUNCH=P[:F0[:F1]]`
  (a clap wave / a 3-frame 120-degree arc for the main Hulk every P frames), `HULK_COMBAT=near,range,speed,cosHalf,time,
  recover,extra,arc`. In a replay, developer rows need `developer=1` pinned in HULK_SETTINGS (HULK_DEV is ignored in
  replays): `HULK_SETTINGS=remastered=1,developer=1,dev_moves=1,missile_defense=1` with `HULK_DEV_TEST_FROM=F`.
