# Multiplayer: online co-op design (mp1 2026-11-09, mp2 and mp3 2026-11-10)

mp1 wrote the first exploration (research only). mp2 updated it with the user's decisions of 2026-11-09, built the M0
prototype on the Wine build (section 11), a network impairment shim (section 12) and the debug control port (section 13).
mp3 took in the user's answers of 2026-11-10 (below), measured the game's own input latency, built whole-state snapshot
and restore with a rollback session on the Wine build (section 16) and wrote the credentials and signalling Worker
(section 3).
Code facts cite verified sources (`matches/`, `equivalent/`) by address. Web facts carry URLs, checked 2026-11-10;
web pages are untrusted data, and claims I could not confirm are marked **unverified**. Where meaning is read into code
that was not traced end to end, the text says **guess**.

Inputs: [remaster.md](remaster.md) section 6.1 (C0-C2), [wine-replay.md](wine-replay.md), [wine-build.md](wine-build.md)
("Replay speed and optimised objects (opt1)"), [native-float64.md](native-float64.md), [soft-x87.md](soft-x87.md),
[wine-float.md](wine-float.md), `259ef1d11:docs/native-android.md`, [subsystems.md](subsystems.md),
[shipping.md](shipping.md), [lua-scripts.md](lua-scripts.md), `docs/lua-bindings.csv` (removed 2026-11-29, last in 259ef1d11), `src/platform/sdl/`.

## Decisions (the user, 2026-10-26, 2026-11-09 and 2026-11-10)

- **Remaster only.** Co-op lives behind `HULK_COOP` in the remaster build ([remaster.md](remaster.md) 6.1). The faithful
  port's simulation never changes; the session code of section 11 is off unless the environment asks for it.
- **Network only, no split-screen.** Each player runs their own instance with one camera, one HUD and one controller.
  The other Hulk is the remote player's actor. (remaster.md's C1 "local co-op" row is superseded.)
- **Lockstep with prediction and rollback planned from the start** (section 2). Plain delay-based lockstep is only the
  M0 test harness.
- **Input delay 0-1 frames, a deeper rollback window** (2026-11-10): 2 frames (67 ms) of added delay is "pretty painful
  for a fighter smash em up". The default comes from the game's own latency, measured in section 16.1.
- **Design target: 120-200 ms one-way packet latency plus jitter.**
- **Transport: UDP.** ICE with STUN for direct connections, a TURN UDP allocation as the fallback relay (libjuice,
  MPL-2.0). No WebRTC (section 3). Credentials and signalling from a Cloudflare Worker on the free tier; no paid spend.
  **The user already has a Cloudflare TURN key** (2026-11-10), used by another of their projects whose Worker mints
  short-lived ICE credentials from two Worker secrets; Hulk's Worker follows that pattern (section 3.1). Agents write
  the Worker and its deploy steps; the user deploys it.
- **Web, wasm and WebGPU port: tabled.** mp1's analysis is in [web-port.md](web-port.md); nothing here depends on it.
- **Cross-platform play (x86-64 SteamOS and arm64 macOS/Android) is required on day 1** (section 4).
- **Respawn as if Ultimate Destruction had shipped with co-op**, Halo-style: a dead player respawns once no enemies are
  around (section 8). **Approved as proposed** (2026-11-10): no engaged enemy within 30 m and no damage to the partner
  for 5 s, a 30 s fallback, partner revive, a smash-point penalty in free roam. **Co-op works in free roam** as well as
  in missions.
- **Player 2 is a second Hulk with a different skin**; the two characters must differ. **Co-op always offers at least
  two skins**, even when the host has unlocked none. **A story mission that forces a skin applies it to the host's Hulk
  (P0; "P1" in the user's words), and the second Hulk (P1) gets a tinted version of the same skin** (2026-11-10;
  section 6.5).
- **One save, the host's** (2026-11-10): the session runs from the host's save and writes only to it. There is one
  store: both players share the movesets and upgrades the host has. The guest earns nothing of its own (section 6.6).
- **First cross-platform test machine (M2):** a Steam Deck or ROG Ally X, not available yet.
- **Mission scripts stay untouched.** The single-player script API gets a co-op meaning in our C++ bindings, plus engine
  events; our own original Lua add-ons only as a last resort (section 9). Game scripts are game content: never
  committed, shipped or quoted.
- **Prerequisite:** the maintainer checks with their employer before any public repository, public binary,
  notarization, or public network endpoint (the Worker, a TURN key in a shipped binary). Builds from source used by
  the maintainer's own machines avoid most of this.

## Summary

Each instance simulates the whole game; peers exchange only pad states (18 bytes per player per frame, 30 Hz). At the
target latency (4-6 frames one way, 8-12 round trip) plain lockstep needs about 8-12 frames of input delay per player
(270-400 ms), which M0 measured (section 11.3), so the design is **rollback with no input delay**: 0 frames of input
delay (the game itself moves the body 1 frame after a press, measured in 16.1), up to 10 frames of prediction,
frame-advantage throttling, and resimulation of the mispredicted frames inside one 33 ms tick (section 2). mp3 built
whole-state snapshot and restore and a two-instance rollback session on the Wine build (section 16). The pieces that exist: a Wine build that replays play3 bit-identically across hosts for 60,000
frames; and now (mp2) a live session mode in which a second instance takes every pad read from the first over UDP,
with a wider state hash (actors, health, life state, mission state; no camera) compared every 30 frames. The pieces
that do not exist: whole-state snapshot and restore (section 2.5), the 64-bit builds running the game (cross-platform
determinism, section 4), the transport (section 3) and the co-op gameplay layer (sections 6-9).

## 1. The engine and the models

### 1.1 What the engine is

- **One thread runs the simulation.** `CGame::MainLoop` 0x87940 → `CGame::Tick` 0x87630 → `GameClock::Update` 0x86450
  → in GS_GAME, `UpdateSimulation` 0x88c30 (about 25 subsystem updates with one dt, physics 0x1e6f10). Then
  `CGame::Render` 0x86cb0 ([subsystems.md](subsystems.md) section 3). Gameplay is paced to 30 fps. The timestep is
  measured (clamped at 66,666 µs) in the original; the replay pins make it fixed.
- **Other threads exist but do not compute game state:** the drive thread (`core::DriveThread`), the audio mixer, and
  a loader fiber (radcore, 0x26d990-0x26dd10).
- **Heaps:** the game's XAPI heaps are host `calloc` blocks in the port (`src/platform/sdl/xdk/memory.cpp`), not one
  arena. The world streams continuously (rooms, `wsm_*`).
- **About 4,244 classes and no serialization** of game objects outside saves.

### 1.2 Models

| Model | Fit |
|---|---|
| **Deterministic lockstep with rollback** (chosen) | Each peer simulates everything; only inputs travel. Needs bit-identical simulation on every target, a whole-state snapshot/restore and resimulation of several frames inside one. The simulation is single-threaded and already deterministic under the replay pins. |
| Delay-based lockstep without rollback | The same determinism without snapshots, but at 120-200 ms one way the input delay is 8-10 frames (sections 2.1, 11.3). Kept as the M0 harness and as a "LAN mode". |
| Host-authoritative state sync | Replication for a codebase with no serialization and thousands of classes. Rejected. |
| Video streaming, split-screen | Rejected (each player runs their own instance; no split-screen). |

### 1.3 What makes the simulation deterministic today

From the replay work ([wine-replay.md](wine-replay.md), pins 1-12). Each pin is also a session requirement:

| Source of nondeterminism | Pin today | Session needs |
|---|---|---|
| Frame time (QPC) | `HULK_VCLOCK=1`: 33,333 µs per Update (`xdk/timing.cpp`) | the same fixed dt on every peer; real-time pacing (`HULK_FPS_CAP`, `pddi/sdl_platform.cpp`) stays outside the sim |
| Pad poll rate limited by real time (the `jb` at 0x26918b) | poll on every call (`hulk_hook_pad_poll`) | same; inputs keyed by **pad read index**, which equals a per-frame key once the frame is known (section 11.1) |
| New-game seed `Seed(GetMicroseconds())` at 0x8668e | the recording's seed | the session seed chosen by the host |
| Sound code drawing from the gameplay RNG (0x964d0 call sites, `rand()` at 0x260ae2, sequencer 0x113e0) | private generators per call site | same (voice timing is host-dependent) |
| Voice-end timing (scripts wait on dialogue) | `HULK_AUDIO_CLOCK=frame` | same; the live mixer follows sim frames and handles device drift (resample or drop) |
| Which frame a file read completes in | `HULK_SYNCIO=5`, lockstep drive I/O | same; a slow disk makes everyone wait |
| `GetLocalTime` | `vdate` | the session date |
| Uninitialised memory | case by case; heap blocks are zeroed (`memory.cpp`) | zeroed heaps and stacks on every build |
| Floats | the Wine build: SSE2 with `-ffp-eval-method=double -ffp-contract=off`, x87-keep functions, retfix/castfix ([wine-float.md](wine-float.md) 13) | section 4 |
| Pointer values (ASLR, 32 vs 64 bit) | not pinned | **risk**: any hash, sort or ordering by address differs between machines and between 32- and 64-bit heaps; found by cross-machine runs |
| Allocation size and exhaustion | not pinned | 64-bit objects are larger: cap pools by count, give all builds the same headroom |

The Wine build replays play3 with checkpoints matching the original to the end of the recording (56,550) and is
identical across three runs on two hosts at all 60,001 frames ([wine-replay.md](wine-replay.md)). M0 (section 11)
adds the live case: two instances, one fed over the network.

## 2. Latency budget, prediction and rollback

### 2.1 The numbers at 30 fps

One frame is 33.3 ms. At the design target:

| | one way | round trip |
|---|---|---|
| base latency 120-200 ms | 3.6-6.0 frames | 7.2-12 frames |
| plus jitter (p99 +30-60 ms on Wi-Fi/cellular, **unverified** typical figure; the shim's default pareto tail) | 4.5-7.8 frames | |
| plus send cadence (an input leaves at the end of its frame: up to 1 frame) | 5.5-8.8 frames | |

**Plain lockstep** can simulate frame F only when every peer's input for F has arrived. With an input delay of D frames
(an input pressed at F is applied at F+D and sent at once) a peer waits unless D ≥ one-way latency + jitter + cadence,
so **D ≈ 6-9 frames (200-300 ms) before anything the game itself adds**; M0 measured 8-12 frames per side for smooth
play with the shim's jitter and loss (section 11.3). That is
unplayable for a brawler (a punch 0.3 s after the button), which is why rollback is planned from the start.

**Rollback** applies local input after a small delay D (hides part of the latency and reduces resimulation) and
**predicts** the remote input for frames whose input has not arrived (repeat the last known pad state). When the real
input arrives and differs, the instance restores the snapshot of the first mispredicted frame and resimulates up to the
present inside the current tick.

| parameter | proposal | why |
|---|---|---|
| input delay D | **0 frames** (the user, 2026-11-10: 2 frames is "pretty painful"); 1 as an option | the game already shows a move 1 frame after the press (measured, 16.1); every frame of delay adds 33 ms on top |
| prediction window (max rollback) | **10 frames** (333 ms) | covers one-way 200 ms + jitter + cadence ≈ 8-9 frames at D = 0. Beyond it the instance stalls instead of predicting further |
| typical rollback depth | 5-7 frames at 160 ms one way | (latency + cadence)/33 - D, with D = 0 |
| snapshot cadence | every frame inside the window (ring of 9) | a rollback restores the frame before the first misprediction |

**How often a rollback happens.** play3's recording has an input change on **4.2% of frames** (2,445 of about 58,500
frames; 17,915 pad-state entries over 1,231,391 polls, `tools/replay_pack.py` load of `build/rp1/play3.hrp`). So
"repeat the last pad state" mispredicts on about 1 frame in 24 per remote player. Analog sticks of a live pad change
more often than the recording's quantized ones (**unverified**): quantize sticks to the recording's precision before
sending (the hybrid `quant` flag already does this for recordings), and treat stick changes inside a dead band as no
change.

### 2.2 Resimulation cost (measured on the Wine build)

A rollback of R frames costs R extra simulation steps inside one tick, with rendering, audio mixing and file I/O
suppressed. The Wine build's headless replay is exactly that kind of loop (noop renderer, `HULK_AUDIO_NOMIX=1`, the
frame audio clock, lockstep drive I/O). From opt1's measurements (play3 to frame 60,000, [wine-build.md](wine-build.md)
"Replay speed"):

| image | mac2 | studio | mac1 | per frame (mac2) |
|---|---|---|---|---|
| `--opt o0` | 122.7 s | 137.6 s | 186.1 s | 2.0 ms |
| `--opt hot` | 106.0 s | 116.5 s | 164.4 s | 1.8 ms |
| `--opt all` | 91.2 s | 105.1 s | 141.1 s | 1.5 ms (658 fps) |

Gameplay frames are slower than the average (loads and menus are cheap): `HULK_FPS_LOG` gave 2.4-5.6 ms per gameplay
frame on the -O0 image before opt1. MP2's own measurement of the worst frames is in section 11.4.

**Budget.** With a rollback of R frames in a tick, the tick needs (R + 1) simulation steps plus one render inside
33.3 ms. Taking render and present at 10-15 ms (**guess** for the remaster renderer on a handheld), the simulation gets
18-23 ms:

| R | sim budget per step | the Wine build's gameplay frame (2.4-5.6 ms, -O0, Rosetta x87) |
|---|---|---|
| 4 | 3.6-4.6 ms | fits on average, not at the worst frames |
| 6 | 2.6-3.3 ms | does not fit at the worst frames |
| 8 | 2.0-2.6 ms | does not fit |

The Wine build spends a large share outside game code (Rosetta's x87 emulation: one instruction after `fsqrt` had 9.7%
of the samples; the audio mixer 13-15% before nomix). A native arm64 or x86-64 build at -O2 without Rosetta should be
several times faster (**unmeasured**: the 64-bit builds do not run the game yet). **Native needs about 2.5 ms per
gameplay step at the worst frames on the slowest target (Steam Deck, Android handhelds)** for 8-frame rollbacks; 4 ms
is enough for the typical 4-6. Mitigations: rollbacks are rare (1 frame in 24 mispredicts), so an occasional deep
rollback can spread over two ticks by slowing the local clock one frame (time sync, 2.3); and the resimulated frames
skip particle and effect updates that do not feed the simulation (to be proven per subsystem, **risk**).

### 2.3 Input redundancy and time sync

- **Redundancy.** Every packet re-sends all inputs the peer has not acknowledged (M0: up to `HULK_NET_REDUNDANCY`=32
  frame records, about 16 bytes per frame without changes). A lost packet then costs nothing as long as the next
  one arrives; with 30 packets per second, a 3% random loss is invisible. Bursty loss longer than the prediction
  window stalls.
- **Acks** carry the highest frame received contiguously, so the sender trims its resend list.
- **Frame advantage and throttling** (GGPO-style). Each peer estimates the remote frame as `remote_frame_in_last_packet
  + RTT/2 / 33.3 ms`. If the local frame is ahead of that by more than one frame on average over a second, it waits one
  frame (a 33 ms hitch spread out as one duplicated frame every few seconds) so that neither side runs ahead and
  forces the other into deeper rollbacks. M0's `HULK_NET_LEAD` is the crude version (a hard cap on the lead).
- **Session start** is a barrier: both peers start frame 0 when both have the session settings and the host's save.

### 2.4 What the player feels

- **Own Hulk**: as responsive as single player at D = 0. The game itself moves the body 1 frame after the press
  (measured, 16.1), then the display pipeline adds its refreshes.
- **Partner's Hulk**: predicted; when the partner presses a button the local view of the partner snaps by up to the
  rollback depth (a punch starts 4-6 frames "late" and the animation skips its first frames). Smoothing the partner's
  rendered transform for a few frames after a correction hides the snap (presentation only, never fed back to the sim).
- **Enemies** react to the partner's real inputs after a rollback: an enemy that was predicted to keep walking may snap
  into a hit reaction. This is the usual rollback artefact.
- **Sound and effects** of resimulated frames are not replayed: sounds started in a mispredicted frame keep playing
  unless the corrected timeline cancels them (GGPO games accept this; a voice-id ledger can stop the orphans).

### 2.5 Snapshot and restore

What must be saved for a rollback is everything the simulation reads:

| state | size | in the snapshot |
|---|---|---|
| the game's heaps (actors, AI, physics, scripts' Lua states, scene graph) | the Xbox title budget is 64 MB including textures and audio; the simulation's share is **unmeasured** (estimate 20-40 MB) | yes |
| `.data`/`.bss` of the image (globals, RNGs, singletons) | about 1-2 MB in the original's layout (**unverified**) | yes |
| main thread and loader fiber stacks | KB | not needed if snapshots are taken at the frame boundary, where the main stack is at `CGame::Tick` and the loader fiber is idle (**to verify**: the fiber can be mid-load) |
| render state (bgfx resources, pddi caches), audio voices and mixer, file handles, drive requests in flight | — | **excluded**: render reads the sim; audio voices are re-derived (the frame audio clock makes voice state a function of the sim, but the device side is not); lockstep I/O completes every request inside its frame, so none are in flight at the boundary |

**Implementation route:** route every game allocation into one arena (a reserved virtual range, our allocator; also
needed for pointer determinism across builds), then snapshot by **copy-on-write dirty pages**: `mprotect` the arena
read-only at each snapshot and copy a page on its first write (macOS, Linux, Android all support it; Windows is not a
target). A frame touches far fewer pages than the arena holds (**unmeasured**: the control port's `snapshot` command is
where this gets measured). A full copy of 32 MB at 10-20 GB/s is 1.6-3.2 ms, too slow for every frame but fine as a
fallback every N frames with resimulation from the last full copy. **Rolling back across a streaming load** (a room
loaded in a mispredicted frame) is the hard case: lockstep I/O makes loads frame-exact, so the rule is to never predict
across a frame whose simulation posted a drive request (stall instead).

## 3. Transport

**What travels:** per frame each player's pad state (18 bytes, quantized), its frame number, acks, and every 30 frames
a state hash. M0's packets are 32-byte headers plus 16 bytes per frame record and 24 bytes per pad change; at 30
packets per second that is about 2-4 KB/s each way plus UDP/IP overhead (about 1 KB/s), roughly 15 MB per hour per
direction. Unreliable, unordered datagrams.

**Path:** plain UDP. **ICE** (RFC 8445) gathers host, server-reflexive (STUN) and relayed (TURN) candidates and picks
the best pair that works; most home NAT pairs connect directly once STUN gives each peer its public address.
Symmetric NATs and CGNAT need the **TURN UDP allocation** (RFC 8656), which forwards bytes and adds about one extra hop
of latency (the relay is at the nearest Cloudflare location of each peer, **unverified** placement). No WebRTC: no DTLS
or SCTP, no libdatachannel (the web client is tabled).

**Library: libjuice** ([repository](https://github.com/paullouisageneau/libjuice), read 2026-11-10): "licensed under
MPL 2.0" (file-level copyleft: our own files stay ours; changes to libjuice's own files would be published). A "simplified
full ICE agent (RFC5245 then RFC8445)", STUN (RFC 5389 then 8489) and "TURN relaying (RFC5766 then RFC8656)", **UDP
only** ("Only UDP is supported as transport protocol and other protocols are ignored": matches Cloudflare, which relays
UDP only). No required dependencies (Nettle optional). Builds on Linux, Android, macOS, iOS and Windows (MinGW and MSVC).
It is the ICE layer libdatachannel uses. One stream of datagrams per agent (one component) is all we need. Not
checked: whether it can send before ICE completes (we don't need to), and its behaviour under Wine (the Wine build
would use it only for tests; plain sockets suffice there, as in M0).

**Credentials and signalling: a Cloudflare Worker** (design only; nothing deployed):

- **TURN credentials.** Cloudflare Realtime TURN issues short-lived credentials: `POST
  https://rtc.live.cloudflare.com/v1/turn/keys/$TURN_KEY_ID/credentials/generate-ice-servers` with `Authorization:
  Bearer $TURN_KEY_API_TOKEN` and `{"ttl": 86400}` returns `201` and an `iceServers` list:
  `stun:stun.cloudflare.com:3478`, `turn:turn.cloudflare.com:3478?transport=udp`, `turn:turn.cloudflare.com:443?transport=udp`
  (plus TCP/TLS URLs we ignore) with a `username` and `credential`; revocation is `POST .../credentials/$USERNAME/revoke`
  ([generate credentials](https://developers.cloudflare.com/realtime/turn/generate-credentials/)). Credentials can be set
  to expire "up to 48 hours in the future"; there is "no maximum duration limit for a TURN allocation"; relay addresses
  are IPv4 only; "TCP relaying" is not supported ([FAQ](https://developers.cloudflare.com/realtime/turn/faq/)). The Worker
  holds the API token as a secret, so no key ships in a binary; it mints a credential with a TTL of a few hours per
  session.
- **Cost.** STUN at `stun.cloudflare.com` is "free and unlimited". TURN is $0.05/GB of egress; "The first 1,000 GB each
  month is free" and "SFU and TURN share this allowance" ([pricing](https://developers.cloudflare.com/realtime/pricing/)).
  At about 15-20 MB per relayed session-hour (both directions), 1,000 GB is tens of thousands of session-hours, and
  only sessions that fail to connect directly use it. **Unverified:** whether enabling TURN needs a payment method on the
  account; the user decides before anything is created. A Worker can cap usage (refuse credentials past a daily count).
- **Signalling and lobby.** A room code; the host's and guest's ICE candidates and session settings pass through the
  Worker (HTTP polling, or a WebSocket to one Durable Object per room). Workers Free: "100,000 requests per day", 10 ms
  CPU per request ([limits](https://developers.cloudflare.com/workers/platform/limits/)); Durable Objects with the SQLite
  backend are on the free plan (mp1, [DO pricing](https://developers.cloudflare.com/durable-objects/platform/pricing/)).
  A connection is a few dozen requests: far below the limits.
- **Zero-infrastructure fallback:** paste a connection code (candidates as text) or LAN play (host candidates only). No
  Worker needed for the first tests.

### 3.1 The netplay Worker (`net/worker/`, mp3)

Written, tested offline, **not deployed** (the user deploys it). It lives in a new top-level `net/worker/` and not in
`tools/`. `tools/` holds development scripts that run in the checkout; the Worker is a deployable service with its own
package, wrangler config and tests, and the game's client side is under `src/platform/sdl/net/`. It follows the pattern of the user's
other project (a Worker that mints short-lived ICE credentials from the secrets `TURN_KEY_ID` and
`TURN_KEY_API_TOKEN`), written fresh for Hulk. Like that one it is a single ES module with no runtime dependencies.

Since wnet1 (D246, 2026-11-24) a room is a lobby of up to three players (`ROOM_MAX_PLAYERS`, 2..4): the host
(slot 0) and two guests (slots 1, 2) in a star, each guest connected to the host only. The host runs one libjuice
agent per guest and signals per slot; a slot a guest left can be taken again, and each join gives it a new
generation (`gen`) so the host's posts for an earlier guest never reach the new one.

| route | request | response |
|---|---|---|
| `GET /` | none, unsigned | `{service, ok, auth, disc}` (a health check: whether the app key and the spot table are set) |
| `POST /challenge` | none | `{disc:true, challenge, file, offset, length, expiresAt}` (one spot at random, a one-time token valid 2 min), or `{disc:false}` without `DISC_SPOTS` (wnet2, 18.1) |
| `POST /rooms` | `{settings?, proof?}` (settings: opaque JSON up to 4 KB, section 5; proof: `{challenge, answer}`) | 201 `{code, token, roomKey, role:"host", slot:0, maxPlayers, expiresAt}`; the code is 8 digits |
| `POST /rooms/<code>/join` | `{proof?}` | `{token, peerKey, role:"guest", slot, gen, maxPlayers, settings, expiresAt}`: the lowest free slot; 409 when full, 404 when missing or expired |
| `POST /rooms/<code>/ice` | a member's bearer token | `{iceServers:[{urls, username?, credential?}], ttl, turn, note?}`: only `stun:` and UDP `turn:` URLs on the ports in `ICE_UDP_PORTS` (3478, 443); `turns:`, `transport=tcp` and port 53 are dropped. Without the TURN secrets: STUN only (`turn:false`). If the API fails: 502 with the STUN list. Past the daily cap: 429 with the STUN list and no API call. `ICE_PER_ROOM` (8) a room. The old `POST /ice` answers 410 |
| `POST /rooms/<code>/settings` | `{settings}` | host only |
| `POST /rooms/<code>/signal` | host: `{to:<slot>, gen?, description?, candidates?, gatheringDone?}`; guest: the same without `to`/`gen` (it signals the host only) | `{ok:true}`; 409 for a slot with no guest or a stale `gen` |
| `GET /rooms/<code>` | none | host: `{role, slot:0, settings, guests:[{slot, gen, description, candidates, gatheringDone}], free, expiresAt}`; guest: `{role, slot, gen, settings, peer:{description, candidates, gatheringDone}, expiresAt}` (the host's agent for that guest) |
| `POST /rooms/<code>/leave` | none | a guest leaves; its slot is free again |
| `DELETE /rooms/<code>` | none | the host ends the room; a guest's DELETE leaves |

- **Rooms:** one Durable Object per room (SQLite backend, free plan). An alarm expires a room 10 minutes after creation
  if no guest joins, and 2 h after creation in any case. Calls after create or join carry a bearer token, compared in
  constant time.
- **Limits:**
  - Request size: 16 KB per request, 4 KB per description, 256 bytes per candidate, 32 candidates per side.
  - Per room: 1,500 requests in its lifetime (all players; the host polls every 6 s while it waits for guests, every
    0.7 s while one connects; a guest polls only until it is connected).
  - Per UTC day: 2,000 credentials and 5,000 rooms, counted by a global `Quota` Durable Object.
  - Credential TTL: `ICE_TTL_S` = 4 h, clamped at 48 h.
  - All of these are `vars` in `net/worker/wrangler.jsonc`.
- **Native client stub:** `src/platform/sdl/net/hulk_ice_config.{h,cpp}`.
  - `hulk_ice_fetch(base, out, err, len)` POSTs to `<base>/ice` through libcurl, loaded at run time with
    `SDL_LoadObject`. SteamOS and macOS ship libcurl. Android needs a JNI `HttpURLConnection` path, which is not
    written yet.
  - `hulk_ice_parse` turns the JSON into up to 8 servers (host, port, TURN or not, username, credential), ready for
    libjuice's `juice_config_t`.
  - `HULK_NET_WORKER` names the Worker.
- **Tests:**
  - `node net/worker/test/worker_test.mjs` uses an in-memory Durable Object stub and a mocked Cloudflare API: 142
    checks pass (wnet1: three-player rooms, slots, generations, leaving and rejoining; wnet2: the handshake).
  - `node net/worker/test/local_server.mjs --port P [--turn URL --user U --pass P]` serves the Worker on a local port
    with the same stubs (no wrangler): the game's co-op tests use it as their lobby.
  - `tests/net/ice_config_test.cpp` is built with `-DHULK_ICE_NO_FETCH` and needs no SDL: 37 checks pass. It also
    passes under ASan and UBSan.
  - An end-to-end fetch against a local mock server worked on the laptop.
- **Who may use it** (wnet2): every request but `GET /` is signed with the app key; rooms are made and joined only
  with a proof of disc ownership; per-IP limits; ICE credentials only for a room's members; peers authenticate each
  other (section 18.1).

**Deploy (the user):** the current steps, with the handshake's secrets, are section 18.1's. The first version's:

1. Install and log in: `cd net/worker && npm install`, then `npx wrangler login`. The only dependency is wrangler, a
   dev dependency.
2. TURN secrets (optional): `npx wrangler secret put TURN_KEY_ID`, then
   `npx wrangler secret put TURN_KEY_API_TOKEN`. Paste the values when asked; never put them in a file in the
   repository. Without them the Worker hands out STUN only.
3. Check the limits in `wrangler.jsonc` (`vars`), then run `npx wrangler deploy`. It prints the Worker's URL,
   `https://hulk-netplay.<your-subdomain>.workers.dev`.
4. Smoke test: `curl -X POST https://hulk-netplay.<your-subdomain>.workers.dev/ice` shows `"turn":true` once the
   secrets are set.
5. Point the game at it: `HULK_NET_WORKER=https://hulk-netplay.<your-subdomain>.workers.dev`. For local testing, run
   `npx wrangler dev` and set `HULK_NET_WORKER=http://localhost:8787`.

## 4. Cross-platform bit-exact determinism (x86-64 and arm64)

Day-1 cross-play means a SteamOS x86-64 build and an arm64 macOS/Android build must compute bit-identical game state.
What is in place and what is left:

| hazard | status | rule for the session builds |
|---|---|---|
| float expression evaluation | the 64-bit front end uses `-ffp-eval-method=double -ffp-contract=off` ([native-float64.md](native-float64.md) table); arm64 contracts to `fmadd` by default, x86-64 can with FMA3 | `-ffp-contract=off` on every target and every TU that feeds the sim (also platform code that writes sim state); no `-ffast-math`, no `-Ofast`; `-fno-builtin` for libm calls so the optimiser does not fold them with host libm semantics |
| host libm (`sin cos atan2 pow exp log sqrt acos ...`) | **softx87**: integer-only implementations of the x87 transcendentals, the same results on both targets (native-float64.md); `sqrt` is correctly rounded everywhere (IEEE) | the session builds call only softx87 for every transcendental the game uses; host libm is banned from sim code (a link-time check: no `sin`/`cos`/... imports from game objects) |
| x87 80-bit intermediates | the Wine build keeps 268 x87 functions; the 64-bit builds reproduce them with **x87ext** (consumers computed from the 80-bit value at 53 bits), checked to 0 mismatches in 2,000,000 per operation | as now |
| float → int conversion | **fpcvt**: the Wine build's results (0x80000000 for out of range) on both targets; x86-64 `cvttsd2si` and arm64 `fcvtzs` differ on NaN and out-of-range (arm64 saturates) | fpcvt on every conversion in sim code (384 sites today) |
| `(float)i` inside an expression, float returns | castfix, retfix64 | as now |
| denormals, FTZ/DAZ | SSE default MXCSR (no FTZ/DAZ); arm64 FPCR cleared by `entry_posix` (FZ/DN/AH off) | assert the modes at session start and after every third-party call that might change them (audio, graphics drivers on Android) |
| NaN payloads and sign | comparisons are identical on all targets; 35 functions depend on a NaN's bits (wine-build.md sweep); x86 produces the "default NaN" with the sign bit set, arm64 with it clear (`0x7fc00000` vs `0xffc00000` for float) | any NaN created by arithmetic must not reach the sim's bits: the 35 sites get an explicit canonical NaN, and the state hash includes them so a difference shows |
| integer behaviour | 32- vs 64-bit `long` in LP64 (macOS/Linux/Android): the gen headers already pin widths; signed overflow is UB that clang exploits | `-fwrapv` on session builds (**to measure** that it changes nothing on play3) |
| pointer order, allocation layout | not pinned (1.3) | one arena per build with the same allocation sequence; no hashing/sorting by address (to be found by cross-build replays) |
| compiler | one clang version for all targets (the toolchain pins it); same optimisation flags per TU | the build identity in the session handshake (section 5) names the compiler, flags and source commit |

**x87 versus SSE/NEON.** The Wine build is the verification build: SSE2 code with x87-keep functions under Rosetta. The
native builds are SSE2 (x86-64) and NEON (arm64) with x87ext and softx87 replacing the x87. The 64-bit builds are
checked against the Wine build's results function by function (`equiv.py --x64`), so if both match the Wine build they
match each other. **Cross-play is between native builds only** (x86-64 ↔ arm64); the Wine build is never a session
peer, it is the reference both are gated against.

**The gate.** A determinism class is a set of builds that produce identical play3 checkpoint and session hashes:

1. each native build replays play3 to 60,000 frames and must print the same per-frame checkpoint hashes as the Wine
   build (`tools/ckpt_gate.py WINE NATIVE`, the existing replay machinery, with `HULK_CKPT_ALL=1`);
2. the M0 pair (section 11) runs across builds: x86-64 SteamOS instance A, arm64 macOS instance B, through the shim;
   every session hash must match (the session hash covers actors, health and mission state, so it is stricter than
   the checkpoint's RNG/camera/clock);
3. the session handshake refuses peers whose build identity is not in the same class.

Because the 64-bit builds do not reach the game loop yet, steps 1-2 are open (M2, section 14).

## 5. Session handshake

Lockstep refuses to start unless all of these match: (1) **build identity** (source commit, compiler, flags, a hash of
the simulation objects, the determinism class); (2) **data identity**: the XBE hash and the RCF hashes, including the
language's `sound_<lang>.rcf` (voice lengths reach scripts); only hashes cross the wire, never data; (3) **settings that
reach the sim**: tick rate, difficulty, logic aspect and FOV (remaster D7), remaster gameplay flags, tweaks; (4) **start
state**: session seed and date, the host's save (6.6).

During play: the session hash every 30 frames. On a mismatch both sides stop, write a desync report (frame, the hash
regions, the `HULK_PRNG_EVERY`/`HULK_CKPT_EVERY` per-frame dumps that `tools/ckpt_gate.py` reads) and return to the menu.

## 6. A second (remote) Hulk

### 6.1 Where the engine assumes one player

| Assumption | Where | Notes |
|---|---|---|
| **The main actor** | `CActorManager` +0x124. `am_SetMainActor` 0x25fc0 → 0x25e50 swaps it, sets the new one's controller index (+0x20a8) to **0** and hands it to a ref-holding singleton (0x1b6580 → 0x1b4c40). `am_GetMainCharacterName` 0x243d0 reads it. | The world global `DAT_004dd700` (the Sim object built by 0x88670) holds the actor manager at +0x20 and `CScenarioManager` at +0x2c. **About 76 functions read the main actor directly** (heuristic grep), mostly hulkfight AI conditions and actions, the HUD overlay, the hypnotic camera, front-end code. |
| **The actor's controller slot** | Actor +0x20a8: −1 = AI, 0-3 = pad port. `am_SetActorControllerIndex` 0x28130. `CControllerAgent::vfunc_4` 0xfd0f0 copies that pad's state into the fighter's input block at +0x1f58 (0xb3d20 → 0xb3660). | The engine separates actor from pad. But the controller list holds **one** entry (`FUN_000b3d20` returns entry `i` only for `0 <= i < 1`; `ctrl_IsButtonPressed` 0xae9f0 loops `i < 1`): co-op raises it to 2. |
| **Pads** | `HULK_INPUT_PORTS 4`, `HulkInputSource` (`src/platform/sdl/input/hulk_input.h`) | The session wrapper (section 11) already sits there; co-op gives port 1 the remote player's pad. |
| **One camera** | `FUN_001c3d90`, a lazily created singleton with **80 callers**, including 0xfd0f0 (camera-relative sticks) | see 6.3 |
| **HUD** | `COverlayManager` (`CGame`+0x2c); `hud_*` 60 bindings | local player; a teammate marker and health bar are new remaster UI |
| **AI's notion of "the player"** | section 7 | |
| **Mission flow** | `CScenarioManager` (`sm_*`), `gfm_*`; section 9 | |
| **World streaming** | `wsm_*`, rooms; focus probably the main actor or camera (**guess**) | 6.4 |

### 6.2 Players versus the local view

- **Player actors** are simulation state, identical on every instance. `P[0]` is the host's Hulk and stays the main
  actor (+0x124), so single-player code and scripts keep working. `P[1]` is created at session start with controller
  slot 1.
- **The local player index** is presentation only: which camera is drawn, which player the HUD shows, which pad rumbles,
  where the audio listener sits. It must never be read by simulation code. The session hash (which excludes the
  camera) and a test that swaps local indices between two instances catch leaks.
- **Input:** each instance reads its local pad, sends it with the frame number, and feeds every player's pad to their
  slot. The remote Hulk is driven by network inputs, not network state.

### 6.3 Cameras

Sticks are camera-relative (0xfd0f0 builds headings from the camera transform), so **every player's camera is simulated
on every instance** and only the local one is drawn: the `FUN_001c3d90` singleton becomes one camera per player, with a
current-player context set around each player's update. **Risk:** any simulation read of the *render* view (culling
counters, LOD by distance; remaster.md section 8 lists `Render::Object`'s culled counter and `CEncounterGenerator`'s view
use as unconfirmed) diverges, because each instance renders from a different camera. M0's session hash leaves the camera
out for that reason, so such a read shows up as a session-hash mismatch once two views differ.

### 6.4 Streaming and distance

A **leash**: both players stay inside the active streaming area. Past it, warn, then teleport the straggler to the
leader. Heaps get headroom for two focus points; every peer uses the same sizes.

### 6.5 The second Hulk's skin

**How skins work (read in code).** A skin is a name, not an actor property:

- The level/world loader object (`DAT_004dd700`+0x54 → `FUN_000862a0()`) keeps the selected skin as a 32-byte string at
  +0xaa4 (`FUN_00203870` writes it, `FUN_00203860` reads it) and the skin whose assets are loaded at +0xac4.
- `FUN_00203890(id)` (equivalent) maps unlockable ids 0-12 to skin names: 0 `hulk_australia`, 1 `grey_hulk`, 2
  `joefixit`, 3 `abomination_ashulk`, 4 `banner_savage`, 5-12 the national Hulks (`hulk_canada`, `hulk_us`, `hulk_uk`,
  `hulk_france`, `hulk_german`, `hulk_italy`, `hulk_spain`, `hulk_japan`). The default is `hulk`.
- At level start 0x203a10 sets `hulk`, then takes the first of ids 0-12 that is unlocked and "on" in
  `CUnlockablesManager` (`um_IsUnlockableLocked` 0x92dc0, `um_IsUnlockableOn` 0x92de0) and applies it. The save holds no
  skin field: the skin is derived from the unlockables' "on" bits.
- The front end: the `unlocked_cheats` selector under `TBS_CHEAT_CHARACTER` (built by 0xb64f0; 0xb5ca0 applies a
  choice: clear the on bits of 0-12, `FUN_00203870(name)`, set the chosen id on).
- Assets: the level load 0x206320 loads `art/global_nonchar.p3d`, then `art/global_<skin>.p3d` into **one**
  `LoadInventory` (+0xaa0), then `scripts/fight/hulk.fig` and `common.fig`; it skips the load when +0xac4 equals +0xaa4. It
  also overrides the skin for some story missions (it forces `joefixit` or a national Hulk for certain mission ids when the
  skin is `hulk`).
- Actors come from `am_CreateActor` 0x2c050 → 0x2b970, which looks up a definition by hashed name (0x44ad0). How the Hulk
  definition finds its model in the loaded inventory is **not traced** (**guess**: by fixed names inside the skin's
  `global_<skin>.p3d`, which would make two skins' resources collide).

**Co-op rule (the user, 2026-11-10).**

- **Two skins at least, always.** The guest picks P1's skin from the skins the host's save has unlocked plus the co-op
  pair: `hulk` and `grey_hulk` are always offered in a co-op session, whatever the save holds (co-op's own grant; the
  save is not changed). If the guest's choice equals P0's, P1 gets the other one of the pair (`grey_hulk` when P0 is
  `hulk`, else `hulk`). The pair is part of the session settings (section 5).
- **Forced skins.** When the level load forces a skin for a story mission (0x206320 forces `joefixit` or a national Hulk
  for certain mission ids), **P0 wears the forced skin and P1 wears a tinted version of the same skin**: one skin's
  resources, P1's model drawn with a tint (a material parameter in the remaster renderer). The mission's look stays as
  designed and the two players still differ.
- **Engine work (M5):** load the second skin's `art/global_<skin>.p3d` into a second inventory (a second +0xaa0-style
  slot owned by our co-op code) and resolve P1's model from it; the tint path for forced skins. **First check (open):**
  whether two `global_*.p3d` files can be resident together or their resource names collide (answered in
  section 20: they collide in one inventory, so each extra skin gets an inventory and a render template of its own). If they collide, the
  tint is also the fallback for the free choice (P1 = P0's skin, tinted), which still makes the characters differ.

### 6.6 The host's save drives the session

The game side of saves is `CGameFlowManager` (`gfm_*`): five slot records of 0xbe8 bytes at +0xac8. A record holds a
magic/version word (checked against `DAT_0049c294`), the chapter and mission block, three floats and flags, the camera
inversion options, the unlockables' "locked" and "on" bit sets (0x2fe bits each, at +0x38 and +0xb8: unlocks, purchased
moves, cheats and therefore the skin), a 100 × 24-byte table, a 50-entry table and the slot name. Functions:
`FUN_000890a0` loads a slot into memory and checks the magic, `FUN_0008b560` captures the live game into a slot,
`FUN_0008a8f0(idx, world)` applies a slot to the live game (the front-end load screen 0xda930 calls it), `FUN_00089d30`
is the new-game reset. The file layer is `core::XboxSaveDrive` over `src/platform/sdl/xdk/saves.cpp`.

**Transfer:** the host captures its slot (0x8b560's record, 3,048 bytes), sends it in the session start message with a
hash, and the guest writes it into a slot of its own `CGameFlowManager` and calls `FUN_0008a8f0` as the load screen does.
The guest's own saves are never touched (the record lives in memory; the guest's save drive is read-only for the
session). Both instances then start from the same state; the session hash's first window checks it. Not in the record
and sent separately: the skins (6.5), the session seed and date, and options that reach the sim.

**One save (the user, 2026-11-10).** The session writes only the host's save. There is a single store: smash points,
purchased moves and upgrades are the host's and both Hulks use them (the moveset and upgrade checks read the one
unlockables record, so P1 has whatever P0 has). The guest earns nothing for its own save; its saves are never read or
written during a session. Progress made in co-op (missions, smash points, purchases) is saved by the host's normal
save points.

### 6.7 Keeping it in the remaster build

- Everything behind `HULK_COOP`; with one player every hook is inert, so single-player replays stay equal.
- Prefer link-level wrappers and interposition (as the replay hooks wrap 0x86450) over editing verified sources.
- Where a source must change, the `#if defined(HULK_COOP)` goes **inside the function body** (a top-level `#if` makes
  gen_tree wrap the source), and the MSVC object must stay unchanged with the flag off.

## 7. Enemies with more than one Hulk

### 7.1 How targeting works today

| Mechanism | Where | Single-player assumption |
|---|---|---|
| Default target | `hulkfight::ai::AcquireTargetCondition::vfunc_6` 0x1245b0: an AI actor with no target (+0x328), on another team, takes the main actor (handle at +0x12c). `AcquireTargetAction::vfunc_5` 0x124a80 special-cases the main actor. | the main actor is the only player candidate |
| Script-forced awareness | `am_UpdateKnownPlayerPos` 0x290a0, `...NoAttack` 0x290f0, `am_ForgetKnownPlayerPos` 0x29340 pass the main actor's handle to the AI controller (+0x1ca0); 0xfe4d0 raises the AI state to at least 3 | "the player" |
| Explicit targets | `am_SetTarget` 0x29500, `am_GetTarget` 0x295a0, forced targets, `SetDefendActor` | name-based |
| Alert levels | `SetAlertStatus` 0x29910, `GetHighestAlertStatus` 0x29990 | per enemy |
| Attack tokens, engaged set | static tracker `DAT_004dc678` (accessor 0x678d0, 33 users), up to **40 engaged actors**; 0x66390 picks the attacker for a position; `TokenCondition::vfunc_6` 0x10dcf0 asks about the main actor's position | one pool around one player |
| Spawning and caps | `CEncounterGenerator` (vftable 0x424fa4), `am_SetMaxActorCountForPerformance` (+0x32c), group caps | global |

### 7.2 What co-op changes

- **Target selection:** a choose-player function where the code reads the main actor as *the* enemy: nearest living
  player in line of sight, weighted by threat, with hysteresis. All inputs are sim state.
- **Per-player engaged sets:** the 40-slot tracker split into one budget per player under a global cap; a downed
  player's attackers return to the pool.
- **Known-position calls from scripts:** apply to the player nearest the enemy.
- **Scaling:** performance caps and group counts ×1.5, enemy health by a co-op factor (session settings).
- The remaster's planned AI revamp takes "a set of players" as input from the start.

## 8. Death and respawn "as if Ultimate Destruction had shipped with co-op"

### 8.1 What the game does today (traced, mp2)

| step | where | what |
|---|---|---|
| damage | 0x43350 → `FUN_0003b1c0` (SetHealth: health float +0x1b0c, clamped to the max at +0x1b10) | on a crossing from > 0 to <= 0 it posts an event (0x1c9a40, type 3; **guess**: `Actor_Zero_HP`) to the event queue (`World`+0x30, 0x1cbc20). It does **not** change the life state |
| life state | `FUN_0003ea10` (matches) sets actor +0x20b0: 0 alive, 1 dying/dead, 2 removed | 0 → 1 zeroes the health, posts a type-1 event (**guess**: `Actor_Death`) and clears enemies' target flags. Callers: `am_SetCharacterHealth` 0x28840, 0x25470, `RemoveActor` 0x2a4b0 |
| script kill | `am_SetCharacterHealth` 0x28840 | value <= 0 on **the main actor** calls `CScenarioManager::SetMissionState(2)` (0x1cc620) directly; any other actor gets life state 1 |
| per frame | `CActorManager` tick 0x2ae80 | an actor in state 1 times out after 1.5 s and is removed (0x2a4b0; removing the main actor nulls +0x124). **The main actor below y = -50** (-200 on two levels) sets mission state 2 unless it is already 2 or 5: the engine's fall-out-of-the-world rule |
| failure | 0x1cc620 state 2 | fade (`DAT_004dd6ec`'s panel fader) and the HUD's `story_mission_fail` or `side_mission_fail` screen; 9 and 12 also end in 2 |

There is **no C++ respawn path**: nothing in the engine revives, refills or teleports the Hulk. The event names
(`Actor_Zero_HP`, `Actor_Death`, `Game_Checkpoint`, ...) have no C++ users, so the reaction to the Hulk's death, in free
roam as in missions, is the scripts' (through the event queue) plus the fail screen's retry (**guess**: the retry handler
behind 0xbc1e0's screen was not found). Free roam and missions share the same C++ path; the only fork is the screen
choice by the chapter counter.

### 8.2 The co-op rule (approved by the user, 2026-11-10)

A Hulk whose health reaches zero is **down**, not dead to the world:

- **Hooks:** wrap SetHealth 0x3b1c0 (a player crossing to <= 0) and SetLifeState 0x3ea10 (0 → 1 on a player). The
  downed player gets our own "down" state: the life state stays 0 for the engine (so 0x2ae80 never removes the actor and
  +0x124 never goes null), the actor plays the knockdown, becomes intangible and is removed from target candidates and
  engaged sets (7.2). The single-player fail calls are filtered while the partner is up: 0x1cc620's states 2/9/12 when
  they come from the death paths (0x28840 on the main actor, 0x2ae80's fall rule), not when a script fails a mission
  for another reason (time out, objective lost).
- **Respawn condition** (checked every frame in our C++, deterministic on every instance):
  1. the partner is up and not in an NIS, scripted camera or grab;
  2. **no enemy is engaged with the partner**: no actor in the partner's engaged set (7.2) and no actor with alert state
     >= engaged (the 0x29990-style scan) within 30 m;
  3. the partner has taken no damage for 5 s;
  4. at least 5 s since going down (the death animation and a beat of tension).
- **Where:** a valid ground point 4-8 m behind the partner, out of the partner's line of fire (the ground query
  `am_GetActorStaticGroundPoint` 0x26d50's data; not inside a building or water), with 3 s of invulnerability
  (`am_SetActorInvulnerable`'s mechanism). Health: full (0x401a0, the health initializer). Rage/meter: empty.
- **Fallback timer:** if the partner never gets out of combat, respawn anyway after **30 s** at the partner's last safe
  point (Halo's rule waits forever; a brawler with endless free-roam military escalation needs a ceiling).
- **Partner assist (remaster mechanic):** the partner can stand over the downed Hulk for 2 s (hold a button) to revive
  him at half health on the spot, even in combat. It makes co-op feel like co-op and costs one input.
- **Penalty:** free roam: lose a share of the smash points earned since the last respawn (mirrors the original's
  feel of loss without ending play); missions: none beyond the time lost.
- **Both down:** the normal single-player failure. Only then does the script world see the Hulk die (the main actor's
  health goes to zero through the original path), so the mission's own fail and checkpoint logic runs unchanged; in free
  roam, whatever the game does for a single player then happens to both (the host's main actor drives it; P1 respawns
  beside P0 when P0 comes back).

### 8.3 Edge cases

| case | rule |
|---|---|
| an objective only the downed player can satisfy (carrying an object, a "Hulk must reach X" trigger) | position triggers and "the Hulk" queries already accept any living player (9.1), so the partner can satisfy it; a carried object drops where the carrier went down and the partner can pick it up. Missions where this is not enough get a per-mission add-on (9.2 c) |
| an NIS or scripted sequence starts while one is down | respawn him at once, before the NIS (scripts take control through `am_SetActorControllerIndex(-1)` / `nism_*`, which our binding layer sees first) |
| grabbed or held when going down (`GetCharacterGrapplee`) | the grab ends on down; the respawn timer starts at release |
| falls out of the world (0x2ae80's y limit) or into a null room (`SetAlwaysKillInNullRoom`) | counts as down; respawn by the normal rule, never at the fall point. For P0, 0x2ae80's direct `SetMissionState(2)` is filtered while P1 is up |
| the partner is far away or streaming another area | respawn at the partner regardless of distance (the leash, 6.4, keeps this rare) |
| a mission fails for a reason other than death (timer, escort lost) | unchanged: both see the fail screen and retry together |
| one player disconnects | a "leave" input at a frame number removes the remote Hulk on both instances at that frame; the game continues single-player. Rejoining mid-mission is not supported: the guest rejoins at the next checkpoint by restarting the session from the host's save |
| the downed player's camera and HUD | local presentation only: an orbit or spectator view of the partner and a countdown |

## 9. Mission scripts

**Constraint:** the Lua scripts are game content from the player's disc. We never commit, ship or distribute them, or
diffs or patches derived from them, and this document does not describe their logic. Counts come from
`docs/lua-bindings.csv` (749 bindings, 479 used by scripts; removed 2026-11-29, last in 259ef1d11) and aggregate scans; no script text is reproduced.

### 9.1 How much of the API refers to "the player"

| Category | Bindings (calls / scripts) | Co-op meaning |
|---|---|---|
| Main actor identity | `am_SetMainActor` (2/1), `am_GetMainCharacterName` | P0 stays the main actor |
| Control hand-off | `am_SetActorControllerIndex` (362/68), `am_GetActorControllerIndex` (21/17), `am_SetAllActorControllerIndex`, `am_ResetAllActorControllerIndex`, `ctrl_SetButtonLock`/`LockAll`, `ctrl_IsButtonPressed` (30) | −1 on the Hulk (cutscene) applies to **all** players; a non-negative index restores each player's own slot; "any button pressed" means any player's |
| AI awareness of the player | `am_UpdateKnownPlayerPos` (555/40), `...NoAttack`, `am_ForgetKnownPlayerPos` | the player nearest that enemy |
| Actor queries on the Hulk's name | `am_GetActorPosition` (1,039/79), `am_SetActorPosition` (719/54), `am_GetActorLocatorDistance` (103/40), `am_GetActorActorDistance` (47/31), `am_GetCharacterHealth` (227/41), `am_SetActorInvulnerable` (66/38), `am_SetTarget` (746/36) | position and distance queries: the player **nearest the queried point** ("any player satisfies"); teleports move **all** players (the second offset by a small radius); health and life state report the **party** (alive while any player is up; the healthiest living player's health) |
| Camera, letterbox, NIS | `cm_*` 64 (3,452 calls), `nism_*` 7 (774) | each instance's local view; an NIS pulls both players into the shot |
| HUD, mission state, objectives, timers | `hud_*` 60 (7,076), `sm_*` 34 (1,964), `gfm_*` 22 (1,600) | shared, unchanged |
| Rumble | `hcm_EnableRumble` (15), `fmvm_SetRumbleEvent` (143) | local pad |

About 15 bindings take a co-op meaning when their argument names the Hulk, plus about 10 about control, rumble and the
main actor. Most `am_*` bindings resolve actors by name (0x2672f0 hash → 0x24280), so "is this the main actor's name?"
can be intercepted in one place, the binding layer (the registrar `equivalent/0x00031310.cpp` and its thunks).
What is built (wtrig1) and what still means the host (positions, health, actions on the Hulk) is section 32; the table
is the plan.

### 9.2 Options, in order of preference

| Option | How | For |
|---|---|---|
| **(a) Co-op meaning in the C++ bindings** | In `HULK_COOP` builds, wrap the bindings of 9.1 (per-binding link wrappers or a hook in the script call dispatcher `FUN_001d22a0`) to apply the co-op meaning when the actor is the main actor (built for the volume, distance, prop, target and known-place bindings by entry hooks on their C++: section 32) | every mission and free roam, by default |
| **(b) Engine events** | Our C++ at fixed points: session start (spawn P1 near P0), mission start and checkpoint (gather both players), NIS start and end, player downed and respawned (8), all-down, mission fail and success (`CScenarioManager` 0x1cc620), objective changes (0x1ccfc0) | respawn, leash, gathering |
| **(c) Our own Lua add-ons (last resort)** | Original files written from scratch, loaded beside the game's from `mods/`; they use only the API and react to (b)'s events; never copy game script text | missions where (a) gives the wrong result |

## 10. Distribution and packaging

Unchanged from mp1's study except that the browser build is tabled. **Prerequisite:** the employer check (top).

- **macOS (arm64):** a locally built binary has no quarantine attribute and needs only the linker's ad-hoc signature. A
  downloaded one needs Developer ID signing, hardened runtime and notarization; an unsigned downloaded app needs System
  Settings › Privacy & Security › "Open Anyway" since macOS 15 ([9to5Mac](https://9to5mac.com/2024/08/13/security-bite-apple-finally-making-it-harder-to-override-gatekeeper-is-a-telling-move/)).
  Library validation blocks `dlopen` of an FFmpeg not signed by the same team (bundle it signed, or
  `com.apple.security.cs.disable-library-validation`). Talking to **LAN** peers triggers the Local Network privacy prompt
  ([TN3179](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy));
  Internet peers do not. Add `NSLocalNetworkUsageDescription`.
- **Steam Deck (SteamOS, x86-64):** the native ELF against Steam Runtime 3 "sniper" (`tools/linux_sysroot.py`, removed 2026-11-29, last in 259ef1d11);
  AppImage or Flatpak (`--share=network`), "Add a non-Steam game". Steam networking and Steam Datagram Relay are not
  available to a non-Steam game, so the lobby is ours.
- **Android handhelds (arm64):** sideloaded APK with `INTERNET`; LAN discovery needs a `MulticastLock`; Google's
  developer verification for certified devices starts 2026-09-30 in four countries
  ([Google](https://support.google.com/android-developer-console/answer/16561738)); opt out of tagged pointers.

## 11. M0: a live lockstep session on the Wine build (mp2; removed)

The Wine-build lockstep harness (`HULK_NET=send|recv`, `tools/lockstep_test.py`), its runs, the plain-lockstep
numbers at 120-200 ms and the resimulation-speed measurements were superseded by the wasm co-op (sections 17-23).
The tools were removed on 2026-11-29 (wclean2, last in 259ef1d11); the section's full text is `git show 259ef1d11:docs/multiplayer.md`.

## 12. Network impairment shim (removed)

`tools/netshim.py` (the Wine-build sessions' seeded UDP impairment proxy) was removed on 2026-11-29 (last in
259ef1d11); the wasm co-op tests use `HULK_COOP_SHIM` (section 18). The section's full text is `git show 259ef1d11:docs/multiplayer.md`.

## 13. Control port (debug builds)

A localhost-only UDP port for tests and start-up debugging (`src/platform/sdl/input/hulk_session.cpp`):

- **Never in release builds:** compiled only when neither `NDEBUG` nor `HULK_RELEASE` is defined (the release packaging
  must define one of them; the Wine build's `hulk_sdl.lib` is a development build). **Bound to 127.0.0.1 only.** Off
  unless `HULK_CTL_PORT=<port>` is set; `HULK_CTL_PAUSED=1` starts paused before frame 0.
- **Protocol:** one text command per datagram, one reply datagram (`printf 'hash' | nc -u -w1 127.0.0.1 PORT`):

| command | reply | what |
|---|---|---|
| `frame` | `frame F` | the current session frame |
| `hash` | `hash F H` | the last session state hash and its frame (section 11.1) |
| `pause` / `resume` | `ok` | stop before the next frame starts / run free |
| `step N` | `ok` | run N frames, then pause |
| `pad P BUTTONS LX LY RX RY [A B X Y BLACK WHITE LT RT] [for N]` | `ok` | port P reads this state (buttons in hex, the rest decimal) for N frames or until `pad P off`; on a session's send side the injected state is streamed like a real one |
| `net` | counters | role, frame, peer frame, reads, hashes ok/bad, stall time |
| `snapshot` / `restore` | `ERR unsupported` | reserved for M3 (2.5): the rollback test hook and where snapshot size and cost get measured |

- **Hooks:** the input wrapper (injection), the per-frame session call at `GameClock::Update`'s entry (pause, step, hash).
  It shares the session's per-frame hook, so it costs nothing when off (one cached flag). Native builds get it when
  `replay_native.cpp` calls the same hook (64-bit follow-up; the Wine build's `replay_hooks.cpp` calls it now).
- **Uses:** lockstep tests (query hashes from a driver instead of parsing logs, pause both sides at a frame, inject a
  divergent input to prove the hash catches it), native start-up debugging (step the first frames, read the frame
  number while a probe runs).

## 14. Phased plan

| Phase | Work | Exit criterion |
|---|---|---|
| **M0: lockstep harness on the Wine build** (done, section 11) | session mode (`HULK_NET`), state hash, shim, control port | two instances agree at every hash across hosts and under impairment |
| **M1: session mode without a recording** (mp3: built, not met; 16.3) | the rollback session `HULK_NET=rb` (inputs from each instance, prediction, restore, resimulation); the pins still come from a recording's header; next: rollback-safe drive I/O (16.4) | a session through the shim agrees across two hosts |
| **M2: cross-build determinism** (needs the 64-bit builds to run the game) | play3 on x86-64 and arm64 gated against the Wine build; the M0 pair across x86-64 ↔ arm64; arena allocator; pointer-order audit | determinism class A = {x86-64 SteamOS, arm64 macOS, arm64 Android} |
| **M3: snapshot and rollback** | arena + dirty-page snapshots, restore, resimulation with render/audio/I/O suppressed, prediction, frame-advantage throttling; the control port's `snapshot`/`restore` as the test hook | 8-frame rollbacks inside a 33 ms tick on the slowest target; a rollback test (restore N frames back, resimulate, same hash) passes every frame of play3 |
| **M4: transport** | libjuice ICE (STUN, TURN UDP), connection codes, then the Worker (credentials, rooms) after the employer check | two machines on different networks at 120-200 ms play with no desync |
| **M5: co-op gameplay (`HULK_COOP`)** | controller list of 2, P1 spawn with the second skin, per-player sim cameras, local-player index, choose-player AI and engaged sets, binding meanings (9a), events (9b), respawn (8), leash, host save transfer | two players finish a story mission and roam free; with one player, play3 is unchanged |
| **M6: polish** | teammate HUD, spectating while down, rejoin at checkpoint, co-op scaling, per-mission add-ons (9c) | |

**Main risks:** cross-build float or NaN differences seen only as rare desyncs; simulation reading render or local
state; pointer-ordered iteration; snapshot size and the fiber/streaming state at the frame boundary; resimulation cost on
handhelds; script missions built around one Hulk.

## 15. Open questions for the user

The questions of 2026-11-10 are answered (Decisions, top). New ones:

1. **Worker: ownership gating.** Should the netplay Worker require proof of game ownership before it mints TURN
   credentials? The other project's Worker uses a disc pass. Without gating, anyone with the URL can mint
   credentials up to the daily cap (3.1).
2. **Worker: per-IP rate limits.** Should it add per-IP limits as well as the global daily caps? Whether Workers
   rate-limit bindings are on the free plan is unverified.
3. **Worker: caps.** Are the defaults right: 2,000 credentials and 5,000 rooms a day, 4 h credential TTL, 200
   requests per room? Should TURN on port 443/udp stay in the list?
4. **Co-op load timing.** One way to make drive I/O rollback-safe completes a co-op session's file requests W frames
   after they are posted (16.4). Loads would take about 0.3 s longer in co-op only. Acceptable, or should the drive
   thread be snapshotted instead (more work, no timing change)?
5. **Steam Deck latency test.** When the Deck or Ally X arrives, measure the display pipeline on it (a camera at
   240 fps, or a latency tester). This is the part of input latency the Wine build cannot measure (16.1).

## 16. Snapshots, rollback and the game's own latency (mp3, Wine build; removed)

The Wine build's input-latency measurements, its whole-state snapshot and restore (`src/platform/sdl/xdk/snapshot.cpp`,
still in the SDL layer) and the M1 rollback session (`HULK_NET=rb`, `tools/rollback_test.py`) were superseded by
the wasm rollback ring and rollback co-op (sections 21-22). The tools were removed on 2026-11-29 (wclean2, last in
259ef1d11); the section's full text, with its measurements (16.1 latency, 16.2 snapshot size and cost), is
`git show 259ef1d11:docs/multiplayer.md`.

## 17. Co-op Hulks in one instance (wcoop1, D246, 2026-11-24)

The user's request (D246): up to three Hulks in a lobby, one player hosting from their current game, guests playing
the host's story with no saves of their own. wcoop1 builds the game side in one instance, without networking
(src/platform/wasm/gfx/coop.c; lane wnet1 owns the transport, join and input exchange). Gated behind the developer row
`dev_coop_local` (Gameplay Options, developer mode: 1 off, 2 or 3 Hulks); faithful runs, replays and play3 never see it.

**What works (first landing).**

- **Spawning.** In play (the main actor holds controller slot 0, the game camera is up, no letterbox) for 30 updates,
  each extra Hulk is made beside the main actor by the game's actor spawner 0x0002b970 (am_CreateActorAtPosition's
  path: the `hulk` template, team `player`, names `coop_p1` / `coop_p2`, ground snap) and given controller slot k. The
  Hulk template takes a second and third instance with no new resources: same model, same fight script. Checked in the
  tutorial c00m01 (a story mission); free roam not yet run (needs a save past chapter 1, see "Next").
- **Input.** The game reads all four pad ports through one `CController` (0x000ae4b0 makes a `CPhysicalController` per
  port, 0x000ae130 sums them: in single player any pad drives the Hulk), one `CSimController` (0x000b3b80; its update
  0x000b3bc0 runs from UpdateSimulation through 0x000b3d80) and a sim-controller list of one (0x000b3d20, `i < 1`) that
  `CControllerAgent::vfunc_4` 0x000fd0f0 indexes with the character's slot (+0x20a8). In co-op three entry hooks give
  each extra player his own chain built from the game's own objects: the main `CController` sums port 0 only, a
  `CController` of ours per player (game-state memory, the game's vftable) sums only port k (ports 1..3 carry the flag
  that sums them into the C/D blocks, moved to A/B for a player's own controller), a `CSimController` constructed by the
  game over ours is updated beside the original's, and the list answers index k with it. `SIM->pads_in` gains ports
  1..N-1, so XInput serves `SIM->pads[k]`.
- **Per-player cameras.** Sticks are camera-relative (0x000fd0f0 reads the logic view's matrix, 0x004e231c +0x1c). Each
  extra player has a simulated camera (a yaw in game state: the right stick turns it at 2.6 rad/s, and it eases behind
  him while he runs); while his controller agent runs, the logic view's matrix is that camera's (the game camera's
  orientation turned about the vertical), and put back right after.
- **Local view (picture only).** `hulk_wasm_coop_set_local_view(k)` / `HULK_COOP_VIEW=k`: from the render function
  0x001c3e10's entry (camera.c's hook; since wdesync2) to World::Render's end the logic view is player k's camera (the
  game camera's framing of the main actor, turned to k's yaw and moved to k); its 0x7c bytes are put back exactly then
  (before GameClock::Update's checkpoint), at the frame's end and before the next update. Until wdesync2 it went in at
  UpdateSimulation's end, and CGame's tick (0x00087630) then runs the sound and effects update 0x001eb2a0 -> 0x001f22f0,
  which reads the logic view and draws from the gameplay RNG and pure3d's particle generators by what it sees: with a
  host sprinting away from his guests (`--test coop-sprint:9000:2`) the peers' particle generators parted at 4,440
  (DESYNC, the guest kicked) and, with three peers, their gameplay RNG at ~4,500-7,000 (`HULK_COOP_TAGS=1` prints each
  settled digest's probe tags; `HULK_COOP_RNG_LOG=1` logs a drawn frame that moved the gameplay RNG). **Still open
  (wdesync2):** far-apart peers still part later (coop:12000:3 with the host sprinting, MISPREDICT=5: 5 of 6 runs,
  particles first, once RNG and actors at 3,120; jobs 114258, 114260): what the render function builds from its
  context camera (0x001c1f30, at its entry) feeds the simulation. With the guests' pictures on the host's Hulk
  (`HULK_COOP_TEST_VIEW=0`) 6 of 6 pass, and with the local view only inside World::Render (the context still the
  game camera's, so not a usable picture) 5 of 5. **Two runs with local views 0 and 1 gave byte-identical checkpoint records** (6,000
  frames, 9,712 checkpoints, the second Hulk running and leashed back three times; this stopped holding once the
  wdesync3/4 guards went in for sessions only, until wdesync6: "Local views 0 and 1 again" below); the game hash differs from the
  first frame of view 1 on (render bookkeeping, as with Draw Distance). A first version put the view back only before
  the next update: the records' camera tag then differed (GameClock::Update runs between the render and the update).
  **wdesync3 (the render function's leftovers):** two things the render function leaves in game state are now put
  right in sessions (coop.c): pure3d's particle generators (0x554be4) are this peer's own while the render function
  runs (host state; the shared ones only the simulation steps), which ends coop-sprint:12000:3's "PARTICLE" desync at
  3,840 (HEAD fails there on every run); and the logic view's frustum (the CameraState at the view's +0, 0x001c1f30)
  is built again from the view's own bytes once the view is back (World::Render's end, the render function's end), as
  the original's render leaves it: the props' streaming 0x001e6390, the vehicles' update 0x00084c40 and the AI test
  spheres against it (0x001c4010), the vehicle spawner's road check 0x0007c5b0 reads its planes directly. wdesync2's
  private sound generator for a whole session was wrong: the sound code draws in the simulation (CSoundRealTimeManager's
  update, by the frustum above), so peers whose private states differ (a later guest, a rollback, which never restores
  host state) parted at once (CLOCK/HULK/ACTORS at 2,580-3,060, jobs 114959/114960); kept to the render function it
  drew nothing in a far-apart sprint (114962). Third, World::Render's culled branch 0x001c4b20 (an active
  Render::Object out of the picture: its fade blend +0x80..+0x88 jumps to its target, +0xac counts) feeds the props'
  streaming 0x001e6390, which deinstances a prop once its fade has run out (`f11c->f80`): peers instanced and freed
  other props (a prop freed and made again at 2,152-2,158 on the host only; the Prop heap's chunks parted). In a session
  the branch is put off while World::Render runs (entry hook, coop.c) and applied after it to every active object the
  game camera's frustum does not see. **Still view-dependent (found with frame-end snapshot diffs,
  build/wdesync3/snapobjs.py):** (1) the culling above is by the host's game camera only, so props near a far guest
  are streamed by what the host's camera sees (multi-Hulk rules: next); (2) poses are
  evaluated while drawing (PolySkin::vfunc_8 -> 0x00284820): the host's own Hulk's bone matrices (Persistent heap)
  differ on guests that do not draw him, and the culling above reads them (0x001c4b50). The probe digest sees neither
  (props and poses are not in it), so a session can run on with them parted until they reach the actors (RNG / ACTORS
  desyncs at 5,160-6,960 before the culled branch was put off: 114964, 115211, 115215).
- **The picture's own framing (wcam1, 2026-12-07).** A guest on Android reported his picture moving a lot while the host
  moved and he stood still. The local view's camera was the host's game camera carried to the guest's Hulk
  (`player_camera(k, 1)`: its offset from the host's Hulk, its pitch, roll and shake, and from the render function's
  entry traversal.c's pull-back and wider field of view at the host's charge sprint). Measured with `HULK_COOP_CAMLOG=1`
  (one line per picture: the camera's offset from Hulk k, its pitch, the host camera's, both Hulks' speeds; build
  115798, `coop-sprint:9000:2` with the guest's pad idle): while the host ran the host camera's horizontal offset ranged
  0.15-13.8 units, its height -8 to +22 and its forward row's y -1.0 to +0.9, and the idle guest's camera moved 0.08
  units a picture against his Hulk on average, 346 pictures by more than 0.3 (0.01 while the host stood); the field of
  view went 1.309 -> 1.434 with the host's sprint. Rollback is not the cause: with prediction spoilt every 5th frame and
  a 40 ms / 20 ms jitter / 5% loss shim (115800, 345 pictures after a rollback) those pictures moved less than the
  rest (0.049 vs 0.068). Now the picture has its own framing (coop.c `picture_camera`, host state): k's simulated yaw
  (game state, as before), the game camera's resting framing (10.02 units back from a look point 2.57 above the Hulk,
  0.165 rad down: the host camera behind a standing Hulk is 9.884 back, 4.212 up, forward y -0.1642), the look point
  following the Hulk smoothed (10/s across, 5/s up and down, stepped by the frames the game advanced; a cut past 12
  units), the right stick's y tilting it (1.2 rad/s, 0.35 up / 0.45 down, easing back), traversal.c's pull-back taken
  out of the local view, then wfloor2's ground clear. The idle guest's camera then moved 0.003 a picture (6 over 0.3,
  all while his Hulk was moved by the soft leash or the ground clear) in the same sprint (115803). What the simulation
  reads is unchanged: the sticks still follow `player_camera(k, 0)` while his controller agent runs, and the multi-Hulk
  rules keep `player_camera(k, 1)` (game state, the same on every peer); the minimap's heading and the bot's steering
  keep the yaw they had. `HULK_COOP_PICCAM=0` gives the old framing (A/B shots: Metal `coop-sprint:5200:2`, 115806 new,
  115807 old). Not done: the guest's picture has no shake of its own, no wall pull-in (only the ground clear) and no
  pull-back at his own sprint.
- **Poses while drawing (wdesync4, coop.c).** The simulation evaluates the actors' poses itself, so the drawing finds
  them clean; it bumps their evaluation count (+0x24), refills each PolySkin's bone list (+0x58) and evaluates the
  dirty poses of props and other drawables. In a session every pose an evaluation (0x00284820, 0x00284860, 0x002848b0)
  touches while the render function runs, and every bone list a PolySkin's display fills, is saved first and put back
  at World::Render's end (before the deferred culling) and at the render function's end: far-apart peers' frame-end
  snapshots then agree on every pose. The shadow skins' caches and volumes (0x002b6f30 -> 0x002b57d0) and the
  Rendering heap's display lists stay each peer's own (written only by the drawing).
- **Particle systems advance in the simulation (wdesync4, coop.c).** A particle controller only gathers time in the
  simulation (slot 6 0x002a6fd0) and advances its frame time and emitters when drawn (slot 7 0x002a7150), but the
  simulation frees an effect when its controller is at its end with no live particles (slot 22 0x002a71d0): peers freed
  effects a frame or more apart and the Effect heap (5) parted (a 24,000-frame far-apart sprint: 3,200-5,500). In a
  session the controller advances right after gathering its time in the simulation; the drawing finds nothing left to
  advance. Found with per-peer logs of the Effect heap's allocations and frees (debug entry hooks on 0x00266e00 /
  0x00266eb0 / 0x0008d330 / 0x0008d340 with a dispatch ring).
- **Props and poses in the digest (wdesync4).** A session's digest (netplay.c `ff_coop_update`, at GameClock::Update's
  entry) also takes coop.c's `hulk_wasm_coop_digest_extra`: the props (CSPManager's instanced smart props: address,
  vftable, state +0x40, hit points +0x108, place) and the poses (every Hulk's local and world bone matrices). Sessions
  only: replays and faithful runs never compute it. `HULK_COOP_TAGS=1` prints them as tags 10 (props) and 11 (poses)
  after the probe's ten.
- **Local views 0 and 1 again (wdesync6, 2026-12-07).** The views-0/1 check above failed on 5bb42d351: a play3 replay
  with the developer's second Hulk (`HULK_SETTINGS=developer=1,dev_coop_local=2`, `HULK_COOP_VIEW=0` / `1`) parted at
  1,337 (particle) and 4,399 (Hulk, camera), from `HULK_COOP_FROM=14000` at 14,451, from 38,000 at 38,372 (whud1, wsnd1).
  Two causes:
  - The wdesync3/wdesync4 guards (the render function's particle generators, the view's frustum rebuilt, the culled
    branch put off, the drawing's poses put back, the particle controllers advanced in the simulation) tested
    `hulk_net_mask()`, so they held in online sessions only and the developer's mode lacked them. They now hold whenever
    co-op Hulks exist (coop.c `view_guard`: a session, or `coop_n() >= 2`); one Hulk outside a session passes straight
    through as before. With that alone, views 0/1 agreed from 0 to 30,000, from 14,000 to 16,100 and with the Hulks
    spread 200 units apart (build 115888: 115890/115894, 115891/115895, 115893/115897), but from 38,000 still parted
    (particle only, at 37,955: 115892/115896).
  - **whud1's gauge (the same path is live in sessions).** HUDOverlay::vfunc_3 (0x000d0240) runs in the simulation; whud1's
    gauge update `FUN_000cbc40` reads each peer's own Hulk and sets its animated parts' frames
    (SimpleFrameController::vfunc_14 0x00285930 on a gauge ParticleController: frame 100 on view 1, 25 on view 0), and
    those controllers, advanced in the simulation (wdesync4's slot-7 advance), emit from the shared particle
    generators. Found with watches on the generators (115918/115919) and on the controller's frame time (115940/115941),
    then an lldb breakpoint for the writer's stack. In a session the same code runs whenever a guest's gauge parts
    differ from the host's (likely his rage; not reproduced in a session: whud1's tests varied only his health and
    agreed). Now the HUD's
    update runs with this peer's own particle generators (hud_coop.c's entry hook on 0x000d0240, coop.c
    `hulk_wasm_coop_prng_hud_begin`), as its drawing already did: the HUD never steps the shared ones.
  Checks (build 115963): play3:30000 identical to HEAD's build 115885 (115963); views 0/1 identical from 0 to 30,000
  (115965/115969), from 14,000 (115966/115970), from 38,000 to 45,000 (115967/115971), spread 200 units (115968/115972),
  the whole of play3 to 56,000 (115977/115978), and three Hulks spread 150 units, views 0 and 2 (115979/115980; view
  2's own camera is applied: `HULK_COOP_CAMLOG` 115987).
  Sessions: coop-sprint:24000:3 with `HULK_COOP_MISPREDICT=5` and `HULK_COOP_TAGS=1` (115973) and coop:12000:2
  MISPREDICT=5 (115974) agree throughout; on 115888 (the guards only) coop-sprint:24000:3, with MISPREDICT=5 and
  lockstep 2-peer (`HULK_COOP_ROLLBACK=0`) agreed too (115898-115900). whud1's gate with the guest's gauge differing
  from the host's (coop:9000:2, `HULK_COOP_TEST_GUESTHP`, MISPREDICT=5: ~400 rollbacks, the guest's gauge at 900 while
  the host's reads 1350) agrees too (115986): the private generators during the HUD's update are host state a rollback
  does not restore, which is safe as long as nothing of the simulation reads them. The game hash still differs between views (render
  bookkeeping). Run this check after any change that puts picture-only state in the game (a HUD, a camera, a per-peer
  rule).
  **Still open: the trap with `HULK_COOP_FROM` 13,000-15,000** ("Unreachable instruction executed" at ~15,900-17,300, 2,100-3,250
  frames after the start; from 16,000 none up to 18,540, inside that window, so not ruled out; HEAD and this build:
  115889, 115903-115906). It is `FUN_0022ca90`'s NaN contract (`HULK_PRE_DEFNAN`,
  `b->m[0]`; wasm's `hulk_pre_fail` prints nothing) in a pedestrian's pose evaluation (CAnimState::Update 0x00081b20 from
  the pedestrian manager 0x00080900). The pedestrian's whole transform (CAnimState +0x34) holds 0x7febab2b: a watch
  (115981) shows 0xffebab2b written there at 16,157 between CollisionSphere::vfunc_4 and a LoadInventory lookup (a
  quieted signalling-NaN pattern, a float read from garbage), then the animation blend clears the sign. Located, origin
  unknown: whether it is a real game bug (the x87 would keep such a payload too) or comes from the replay feeding
  recorded input and I/O to a game co-op has taken off script is still open. Next: watch the writer's inputs (a dispatch ring around
  16,157), or a `HULK_CONTRACTS=1` build to see whether the game carries on.
- **Every Hulk counts (wdesync3, coop.c "the multi-Hulk rules").** With co-op Hulks the simulation's culling, spawning
  and despawning ask about every Hulk, by each one's place and camera at the end of the last update (game state):
  an object is seen when any Hulk's camera sees it (an entry hook after the view's own test 0x001c4010: the props'
  streaming, the vehicles' update, the AI and the deferred culled branch; the extra cameras are tested by their own
  cone, the logic view's field of view at 4:3, to 400 units); the despawn distances of vehicles 0x0007efc0 (180 units),
  pedestrians 0x00080900, cows 0x0007ee10 and expendable actors 0x0002a960 (238) are to the nearest Hulk (the blocks'
  wasm builds call `hulk_coop_nearest_hulk`, include/compat/hulk_coop.h; MSVC, Wine and native code unchanged); the
  vehicle, cow and pedestrian spawners take the Hulks in turn (`g_co.focus`), each call with the actor manager's main
  actor that Hulk and the logic view and its frustum his camera; a prop throw aims along the thrower's own camera
  (PropThrowAction::vfunc_4 0x001841a0 adds the view's forward row); the props' streaming 0x001e6390
  (src/game/om/Stream.cpp, which sorts props by distance to the game camera) measures each prop from the nearest Hulk
  (wdesync4), so props near a far guest stream in around him. Poses: above.
- **Enemies.** An AI actor choosing a target (AcquireTargetCondition::vfunc_6 0x001245b0) takes the nearest living Hulk:
  the actor manager's main-actor word holds that Hulk while the original runs. Built, not yet seen working (the tutorial
  has no enemies).
- **Leash and falls.** A player more than 300 units (horizontally; 80 at first, the user found it too short, 11-24; 200,
  then 300 with streaming, section 19; 400 with the 40 room slots of scaled heaps, wslots1; 800 with 64 room and 6
  district slots, wslots2) from the main actor, or below y = -45, is put back 5
  units behind him. Streaming then never has to hold rooms far from the main actor (the game loads rooms to ~390 units
  around the camera); no second focus point is needed while the leash holds.
- **Down and respawn (first version of 8.2).** An extra Hulk whose life state leaves 0 is down (the engine removes him
  1.5 s later); he is made again 5 units behind the main actor once down 5 s with no damage to the main actor for 5 s,
  or after 30 s whatever happens. A cutscene's slot -1 on the main actor also takes the extras' control, and gives it
  back. The main actor's death is still single player's (mission fail). Not yet exercised by a test.
- **Tests (HULK_INPUT `pK:FROM-TO:...` items drive pad K, host/frame.c).** play3 to 30,000 with the feature off: records
  identical to HEAD's (112027 against control 112025). HULK_ROLLTEST 3000:4600 with three Hulks: identical (112028).
  Metal free runs on the queue with 2 Hulks, view 0 and 1 (112023, 112024) and 3 Hulks, view 2 (112029): the shots show
  the extra Hulks running and the camera following the local player.

**Interface for wnet1.** A remote player's pad goes in `SIM->pads[k]` (XINPUT_GAMEPAD, 18 bytes) before each frame's
poll, k = 1 or 2, the same on every instance; the session sets `dev_coop_local` (2 or 3) on every peer (it is per
session, like every setting that changes the game); `hulk_wasm_coop_set_local_view(k)` picks the instance's own Hulk
(host state, never sent); `hulk_wasm_coop_player(k)` gives player k's character (0 while down). The spawn happens on the
same update on every instance because it depends only on game state.

**What the engine fights / what is left.**

- **Skins and tints (6.5):** per-player skins done in section 20 (wskin1); the tint of a forced skin's extra copies
  too (wskin2: the runner draws an extra Hulk who wears player 0's skin with a tint of his own, knowing his draws by
  their bone matrices).
- **One-player notions left:** the HUD, rumble and audio listener follow the main actor (P0) on every instance (the minimap is each peer's own since section 25; a guest's mix is made from his own camera since wsnd1, section 26);
  attack tokens and the scripts' known-player positions mean the main actor; traversal.c's charge sprint follows one
  character (two players sprinting at once share its state).
- **Heap:** each extra Hulk is a full CCharacter and its components on the game heap; the cost on a full city level is
  not measured yet (the heap has little margin: watch for the out-of-memory spin 0x0008d320).
- **Free roam and enemies** need a scripted run from a save past chapter 1.

## 18. Online co-op: lobby, transport and joining a game (wnet1, D246, 2026-11-24)

The network side of D246 (wcoop1's section 17 is the game side). Remaster-only; replays, playthroughs and every faithful
run never start it (the module's hooks return at once under a recording, and nothing runs without a lobby).

**Pieces.**

- **Lobby: the netplay Worker** (`net/worker/`, section 3.1): rooms of up to three players, the host and two guests in a
  star. Codes are 8 digits (a guest enters them with a gamepad, a digit a menu row). Not deployed: the user deploys
  (below). `net/worker/test/local_server.mjs` runs the same Worker on a local port for tests.
- **Transport: libjuice 1.7.4** (MPL-2.0, vendored unchanged in `src/platform/wasm/run/net/libjuice/`, pinned by the
  release archive's sha256 in `run/app/netplay_juice_core.c`; compiled as four units of run/app, which every app build
  tool already compiles: no tool change for macOS, Linux or Android). Why libjuice and not a TURN client of our own:
  it is a whole ICE agent (a direct UDP path when the NATs allow, else the TURN relay), consent freshness and TURN
  allocation refresh included, and is what libdatachannel users run against Cloudflare's TURN every day; our own
  client would need long-term-credential TURN (MD5/HMAC-SHA1, nonces, refreshes, permissions, channels) plus
  connectivity checks, about 1,500 lines nobody here can test against Cloudflare before the Worker is deployed. Its
  server half doubles as the tests' local relay (`HULK_COOP_RELAY=PORT`). Size: ~10,000 lines of C, ~240 KB of
  objects.
- **The runner's session** (`run/app/netplay.cpp`, helpers `netplay_util.cpp`: HTTP by plain sockets for `http://`,
  libcurl loaded at run time for `https://` on macOS and Linux, `HttpURLConnection` through JNI on Android
  (`GameActivity.hulkHttp`; the manifest gains INTERNET); the join's state packed with zstd, run/zstd_dec.c). libjuice calls back on its own
  thread with its lock held, so a callback only queues the event; the session's lock is never held by a callback.
- **The module's side** (`src/platform/wasm/gfx/netplay.c`): hooks at GameClock::Update (replay.cpp), at every frame
  end and at the scheduler's switch (sched.c), weak, so the headless module is unchanged.

**Lockstep (delay-based; since wroll3 the fallback: section 22 predicts and rolls back in gameplay, and keeps this
wait only in menus, loads and the front end).** Keyed by presented frames (`SIM->frame`): at the end of
frame F each peer publishes its own pad (the frame end's sample: the runner's controller, or HULK_INPUT) for frame
F+1+D; the host gathers its own and each guest's pad for F+1 into the set for F+1 and sends it to every guest; every
peer then plays frame F+1 with the set: slot k's pad goes in `SIM->pads[k]` (section 17: Hulk k), the host's in 0.
A first version keyed the sets by GameClock updates: the pause menu and the front end read the pad with no update
running, so their pads froze. Presents are counted alike by every peer with the same renderer class (the pddi front
end of every real renderer, or every peer null), which the hello checks. D = round trip / 16.7 ms + 2 (2..12;
`HULK_COOP_DELAY`), from the round trip measured before the first join. Pads and sets are sent redundantly until
acknowledged (18 sets or 32 pads a datagram).

**Joining a game in progress.** A connected guest says hello (protocol, the app's build id, a hash of the XBE); the host
refuses another build or another game. At its next frame end (every fiber suspended) the host zeroes its free arena
blocks (`ff_arena_scrub`: nothing reads a free block, the arena zeroes what it hands out; the snapshot compresses
better and host and guest hold the same bytes), writes the playthrough snapshot (sched.c `ff_snap_write`), and the
runner packs it with the host's save folder (T, U, Z; not port_settings.txt) and its settings, compresses it (zstd
level 3 since wjoin3, section 18.2; zlib level 1 before) and streams it: paced by rate, 1.1 KB chunks, selective acknowledgements, a slow start
(wnet3, section 23) and then the rate up 25% an epoch while the loss is within 3% of the path's own and down 25% past 10% above it (random loss on a relay is not congestion). The
acknowledgement (protocol 3, wcoop3b) carries every chunk below the first missing one plus a 256-chunk window that ends at
the newest chunk the guest got, so each chunk it holds is reported in many acknowledgements however far past a hole it
is; the loss is the share of the epoch's settled chunks (acknowledged or timed out) that timed out, and the path's own
loss is learnt from the epochs that did not look congested. (Protocol 2's window followed the first missing chunk:
once more than 256 chunks were in flight, a hole left everything past the window unacknowledgeable; it was sent again
and again, counted as lost, "loss" went past 100%, and the rate sank to its floor, where an epoch of 16 sends never came
again: the 12 MB join crawled at 0.1 MB/s and a second guest's never finished under 3% loss.) The guest writes the saves into a throwaway
folder under its temp directory (removed when it quits), takes the host's settings for the session (never saved:
the menus are game state too, and follow the host's presses), and puts the state back at one of its own frame ends
(`ff_snap_read`; `ff_gfx_foreign_restore` first: another process's stamps say nothing about this runner's GPU
objects). Both continue from the frame after the snapshot; the guest's own pads count from D frames later. Its
local view becomes its own Hulk (`hulk_wasm_coop_set_local_view`).

Two host-path leaks had to go for a state to move between machines: file records kept the host's path (an open
archive restored on another machine pointed at the first machine's disc folder), so xapi.c now keeps the game's own
path (`D:\art\...`) in the record and resolves it when it opens the host stream. Free-run game hashes no longer
depend on the run's folders either.

**Desync check.** Every `HULK_COOP_HASH_EVERY` frames (60) each guest sends a digest of the simulation and the host
compares it with its own for that frame: the replay probe's tags (replay.cpp `ff_probe_digest`: flow, clock, RNG, the
main actor, the logic view, every actor, the mission; taken at the last GameClock update). Not the whole state: peers
whose pictures follow different Hulks differ in render bookkeeping (section 17), and a whole-state hash reported a
false DESYNC within 60 frames of the extra Hulks' spawn. `HULK_COOP_HASH=state` compares the whole state (ff_game_hash's
ranges, word-wise) for runs whose peers share a view. A difference ends that guest's session (it plays on alone) and
is logged as `DESYNC`.

**Leaving.** A guest silent for 10 s leaves the set from the next frame; when the last guest leaves the host plays on
alone without delay, and a later guest starts a new session. When the host leaves, a guest plays on alone (nothing it
saves is kept).

**The guest's menu (wcoopmenu1, remastered, gamepad only).** In a session every peer's menus follow the host's pad, so a
guest has no menu of its own and used to have no way out but the host's Online Co-op row. A guest's own START now
opens a small menu instead (run/app/coopmenu.cpp, drawn by photo.cpp's text box in the sink's fourth overlay slot):
Resume, and Leave Game, which asks once more (A leaves, B stays); d-pad or left stick to choose, A to select, B or START
to go back. It is picture and input only, no game state: while it is open (and until every button is up after it
closes, so the A that chose Resume is not a punch) the pad this guest publishes is neutral, kept in `w2c_hulk_net_frame`
(netplay.cpp) before the pad goes into `S->local`, so nothing it presses reaches either game, no DESYNC, the host's game
is not paused and its own START still opens the pause menu for everyone. The guest's Hulk stands still meanwhile (the
host's game goes on). The skin request in wButtons' bits 8..11 is kept. Leave Game is the row's Off for a guest
(`stop()`: the slot says goodbye, "player N left at frame F" on the host, the slot is free for a later guest), and then
the guest goes back to its own game (wcoopmenu2): just before the host's snapshot is restored over it, the guest writes
its own state to `join.snap.own` (gfx/netplay.c, command 2), and `w2c_hulk_net_frame` returns command 4 on a menu leave,
so at that frame end the module puts it back (`ff_snap_read`, as for the join; gfx foreign restore, audio restored), the
`HULK_SAVE_DIR` it had before the join (the join's save folder was a throwaway) and its own settings
(`hulk_settings_session_end`: the host's session values dropped). A guest joins from its front end, so that is where it
lands (the code screen it joined from; frames continue from the frame it joined at). The host leaving or a desync still
leaves the guest playing on alone in the host's world. Without an own snapshot (its write failed) a leave plays on alone. Only in a
session: a guest still joining, a host and a solo player never see it. `HULK_COOPMENU_SHOW=N` draws state N with no
session (tests, Metal shots: 1 the menu, 3 Leave Game chosen, 7 the confirmation); `coop:N:2` with
`--test-env HULK_COOP_TEST_MENU=1` scripts guest 1's START, Resume, START, down, A, A.

**Menu (remastered only, never saved).** Gameplay Options' "Online Co-op" row: Off, Host a Game, Join a Game. The
join code is typed on the game's own code keyboard (wjoin1): Story Mode's "Join Online Game" (wjoin2; after Load Game,
before Quit Game; or Join a Game on the row, in the front end) opens the Code Input screen in join mode, the screen
the game types cheat codes on (an FETextInput of 7 boxes: A starts typing, left/right moves between boxes, up/down
steps a box through A-Z and 0-9, A enters). In join mode the screen's prompt shows the co-op status (wjoin2: without
its "Co-op: ", fitted to the line by its width in the font: a reason in brackets goes first, then words, ending
"...") and the entered text goes to the join instead of the cheat check (fe_options.c answers the front-end function "DoFECodeInput" with a handler that forwards to the game's own outside join
mode); Code Input itself stays the cheat screen. The pause menu has no keyboard: Join a Game there says to join from the
main menu. The menus show a room's code as those 7 characters (src/platform/wasm/host/room_code.h): 6 base-21 symbols of
the Worker's 8-digit number (wjoin3: only 2 3 4 6 7 9 A C E F H J K M N P R T W X Y, none that the font or an eye mixes up; shown as "ABC-DEFG", the dash ignored when typed; wjoin5 dropped D, which reads as O, so the Worker's codes are below 21^6 = 85,766,121 and games before wjoin5 read them as other characters: games and Worker change together) and a check symbol that catches any one
wrong character; in join mode the keyboard's boxes step only through those 21 symbols (A C E ... Y, then 2 3 4 6 7 9;
an entry hook on FETextInput::vfunc_12 0x000dd040, wjoin5), never 0, O or another character no code holds; the Worker and the runner's requests keep the digits. While co-op is on, the Online Co-op row's label
shows the status: "Co-op: room 0BRRAEW, waiting for players" / "..., 2 players" / "joining ..." / why it failed. In a
session the label is set at the same update on every peer from what they all know (the code, how many play), so the
menus stay equal. Launch options do the same: `--host`, `--join 0BRRAEW` or `--join 12345678` (HULK_COOP_HOST=1, HULK_COOP_JOIN=CODE). The lobby server's URL and
the app key are compiled into the app (18.1); `HULK_NET_WORKER` / `HULK_NET_KEY`, or `coop.txt` in the app folder (the
URL on its first line, `key=HEX` on another), override them.

**Joining while this peer has a room (wjoin5, 2026-12-07).** A code typed while this peer hosts a room nobody is in
(none connected, being sent the game or playing; a guest still connecting counts as nobody), is still making one, or
is already joining another, replaces it: the runner ends that room (the lobby's DELETE) or join and joins the typed room
(w2c_hulk_net_menu), and the row's Host a Game becomes Join a Game (so Off and Host stay real changes). The join waits
in the runner (`pend_what`, started from the status call each frame) while the last attempt's thread is still ending,
which `begin()` used to refuse. The screen says so before anything is typed: "Enter the host's room code (your room
ABC-DEFG closes)". Refusals are said when the screen opens, not after the code: in a session "You are in a co-op game:
turn Online Co-op off first" (from G alone, so every peer's menu says the same), and outside one with a partner in the
room (status bit 0x200) "A player is in your room: ...". The row's Join a Game opens the keyboard in the same cases
(wjoin4 kept it closed while hosting). A host whose last guest has left keeps the room open on purpose: a dropped or
desynced guest rejoins with the same code, the menus show it (the row, Story Mode's "Room ABC-DEFG"), and joining
elsewhere now just closes it. The row itself follows what co-op does (fe_options.c `coop_row_choices`, netplay.c `hulk_wasm_net_row_mode`; the user
12-07: "you can host a game and join a game at the same time" read oddly): while this peer hosts or makes a room its
choices read Stop Hosting / Hosting / Join Another and its value is Hosting (set without applying it, also for a
launch option's room; port_settings.c `apply_coop` notes the value before applying, so a row set inside its own apply
stays consistent); otherwise, and always in a session (the row's text is game state there; the label and texts only
move at updates), Off / Host a Game / Join a Game, and a Join a Game chosen in a session goes back to Host a Game on
every peer. Test: `coop:12000:2 --test-env HULK_COOP_TEST_KEYBOARD=1 HULK_COOP_TEST_REHOST=1
HULK_SETTINGS=remastered=1` (guest 1 hosts its own room by the launch option, then types the host's code).

**Hosting turns the extra Hulks on itself (wnet2, the user 11-24).** Hulk k exists while slot k is in the session's
set: coop.c reads netplay.c's `hulk_net_mask()` (game state, equal on every peer at every update), so a guest's Hulk is
made (after the usual 30 settled updates in play) once he is in the lockstep, and removed by the game's own
`KillActorByName` (0x0002b830, what a script's `am_KillActorByName` calls) at the first update without him; a host
alone has none, and when the last guest leaves the extras go. A joining guest's pad port is marked present
(`SIM->pads_in`) at the same frame end on every peer. `dev_coop_local` stays the developer knob (it adds Hulks whatever
the session).

**Knobs (tests).** `HULK_NET_KEY=HEX`, `HULK_NET_SKEW=S` (seconds added to the signed time),
`HULK_NET_TEST=replay|baddisc|badpeer` (the challenge request sent twice; a wrong disc answer; a hello under a wrong peer
key), `HULK_COOP_CODE_FILE=F` (the host writes its code there), `HULK_COOP_JOIN=@F` (a guest reads it,
waiting), `HULK_COOP_SHIM=seed=S,delay=MS,jitter=MS,loss=PCT` (a seeded impairment on every datagram this peer sends),
`HULK_COOP_RELAY=PORT` + `HULK_COOP_RELAY_ONLY=1` (a local TURN relay in this process; only relayed candidates),
`HULK_COOP_LOG=1|2|3`, `HULK_COOP_TMP=DIR`, `HULK_COOP_HASH_EVERY=N`, `HULK_COOP_DELAY=N`, `HULK_COOP_POLL_MS=N`
(the host's idle lobby poll, 6,000; the coop test uses 700).
`HULK_COOP_FORCE_DESYNC=F` (the host's first state-hash check at or after frame F fails: the guest is dropped as by a real
DESYNC; wexit1), and the coop harness's `HULK_COOP_TEST_DROPEXIT=1` (that drop at frame 2,400, then guest 1 scripts START,
up, A, up, A: pause > Exit to Main Menu and its confirm, and runs on to HULK_FRAMES; the verdict needs the join, equal hashes
before the drop, the DESYNC and "playing on alone" lines, the front end's string tables loaded again after the exit and rc 0),
`HULK_COOP_GUEST1_FRAMES=N` (guest 1's own HULK_FRAMES), `HULK_COOP_GUEST1_INPUT=ITEMS` (more of guest 1's pad script; a
leading `=` replaces its walking script) and `HULK_SETTINGS_HOST` / `_GUEST1` / `_GUEST2` (that peer's HULK_SETTINGS: a joiner
boots with them and drops them for the host's).

**Tests.**

- `tests/net/coop_loop.sh OUT [PEERS] [FRAMES] [SHIM] [RELAY]`: the runner's session without the game (a toy game
  calling the same imports: updates on most frames, a 4 MB state, hashes), a local lobby, a host and one or two guests
  joining mid-run; every peer's final state must agree. Passed on the laptop: 3 peers direct; 3 peers with 60 ms +
  0-30 ms jitter and 3% loss each way (round trip ~160 ms, D = 7, the 1.7 MB join at ~1 MB/s); 3 peers through the
  local TURN relay with 20 ms + 10 ms jitter and 1% loss. Since wnet2 the lobby runs with the handshake (a test app
  key and spot table over a made-up disc folder), and `NEG=1` adds peers that must be refused with their status
  (wrong app key, clock 10 min off, replayed request, wrong disc answer; with PEERS=2 also a wrong peer key).
- `tests/net/disc_spot_test.sh OUT SRC...`: the spot table read through run/disc.c from each disc source must hash as
  recorded (wnet2).
- `wasm_build_job.py ... --test coop:FRAMES[:PEERS[:SECOND_JOIN_S]]`: the app (null renderer) as a host (into the game
  with HULK_INPUT; no developer setting since wnet2) and one or two guests with scripted pads of their own joining it
  on loopback, through the local lobby with the handshake on (the candidate's compiled-in app key, or a fresh one; a
  spot table sampled from the host's disc); every guest's game hashes from its join on must equal the host's at the
  same frames, no DESYNC, each guest's Hulk spawned. With 3 peers the second guest starts once the first is in the game
  (SECOND_JOIN_S seconds later when given; wcoop3: a fixed 20 s from the first's launch came after a short run's end)
  and leaves 3,000 frames before the end (his Hulk must be removed) and refused peers run beside them (wrong app key, clock off, replayed request, wrong disc
  answer, wrong peer key), each showing its status in the Online Co-op row. Results below.

### 18.1 The handshake (wnet2, 2026-11-24)

The user's ask: keep strangers off the Worker and its TURN key. Layers, each refused with a status the Online Co-op row
shows ("Co-op: the lobby refused this app (app key)", "... this device's clock is wrong: set the time", "... the lobby
refused a repeated request", "... the lobby could not confirm the game disc", "... too many tries from this network",
"... the host refused: not a player of this room"):

- **App key.** A random 32-byte key (tools/netplay_keys.py) compiled into the app and set on the Worker as the secret
  `APP_KEY`. Every request but `GET /` carries `X-Hulk-Time` (unix seconds), `X-Hulk-Nonce` (32 hex) and `X-Hulk-Sig` =
  HMAC-SHA256(key, `hulk-v1\n` METHOD `\n` PATH `\n` TIME `\n` NONCE `\n` hex SHA-256(body)). The Worker refuses a bad
  MAC, a time more than 300 s from its own, and a nonce it has seen (kept 12 minutes: a room's in its Durable Object,
  the others in the global one). Without `APP_KEY` the Worker answers 503 to everything (`ALLOW_UNSIGNED=1` only for
  a local development server).
- **Disc ownership** (the user's decision, section 15). The secret `DISC_SPOTS` holds 15 spots, each (file, offset,
  length 4-64 KiB, SHA-256 of those bytes), sampled by tools/netplay_keys.py from the player's own disc: hashes only,
  never disc bytes, and never committed. `POST /challenge` names one spot with a one-time token (its own MAC under a
  key derived from the table, valid 2 minutes); room create and join carry `{proof:{challenge, answer}}`, answer =
  HMAC-SHA256(key = the spot's hash, `hulk-disc-v1|` + challenge): the hash never travels, and a token answers once.
  Spots are files read through `hdisc_*` (run/disc.c), never image offsets, and only from `default.xbe` and the .rcf
  archives holding no Bink movie (an AV1 pack zeroes movies past 64 KiB; packs add only `.hulk/` files): the
  extracted folder, a trimmed .iso and the user's AV1 + texture-pack .hulkdisc gave the same 15/15 (and 400/400)
  hashes and answers (tests/net/disc_spot_test.sh, netplay_keys.py check).
- **Per-IP limits** (CF-Connecting-IP; vars): 40 challenges and 30 joins per 10 minutes (a code guesser gets 30 tries
  in 10^8), 12 rooms and 30 ICE requests an hour.
- **ICE credentials for members only:** `POST /rooms/<code>/ice` with the room's token, 8 a room, on top of the daily cap.
- **Peers authenticate each other.** Create returns the host a 32-byte room key; join returns a guest its peer key
  HMAC-SHA256(room key, `peer|SLOT|GEN`), which the host derives too. The game's hello carries a nonce and a MAC under
  it (protocol 2), so the host talks only to the guest the Worker gave that slot and generation; the welcome that
  accepts carries a MAC over the guest's nonce, so a guest plays only with the room's host. ICE itself already keys
  connectivity checks by the ice-pwd only room members see, and the TURN relay forwards only to peers it has
  permissions for.

**What it does not stop.** The app key and the address are in every copy of the app (masked, not encrypted): anyone
who has the app can pull them out and script the Worker; the disc check then still needs the disc's bytes (or the 15
hashes, which one owner could publish), and the per-IP and daily caps bound what a scripted client takes. It is a
fence against strangers and casual reuse of the TURN key, not DRM. Rotating the key (`netplay_keys.py init
--new-key`, rebuild, `wrangler secret put APP_KEY`) shuts out every older build.

**Where the values live.** One untracked, gitignored file at the checkout's root, `netplay.local.json` (mode 0600):
`worker_url` (the lead's), `app_key` and `disc_spots` (netplay_keys.py, merged in). `HULK_NETPLAY_CONFIG` names
another (tests). tools/wasm_app.py writes worker_url and app_key into `app-gen/hulk_netplay_config.h` (masked; runner
only, never module memory) for the macOS app, and wasm_android.py and wasm_linux.py through the same call;
wasm_build_job.py ships a copy of just those two as the job file `wbrun/netplay.json` (`--netplay FILE|none`), never
the spot table.

**Deploying the Worker (the user; after the employer check).** From the checkout's root:

1. `cd net/worker && npm install && npx wrangler login && cd ../..` (once).
2. `build/venv/bin/python tools/netplay_keys.py init` (adds app_key and disc_spots to netplay.local.json; `--disc`
   names another disc source than isos/extracted), then `netplay_keys.py check isos/extracted build/hulk-hd.hulkdisc`.
3. `build/venv/bin/python tools/netplay_keys.py secret APP_KEY | (cd net/worker && npx wrangler secret put APP_KEY)`
   and the same for `DISC_SPOTS` (the values go through the pipe, never onto the screen); TURN as before:
   `(cd net/worker && npx wrangler secret put TURN_KEY_ID)`, `... TURN_KEY_API_TOKEN` (pasted when asked).
4. `(cd net/worker && npx wrangler deploy)`; `curl https://hulk-netplay.<subdomain>.workers.dev/` says
   `"auth":true,"disc":true`.
5. Rebuild the apps (the key and address are compiled in); players need no coop.txt.

### 18.2 What a join sends (wjoin3, 2026-11-28)

User (11-28): "Let's measure it and then make some simple tweaks." `HULK_SNAPSTAT=DIR` (module netplay.c and runner
netplay.cpp, off unless named) writes each join's raw package, its snapshot and a map of what the snapshot's bytes are
(the dl heaps from `MemoryHeapSlot` 0x527c60: chunks in use, free chunks from the bins, the arena above each heap's
break; live and dead stack, `ff_sched_dead_ranges`; audio voices), and `HULK_SNAPSTAT_AT=F[,F...]` the peer's own
snapshot at those frames, in a co-op run or a replay. `tests/net/snapbench.c` (zstd 1.5.7 from
build/third_party, lz4 1.10.0, the system's zlib) reads them. Runs: coop:16000:2 faithful (join at frame 1,281: 35.0
MB; job 112600), coop:16000:3 remastered with doubled heaps (second join at 6,463: 53.1 MB; 112601), play3 snapshots
(112626). Times on mac2 (M3 Max, 4 slots of a shared host; job 112620), one thread unless said.

What the snapshot is (MB raw, share of zero bytes, zstd -3 of the region alone):

| region | faithful 35.0 MB | remastered 53.1 MB |
|---|---|---|
| arena: game malloc, Lua, voices' data, fibers' contexts | 15.8 (41% zero) -> 6.6 | 19.4 (45%) -> 7.6 |
| dl heaps: chunks in use | 8.1 (42%) -> 3.0 | 9.0 (41%) -> 3.5 |
| dl heaps: above each heap's break (never touched) | 6.1 (91%) -> 0.2 | 19.7 (98%) -> 0.2 |
| dl heaps: free chunks' bodies | 0.3 (42%) -> 0.1 | 0.3 (52%) -> 0.1 |
| dead stack (below suspended fibers' stack pointers, Asyncify buffers past their data) | 3.5 (99.6%) -> 0.01 | 3.5 (99.8%) -> 0.00 |
| live stacks, Asyncify data | 0.1 | 0.1 |
| image .data/.bss | 1.0 (56%) -> 0.12 | 1.0 (48%) -> 0.25 |
| sim block, hulk_game_state, save files, settings | 0.1 (nearly all zero) | 0.1 |
| all-zero 4 KB pages | 3,385 of 8,967 (13.2 MB) | 7,464 of 13,588 (29.2 MB) |

So ~90% of what goes on the wire is the game's own heap data (arena and dl heaps in use); zeros, dead stack and dead
heap compress to almost nothing already. The whole package:

| encoding | faithful: MB, encode / decode ms | remastered: MB, encode / decode ms |
|---|---|---|
| zlib -1 (before) | 11.16, 397 / 56 | 12.87, 507 / 54 |
| zlib -6 | 10.65, 804 / 42 | 12.29, 948 / 57 |
| zstd -1 | 10.91, 44 / 17 | 12.60, 59 / 23 |
| **zstd -3 (now)** | **10.12, 66 / 21** | **11.71, 91 / 28** |
| zstd -6 / -9 / -12 | 9.98 / 9.81 / 9.79; 223 / 333 / 516 ms | 11.57 / 11.36 / 11.33; 251 / 383 / 638 ms |
| zstd -19 | 9.19, 5,566 / 32 | 10.60, 5,905 / 32 |
| zstd -3 / -9 / -19 --long=27 (128 MB window) | 9.81 / 9.63 / 8.95; 148 / 429 / 6,507 ms | 11.45 / 11.20 / 10.44; 162 / 525 / 7,307 ms |
| zstd -3 / -9, 4 threads | 10.18 / 9.95; 75 / 195 ms | 11.78 / 11.38; 63 / 170 ms |
| lz4 / lz4hc -9 | 12.87 / 11.73; 26 / 882 ms, 4 ms decode | 14.89 / 13.61; 29 / 1,279 ms, 5 ms decode |
| zero 4 KB pages skipped (2-3 ms), then zstd -3 | 10.11, 82 / 18 | 11.71, 92 / 25 |
| dead stack zeroed by the host, then zstd -3 | 10.10 | 11.69 |
| and free dl chunks zeroed too (estimate only) | 9.76 | 11.39 |

**Landed: zstd -3** (`HKS1` packages; run/zstd_dec.c now carries zstd's compressor too, `hulk_zstd_pack` /
`hulk_zstd_unpack`, so the runner no longer loads the system's zlib): 9% fewer bytes in a sixth of zlib -1's encode time
and half its decode. Not taken, because the numbers do not pay for them: a long window (-3%, twice the time), higher
levels (-3 to -9% for 3-80x the time; the transfer saves ~0.1 s a MB on a good link), zero-page skipping (zstd already
codes 4 KB of zeros in a few bytes, and the pass costs more than it saves), scrubbing dead stack (99.6% zeros already)
and zeroing free dl chunks (-3.5%, and the game does read uninitialised heap words: wasm9). Encode on a handheld
(~2.5x, section 21.5): ~170-230 ms instead of ~1.0-1.3 s.

**The join's time is the transfer's ramp, not its bytes.** On loopback (jobs 112610 / 112624, HEAD control 112609):
before, 11.2 MB in 1.5 s after a 250-300 ms encode; after, 10.1 MB in 1.5 s after 55-90 ms, unpacked in 16-19 ms. With
the shim (seed=7, delay 40, jitter 20, loss 3%: 112622 / 112623) before 11.2 MB in 2.0-2.2 s, after 10.1-11.4 MB in
2.1-2.3 s. The pacer starts at 1 MB/s and rises 25% an epoch (at least 100 ms), so 10-12 MB take ~14 epochs on any path
fast enough, and 10% fewer bytes save about half an epoch. Bytes count once the rate reaches the path's own (a slow
relay): there the time falls with them. A faster start (the measured round trip and the first epochs' acknowledgements
could seed it) is the change that would shorten joins on good links: a transfer-code change, left to the netcode lanes.

**A delta against a fresh level load (estimated, not built).** If the guest loaded the host's level itself and the
host sent only the 4 KB pages that differ (XOR with the guest's page, zstd -3, plus a page bitmap), this is what it
would send, measured as the pages of a later snapshot that differ from the same peer's own snapshot just after the load
(the same heap history: a guest's own load would differ more, so these are lower bounds):

| from the load to the join | pages differing | delta, zstd -3 | the whole state, zstd -3 |
|---|---|---|---|
| co-op tutorial, faithful: 720 frames (1,281 vs 2,000) | 937 of 8,967 | 1.41 MB | 10.12 MB |
| co-op tutorial, faithful: 10,700 frames (vs 12,000) | 1,036 | 1.61 MB | 10.12 MB |
| co-op, remastered: 460 / 4,460 frames (vs 6,000 / 2,000) | 615 / 882 of 13,588 | 1.15 / 1.81 MB | 11.71 MB |
| play3 after the load at 36,069: 3,800 frames (36,200 -> 40,000) | 1,769 of 11,206 | 3.35 MB | 15.0 MB |
| play3: 2,500 frames (17,500 -> 20,000) | 2,787 of 10,961 | 6.39 MB | 14.9 MB |
| play3: 6,500 / 9,800 / 15,800 frames (17,500 -> 24,000; 36,200 -> 46,000 / 52,000) | 4,697 / 4,841 / 5,083 | 13.1 / 10.8 / 12.2 MB | 13.8 / 15.1 / 15.2 MB |

The co-op test stands still (its Hulks walk in the tutorial's yard), so its deltas stay small; in play3's fights and
streaming a delta saves 57-78% one to two minutes after a load but only 5-20% of the whole state after three to nine
minutes, before any difference in heap layout between the host's long session and the guest's fresh load. A
join an hour into a session would gain little; it pays only for a join right after a load (a level start, a respawn):
the user's decision (it needs the guest to load the level first, both peers to agree on that baseline state, and the
loads to be deterministic across machines).

### 18.3 Co-op reports (wlog1, 2026-12-03)

A field DESYNC or stall is only diagnosable from both peers' logs, which players do not have to hand. A player can send
the log to the maintainer, who reads it by id.

- **Worker** (`net/worker/src/index.js`). `POST /reports` (signed like every route; a JSON object of at most 256 KB, counted
  in bytes; other routes keep 16 KB) answers `201 {id, expiresAt}`: a 12-character id from `a-z2-7` (60 random bits). Each
  report is its own Durable Object (class `Reports`, SQLite-backed, named by the id; players cannot list them; the
  maintainer's index, below, is the only list) and deletes itself by alarm after `REPORT_TTL_S` (14 days). Caps: `IP_REPORTS_PER_HOUR`
  (6) per address and `REPORT_DAILY_CAP` (300 a UTC day, all players; 429 `daily`), so the store holds at most
  300 x 14 x 256 KB in the worst case (a real report is 5-60 KB). `GET /reports/<id>` is signed too and limited per address
  (`IP_REPORT_READS_PER_HOUR`, 60); the app key is in every app, so the id is the read secret, and with the optional secret
  `REPORT_READ_KEY` set the read also needs header `X-Hulk-Admin: <key>` (a wrong id, key or expired report all answer 404).
  No R2: a Durable Object per report needs no new paid binding.
- **Game.** Gameplay Options has two rows, each player's own (never taken from the host: `hulk_settings_line` leaves them
  out), remastered only: **Send Co-op Report** (a one-shot: Send, then back to Ready) and **Share Co-op Reports with Developer**
  (saved; see "Default and privacy" below). With Share On, a DESYNC (the host's hash check, or the host's notice to a guest) or a stall / freeze watchdog
  sends one report a session by itself, with no question. In a session every peer's menu follows the host's pad: a guest
  sends on the host's Send only when its own Share is On. The module reaches the runner through the existing `net_menu`
  import (10 send, 11 / 12 Share off / on); no new import. The id shows as `Co-op: report sent: ID` on the Online Co-op row
  for a minute **outside a session** (the row's text is game state in one, and a per-peer id would desync it); the log has
  `hulk: co-op: report sent: ID` (a failure says why) wherever the player is.
- **Default and privacy** (wshare1). The row defaults **On in a build made with a lobby address compiled in**
  (`netplay.local.json`: the maintainer's own and family builds; `tools/wasm_app.py` writes `HULK_NET_BAKED_LOBBY 1` into
  the masked `hulk_netplay_config.h`) and **Off in a plain clone** (no baked address; `coop.txt` / `HULK_NET_WORKER` do not
  count). The module learns it with no new import: the runner's `net_status` return carries bit 8 (0x100) when a lobby is
  baked (`gfx/netplay.c` `hulk_wasm_net_baked`, masked off where the status is read), and `hulk_settings_load` starts the
  row On from it. A stored choice always wins: a file's `report_share=0` or `1` is read as written; a file that lacks the
  key takes the default; `save` leaves the key out while the row equals the default, so only a real choice is stored
  (files written by the first wlog1 builds hold `report_share=0` for everyone and so stay Off). Never in a replay, a
  `HULK_INPUT` / `HULK_ROLLTEST` run (their settings are pinned faithful, Off) or a faithful session (the row is
  remastered only); `HULK_SETTINGS=report_share=N` pins it. The disclosure is the row's own name, "Share Co-op Reports
  with Developer" (the settings screen has no description field). What is sent is what **Contents** lists, scrubbed as
  there (home folder and user name, room code, keys, token, addresses, long hex runs); never save data, the settings
  file or room secrets; held 14 days, readable only with the report's id (and the read key when set).
- **On leaving (wlog2, temporary; the user, 2026-12-07).** While co-op's field bugs are chased, a session's end also sends
  the session's report (kind `leave`): a guest leaving (the host's side), the host gone (a guest's side), every guest
  gone, or this player turning Online Co-op off in a session. Same rules as a DESYNC's: once a session, only with Share
  Co-op Reports On, sent after 300 ms (the player may be quitting the app). `kReportOnLeave` in netplay.cpp turns it off
  (`HULK_COOP_REPORT_LEAVE=0` at run time). Deployed 2026-12-07 with the `REPORTS` migration, the read key, and Workers
  Logs (`observability` in wrangler.jsonc).
- **Contents** (runner, `netplay.cpp` "co-op reports"): build id, protocol, platform and arch, role, slot, players, the
  frame numbers (now, settled, last final, played, predicted, stalls, rollbacks), the status (state, why, drop reason),
  the session's settings line (the host's: what every peer runs; a player's own rows are not in it), the last ~2 minutes
  of state hash lines (frame, digest) and of the runner's event lines, and the module's `hulk: co-op:` lines from its
  stderr (the per-tag digests of wdesync5, joins, rollbacks; native.c's `hulk_stderr_tap`). `pairs` holds
  HMAC(peer key, "report")[:12], the same on both peers' reports of a session and not reversible to the room. Scrubbed from
  every string: the home folder and user name (also `/Users/x`, `/home/x`, Android data paths), the room's code in digits
  and typed form, the room's and peer keys, the token and the app key, IPv4 addresses and any hex run of 32+ digits. Never
  included: save data, the settings file, the room secrets. The log shrinks from its oldest end to fit 230 KB.
- **Listing** (the maintainer; wlog3, 2026-12-08). One more `Reports` object, named `~index` (never a report id), keeps an
  entry per stored report: its id, time, expiry, size and short fields of the report's own header (kind, why, build,
  platform, arch, role, players, the first `pairs` tag; strings capped, never the log, hashes or an address), at most
  2,000, dropped as their reports expire. `GET /reports` returns them newest first, and only with the Worker's
  `REPORT_READ_KEY` in `X-Hulk-Admin` (signed like any request, per-IP read limit); without the secret set, or with a
  wrong key, it is 404. A failure to index never loses the report. `tools/coop_report.py list` prints the table;
  `fetch-all [--dir build/coop-reports]` saves every listed report not already there. Reports sent before the
  2026-12-08 deploy are not in the index.
- **Reading one** (the maintainer): `build/venv/bin/python tools/coop_report.py fetch ID [--out FILE] [--summary]` (signed with
  the app key from netplay.local.json, and its `report_read_key` when there is one). Diff the two peers' `hashes` and
  `tags` lines (matching `pairs`) as for any DESYNC.
- **Tests.** `node net/worker/test/worker_test.mjs` (accept, bad key, unsigned, replay, no listing, unknown id, 200 KB ok / 300 KB and
  multibyte over-cap 413, per-IP, daily and read caps, the read key, 14-day expiry by alarm, a Worker without the
  binding); `REPORT=1 tests/net/coop_loop.sh OUT 2 2400` forces a DESYNC (`HULK_COOP_FORCE_DESYNC`) with
  `HULK_COOP_SHARE_REPORTS=1`: each peer must send, the report must come back through coop_report.py with hashes, log and
  no home folder, room code or app key.
- **Deploying** (the user, once; the new Durable Object class needs its migration, which `wrangler deploy` applies from
  wrangler.jsonc's `v2`): from the checkout's root,
  1. `build/venv/bin/python tools/netplay_keys.py init --report-key` (adds `report_read_key` to netplay.local.json),
  2. `build/venv/bin/python tools/netplay_keys.py secret REPORT_READ_KEY | (cd net/worker && npx wrangler secret put REPORT_READ_KEY)`
     (optional, advised),
  3. `(cd net/worker && npx wrangler deploy)` (the `REPORTS` binding and migration `v2` come from wrangler.jsonc; the
     other secrets stay),
  4. rebuild the apps (the runner sends reports; the app key is unchanged, so older builds keep working without reports).
  Until then a report is answered 503 (`noreports`) and the row says "the lobby does not take reports yet".

### 18.4 Play data (wplay1, 2026-12-08)

The user (12-08): record per-frame play data as the game is played and send it, compressed, to the lobby Worker, so the
co-op input predictor (§30.7/30.8) and later a Hulk that plays (a stand-in for a dropped player, an AI partner) get far
more, and more varied, training data than two recorded sessions.

- **Recording** (module, `gfx/playdata.c`). At each frame end (gfx.c and frame.c, beside bot.c's `HULK_STATELOG`, once a
  frame) one record of this player's own play goes to the runner through a new import, `play_data(what, ptr, len)`. Read
  only: it reads game memory (no game call, no write) and the pad the game read from this player's port (host/input.c
  `ff_pad_seen`); its own state (the enemy slots it follows) is host statics, never `hulk_game_state` or the arena, so a
  replay with recording forced on gives identical checkpoint records (gates below). Only the local player (slot 0 alone
  or hosting, slot k a guest) and his own controller's pad, never a remote's (which may be a guess). Never in a frame played
  again after a rollback; in a session a frame is recorded as first played (what the player saw), so other Hulks can stand
  where predicted pads put them. Never in a replay, a `HULK_INPUT` / `HULK_ROLLTEST` run, or while the bot drives the pad;
  and the runner refuses any run with `HULK_INPUT`, `HULK_KEY_SCRIPT`, `HULK_INPUT_SOURCE`, `HULK_CKPT`, `HULK_ROLLTEST`,
  `HULK_NO_UI`, `HULK_BOT`, `HULK_REPLAY` or `HULK_COOP_HOST_INPUT` set (a queue build can carry the maintainer's lobby and
  default). `HULK_PLAYDATA=1` (tests) records in any run, replays included, into `HULK_PLAYDATA_DIR` (else a temp folder),
  and sends nothing unless `HULK_PLAYDATA_UPLOAD=1`.
- **The record** (version 1, 59 int32 fields; `tools/play_data.py FIELDS`): frame; flags (in play, Hulk found, in a
  session, forced, prop near, the local slot, which enemy and partner slots hold something, the game-flow state); the
  pad (buttons, the 8 analog buttons packed in two words, both sticks); the Hulk's place (x 64), velocity (x 256), camera
  yaw (x 10000) and the forward row's y (pitch's sine, x 10000; no `asinf`, which the binding map takes for 0x189c0);
  health and maximum (x 16); two undecoded words kept raw (+0x1b14, FUN_00036090's value; +0x1b28, whud1's "rage mode");
  the mission (chapter << 8 | mission) and the scenario state (break_mission.c's readers); hostiles within 10 / 30
  units; the nearest smart prop (as bot.c's statelog: any distance, 6 units of height) (relative place x 16, its vftable as a kind); four enemy slots (hostiles
  within 40 units; a slot keeps its hostile while it stays near, a free slot takes the nearest unheld one): relative
  place x 16, health x 4, the character's vftable (his class) and team; the other two Hulks' relative places in a
  session. Not recorded: an objective marker (no decoded field: the HUD map's shots are map points with undecoded ids),
  walls, grab/carry state (no decoded field), the character's grounded byte (+0x1a39 reads 1 throughout a replay).
- **Chunks** (runner, `run/app/playdata.cpp`). Records collect in memory (the game thread only appends under a lock);
  a chunk ends at a save (the game opens a save game for writing: xapi.c's XCreateSaveGame calls the module; a chunk
  under 300 records stays open), at 9,000 records (5 minutes of 30 Hz play; `HULK_PLAYDATA_CHUNK`), and when the app
  quits (written, sent at the next launch; a crash or a killed process loses the open chunk, at most 5 minutes). A thread of its own packs it (each field a column of deltas from the previous
  value, or from the line through the previous two for the frame and the place, zigzag LEB128 varints, zstd level 12:
  `run/zstd_dec.c`'s compressor) into `<app dir>/playdata/queue/` (at most 64 files and 24 MB, oldest dropped) and
  uploads the queue oldest first. The chunk file's 96-byte header (format 1): "HPD1", the install id (8 random bytes,
  `<app dir>/playdata/install.id`), a session id (8 random bytes a launch), the chunk number, records, the first frame,
  sizes, field count, platform, arch, why it ended, the record version, which fields use the line, the build id.
  Upload: `POST /playdata` `{v:1, data: base64}` signed with the app key like every lobby request (base64 in JSON: the
  Worker signs and reads bodies as text, and Android's HTTP goes through Java strings). 201 deletes the file; 400 / 413
  drop it; 429 waits 15 minutes (2 hours at the daily cap); 401 or 503 an hour; no answer backs off 1..30 minutes.
- **Size** (measured): about 6.5 bytes a record in play3, 0.7 MB an hour of play ("Gates").
- **Setting.** Gameplay Options, remastered only: **Share Play Data** (`play_share`), each player's own (never in
  `hulk_settings_line`), saved like `report_share`: stored only when it differs from the build's default. Default **Off**
  in a plain clone; **On** in a build whose `netplay.local.json` has `"play_data_default": true` (`tools/netplay_keys.py
  play-data-default on`; `tools/wasm_app.py` writes `HULK_PLAYDATA_DEFAULT 1` into the masked `hulk_netplay_config.h`;
  `wasm_build_job --netplay` ships the key with the URL and app key). The module asks the runner through the import
  (`what 0`: bit 0 the build's default, bit 1 a lobby to send to). With no lobby configured nothing is recorded. **Off**
  drops the unsent chunks and the install id (On later makes a new one): turning the row Off and On is the player's
  reset. In a session every peer's menu follows the host's pad, so the host's keys move each guest's row
  too; a guest's recording ignores that (gfx/playdata.c: a guest keeps the choice he joined with, his saved row is not
  touched), so nobody else can turn a player's sharing On or Off (or clear his queue). After leaving, the guest's menu
  may show the host's value until the next launch; his own choice is what records.
- **Privacy, field by field.** Pad and game-state numbers only: no names, room codes, keys, device or account ids, IP
  addresses, paths or save data. The install id is random, the session id random per launch, both resettable by the
  row. The build id (the short commit) is the app's own. Frames are game frame counts, not clock times; the chunk files'
  local names carry the device's clock (never sent). The Worker keeps no address and stores a chunk under its UTC day
  (`pd/<day>/<install>/<session>-<chunk>-<random>.hpd`); R2 itself records each object's upload time, which the list
  route does not return. A vftable or team number is the game's own constant.
- **Worker** (`net/worker/src/index.js`; R2 binding `PLAYDATA`, bucket `hulk-playdata`). `POST /playdata` (signed; body
  at most 1 MB; the chunk's header is checked: magic, format 1, sizes, a zstd frame) stores the bytes as sent, with a few
  header fields as custom metadata (ids, chunk number, records, fields, record version, flags, platform, arch, why,
  build). Caps: `IP_PLAYDATA_PER_HOUR` (30) per address, `PLAYDATA_DAILY_CAP` (2,000 a UTC day, all players: at most
  ~1.5 GB a day in the worst case, a real chunk is far smaller). Players can upload but never list or read: `GET
  /playdata[?cursor=C]` (500 a page, with metadata), `GET /playdata/<key>` (the bytes) and `DELETE /playdata/<key>` take
  `REPORT_READ_KEY` in `X-Hulk-Admin` (404 without it, or when the secret is not set; per-IP limit
  `IP_PLAYDATA_READS_PER_HOUR` 2,000). Without the binding, 503 `noplaydata` (the app keeps its queue and tries hourly).
  Retention: no expiry in the Worker; the maintainer deletes what he has fetched (`fetch-all --delete`) and an optional
  R2 lifecycle rule expires anything older than 180 days. R2 rather than a Durable Object per chunk: binary objects,
  list and delete by prefix, and the free tier (10 GB-month, 1M writes a month) is far above this use.
- **Tool** (`tools/play_data.py`, the maintainer): `list`, `fetch-all [--dir build/play-data] [--delete]`, `decode
  CHUNK... [--csv]`, `ingest [--dir]`: each session's chunks joined in order, written as `HULK_STATELOG`-style lines
  (DIR/st/NAME.st) and put through `coop_predict.py ingest` (build/coop_predict/NAME.npy, .state.npz) plus NAME.world.npz
  (every field); the names go to DIR/names.txt for `coop_predict.py cv --data ...`. build/play-data/ is local only.
- **Tests.** `node net/worker/test/worker_test.mjs` (accept, unsigned, other key, not a chunk, unknown format, bad base64,
  short, over 1 MB, players cannot list / read / delete, a server without the read key, the maintainer lists (pages),
  fetches and deletes, per-IP and daily caps, no binding, no address kept); `tests/net/playdata_loop.sh OUT` (the runner's
  playdata.cpp with made-up records against `local_server.mjs`: record, a save's chunk, the quit's chunk, a later launch
  sends the queue, a player's list is 404, `play_data.py list / fetch-all / decode / ingest`, decoded records identical to
  the ones fed, Off empties the queue and forgets the id); `tests/test_play_data.py` (pack / decode round trip, the
  statelog lines coop_predict reads).
- **Gates** (wplay1): play3:30000 with `HULK_PLAYDATA=1` against a control of the base without play data (build 116440 vs 116439, wasm test 116441, studio; also 116436 on the first build): checkpoint records identical to the control's (no divergence; both runs show only play3's known camera@5875 / particle@14584 transients against the reference), so recording is read-only. Its chunks: 30,728 records (frames 1..30,728) in five chunks (three ended by the game's saves, one full, the last at exit), 206 KB in all, 6.7 bytes a record: **about 0.7 MB an hour** of 30 Hz play (a scripted co-op host standing still: 0.1-0.4 bytes a record). A run the harness kills loses its open chunk (116436 lost its last 7,800 records), as a crash would. The records decode and ingest (stick, place, yaw, pitch, health, mission, enemies and props all vary; +0x1b28 stayed 0). Against bot.c's `HULK_STATELOG` lines of the same frames (coop:8000:2, 116440; host 6,992 and guest 6,171 frames): frame, slot, game state, in play, place, velocity, yaw, n10/n30, health and the pad identical; the ingest's lsx..rsy are 0 (statelog's undecoded input block, not recorded); the nearest hostile differs on 1.9% (the record keeps hostiles within 40 units) and the nearest prop on 6% of the guest's frames. coop:8000:2 (116440: 103 state-hash checks agreed) and coop:12000:2 (116437, the first build: 169 agreed, 48 rollbacks, their frames not recorded again) with `HULK_PLAYDATA=1` on every peer: ok, no DESYNC; host and guest each wrote their own chunks. `tests/net/playdata_loop.sh` PASS (12,000 made-up records: identical after upload, list, fetch and decode; 2.2 bytes a record), worker_test.mjs 208 passed, tests/test_play_data.py ok. Not run: the row's own (unforced) path in a real session, which scripted runs refuse by design (read, and the baked default checked through wasm_app.write_netplay_config); the new row sits before the developer rows on Gameplay Options (they move down one; no test walks that screen).
- **Deploying** (the user, once; the lead asks): from the checkout's root,
  1. `(cd net/worker && npx wrangler r2 bucket create hulk-playdata)` (R2 must be enabled on the account: the dashboard's
     R2 page, free tier; the bucket has to exist before the deploy that binds it),
  2. optional: `(cd net/worker && npx wrangler r2 bucket lifecycle add hulk-playdata expire-180d pd/ --expire-days 180)`
     (the syntax is from memory, unchecked here: check `npx wrangler r2 bucket lifecycle add --help` first; the dashboard's
     bucket settings can add the same rule),
  3. `(cd net/worker && npx wrangler deploy)` (the `PLAYDATA` binding and the new vars come from wrangler.jsonc; the
     secrets stay; `REPORT_READ_KEY` is already set from wlog1, and play_data.py reads `report_read_key` from
     netplay.local.json),
  4. `build/venv/bin/python tools/netplay_keys.py play-data-default on` (the maintainer's own builds record by default),
  5. rebuild the apps. Until the deploy, uploads answer 503 and chunks wait in the queue (64 files at most).

## 19. Memory and streaming for co-op (wstream1, 2026-11-25)

**The game heaps.** The "game heap" behind 0x00266e00 is a set of core::MemoryDlAllocator heaps carved at start-up
(0x0008d480 -> 0x0008d3a0, ids 3..18) out of the default heap (malloc; on this port the arena). Their sizes are
constants in the XBE's table 0x00400520 (`{name, size, 0}` by id), not a share of the console's memory:
GlobalMemoryStatus (0x00209f01; 64 MB here, as on a retail console) is only stored. Heaps 19..40 are carved later:
two district ("texture data") heaps of 200 KiB from the Stream Heap (11; 0x00205910) and twenty room-data heaps of
0x25800 bytes from the Room Heap (7; 0x00204e40), which fill it (3,000 of 3,050 KiB). A heap that cannot serve a request calls 0x0008d320, which spins forever.

With the remastered edition on (or the developer's `dev_coop_local` > 1) the app doubles every table size but the
Debug Heap's before any game code runs (`ff_boot_image_loaded`, called by boot.c after the image is loaded;
gfx/stream.c): 14,772 KiB -> 29,534 KiB of arena. Replays, `HULK_INPUT`/`HULK_ROLLTEST` runs and every faithful run
keep the original sizes (their settings start faithful). An online guest restores the host's memory, heaps included,
so every peer runs the host's sizes. `HULK_HEAP_SCALE=P` (100..400) overrides the scale where it applies;
`HULK_HEAP_LOG=N` / `HULK_HEAP_LOG_FROM=F` print every heap's live bytes, most live and highest break since F.

Measured (KiB, most live / highest break, play3's night city from frame 38,000 to ~52,000; the original's sizes in
the last column):

| heap | one Hulk | 3 Hulks, 400 units apart | size |
|---|---|---|---|
| 3 Script | 422 / 427 | 427 / 431 | 600 |
| 5 Effect | 268 / 275 | 259 / 269 | 400 |
| 6 Sound | 962 / 969 | 957 / 967 | 1,212 |
| 10 Prop | 416 / 428 | 409 / 410 | 850 |
| 11 Stream | 3,098 / 3,101 | 2,903 / 2,905 | 3,640 |
| 12 Game Object | 85 / 85 | 177 / 199 | 300 |
| 13 Fight | 136 / 171 | 172 / 181 | 300 |
| 14 Game FE | 452 / 465 | 452 / 463 | 500 |
| 15 Rendering | 198 / 202 | 228 / 240 | 400 |
| 17 Persistent | 3,230 / 3,236 | 3,230 / 3,238 | 3,260 |

Three Hulks cost ~115 KiB of Game Object heap, ~35 of Fight and ~40 of Rendering; nothing came near a size, and the
same runs at the original sizes (`HULK_HEAP_SCALE=100`) finished too. The heaps with the least margin are not co-op's:
Persistent (22 KiB left over the whole of play3) and Game FE (35 KiB; the menu screens of wquit1). Doubling gives
co-op's heaps 2-3x headroom for fights the replay never had, and the remaster's menus room to grow.

**Streaming.** CWorldStreamManager (pump 0x002089f0) keeps a state per room id (+0x5a4: 0 out, 1 resident and
wanted, 2 wanted, 3 resident and unwanted) and follows the main actor's room (+0x59c): a change applies the transition
table's entry (from, to) (+0x58c, 0x56-byte entries: two lists of up to 20 room ids; entry (0, R) lists R's whole set)
through 0x00207a00 and sets the request (+0x590); while a request is set the pump loads the nearest wanted room (one at
a time, asynchronously, +0xaec), then unloads the farthest unwanted ones. Rooms live in 20 fixed slots (+0x48) and two
district slots (+0x570); a load with no free slot writes through a null slot. Downtown night has 128 rooms and sets of
5..19 rooms (mean 13): the main actor alone holds 16..19 of the 20 slots in the city.

**40 room slots when the heaps are scaled (wslots1, 2026-12-08).** The port builds (`HULK_PORT_ABI`) give the manager 20
more room slots in a game-state array, `hulk_wsm_pools[20]` (include/game/wsm_rooms.h), with their own room-data heaps,
ids 46..65 in a game-state extension of the heap registry (`hulk_heap_ext`, include/engine/heap_ext.h; every indexer of
DAT_00527c60 goes through `HULK_HEAP_SLOT`: 0x266e00, 0x266eb0, 0x266f00, 0x266f20, 0x266f40, 0x2670b0, 0x267110, init in
0x267280). The constructor 0x00208210 sets `hulk_wsm_rooms` from the Room Heap's size in the XBE heap table (heap 7,
0x2fa800 = 20 x 0x25800 + 50 KiB): 20 at the original's size, 40 when stream.c has doubled it (remastered, or more than
one local Hulk). The loops over the room pools (0x00204540 lookup, 0x00204e40 heap set-up, 0x002059d0, 0x002061e0,
0x00207580 find-free, 0x002071e0, 0x002088a0) take `hulk_wsm_nrooms()` and `hulk_wsm_room(i)`; the district slots stay
where they are (+0x4f8, keys +0x570). The temp-memory release 0x002071e0 keeps the original's rule over the first 20
rooms (it unloads exactly what the original does while the game holds 20 or fewer), so a single-player remastered game
plays as before: the extra slots only take co-op Hulks' rooms. No new memory: the 20 extra 150 KiB room heaps come from
the already doubled Room Heap (6,046 of 6,100 KiB held with 40 heaps); a room's data in downtown peaks at 95-97 KiB of its
150 KiB (mean 65-73). The extension's own globals are ~1.5 KB. stream.c's cap follows `hulk_wsm_rooms` (`room_slots()`,
`room_slot(m, i)`); wstream3's rules stand (no load without a free slot, no district freed under a load in flight, the
safety net). Faithful builds (heaps unscaled) keep 20 and the original's code paths.

gfx/stream.c makes each living extra Hulk's room and then his set (nearest first) wanted as well, while the rooms
that are or will be resident stay within 20 and two districts; rooms only an extra wants are recorded in game state
and go back to unwanted when no Hulk wants them. It runs before each pump and after each of the main actor's
transitions (entry hooks on 0x002089f0 and 0x00207a00; the latter is called from another TU than the pump's own). When
the main actor's new set needs a slot the game's unwanted rooms go first, then ours (the game's 0x00207080 unloads a
resident one at once). An extra whose room stays out for 45 updates is put back beside the main actor ("stream").
Everything is computed from game state (the session's Hulks, their positions, the manager's tables), so peers stay in
lockstep.

**The 238-unit cull.** Each update 0x0002a960 removes any actor but the main one whose room is not resident (or who is
in no room) and who is more than sqrt(56700) = 238 units from the main actor, unless the actor is never expendable
(+0x1d78, am_SetNeverExpendable 0x00026ab0's byte), frozen (+0x1cf4) or +0x119. Extra Hulks were removed the update
after they crossed it (56 removals in a test that put them 250 units out every 10 s); coop.c now makes them never
expendable at every spawn (4 removals, all scripted events of the replay, as at 200 units).

**The leash: 300 units.** From the location's own tables (room centres and sets): with a Hulk within 250 units of the
main actor his room is in the main actor's set 98.8% of the time and his room plus its neighbours fit beside it
99.9%; at 300, 84.8% and 95.3%; at 400, 21% and 69% (the slots run out). Test runs put the extras 250, 300, 400 and 600
units out every 10 s for ~14,000 frames: at 250 and 300 every target room was already resident; at 400, 16 of 70
placements landed in rooms that were not, and 6 Hulks had to be put back; at 600, 27 and 14.

**The leash with 40 slots: 400 units (wslots1).** From the same tables, an extra Hulk's room and whole set fit beside
the main actor's within 250 / 300 / 400 / 600 units 95 / 93 / 85 / 72% of the time with 40 slots (62 / 60 / 49 / 40% with
20; peak use 37 slots); three Hulks 83 / 80 / 63 / 41% (39 / 34 / 24 / 15% with 20). With three or four district slots it would be ~99% to 400: the two
district slots are now the binding limit. In the city (play3 from 13,000, the extra walked straight out 0.8 units an
update for 600 updates, `HULK_COOP_WALK`, leash off), with 40 slots he reached 400+ units in 24 of 25 walks and was never
put back (20 slots: 9 of 24, 17 stream put-backs; 116338); three Hulks 36 of 48 walks, 12 put back (20 slots: 20 of 48,
37; 116339; all 40 slots held at the peak). The evidence is mixed elsewhere: from 38,000, where the main actor's sets are
small, the walks showed no gain (median 386 against 388 units, 5 against 6 walks past 400; 116261), and teleport
spreads of 250-600 there differed little (at 400, one placement in a non-resident room in both builds). coop.c's leash
is `LEASH_WIDE` 400 when the manager has 40 slots and stays 300 otherwise (a session whose heaps are not scaled: an
online host with Remastered Edition off keeps 20 slots).

**64 room slots and 6 district slots; the leash 800 (wslots2, 2026-12-11).** With 40 room slots the two district slots
bound how far apart the Hulks could be; downtown has six districts. The district slots now follow the rooms' pattern
(include/game/wsm_rooms.h): districts 2.. are `hulk_wsm_dpools` with their keys in `hulk_wsm_dkeys` (game state; the keys
cannot grow in place, the manager's +0x578 follows them) and their 200 KiB heaps at ids 90..93 of `hulk_heap_ext` (now 48
ids: 44 rooms, 4 districts). The constructor 0x00208210 sets `hulk_wsm_districts` to 6 once the Stream Heap has grown by
half, else 2. Every district walk goes through `hulk_wsm_dpool` / `hulk_wsm_dkey` under `HULK_PORT_ABI` (a whole-XBE scan
for the pools' and keys' displacements and the helpers' callers): 0x00203db0 (a district's inventory), 0x00204540
(lookup by name), 0x00204720 / 0x00204760 (add / clear a key), 0x00205860 (free a district with no rooms), 0x00205910
(heap set-up), 0x002059d0, 0x002061e0, 0x00207150 and 0x00207580 (the district load). Only 0x00207150 has the count as
behaviour: before a district load it frees a district no room needs, or unloads the farthest unwanted room, until fewer
than two districts are held (and spins when neither is possible). It keeps that threshold unless gfx/stream.c raises it
by the districts only extra Hulks' rooms hold (`hulk_wsm_dlimit`, game state written from game state), and with a district
slot free and nothing to unload it stops instead of spinning: the main actor's districts are freed exactly as before.
stream.c's caps keep the districts of the rooms that hold or want a slot within the manager's count.

The rooms: the Room Heap is scaled to at least 320% whenever the heaps are scaled (stream.c `HEAP_PCT_ROOMS`; the other
heaps stay at 200%), which the constructor's ratio turns into 64 room slots (ids 46..89). Two Hulks never needed more
than 38 in the city; three need up to 54.

Fit from the location tables (downtown night, 128 rooms, 6 districts; an extra Hulk's room and whole set beside the
main actor's; 24 directions from every room):

| room / district slots | 2 Hulks, 400 / 600 / 800 / 1,000 units | 3 Hulks, 400 / 500 / 600 / 800 units |
|---|---|---|
| 40 / 2 (wslots1) | 85 / 72 / 59 / 51% | 63 / 50 / 41 / 25% |
| 40 / 4 | 100 / 100 / 100 / 100% | 95 / 90 / 88 / 88% |
| 64 / 4 | 100% | 100 / 99.7 / 99.6 / 98.8% |
| 64 / 6 | 100% | 100% |

Outskirts day (os_day, 181 rooms, 4 districts; play4 reaches it at ~76,200): two Hulks fit 99 / 97 / 95 / 92% with 40/2
and 100% with 4 districts; three Hulks 89 / 76 / 69 / 62% at 400 / 500 / 600 / 800 with 40/2, 72% at 800 with 40/4, 100%
with 64 rooms (peak 55 slots).

Walked straight out in the city from 13,000 (`HULK_COOP_WALK=SPEED:EVERY`, leash off; walks, then how many got past 600
units, the median reach and the stream's put-backs; the 40/2 build is HEAD's app, 116445, in the same job):

| walk | 40 rooms / 2 districts | 40 / 4 | 64 / 6 |
|---|---|---|---|
| 2 Hulks, 1.5 for 600 (to 900) | 24 of 24, median 860, 1 put back | 25 of 25, 874, none | 24 of 24, 874, none |
| 3 Hulks, 1.5 for 600 | 26 of 50, 611, 34 | 25 of 48, 630, 58 | 47 of 48, 859, none |
| 3 Hulks, 2.0 for 600 (to 1,200) | crashed at 15,835 (below) | - | 48 of 48, 1,161, none |
| 3 Hulks, 3.0 for 300 (to 900) | 42 of 98, 552, 71 | - | 100 of 100, 876, none |
| 3 Hulks, 1.0 for 500 (to 500; past 400) | 47 of 58, 480, 14 | - | 57 of 60, 497, none |
| 3 Hulks, 1.2 for 700 (to 840) | 20 of 42, 571, 36 | - | 16 of 18, 763, none (the diverged replay sat in a menu 19,500-28,700) |
| 2 Hulks from 38,000, 2.0 for 600 | 10 of 11, 1,149, none | - | 9 of 10, 1,150, none |
| 3 Hulks from 38,000, 2.0 for 600 | 15 of 18, 1,129, none | - | 15 of 18, 1,129, none |
| os_day (play4 from 77,000), 2 Hulks, 2.0 for 600 | 19 of 20, 1,078, 5 | - | 19 of 19, 1,144, none |
| os_day, 3 Hulks, 1.5 for 600 | 30 of 40, 777, 19 | - | 36 of 38, 846, none |

(Jobs 116455-116464: the 40/4 build 116446, and 64/6 at `HULK_HEAP_SCALE=320`; 116488-116491 and 116512-116516: build
116477, the final one but for the leash and the district-load wait; os_day 116575/116576 on the final build. Falls,
y < -45, are the outskirts' own: 6-9 a run in both builds.) In os_day with the real leash three Hulks walked out to
the soft zone and back with no stream put-back (116577) and spreads of 780 ran clean to 89,500 (116578).
Four districts alone help two Hulks but not three: with 40 room slots the room count binds again and the extra districts
let more of their rooms compete for it (more put-backs). From 38,000 (smaller sets) every build reaches the walk's end.
coop.c's leash is `LEASH_FAR` 800 with 64 room and 6 district slots (400 with 40, 300 with 20): a third below the
reach the walks found, with the soft zone from 640. Teleport spreads (`HULK_COOP_SPREAD`) of 500, 600, 700, 800 and 1,000
units from 13,000 to 30,000 and from 38,000 to 52,000, two and three Hulks, ran clean (no stream put-backs, no floor
warnings; a Hulk placed in a room that is not resident is held until it streams in).

**wslots1's build hangs with Hulks far apart (leash off).** In two of these walks HEAD's app spun for good in 0x00207150
(sampled: 0x00207150 -> 0x00204c10; 116488 two Hulks 2.0:600 at 29,591, 116516 three Hulks 1.7:800 at 28,600): both
district slots held by wanted rooms and none unwanted, so it can neither free a district nor unload a room. It also
once made an indirect call through a freed object (`this` 0x02415850, vftable 0x02415d98 in the arena; 116489's control,
three Hulks 2.0:600, ~15,835; found and fixed by wuaf1, below). Neither was seen with the 400 leash, nor in 50+ runs of the 64/6 build. Beyond the
threshold rule above, stream.c's load hook makes a district load wait (as wstream3's room loads) when 0x00207150 could
free no district slot (`district_room`). With 64 rooms and 2 districts (`HULK_HEAP_SCALE=140`: the Stream Heap below
150%) the two-Hulk walk reached that state at the very update HEAD hung in (29,591): the load waited one update, the
run went on to 30,000 (116573; three Hulks 116574). Unscaled sessions (20 / 2, `HULK_HEAP_SCALE=100`, the same walks)
run as HEAD's, room-bound, and finish (116568/116569). Synchronous loads (a script's, 0x00207580 with its second
argument set) pass the hook as before.

**The props' placement table fills (wuaf1, 2026-12-12).** CSPManager (the World's +0x0c) keeps every room's smart-prop
placements in one table of 0x800 items (0x28 bytes at +0x608; +0x16 the room, 0 free; +0x22 its node) and 0x800 nodes
(0x14 at +0x14608; +0x10 bit 0 instanced, +0x12 the item), with a free-item cursor at +0x1e608 and the count at +0x1e614.
The original's 20 rooms never fill it; three Hulks far apart with 40 or 64 room slots do (HEAD's walks from 13,000 fill
it from ~15,000 on, 20-45 times by 32,000, with the real leash 800 too; from 38,000 it stays below). The adders (0x001dd330 and CSPManager::vfunc_1
0x001e5f10) refuse only when the count is 0x800, and fill `items[cursor]` without looking; the cursor moves only after
an add (0x001dbe60 looks for the next free item and leaves the cursor where it was when none is). So once the table was
full the cursor sat on a used item, and the first add after a release re-initialised it: two nodes for one item. A
room's unload (0x001e73b0 -> 0x001e5bc0) followed the item to the node that was not instanced and released it without
deinstancing the live prop of the other, which then outlived its room's pool; the pool's next room overwrote the prop's
animation data and the game called through it (116489; reproduced locally on HEAD's app of then, 116445, with an lldb
table checker: full at 15,289, item 1748 shared at 15,320, room 366's unload at 15,618, its slot 39 reused at 15,839).
The fix (CSPManager.cpp 0x001e5bc0, `HULK_PORT_ABI`): a release that finds the cursor on a used item points it at the
item just freed. The 32-bit code is unchanged (MSVC and Wine hashes as before), and in faithful runs the cursor is
always free there. gfx/stream.c's pump hook reads the table after each world update and logs (`hulk_coop_logf`, so co-op
reports carry it) `stream: WARNING placement table full (2048)` once per episode and `stream: WARNING placement cursor N
is in use` whenever the bad state is back at an update's end (a release and an add within one update pass unseen); `HULK_STREAM_LOG=1` adds the peak count per 128. Still
open: with the table full, rooms that load get no props (the adds are refused), which is visible as missing props near
a far Hulk; growing the table means every block that hard-codes 0x800 and the layout's offsets. wprop1 (2026-12-13)
surveyed that: 66 blocks index the items or nodes or bound by 0x800 (24 matches, 42 equivalent; 58 in CSPManager.cpp,
4 in om/Stream.cpp), and 20 more read only the tail fields. The plan keeps the inline layout and puts entries 0x800.. in
game-state arrays reached through an accessor (wslots2's `hulk_wsm_room` pattern), with a run-time capacity of 2048
unless remastered.

**The placement table grows (wprop2, 2026-12-15).** include/game/spm_table.h: under `HULK_PORT_ABI` items and nodes
0x800.. live in the tree's `hulk_spm_items` / `hulk_spm_nodes` (CSPManager.cpp; module game state, so in snapshots and
the rollback ring), every indexing site reaches entry i through `HULK_SPM_I` / `HULK_SPM_ND` (or `hulk_spm_ip` /
`hulk_spm_np` for raw offsets), and every 0x800 bound reads `HULK_SPM_N` (`hulk_spm_n()`, the capacity `hulk_spm_cap`).
The capacity starts at 0x800 and grows only when an add finds it full: the adders (0x001dd330, CSPManager::vfunc_1
0x001e5f10) call `hulk_spm_grow(&cursor)`, which adds 0x800 entries up to the ceiling and puts the free-item cursor on
the first new item, or refuses (counting in `hulk_spm_refused`) at the ceiling. The ceiling is 8192 while more than the
original's 20 room slots stream (`hulk_wsm_rooms`, wslots1: remastered or the developer's co-op Hulks), else 0x800; it
is decided at the add, not in the constructor (a ceiling chosen in the constructor 0x001e7470 from the Room Heap's size
went from 8192 back to 0x800 later in a run, 116673; not traced). The constructor sets entries 0x800.. up like the inline ones; it and the reset
0x001dec10 put the capacity back to 0x800.
So faithful and single-player sessions never leave the original's 2048 (play3 peaks at 1,420) and their code paths take
the inline entries only. The streaming walk 0x001e6390 sorts a range that crosses from the inline nodes to the extension
in a contiguous copy. MSVC 7.1 and the Wine build see the original's source (the macros expand to it). gfx/stream.c's
guard now reports the capacity: `placement table now N of 8192` (HULK_STREAM_LOG) at a growth and `placement table full
(8192, K adds refused so far)` at the ceiling. Measurements and tests: docs/journal.md 2026-12-15 wprop2.

Memory: the Room Heap grows from 6,100 to 9,760 KiB (+3,660 KiB, the game heaps 29,534 -> 33,194 KiB of arena); the
four district heaps take 800 KiB of the doubled Stream Heap (peak 3,029 -> 3,834 of 7,280 KiB in remastered play3); the
game-state additions are ~3.7 KB. Only pages the rooms write are touched (a room's data peaks at 97 KiB of its 150; a
district's at 173 of 200), and the rollback ring stores an all-zero page as nothing and shares unchanged pages: with
three Hulks 400 units apart the ring's peak (a keyframe every frame, `HULK_RINGSTAT=1`, 13,000-19,000) went from 98.0 to
102.6 MB and a keyframe's mean save from 3.13 to 3.31 ms (116525); a rolltest snapshot is 72.6 MB (116503). On a
handheld the cost is the ~3.6 MiB of address space plus the rooms actually held: up to ~24 more (~2 MiB) with three
Hulks far apart. The renderer's textures: the Metal runs with two Hulks 700 units apart peaked at 12.1 MB of texture
memory against 10.2 MB for HEAD's app in the same job (116561/116562; HEAD's leash keeps him within 400).

Gates (D187; final build 116536): play3:30000 faithful records identical to HEAD's (116536, also 116446/116477);
remastered play3 identical (116545: the extra slots and the larger Room Heap change nothing while one Hulk plays);
co-op from 13,000 at the default spread identical (116546); spreads of 780 units (inside the real leash) two and three
Hulks from 13,000 / 15,000 / 38,000 clean to 30,000 / 52,000 (116547-116550); walks with the real leash (116551/116552:
pulled back by the soft zone, median ~770, 2-3 leash put-backs, none by the stream) and without it (116553/116554:
to 1,163 / 1,282 units, none put back); views 0 and 1 with spread 700 (116555/116556); rolltest 14,000-16,000 with three
Hulks spread 700 identical (116557); coop:12000:2 and coop-sprint:24000:3 with MISPREDICT=5 and the session matrix
(on-on, on-off, off-off, heapscale, three-mixed) agree (116558-116560); Metal shots of downtown from both views, 120
updates after each spread (116561/116562); tests/net/coop_loop.sh 3 peers 3,000 frames PASS (transport only: unchanged
code); tree_tu verify --relocs (116507: 139 MATCH, 49 equivalent hashes unchanged, no view changes).

**Tests.** play3 to 60,000 frames with co-op off, against HEAD's app: identical records (job 112134). Measurements:
jobs 112105-112111, 112126-112131 (`HULK_COOP_FROM=38000`, `HULK_COOP_SPREAD`, `HULK_COOP_LEASH=3000`,
`HULK_COOP_STREAM=0`).

## 20. Skins: each player's own, and comic skins (wskin1, D248 / D250, 2026-11-27)

Code: src/platform/wasm/gfx/skins.c (with hooks in coop.c, netplay.c and tutorial_skip.c's update hook; rows in
port_settings.c; menu strings in fe_options.c).

**How a Hulk gets his model (traced).** Section 6.5's open question is answered: every `art/global_<skin>.p3d` names
its objects alike (CompositeDrawable `hulk`, PolySkin `hulk_skin`, Skeleton `hulk_skeleton`, ShadowSkin
`hulk_shadow`, shaders `lambert1` and `TheIncredibleHulk_*` or `Hulk_*`), so two skins collide in one inventory. But a
character does not find his model by name at draw time: CCharacter's set-up (0x00042b40's `Setup`) asks the render
engine (`FUN_001c3d90()`) for a CRenderableCharacter through 0x001c3b20 (character name id, drawable name id) ->
0x001c60f0 -> 0x001c5900, which copies an **ObjectTemplate** found by the drawable's name id in the object manager's
template store (engine +0xc; templates are made by 0x001c4190 from the level loader's inventory when the character
template manager sets up a definition, 0x00045da0's tail). So a second skin needs only (1) its own inventory, loaded
by the game's own loader (0x00203e90, asynchronously: request polled with 0x00266750, taken into the inventory with
0x00266220), and (2) a template under a name id of ours (`port_skin_<name>`: ObjectTemplate 0x001c5cf0 over the
inventory's `hulk` DrawableHierarchy, added with 0x001c5ae0), and (3) the drawable id of the one model request made
while the spawner builds that Hulk swapped for ours (entry hook 0x001c3b20). The pose still comes from the main
definition's skeleton; every skin's `hulk_skeleton` has the same joints (3,724-byte chunk in all 14 files).

**Choosing (D248; the row is "Hulk Skin" since wskin4, below).** Gameplay Options gets "Co-op Skin" (remastered only; choices are the game's own cheat names, so no
new strings): the skin this player wears in someone else's co-op game. It is each peer's own (left out of the settings
the host hands a guest) and rides in bits 8..11 of the peer's pad wButtons in every lockstep set (netplay.c; the game
never reads those bits), so every peer learns slot k's choice at the same frame. The skin Hulk k is made with: a comic's
skin he picked up (below), else his choice, else the co-op pair's other one; a choice the host's save has not unlocked
falls back to the pair (`hulk`, `grey_hulk`: always offered); a skin another Hulk already wears gives way to the pair's
other one (section 6.5's rule). The developer's local Hulks (`dev_coop_local`) take the row for P1 and the pair for P2.
In a mission that forces a skin (0x00206320: joefixit or a national Hulk) every extra Hulk wears the forced one,
tinted (below).
Skins no Hulk wears are never loaded; at most two extra skins are resident (Persistent heap 0x11, ~200 KB each, which
the doubled co-op heaps of section 19 hold). Hulk k waits for his skin's load before he is made (a few updates; a
failed load makes him with the main actor's skin).

**Comic skins (D250, D250c).** Gameplay Options "Auto-Apply Comic Skins" (remastered only, faithful off, remastered
default on). A comic book whose reward is a skin's cheat (comic -> reward is the game's Lua table
`jk_comic_to_unlockable`; its pick-up handler in scripts/fight/common.fig only shows the code) is now unlocked the way a
typed code unlocks it (`um_SetUnlockableLocked` -> 0x00093db0 -> 0x00093600) and worn: the pick-up (0x001d8350, a
ComicBook prop, kind 8) marks the Hulk that took it; the next updates ask the game's Lua which skins' comics are
collected (our one line over the game's table and bindings, as kmcIsCheatComicCollected does); a skin that has just
joined the set is unlocked and worn. Player 0 wears it through the cheats screen's own path (every skin's "on" bit off,
this one on, `um_SetUnlockableOn`), which the game applies at the next level load (0x00203a10; the mission, a retry or
the next area), as a choice in the cheats screen does, and at once (wskin2, below). An extra co-op Hulk wears it at
once (he is made again beside the main actor with it). When a save
is loaded (0x0008a8f0) and at every level start, every skin whose comic the save holds is unlocked, and nothing is
switched (the user, 11-25). The save gains only the locked and on bits a typed code and the cheats screen would have
written.

**Menus.** A text selector's choice list is one line of the front end's script: the Co-op Skin row's fourteen
`TBS_CHEAT_*` ids made a line the parser crashed on at start-up (every run, faithful or not). fe_options.c parses such
a row (ids longer than 160 characters in all) with its first choice and relabels it in full when its screen is set up,
as a scrolled place is.

Extra skins load only where the game heaps were scaled for co-op (the Persistent heap's row of the image's heap table
at least 4 MiB: section 19); with the original sizes every Hulk wears the main actor's skin. The table is image data,
so an online guest, who takes the host's memory, decides as the host does.

**Tests** (app 112272, HEAD control 112253): play3 to 60,000 with the rows faithful: records identical to HEAD's (112273).
`HULK_COMIC_TEST=4000:0:2` (comic 2 as if player 0 picked it up): unlocked by its comic 0x0020 (Canadian flag shorts),
worn (on bits 0x0020) (112274); `4000:-1:2` (swept as a loaded save is): unlocked, not worn (112275). A real save that
holds skin comics (a copy of whang1's test saves, loaded by the front end's auto-load and Continue): with the row on the
load unlocked the skins of its collected comics (0x0420: Canadian and Italian flag shorts) and switched nothing; with
it off nothing changed (job 112294, build/wskin1/retro/run.sh). Online co-op (`coop:12000:2`, remastered, the guest's
Co-op Skin Joe Fixit, app 112292): host and guest load `global_joefixit.p3d` at the same frame (4,531 -> 4,534), make
the template and spawn player 1 with it at frame 4,535, no desync, every game hash agrees. Three local Hulks
(`dev_coop_local=3`, Co-op Skin Joe Fixit; P2 takes the pair's grey_hulk), Metal: the tutorial shows Joe Fixit, the green
Hulk and the grey Hulk side by side, each with his own textures and animating (112286, shots 4,500 and 5,500). A
rolltest 4000:6500 over the same set-up (both skins loaded at ~1,560): identical game hash after the restore (112300). A comic
for player 1 (`HULK_COMIC_TEST=4000:1:2`, two local Hulks, Metal): the Canadian flag shorts unlocked, player 0's "on"
bits untouched, Hulk 1 made again with them at frame 4,007 (112307). Landing checks on the rebased build (app 112302,
HEAD control 112301): play3 to 60,000 records identical (112303); the comic test (112304); `coop:12000:2` with skins
(112305) and without (112306) ok.

**Player 0's comic skin at once (wskin2).** With the comic row on (remastered) and the heaps scaled, player 0's new
skin is loaded into a slot of ours (as an extra Hulk's) and his model is made again in play the way CCharacter's
`Setup` (0x00042b40) makes it: the CRenderableCharacter under the character's name is let go (render engine
0x001c3b30), a new one is asked for with our template's name id (0x001c3b20), given the character's pose (+0x120,
0x001c5e20) and the rig's flag (rig +0xc: 0x001c5050 on the model's object and its +0x20). The pose, the skeleton, the
collision and the animation are the character's and do not change: the swap is between two updates and the Hulk goes
on in the same pose (play3's checkpoint records are unchanged by it). The on bits are still set as the cheats screen
sets them, so the next level load wears the skin by the game's own path, and the slot is not needed after it. Not in a
level that forces a skin (the mission's look stays; the skin comes with the next level load), and with the original
heap sizes only from the next level load. Skin slots are three now (one a player at most); an extra co-op Hulk in the
skin player 0 just took is made again with another (section 6.5's rule). Whether the level forces player 0's skin is
found once a level (by its main actor), before a comic's skin turns the on bits over.

**Tinted copies of a forced skin (wskin2, the user's rule in 6.5).** An extra Hulk who wears player 0's skin (a
mission's forced skin; also every extra Hulk where the heaps keep only the main actor's skin) is drawn with a tint of
his own (player 1 red, player 2 blue, luminance kept, 60%): picture only, game state unchanged. Every Hulk's model has
PolySkins of its own (the template's copied by 0x002b7e50), each with its pose (+0x60) and a BoneMatrixList of its own
(+0x58), which its display (PolySkin::vfunc_8 0x002b7900, entry hook) fills from the pose. The skinned primitives are
sorted into pure3d's display lists and drawn when the lists are flushed (so a hook around a character's display sees
none of his draws), each handing its bone matrices to the pddi front end's skinning extension
(bgfxExtHardwareSkinning::vfunc_5, the game's 0x00322200) just before its draw. skins.c records the bone lists of the
tinted Hulks' PolySkins; the extension (under HULK_PDDI_WASM) asks skins.c whose list a matrix is in, and gfx.c tags
the skinned draws that follow (`DrawPacket::instance` = "HULK" << 32 | k). The runner's lighting pass draws a tagged
skin draw with `fs_px_chartint` (fs_px_char's program with fs_px_stage.sh `PX_TINT`: the tint at the combiner's output,
`u_rmTint`), whatever Character Lighting is. `HULK_SKIN_TINT=r,g,b,s;r,g,b,s` tunes the two tints; `HULK_SKIN_SAME=1`
(tests) dresses every extra Hulk in player 0's skin, as a forced mission does.

wskin2 tests (app 112482, HEAD control 112483): play3 to 60,000 with the rows faithful, records identical (112484);
`HULK_COMIC_TEST=4000:0:2` on Metal: the Canadian flag shorts from frame 4,064, same pose (112486); rolltests across
the swap (3,950:4,400, 112482) and after it (4,100:4,400, 112485) identical; three local Hulks with
`HULK_SKIN_SAME=1 HULK_COOP_SPREAD=5:30` on Metal: players 1 and 2 tinted (112498). The game's cheats screen calls the
default skin "Savage Hulk" (TBS_CHEAT_HULK), so the Co-op Skin row's first choice (value 0, the plain Hulk) reads so.

**The church's Skin item (wskin3, the user 11-29).** The church is the front end's `computer_interface` screen
("Church": the game exits to it from the church and returns with Return to Gameplay, which loads the level again;
Continue Game opens it too), eight buttons in FEsubMenu_text1..8 (the game greys Blonsky Files and Challenge Missions
and hides Replay Story in story play). fe_options.c adds a ninth place, a text selector "Skin" (`TBS_PORT_CHURCH_SKIN`,
one string) over the skins player 0 may wear: Savage Hulk and every unlocked skin, by the cheats' own names, in the
cheats screen's order (skins.c `hulk_wasm_skin_menu_list`). It shows the one his on bits give him (0x00203a10's rule)
and left / right choose: the cheats screen's own path (0x000b5ca0: every skin's on bit off with 0x00092870, the level
loader's skin name 0x00203870, the chosen one on), so Return to Gameplay's level load wears it and the save keeps it
(no new save data). No new screen and one named int (`Port_church_skin`, its callback a handler of ours through the
int-callback hook); the screen's `OnTransitionInStart function "Port_ChurchSkinShow"` sets the choices each time it
opens (a load, the cheats screen or a comic may have changed them), parsed with one choice as the Co-op Skin row is.
Remastered only: with the edition switch off it shows the worn skin and turns back when changed. In the front end no
Hulk is in play (the main actor is 0), so the skin comes with the level load right after; were one in play, wskin2's
swap makes him again at once. The menus follow the host's pad in a session, so the item changes player 0's skin on
every peer alike (game state); guests keep their Co-op Skin (a guest in player 0's new skin gives way, 6.5's rule).
wskin3 tests (app 114292, HEAD control 114293): play3 to 60,000 records identical to HEAD's, faithful (114300) and
remastered with the Desktop preset (114301; play3 never opens the church menu, and the faithful string table holds
2,278 of 2,300); Metal from a save (whang1's, its comics unlocking Canadian and Italian Flag Shorts; shipped with
`--files ...=wbrun/free.seed/...`): Continue, the item to Italian Flag Shorts, Return to Gameplay: the Hulk wears them
(114292; the same run without the choice, Savage Hulk: 114252); the save made after the choice (A, slot, up to
Overwrite, A), loaded again: the item shows Italian Flag Shorts and the level wears them, rm bind check 0 unbound with
`HULK_HUD_RES=2` (114303); faithful: a change turns back (null run); `coop:12000:2` remastered ok, no desync (114302).

**Hulk Skin: Auto, Savage Hulk, and the host's own choice (wskin4, 2026-12-01).** Two player questions: "how do I select
the normal skin?" and "how do I pick a different skin than my friend?".

*Why "normal" was hard.* The level load wears the first skin that is unlocked **and on** (0x00203a10); unlocked alone
never wins. What re-dresses a player is Auto-Apply Comic Skins (a comic's skin is unlocked and its "on" bit turned over,
so it sticks through the save), and the way back was the church's Skin item or the cheats screen, both story-mode places a
co-op guest never sees (the menus follow the host's pad). The Co-op Skin row's first choice read "Savage Hulk" but was
the row's default (value 0) too: choosing it from a fresh row changed nothing (a selector fires on a change), it asked for
the plain Hulk only as "the pair's first" (a guest in a game whose host wears Savage Hulk got Grey Hulk), and the host's
own Hulk never read the row at all.

*The row now (key `coop_skin`, label "Hulk Skin").* 15 choices: **Auto** (value 0, the default: nothing is asked; the
game's co-op pair, i.e. what the old default did), **Savage Hulk** (value 14: asked for by name) and the other skins by the
cheats' own names. Auto is borrowed from the upscaler row's "Auto" string, so there are no new strings and no stored
setting changes meaning (a stored 0 was the old default and is Auto). Because Auto is the default, "Savage Hulk" is always
one change away, and:
- **the host / one player:** choosing a skin turns player 0's on bits over by the church Skin item's path (every skin off,
  this one on, the level loader's skin name, wskin2's swap at once where a Hulk is in play), so it sticks and is saved
  with the game. Savage Hulk clears the bits: the plain Hulk again, whatever a comic put on. A skin the save has not
  unlocked is ignored (the row cannot unlock). Auto changes nothing. Not applied when the row is first read (a saved
  choice never overrides a church or cheats-screen choice at every launch), in a recording's run, or with the edition off.
- **in a session:** each peer's choice rides in bits 8..11 of its own pad (slot 0 included, since wskin4: the host's
  slot too; an absent slot is -1 in the set, so Auto is told from "nobody"). A change is game state read from the shared
  set, so every peer takes it at the same update, rollback and lockstep alike: the host's change is player 0's church
  path above; a guest's makes his Hulk again in the new skin (`reskin`; the guest's choice is **never** the host's, and the
  host's never overrides the guest's). The first set a slot's choice is seen in changes nothing.
- **equal picks stay (wskin5, the user 12-01; replaces 6.5's give-way rule):** a guest may pick any skin the host's save has
  unlocked (plus Savage Hulk and Grey Hulk, always offered); a pick the host's save has not unlocked still becomes the
  pair's other skin. If a Hulk's skin equals player 0's or a lower player's, he keeps it and is **drawn tinted**: the
  existing picture-only tint (wskin2: player 1 red, player 2 blue, luminance kept, 60%, `fs_px_chartint`, known by his
  PolySkins' bone lists), now for every duplicate and not only a forced mission's. Chosen as the least risky: it exists,
  is per player, touches no game state, and needs no new shader. Auto is unchanged (Savage Hulk, or Grey Hulk where
  player 0 wears Savage Hulk), so it is distinct without a tint.

*Can two different skins coexist?* Yes, and they already do (this section's first paragraphs): each extra skin has its
own inventory and a render template under its own name id, so nothing collides; a texture swap at draw time was not
needed. The cost is one `global_<skin>.p3d` (~200 KB, Persistent heap) per extra skin.

## 21. A 30-frame rollback ring (wroll2, D253, 2026-11-28)

The user (D253, 11-28): "plan on 30 frames of rollback and look into ways to make the ring cheaper", and then: "keep a
snapshot every 5 frames and record input, then replay that rather than snapshotting every frame". The window is 30
frames (1 s at the game's 30 updates a second; in gameplay one present is one GameClock update). A ring of 30 whole
copies would be 30 x 38-55 MB = 1.1-1.7 GB: it does not even fit in the module's fixed 1.5 GB of linear memory, and
copying 38 MB every frame costs ~1-2 ms. This section measures what actually changes, builds a page-shared keyframe
ring behind the snapshot code (`src/platform/wasm/host/ring.c`) and proves deep rollbacks on play3 and in co-op.

### 21.1 What changes per frame (measured)

`HULK_RINGSTAT=1` keeps a keyframe every frame (the ring below, 31 slots) and prints, per frame, the 4 KB pages that
differ from 1, 3, 5, 10 and 30 frames earlier by region, and the bytes that differ from the previous frame. Runs:
play3 to 60,139 presents (aot, null renderer, studio, job 112469) and a co-op free run (app, null renderer, remastered,
`dev_coop_local=3`: three Hulks walking and punching, doubled heaps; gameplay frames 2,400-6,000, job 112470).
`build/wroll2/bench/ringsum.py` summarises the lines.

| | play3 | co-op (3 Hulks, heaps x2) |
|---|---|---|
| state (the five snapshot ranges) | 38.3 MB at frame 10,000 (9,793 pages); ~45-50 MB late in play3 | 53.1 MB (13,592 pages) |
| pages changed in 1 frame | mean 340 (1.33 MB), p50 376, p99 586, max 4,984 (19.5 MB, a load at 52,175) | mean 281 (1.10 MB), p99 402, max 513 |
| over 3 / 5 / 10 frames | 411 / 453 / 531 | 339 / 364 / 398 |
| over 30 frames | mean 752 (2.9 MB), p99 2,002, max 5,849 | mean 484 (1.9 MB), max 698 |
| bytes changed in 1 frame | mean 121 KB, p99 677 KB, max 15.7 MB | mean 82 KB, p99 609 KB |
| worst 30 consecutive frames (sum of per-frame new pages) | 16,025 pages (62.6 MB, a load ending at 54,439) | 9,699 (37.9 MB) |

Where the changed pages are (play3, mean pages per frame; over 30 frames in brackets): the game's dl heaps (0x266e00,
`MemoryHeapSlot` table 0x527c60) 213 (428), the rest of the arena (game malloc blocks, Lua, voices' buffers, fiber
contexts) 103 (282), the image's .data/.bss 9.2 (16), the live parts of the stacks (main stack, fibers' C stacks and
Asyncify buffers) 6.7 (15), dead stack (below a suspended fiber's stack pointer, past its Asyncify data) 1.0 (2.9),
the sim block 1.9 (3.0), the audio model's voices 4.5 (4.6), `hulk_game_state` 0.0 (0.5); `hulk_pddi_state` is empty
with the null renderer. So **96% of the change is in the game's own heap and arena data**: there is nothing large to
exclude (dead stack is under 1%), and the state cannot shrink much without touching the game. Peak frames are loads
(the boot load at 568, room and mission loads at 17,375, 24,655, 26,655, 33,211, 34,590, 36,069, 52,175): 4,000-5,000
pages in one frame. Explosions and fights stay under 600 pages a frame.

The changes are sparse inside a page: 7.5% of a changed page's bytes differ. XOR deltas of 31 consecutive frames
(10,000-10,030, 8,758 pages) compress to 9.2% with lz4 -1 and 7.2% with zstd -1 (`bench/xorcomp.py`).

### 21.2 The ring

**Keyframes with shared pages.** A keyframe is what sched.c's snapshots copy (image data from 0x48ca80, main stack
and sim block, `hulk_pddi_state`, `hulk_game_state`, the arena to its top) plus the replay's and lockstep I/O's
blobs and the fiber to run next, taken at a frame end (`ff_frame_checkpoint`'s self-switch: every fiber suspended).
The state is cut into 4 KB pages in a fixed order (fixed ranges first, the arena last). A save compares each live page
with the previous keyframe's version (64-bit words, early out): an equal page is shared (a reference count), a changed
one is copied into a page pool in the module's own heap, an all-zero page is stored as nothing. A restore copies the
keyframe's pages back (the whole state, ~1.3 ms for 38 MB) and calls the existing restore hooks (`ff_files_flush`,
`ff_audio_restored`, `ff_movie_restored`, `ff_gfx_restored`). **Keyframes every K frames**: a rollback to frame F
restores the newest keyframe at or before F and resimulates to the present with the frames' inputs (recorded or
predicted), at most K-1 frames more than a keyframe every frame.

API (ring.c): `ff_ring_config(slots)`, `ff_ring_save()` (at a frame-end switch), `ff_ring_restore(frame)` (the newest
keyframe at or before it; returns its frame), `ff_ring_forget_after(frame)` (another timeline's keyframes),
`ff_ring_resim()` (1 while resimulating: replay.cpp then writes no records or trace lines, so a replay's records are
those of the first pass), `ff_ring_bytes()`. sched.c calls `ff_ring_switch()` at frame-end switches only.

**The deep test.** `HULK_ROLLDEEP=A-B[+A-B...]:D[:K]`: inside each window, at every frame's end F roll back D frames
(restore the keyframe at or before F-D) and resimulate to F; the game hash (by words, the stacks left out), the
module hash and the pddi hash at F must be the first pass's, else exit 3. `HULK_RINGSTAT` / `HULK_RINGSTAT_DUMP=P:A:B`
are the measurements above. All of it is off unless named; faithful runs are unchanged (play3 records identical to
HEAD's: below).

### 21.3 Options compared (play3 10,000-12,600, D = 30 at every frame: 2,601 rollbacks each, all identical)

Studio, aot, one slot of a shared host (jobs 112506, 112513-112515; plain gameplay simulation is ~1.0 ms a frame
there):

| keyframe every K | ring peak (all keyframes, the base included) | save (per keyframe) | per-frame cost without rollbacks | restore | 30-frame rollback, mean / slowest | resimulated frames, worst |
|---|---|---|---|---|---|---|
| 1 (every frame) | 73.2 MB | 1.99 ms | 1.99 ms | 1.52 ms | ~99 ms / 133 ms | 30 |
| 3 | 47.1 MB | 1.76 ms | 0.59 ms | 1.25 ms | ~50 ms / 91 ms | 32 |
| **5 (chosen)** | **41.6 MB** | 1.79 ms | **0.36 ms** (1.8 ms every 5th frame) | 1.27 ms | **~44 ms / 81 ms** | **34** |
| 10 | 36.5 MB | 1.88 ms | 0.19 ms | 1.33 ms | ~41 ms / 87 ms | 39 |
| naive: 30 full copies | 1,150 MB (does not fit in 1.5 GB of linear memory with co-op's 53 MB) | ~1-2 ms (memcpy) | 1-2 ms | ~1 ms | ~31 x sim | 30 |

The ring peak is below the state for K = 10 because zero pages cost nothing; co-op's 53 MB state took a 37 MB ring at
K = 5 (its doubled heaps are mostly zeros). A rollback of depth d costs a restore, d + (0..K-1) frames of simulation and
a save at each keyframe it passes (resimulated frames get new keyframes: their inputs changed). Estimated from the
measured parts (sim 1.0 ms, save 1.8 ms, restore 1.3 ms; studio):

| depth d (worst / average) | K = 1 | K = 3 | K = 5 | K = 10 |
|---|---|---|---|---|
| 1 | 4 ms | 6 / 5 ms | 8 / 5 ms | 13 / 8 ms |
| 5 | 16 ms | 14 / 11 ms | 14 / 11 ms | 19 / 13 ms |
| 10 | 31 ms | 21 / 19 ms | 21 / 18 ms | 24 / 18 ms |
| 30 | 91 ms | 53 / 51 ms | 48 / 45 ms | 48 / 42 ms |

**K = 5 is the choice**, as the user proposed: a fifth of the per-frame cost of a keyframe every frame and 57% of its
memory; for the typical rollback (4-7 frames, section 2.1) it costs about what K = 3 does, and a 30-frame rollback
half of K = 1's (K = 1 pays a save on every resimulated frame). K = 10 saves little more and makes shallow rollbacks
dearer. Worst-case resimulation is 30 + K - 1 = 34 frames.

**Not built, and why** (the numbers say they are not worth it yet):

- *Dirty-page tracking by `mprotect`* in the runner: a write fault costs ~3 us on macOS (16 KB pages; laptop,
  `build/wroll2/bench/fault.c`); at ~450 4 KB pages changed per 5 frames that is ~0.5-1 ms per keyframe, the same as the
  compare (1.8 ms per 5 frames), plus a signal handler beside wasm2c's own guard-page trap handler on three systems.
- *Store instrumentation* (a Binaryen pass marking a page bit at every store, plus the host imports that write module
  memory): saves and restores would copy only dirty pages (~0.1-0.2 ms), but every store of the game pays; worth
  measuring only if the 1.8 ms keyframe spike shows on the slowest handheld.
- *XOR deltas compressed with lz4/zstd*: they shrink the deltas to 7-9%, but after page sharing memory is not the
  constraint (42 MB at K = 5), and compressing costs CPU every keyframe.
- *Shrinking the state*: dead stack is under 1% of the change; zero pages are already free.

### 21.4 Deep rollbacks proven

| run | windows | rollbacks of 30 | result |
|---|---|---|---|
| 112480 play3 (K = 5) | 560-760 (the boot load and PRESSSTART -> GAME), 10,000-11,000, 12,500-12,900 | 1,603 | all identical; play3's records identical to HEAD's (112468) to 13,000 |
| 112506 / 112513-112515 play3 (K = 1, 3, 5, 10) | 10,000-12,600 | 2,601 each | all identical |
| 112510 co-op app, 3 Hulks, heaps x2 (K = 5) | 1,200-1,700 (the load into the game), 2,400-4,000 | 2,102 | all identical |
| 112516 play3 (K = 5) | 26,500-26,800 (the menus' re-parse), 33,100-33,300, 52,100-52,300, 54,300-54,500 (the biggest loads) | 904 | all identical (state 43.8 MB, ring peak 64.6 MB across loads); records identical to HEAD's (112505) to 56,600 |
| 112523 play3, no ring | | | records identical to HEAD's to 60,000 |
| 112528 free run (aot, START script, K = 5) | 900-2,200 (front end, PRESSSTART -> GAME, the first gameplay) | 1,301 | all identical (front-end and load frames resimulate at ~11 ms a frame in a free run: rolling back there should stall instead) |
| 112511 app with Metal (paced free run, K = 5) | 900-2,200 | 1,301 | all identical, the pddi hash included (`ff_gfx_restored` after every restore); a resimulated frame took 34 ms because it presented and was paced: phase 2 must skip both |

A free run's game hash is not comparable between two builds whose host code differs, even with the ring off: the
image's data holds words pointing into module data, which moves with the host code (job 112533: 2,434 bytes differ at
frame 100 between this build and HEAD's, in 16-bit halves of such words). Builds are compared by play3's records; the
deep test compares a build with itself.

### 21.5 Resimulation budget

The headless aot build is the resimulation loop: no rendering, no mixer, lockstep I/O. Gameplay simulation on studio is
~0.7-1.4 ms a frame (play3 at 700-1,400 frames/s over 600-frame windows), and the slowest 30-34-frame stretches of
gameplay took 81-87 ms with K = 5-10 (~2.5 ms a frame including saves); loads take 300 ms-1 s for 30 frames (co-op's
slowest rollback, 1,045 ms, crossed the load into the game). Other targets (**estimates**, from the Z2 Extreme's play3
replay of the same module, ~113 s for 62,003 frames against mac2's 70 s: ~1.6x; the Steam Deck's Zen 2 at ~2.5x and an
Android handheld at 2-3x are guesses until measured on devices):

| | studio (measured) | Z2 Extreme (~1.6x) | Steam Deck / Android handheld (~2.5x) |
|---|---|---|---|
| 5-frame rollback, K = 5 (avg) | 11 ms | 18 ms | 28 ms |
| 10-frame rollback | 17 ms | 27 ms | 43 ms |
| 30-frame rollback, mean / worst | 44 / 81 ms | 70 / 130 ms | 110 / 200 ms |
| keyframe spike (every 5th frame) | 1.8 ms | 2.9 ms | 4.5 ms |

What 30 frames of rollback means in play: at 120-200 ms one way a misprediction rolls back 4-7 frames (section 2.1),
which fits one tick on every target with rendering (a handheld's 33 ms tick less ~15 ms of rendering leaves ~18 ms:
5-6 frames at once on the Deck). The 30-frame window is the ceiling a peer may run ahead on predictions before it
stalls; rollbacks that deep only follow a second of missing input (a loss burst, a Wi-Fi stall). Those cannot finish
in one tick anywhere but a desktop Mac, so phase 2 spreads them: the instance shows its predicted frame, resimulates at
most a budget of frames per tick (`budget = (tick - render) / sim_per_frame`, ~5 on the Deck) and catches up over the
next ticks, while the frame-advantage throttle (section 2.3) slows the peer that is ahead so that the two sides meet.
Mispredictions are rare (1 frame in 24 per remote player, section 2.1), so a 5-frame rollback every ~12 frames with two
guests costs ~1-2 ms a frame on average on the Deck, plus 0.36 ms of keyframes.

### 21.6 Phase 2 (the plan)

(Built by wroll3: section 22.)

Replace the delay-based lockstep of section 18 with prediction and rollback over this ring, after wcoop3b's
state-transfer fix lands (netplay.c's transfer code is theirs until then):

1. **Input sets keyed by presented frame** as today, but each peer plays frame F+1 at once with the remote pads it has,
   repeating each remote's last known pad (sticks quantised as recordings are, section 2.1); local input delay 0 (1 as
   an option). The sets a peer played with are kept in a 64-frame ring in host state with a per-slot "confirmed" bit.
2. **Keyframes** (`ff_ring_save`) every 5 frames at the frame end netplay.c already switches at
   (`ff_coop_frame_end`); the ring holds frames back to the oldest unconfirmed one.
3. **On a correction** (a remote pad for frame G differs from what was played): `ff_ring_restore(G - 1)`,
   `ff_ring_forget_after`, then resimulate to the present inside the next ticks with `ff_ring_resim()` set, which must
   also silence the app's side effects: the renderer (no present: skip `gfx.c`'s sink stream for resimulated frames),
   the mixer's mirror (`ff_audio_restored` makes it again from the model after the last resimulated frame; sounds the
   corrected timeline no longer starts are cut there), movies (`ff_movie_restored`), and file writes (saves: the host
   writes saves only on confirmed frames; guests never save).
4. **Stall** when the remote is more than 30 frames behind (the window); **frame-advantage throttling**: a peer more
   than one frame ahead of the remote estimate on average over a second waits a frame.
5. **Desync check unchanged** (`ff_probe_digest` on confirmed frames only), protocol bump (3), hello refuses older peers.
6. **Tests**: `wasm_build_job --test coop:...` under `HULK_COOP_SHIM=delay=80..200,jitter,loss=2..5` with the
   digests agreeing; the depth histogram and the time spent resimulating per tick from the runner's log; and a forced
   misprediction knob (`HULK_NET_TEST=mispredict`) so every N frames the remote pad differs from the prediction.
   Open risks: `ff_gfx_restored` re-makes GPU objects after every restore (with Metal each restore re-uploads what
   changed; measure it before shipping), and the 1.8 ms keyframe spike on the slowest handheld.

## 22. Prediction and rollback in online co-op (wroll3, D253, 2026-11-28)

Section 21.6's phase 2, built on wroll2's ring (`host/ring.c`) and protocol 3's join (wcoop3b). Code: the runner's
side in `run/app/netplay.cpp` (`step()`: the sets, predictions, rollback decisions, throttle), the module's in
`gfx/netplay.c` (keyframes, restores, resimulation, what is reported only once settled), the suppression of a
resimulated frame's side effects in `gfx/gfx.c` and `gfx/audio.c`. `HULK_COOP_ROLLBACK=0` gives section 18's
delay-based lockstep back.

**Sets and predictions.** Sets are keyed by presented frames as before. At the end of frame F each peer publishes
its own pad for frame F+1+D and asks the runner for the set of frame F+1 (`net_step`). In gameplay (the game flow's
GS_GAME) D is the local input delay, **0 by default, 1 as an option** (`HULK_COOP_INPUT_DELAY`), and the runner
answers at once: the confirmed set when it has it, else a prediction, each remote player's last known pad again (the
host: a guest's newest received pad; a guest: the newest confirmed set's pads, its own published pad in its slot)
with the newest known mask. Outside gameplay (front end, pause menu, loads, movies, a mission's end, where saves are
written) nothing is predicted: D is the session's delay (round trip / 16.7 ms + 2, as in section 18) and the runner
waits for the confirmed set, as the lockstep did (a frame there costs ~11 ms to play again: 21.4). The pad a peer
publishes in a session has its sticks and triggers quantised as recordings are (hybrid's `quant`: 1,024 steps past a
dead zone of 3,072, triggers by 32), so a live stick does not mispredict every frame; every peer plays that pad, its
own instance included.

**The record.** The runner keeps the set each frame was played with (64 frames, `SetRec played[]`) and the newest
frame played (`f_now`); a frame is *settled* when it was played with its confirmed set. At each frame end at the
frontier it compares every unsettled frame's played set with the best set it knows now (confirmed, or the prediction
it would make now); the first that differs, G, is a rollback (`net_step` 3). The host confirms set U when every pad
in it has arrived (never past the frame being decided) and sends confirmed sets only, as before; a guest gone silent
leaves from his first missing pad, so the frames played with his predicted pads roll back without him.

**Rollback.** At the frame-end switch the module restores the newest keyframe at or before G-1
(`ff_ring_restore`; keyframes every 5 frames, 10 slots), forgets the later ones, takes the restored frame's next set
as known now and plays the frames to the frontier again with `ff_ring_resim()` set. While it is set: no pass, draw,
effect, frame copy, present, frame or pace reaches the runner (resources, pipelines and queries still do: they are
the front end's state), the mixer mirror takes no calls (`audio.c`; `ff_audio_restored` makes it again from the model
at the frontier), and frame.c prints no report lines. A resimulation longer than `HULK_COOP_RESIM_MS` (20) ms in one
tick paces a tick without drawing (the picture stays on the last frame shown) and goes on. Keyframes are taken on the
new timeline as it is played. Saves are not suppressed: a frame that saves is not predicted, and a resimulated frame
that writes writes the corrected timeline's bytes.

**Limits and throttle.** A peer never plays more than `HULK_COOP_WINDOW` (30; 150 since wroll4, section 30) frames past
the newest confirmed set: beyond that it stalls. Each peer sends its newest frame and its own advantage every 15 ms (`T_SYNC`, protocol 4);
the frame advantage over the slowest remote is GGPO's ((our lead over what it last said) - (its lead over us)) / 2,
which the latency cancels out of; while its average is over a frame the peer waits (at most 34 ms a frame,
`HULK_COOP_THROTTLE_MS`), so neither side runs ahead and pushes the other into deeper rollbacks.

**Reported once settled.** The desync check's digests (`ff_probe_digest`, every 60 frames) are taken at each frame's
end, kept by frame (the last pass's) and sent when the frame is settled; the host keeps a guest's digest that comes
before its own. coop.c's event lines (`hulk_coop_logf`) wait in the same way: a rollback drops the lines its frames
made, frames played again print nothing printed before. So the test harness's comparisons (digests, game events) see
only the confirmed timeline.

**Joins.** A later guest's snapshot holds only settled frames: while a guest wants to join nothing is predicted, and
the host writes the snapshot at the first frame end with every played frame settled, the set after it confirmed. The
guest seeds its record with the restored set (`net_seed`) and takes its first keyframe at the restored frame; the
host takes one at the first guest's snapshot. The transfer itself is wcoop3b's, untouched.

Every keyframe holds the next frame's set already applied (a frame end applies set F+1 before its switch, and a
rollback to keyframe K applies set K+1 again, which changes nothing). The first guest's snapshot is the session's first
keyframe, so the host applies the session's first set in full there (`apply_set`: G, the pads, the guest's pad port in
`SIM->pads_in`) before writing it (wdesync1). Until 2026-11-29 it set only G's words: the guest's port went in a frame
later in the first pass (and on the guest) than in a resimulation from that keyframe, so the game saw port 1 inserted
at different frames, and a misprediction within the first keyframe's 5 frames (a delay of 2-3 frames: round trips
under ~35 ms) desynced the session once the host rolled back to that keyframe and the guest did not (since wnet3's
partial sets the guest knows the host's pads and rarely rolls back there; before, it mispredicted them too and replayed
from its own first keyframe, which hid the difference). Tests join at frame 1,800 on every host (`HULK_COOP_JOIN_AT`, the host holds a join
until that frame; 0 = wherever the timing falls): unpinned, mac2 joined at ~1,800, where play3's input presses A two
frames before the guest's first mispredicted pad, and studio earlier, so the bug failed on one host only.

**Protocol 4**: `T_SYNC {frame, advantage}`; the hello refuses protocol 3 peers. The host still gathers and relays
the sets for three players (since protocol 5 it also relays each pad of an incomplete set: section 23).

**Knobs.** `HULK_COOP_ROLLBACK=0|1`, `HULK_COOP_INPUT_DELAY=0|1`, `HULK_COOP_WINDOW=N`, `HULK_COOP_THROTTLE_MS=N`,
`HULK_COOP_RESIM_MS=N`, and the test `HULK_COOP_MISPREDICT=N`: every Nth predicted frame has the remote's left stick
pushed far over, so the confirmed set always differs and the frames are played again (a HULK_NET_TEST value would
reach the refused test peers too: a test's environment goes to every peer). `HULK_COOP_LOG=2` prints each rollback
(`rollback at frame F: from frame K, N frames again in T ms (n ticks, the longest t ms)`); every peer prints
`rollback stats` (depth histogram, predicted, stalls, throttle waits) every 10 s and at the end, and
`rollbacks: ...` (frames played again, per-frame cost, deepest, slowest, ticks; presents, paces and draws withheld).

## 23. Faster joins and partial sets (wnet3, protocol 5, 2026-11-28)

Two follow-ups wroll3 left open: a join's transfer took ~14 pacer epochs on any fast path however few bytes it sent
(18.2), and with three players a guest learnt the other guest's pad only when the host's set for the frame was
complete.

**The join's slow start** (`run/app/netplay.cpp` `pump_transfer`). The first rate is 16 chunks a round trip
(the round trip the pings measured before the join; at least 1 MB/s, wcoop3b's start, and at most 8 MB/s). Each epoch
of a round trip (at least 50 ms; still until 48 chunks settled) the rate becomes twice what was actually sent in it,
which doubles it each round trip on a free path and stays honest when the sender cannot keep its rate (a loaded
machine: the pump thread oversleeps its 1 ms). The path is full when for two epochs in a row the delivery rate (the
chunks acknowledged in the epoch) stays under 70% of the lower of this and the previous epoch's send rates (the
acknowledgements trail by up to a round trip); that, or congestion by wcoop3b's rule (loss over the learnt floor +
10%), ends slow start, the rate then the highest delivery rate seen. In slow start at most 3 round trips of the
delivery rate seen (or of the first rate) are unacknowledged, so the doubling cannot put seconds of chunks in flight
before the first loss is known. After it, wcoop3b's rule as before (+25% / -25% an epoch of at least 100 ms, the loss
floor learnt the same way, the 256-chunk window), with the rate kept under twice the recent delivery rate (it decays
a fifth an epoch; never under the first rate), and the pacer's burst allowance is 25 ms of the rate instead of 4 ms
(on a loaded host a 4 ms cap held the send rate at half to two thirds of the rate).

Two things the first version showed (both on a laptop at load 80-100 and on studio running ten co-op tests at once):

- *An acknowledgement gap.* A chunk the guest gets that lies more than 256 chunks below the newest one it has (a
  resend after a burst of losses spread wider than the window) was acknowledged only once every hole below it had
  filled: the host sent it again and again, counted it lost, and the "loss" went to 98-100% with the rate at its floor
  (0.05 MB/s). The guest now starts the window of the acknowledgement such a chunk triggers at that chunk (the format
  is protocol 3's: cum, base, 256 bits; only where the guest puts the base changed).
- *A death spiral.* Clamping the rate to 1.5x the delivery rate let a sender that could not keep its rate (CPU) pull
  the rate down with its own shortfall: 63 s and 53 s joins. Twice the delivery rate, never under the first rate, and
  the 25 ms burst allowance fixed it.

**Bandwidth-limited shim.** `HULK_COOP_SHIM=...,rate=KBPS[,queue=MS]`: a bottleneck of KB/s (1 KB/s = 1 byte a ms,
28 bytes of IP and UDP header counted) with a drop-tail queue of MS (50); every datagram the peer sends waits its turn,
pads and sets included, so a join's transfer and the session's sets share the host's uplink. The join's log line
counts its datagrams (resends included) and the shim's queue drops.

**Join times** (studio, one test at a time, base = HEAD with only the shim's rate and the log line added, job 112654;
new = 112682; coop:16000:3 unless said; the two joins of each run):

| path | before | after |
|---|---|---|
| loopback | 1.49 / 1.50 s (6.8 MB/s) | 0.37 / 0.42 s (27 MB/s) |
| seed=7, delay 40, jitter 20, loss 3% | 2.13 / 2.24 s (11.4k / 13.7k datagrams) | 1.37 / 1.35 s (9.96k / 9.93k) |
| seed=11, delay 80, jitter 40, loss 8% | 5.20 / 5.43 s | 2.99 / 3.41 s |
| seed=13, delay 150, jitter 30, loss 3% | 5.55 / 5.12 s | 4.60 / 3.75 s |
| rate 1,500 KB/s, queue 60 ms, delay 20 (coop:16000; the link's own floor ~6.9 s) | 7.98 s, 13.1k datagrams, 3.2k queue drops | 7.60 s, 11.9k, 2.4k |
| rate 4,000 KB/s, queue 60 ms, delay 20, loss 1% | 3.75 / 4.68 s, 14.3k / 15.2k datagrams | 3.14 / 3.47 s, 11.6k / 13.1k |

(10.1-11.5 MB each.) On a free path the join now takes a few round trips instead of ~14 epochs; on a slow link it
fills the link with fewer resends and queue drops than before, so the faster start does not flood it. The 150 ms path
gains least: its epochs are a 330 ms round trip long, and 10 MB still takes 6-7 of them. tests/net/coop_loop.sh on the
laptop (COOP_LOOP_MB=28, quiet machine) agrees: 40 ms 2.25 -> 1.4-1.6 s, 80 ms 5.85 -> 2.95 s, 150 ms 5.1 -> 4.4 s,
600 KB/s 19.7 s either way with 1,540 queue drops instead of 3,879.

**Partial sets** (protocol 5, `T_PART`). The host sends each guest the pads of the sets after the newest complete one
as it gets them: for each frame (at most 16 a datagram) the host's mask for it now, a known bit a slot (the guest's own
slot left out) and those slots' pads, whenever a pad arrived or the host published its own (else every 15 ms), never
while a guest is joining (the frame's mask is not settled then). A guest keeps them by frame (`PartRec part[64]`) and
`best()` takes a relayed pad as that player's; a missing one is predicted from the newest pad known before the frame
(a partial set's or a complete set's). The complete set still confirms (settles) a frame: a partial one only replaces
a prediction, so a mask that changes later (a leave, a join) is a rollback like any misprediction, never a desync.
`HULK_COOP_PARTIAL=0` (every peer) turns it off for A/B runs in one build; the rollback stats line counts the pads a
guest learnt from partial sets.

What it changes (rollback stats, `HULK_COOP_MISPREDICT` spoils every Nth predicted frame's remote pads, all of them):

| run | guest 1: rollbacks, frames played again, depth | guest 2 |
|---|---|---|
| Metal coop:9000:3 paced, 40/20/3, MISPREDICT=7, partial (112689) | 1,552, 9,006; 1: 126, 3-4: 903, 5-8: 493 | 628, 2,014; 1: 487, 2: 140 |
| the same, HULK_COOP_PARTIAL=0 (112690) | 1,102, 7,510; 3-4: 599, 5-8: 495 | 493, 2,766; 3-4: 489 |
| null coop:16000:3, MISPREDICT=5: base (112706) / partial (112707) / off (112708) | 2,238 / 1,658 / 2,349; 16,930 / 14,332 / 16,923 | 1,727 / 1,383 / 1,774; 12,929 / 11,296 / 12,979 |
| null, 80/40/8 + MISPREDICT=5: base (112709) / partial (112710) / off (112711) | 1,869 / 2,553 / 1,777; 51,472 / 53,050 / 49,170 | 1,387 / 2,221 / 1,438; 38,636 / 46,519 / 39,987 |

Repeats of the paced run (112701-112704: partial / off / partial / off): guest 1 1,570 / 1,098 / 1,559 / 1,100
rollbacks, 8,511 / 7,299 / 9,225 / 6,456 frames played again; guest 2 674 / 492 / 677 / 497, 2,391 / 2,779 / 2,272 /
2,883, depth 1-2 with partial sets, 3-4 without. With `HULK_COOP_MISPREDICT_APART=1` (each remote slot spoilt at its
own frames, as independent players would; build 112718):

| paced Metal coop:9000:3, 40/20/3, MISPREDICT=7 APART | host | guest 1 | guest 2 |
|---|---|---|---|
| partial (112727) | 1,549, 6,024 frames | 1,543, 8,513; depth 1-2: 262, 3-4: 815, 5-8: 454 | 953, 3,700; 1-2: 920, 3-4: 33 |
| off (112728) | 1,577, 7,302 | 1,438, 9,156; 3-4: 874, 5-8: 550 | 981, 5,537; 3-4: 973 |

A guest learns the host's pad and the other guest's one hop after the host has each, so a misprediction is corrected
sooner and the rollback is shallower (guest 2 of the paced run: depth 1-2 instead of 3-4, 27% fewer frames played
again; the null run without a shim: 13-15% fewer). The count of rollbacks can rise: a frame whose predictions for both
remote slots were wrong is corrected twice, once as each pad arrives (MISPREDICT spoils every remote slot of a frame at
once, which real players rarely do). In the unpaced null-renderer runs at 80 ms every guest runs the whole window
ahead, so depth is the window's whatever arrives when, and the second correction only adds rollbacks (+8-16% frames
played again there). Without MISPREDICT the scripted pads change rarely and the counts are the same either way
(10-15 rollbacks a peer per run). All hashes equal and no DESYNC in every run.

## 24. The same weather on every peer (wweather2, 2026-11-28)

The app's Weather (wrain1, docs/weather.md) is picture only, but co-op players should see the same rain. Its schedule
depends on four things, and each now reaches every peer:

- **The Weather row**: a port setting, so it travels with the host's settings line (section 18).
- **The location**: game state (gfx/weather.c reads it at each present).
- **The clock**: the game's virtual clock `SIM->clock` (gfx/weather.c sends it as gfx_quality word 0x10f at each
  present). It is game state, so every peer has the same at the same frame; a rollback's resimulated frames present
  nothing, so a present always sees the frontier's clock (no doubled or skipped time); free play paces it to real time
  (two fields a gameplay update). The model's time follows it, smoothed between updates by the display clock (a 5%
  pull a present, set outright past a second's difference).
- **The seed**: drawn at the host's launch. make_package appends an `HKW1` block (the magic and the seed, 8 bytes)
  after the snapshot; open_package reads it only when present (an older package still opens: the guest keeps its own
  seed), and the guest takes it when it restores the state (`hulk_app_weather_session_seed`). No protocol change (peers
  must share the build anyway). A later guest gets the same seed.

The model's state (rain, wetness, puddles, clouds) is stepped on a quarter-second grid of that clock from a point
where it is known exactly (docs/weather.md), so a guest that joins late gets the host's state at once, not after
minutes of converging. Nothing of it is game state: not in the snapshot's game regions, the ring, the game hash or
`ff_probe_digest`. Test knobs: `HULK_WEATHER_SHOT=S,...` (a shot at the first present whose game clock reaches S: the
same frame on every peer) and `HULK_COOP_TEST_VIEW=k` (a guest's picture follows Hulk k). coop_loop.sh checks that
every guest of the toy takes the host's seed.

## 25. The minimap in co-op (wmap1, 2026-12-01)

Two reports from a guest: the minimap turned with the host's camera, and the other player had no blip. The HUD's map
(`CHudMap`, drawn by `Marker::FUN_000c8850` 0x000c8850 from `HUDOverlay`'s render) reads the logic view's forward row
(the game camera, the main actor's), is centred by 0x000c9810 on the "hulk" mark (0x000c9720 stores the centre in +0x38 /
+0x3c) and draws one Hulk icon, the shots' id 0 (the shot table is at +0x258: 128 entries of 0x40 bytes, the icon's map
point at +0x10, its heading at +0x18). All of it is the main actor's, so every peer's map followed the host.

`gfx/minimap.c` (an entry hook on 0x000c8850, picture only, host state): while the original draws, in a session
(`hulk_wasm_coop_map_info`, coop.c: the Hulks up, the local one, his camera's forward row) the logic view's forward row is
this peer's own camera, the map's centre is his Hulk (0x000c9720), the id-0 icon is his (position by 0x000c9460, heading
as 0x000c9810 builds it: facing 0x00035550 turned by 0x0022bab0(4.712389)), and each other Hulk gets one more id-0 shot in
a free slot. Everything is put back byte for byte when the draw returns (game memory is the original's at every other
moment, so snapshots, hashes and rollbacks see nothing). The extra icons are tinted (player 0 pink, 1 purple, 2 orange; a
peer's own icon keeps the game's green): a site hook on the heading matrix call (0x0022cd50, once per id-0 icon, in shot
order) names the icon about to be drawn, a second on 0x00293d00 (the position call before every icon) takes the tint off
again so the icons drawn after id 0 (the shot order ends 2, 0, 1) stay green or red. `gfx.c` passes each packet drawn
while the map is, at prepare and at submit, through `minimap_pkt.cpp`: the icon is an unlit quad (combiner
`c4.0.2a4.0.2r1`: texture x diffuse, a green ring round a black glyph), and the packet gets a second stage in the generic
combiner (frag[8] / frag[9]: D3D op 10, subtract, the texture factor minus the current colour, `forceGeneric`; the
factor in frag[3]): fill and glyph come out as the tint, the ring as its saturated form, the rim black. A partner at the
map's edge sits on the rim, as the game's own off-map icons do. Faithful runs and a session of one never take the hook's
path. `HULK_MAP_LOG=1|2` (every 300th frame: the draw's players; 2 the icons' packets), `HULK_MAP_OFF=1` (the original's map).

Tests (Metal, play3 replay with `HULK_SETTINGS=remastered=1,developer=1,dev_coop_local=2 HULK_COOP_FROM=38000`, shots at
38,500..44,000; the guest's camera stays where it spawned while the host's follows the recording, so the maps differ):
view 1 with the change (job 115492), view 0 (115495), view 1 with `HULK_MAP_OFF=1` as the control (115494). The control
rotates with the host and is centred on him; with the change the view-1 map turns with the guest's camera and is centred
on the grey Hulk, a pink blip is the host, and the host's own view shows a purple blip for player 1. play3 to 60,000
against a control build (115496): records identical (115503). Not seen on an online session: the new game's tutorial has
no minimap (`coop:9000:2` with Metal peers, 115497, drew none, and failed on "Hulk not spawned", unrelated to the map).

## 26. Known issues and audit results (waudit1, 2026-12-02)

A code audit of coop.c, netplay.c, skins.c, run/app/netplay.cpp and the join path, plus two play3 / free-run Metal and
null-renderer checks (jobs 115540, 115554-115558; dev co-op `dev_coop_local=2`, `HULK_COOP_LOG=2`, which now also prints the
host's health and, in the 600-frame rules line, how often an enemy picked the host or a guest as its target). Fixed in the
same lane (commit "wasm co-op audit"): a guest's join allocation was sized by the packet (`T_SNAP` total, the package's raw
size: up to 4 GB; now capped at 1 GiB, `kMaxJoinBytes`); a guest whose snapshot did not read kept the throwaway save folder
and the host's settings for the session (now put back); a host whose first join snapshot failed left the guest's pad, skin
requests and mask in game state (now cleared); `hulk_wasm_coop_pose_skin` read low memory when a PolySkin had no bone list.

**What happens today (tests, not guesses).**

| question | result |
|---|---|
| Do enemies target the guest? | Yes, when they choose a target: `AcquireTargetCondition` picks the nearest living Hulk (play3 38,000-44,000 with the guest 10-25 units out: one enemy took player 1's target, 0x0245a920 at 40,375; the guest then lost health to enemies, 1,350 to 992, and was killed and respawned 150 frames later). Most enemies in play3 already had a target (the host's) when the guest arrived: the condition only runs for an enemy with none (`+0x328`), so 11,442 calls gave 2 host picks and 1 guest pick. An enemy engaged with the host stays on him even if the guest is nearer (the game's own hysteresis). Not tested: a fresh enemy next to the guest at a rollback (the hook reads only game state, so it replays the same). |
| Do the Hulks hurt each other? | No damage observed. The guest mashed punch and kick (X, Y, B) at 1.2 units from an idle host for 2,600 frames in the tutorial (no enemies): neither health moved (job 115558; the spread teleports the guest next to him every 48 updates, so some swings connected or auto-aimed, not proven). The host's ground pounds, thrown tanks and shockwaves in play3 with the guest within 10 units took no health from the guest beyond what enemies did (job 115555: the drops line up with enemy fire, the host's at the same time). The explosion's and the charge sprint's friendly-fire tests are by team (`+0x11c` -> `+0x1b0`, both Hulks are team `player`). So no partner-damage filter was added: the game's own team rules already protect partners for punches, explosions and the sprint. Thrown cars and props hitting a partner were not isolated; if one hurts, filter it in the damage path under co-op only. |

**Open (not fixed), by severity.**

- **High-ish (visible).** The HUD (health, rage, score, combo, mission text), rumble and the audio listener follow the main
  actor on every peer: a guest sees the host's bars (the minimap and Spatial Audio follow the local Hulk). Needs the HUD's
  read of the main actor swapped per peer, which is game state in the overlay objects: do it by drawing the HUD from the
  local player's numbers in the runner (picture only), never by swapping the main actor in the simulation. (whud1: the
  health and rage gauge is each peer's own, section 27; score, combo and mission text are shared by design.)
- **Medium.** Scripts and AI conditions that read the main actor directly (about 76 functions, section 6.1: attack tokens,
  `am_UpdateKnownPlayerPos`, position and distance queries, "the Hulk is in the zone" triggers, `am_SetActorPosition`
  teleports) mean the host only. (Since wchal1 (31) a scripted move takes the partners along; since wtrig1 (32) the
  volume, distance, carried-prop, target and known-place bindings answer for either Hulk in remastered co-op; what is
  left is listed there.) A trigger only the guest can reach does not fire; a scripted warp moves the host and the guest
  stays until the 300-unit leash puts him back; a cutscene takes the guest's control (slot -1) and leaves him standing
  where he was, outside the shot. The leash and the fall rule bound it; a mission that needs both Hulks at one place needs
  section 9.2 (a)/(c) per mission.
- **Medium.** The host's death is the mission fail for everyone (the original path); only a guest's death is a respawn
  (5 s down and 5 s without damage to the host, or 30 s; no revive; section 8.2's rest is not built). Since waudit2 a
  respawned guest is invulnerable for 3 s (the game's own counters, CCharacter +0x114 and +0x1b1c as CInvulnerableAction
  raises them; game state, so rollback and joins carry it): job 115580 logs counters 1,1 at the respawn and 0,0 91 frames
  later; no hit landed in that window, so that the counters stop damage is by the action's use, not seen. A guest respawns
  with the spawner's defaults (full health).
- **Fixed (waudit2).** `coop.c` pose saves now hold 4,096 poses / 8 MB (was 512 / 4 MB) and a save that does not fit prints
  `hulk: coop: WARNING frame F: N pose saves did not fit ...` always (every 300 frames at most). `HULK_COOP_POSE_CAP=N` forces
  a small table: `coop:5000:2` with `HULK_COOP_POSE_CAP=1` warns on both peers and fails (job 115581); without it passes
  with no warning (115585).
- **Low.** `session_end` leaves pad ports 1 and 2 reported as inserted; the join snapshot is trusted (a malicious host
  can set any game memory of a guest, inside the wasm sandbox) and every datagram after the hello is unauthenticated beyond
  ICE; a package file name is checked for `..` and a leading `/` only. libm's `atan2f`/`sinf`/`cosf`/`tanf` in coop.c are
  the module's own (emscripten's musl, linked into the wasm), so arm64 and x86-64 agree; not re-checked import by import.
- **Not tested here.** Missions and cutscenes with a guest (the tutorial and play3 only); free roam from a save past
  chapter 1; a rollback landing on a guest's down or respawn; throwables aimed at a partner; a guest leaving mid-mission.

**waudit2 status of the follow-up items.** (3) invulnerability after a respawn and (4) the pose table: done and tested above.
(1) The guest's own HUD, rumble and audio listener: not done. The HUD is driven by the game's Lua (60 `hud_*` bindings; the
overlay objects hold the values in game state), so a picture-only version needs a second, per-peer HUD pass the runner draws
from the local Hulk's numbers while the shared overlay state stays untouched; swapping the main actor inside the simulation
would desync. (2) A thrown car or prop hitting the partner: not tested (no scripted throw at a partner exists and the damage
path of a thrown prop on a character is not traced), so no filter was added.

**wguest1 status (2026-12-03), what landed and what did not.**

- **Landed: the host's down.** `coop.c` (`hulk_wasm_coop_host_down`, called first by combat.c's SetHealth hook 0x0003b1c0):
  in a session, the main actor's health falling to 0 or less while a partner is up is held at 30% of the maximum (a health of
  5% or less freezes the tutorial's updates, also without co-op; 30% does not), the invulnerability counters are raised, enemies
  stop choosing him (`ffh_hulk_app_coop_acquire`) and his input block is zeroed after the controller agent. A partner within
  8 units for 2 s revives him at half health with 3 s of invulnerability; after 20 s, or when no partner is up, the original's
  death runs (SetHealth 0). Game state in `hulk_game_state`, so joins and rollbacks carry it. Script and fall kills (0x28840,
  y < -50) do not come through SetHealth and still fail the mission. `HULK_COOP_HD=0` turns it off; tests:
  `HULK_COOP_TEST_HOSTDOWN=F`, `HULK_COOP_HD_RADIUS`, `HULK_COOP_HD_WINDOW`, `HULK_COOP_TEST_EXPECT=expire` (jobs 115696 revive,
  115697 expiry; coop:5000:2). No on-screen "downed" text (no text overlay exists): log lines only.
- **Landed: the soft leash.** From 80% of the leash an extra Hulk is moved towards the host by up to 1.2 units an update (only
  in a resident room), his own pad gets a short tug (rumble.c `hulk_wasm_rumble_leash`), and the hard put-back at 300 stays as
  the backstop. Test: `HULK_COOP_TEST_LEASH=1 HULK_COOP_LEASH=60 HULK_COOP_SPREAD=55:48` expects a "pulled back" line and no
  "put back (leash)" (job 115671). No edge-of-screen text indicator.
- **Already true, now stated:** rumble is per peer (rumble.c `pad_of`: only the peer's own Hulk reaches its pad); Spatial Audio's
  listener follows the local Hulk (section 25 and `hulk_wasm_coop_listen_xform`). The non-spatial mix was not changed.
**wguest2 status (2026-12-03): the status overlay, the resync and the guest's own bar.**

- **Landed: the status overlay** (`run/app/statusov.cpp`, an rm pass, order 2004; picture only, remastered sessions only, never in
  a replay: a replay has no session). Two images in new sink overlay slots 4 and 5 (bgfx_sink.cpp, app builds only), made
  again only when their text changes: a banner at the top (one line a message: a coloured stripe, the 5x7 font in whole
  pixels) and a panel at the bottom left. Messages: "Waiting for host" (a guest outside gameplay for 90 frame ends: the pause
  menu, loads, Mission Success; the module's `how` bit 0 of `net_step`), "Too far from the host - move closer" (the leash's
  soft zone, `g_co.tether` of this peer's own Hulk), "Partner dropped" (host: a guest left the set), "Host left - playing on
  alone", "Out of sync - rejoin to resync" (resync off), "Partner out of sync - resyncing" / "Out of sync - getting a fresh
  game from the host" / "Back in sync", and "report sent: ID". The module hands the runner its notes in bytes 18..29 of the
  pad buffer it already passes to `hulk_net_frame` (flags, the local Hulk's health and maximum: no new import); netplay.cpp
  feeds `hulk_status_notice/flags/vitals`. `HULK_STATUS_SHOW=N` draws them without a session (bits: waiting, leash, dropped,
  out of sync, report, panel at 60%, panel down); Metal shot, job 115730.
- **Landed: a guest's own health bar.** The bottom-left panel ("YOU", a bar, "YOU - DOWN") reads the local view's Hulk
  (`hulk_wasm_coop_local_vitals`: CCharacter +0x1b0c health, +0x1b10 maximum, game state read only). The game's own HUD
  still shows the host's bars: it is not replaced, and rage, score, combo and mission text are not mirrored for the guest
  (the rage meter's field was not traced). (Superseded by whud1, section 27: the game's HUD shows the guest's own health
  and rage, and the panel shows the host's.)
- **Landed: the resync.** On a hash mismatch the host (`compare_hash`) no longer drops the guest: it sends `T_DESYNC` with a
  flag byte and puts that peer back to `P_WANT_JOIN` (out of the set from the next frame: its Hulk goes, as when a player
  leaves; `start`, `in_u` and the transfer cleared); the next frame end prepares a join snapshot for it as for a later guest
  (`host_ready` clears `left`). The guest (`handle`) asks for it: its next frame end (`step`) ends the old session, clears
  its set, pad and hash rings and plays on alone until the host's package arrives over the same connection (`net_frame`
  returns the restore command as at a join); it is restored, seeds the set and says "Back in sync". The module keeps the
  first own-state snapshot (`g_own_ok`) so Leave Game still returns to the guest's own game. `HULK_COOP_RESYNC=0` restores
  the old behaviour (the guest leaves; the wexit1 drop test sets it). `HULK_COOP_FORCE_DESYNC` now fails only guest 1's check.
  Test: `coop:5000:2 --test-env HULK_COOP_TEST_RESYNC=1` (forced at 2,400): the guest asked, the host sent, restored at
  2,403, every hash before the drop and from 300 frames after the restore equals the host's, rc 0 (job 115734; the first
  try, 115727, ran with `HULK_COOP_LOG=1`, which hides the hash lines the test reads). Not tested: a resync beside a
  playing guest 2, or during a mission.
- **Landing bar.** play3:30000 job 115726: records identical to control 115720; coop:9000:2 job 115728 and coop:9000:3 job
  115729 pass (no DESYNC, every hash equal, game events the same).

- **Desync/drop:** a dropped or desynced guest plays on alone and can leave to the front end (wexit1's `HULK_COOP_TEST_DROPEXIT`);
  a silent peer times out after 10 s. A resync from the host was not built (a re-join would need a fresh slot key and a new
  snapshot); the guest has no on-screen notice either.
- **Not landed:** the guest's own HUD (still section 27's findings), "Waiting for host" on Mission Success / pause screens and
  a guest vote (no text overlay and no protocol message for it), the resync offer.

**wsnd1 (2026-12-07): a guest's hits made no sound.** User report (online co-op, Linux guest, cf40741): hitting things as
the guest made no sound on his screen. Measured (coop:7600:2, the guest punching near the host, then 55 and 75 units away,
a voice log of every DirectSound Play with its emitter's place, jobs 115801-115822): on both peers 714 voices started at the
host's Hulk and none at the guest's, near or far. The cause is the simulation's voice manager (CSoundVoiceManager): each
sound object's distance is measured from the "hulk" object (the main actor, 0x001f42d0), the voice update 0x001f5c20
sorts by it and starts a voice only under the type's distance (0x004c7e10: 5000, 200, 100, 75, 50, 25 for types 1..6) and
while the type's count lasts (0x004c7dfc: 2, 12, 10, 10, 10, 1). Every Hulk's object is type 1 (the "hulk" template,
0x001ed320), so the host's two voices held type 1's whole count and the guest's object never got one (2 bindings
requested, 0 voices at 6.9 units); props and debris near a far guest lost type 5's 50 units and count to those near the
host; and footsteps (0x001ed0b0) run for the main actor only. Fix (coop.c, entry hooks, game state, every peer alike; one
Hulk passes straight through): an object's distance is to the nearest Hulk; during the voice update type 1's count is the
original's times the Hulks in play; footsteps for every Hulk. The guest's own voices then started at his place on both
peers, near and 82 units away (115835: 66 / 59 / 84 in the near, middle and far phases), and his steps while walking (110,
before 0, 115843). The mix: the game's volumes are the host camera's (game state), so a guest 85 units away still heard his
blows at -38 to -100 dB; the guest's runner now makes each positional voice's power from his own camera (docs/audio.md
"Co-op"; -9 dB there). Gates (app build 115864, control 115863 at HEAD): play3:30000 records identical to the control's (gate
0, 115867); coop:9000:2, coop-sprint:9000:2 (115864), coop-sprint:12000:3 (115868; its first run, in 115864, had guest 2
never join and the wrong-peer-key peer refused as "repeated request", a harness timing failure, no desync) and coop:4000:2
with `HULK_COOP_MISPREDICT=7` (115870): every tag agreeing. Local views 0 / 1 in a play3 replay with `dev_coop_local=2
HULK_COOP_FROM=38000` to 44,000: the two records part at 38,372 (rng, then hulk), and HEAD's do at the same frames (115879 /
115880), so that check is not view-identical in this setup today (open); the candidate's view-0 records differ from HEAD's
in the sound and particle tags only, from 37,953 (the extra Hulk's sounds), every gameplay tag equal (115871).
Open: whether the host hears the guest (his mix is his own camera's; the guest's voices now start on every peer, so a host
near enough hears them); the reverb send and centre / LFE of a guest's voices stay the host camera's.

### 26.1 Falling through the floor, and the ambients' blocks (wfall1, 2026-12-08)

**Field report (user, 2026-12-07, online co-op, cf40741):** on an open street the host's Hulk fell through the floor on
the host's own screen (Android host, Bazzite guest over a TURN relay, ~1,650 rollbacks mostly depth 2, 16 stalls), then
moved and jumped as if in water. No DESYNC, no report. **Not reproduced.** Tried on the dev co-op (`dev_coop_local=2`)
and in sessions: play3 from 13,000 / 14,000 / 15,000 / 38,000 with the second Hulk spread 200-310 units (soft leash and
streaming logs; 116022-116025, 116057, 116070-116082, 116097-116098, 116119-116126, 116129-116144), coop / coop-sprint
with `HULK_COOP_MISPREDICT=5`, also spread 250 (116101/116102, 116116/116117, 116127/116128), the bot soaks
116015/116016. The main actor's room was always resident (the detector below never fired).

- **What "as if in water" is.** A Hulk with no ground under him sinks to about 6 units below a water surface and leaps
  out again on a ~107-frame cycle. Seen often: the second Hulk (put there by the developer's spread and the leash) and
  once the main actor (116057, frame 29,281: 16.6 -> -16.0 at (-1550.8, -643.8), room 276) settle at y -16 under the
  city's sea plane (y -10, docs/water.md: one plane under the whole city), and at y -31 in the outskirts' river (surface
  y -25.2; 116071/116073). Those spots are water in the original too: in a faithful play3 run with the main actor
  nearby and the rooms resident, the ground query finds nothing there (116118, debug hook: (-1550.8, -643.8),
  (-1541.5, -589.4), (-1576.2, -569.4) in room 276, (-1706.8, -712.9) in room 337). Since the sea plane lies under every
  street, a Hulk whose street has no collision would drop to y -16 and behave exactly like this: the report reads as the
  host's game finding no street under him (the room not resident, or its data gone), not a position glitch. The host
  is the main actor, whose rooms are the game's own; co-op streaming (section 19) evicts only rooms marked as wanted for
  an extra Hulk.
- **Detectors (always on, "hulk: floor:" log lines, so in co-op reports' logs):** coop.c's floor watch's `FALL END` line
  now gives the ground under the Hulk, looked for from where the fall began and from 60 above (`ground A / B`, `none`
  when nothing is there, `BELOW GROUND` when the first finds a surface more than 2 above where he stopped). A bridge or
  bank over water also counts there: the three `BELOW GROUND` lines in 116071/116073 are the second Hulk in the river
  under a surface at y 0. stream.c logs `WARNING ... the main actor's room N is not resident` when the room the main
  actor stands in has not been resident for 15 updates (then every 300). It never fired.
- **Not landed, for lack of evidence:** clearing "ours" for rooms of the main actor's set (a room an extra Hulk asked for
  first, later wanted by the game too, stays a cap victim while the extra still wants it; old and new rules gave
  identical records in four runs, 116070-116073), and holding forced unloads while a load is in flight (did not change
  the crash below, 116097).
- **A streaming crash (fixed, wstream3, gfx/stream.c).** play3 + the developer's second Hulk spread from 13,000
  crashed in the stream pump's load completion 0x00207410 (spread 250 ~16,770 through 0x00204f00, "indirect call to
  0x5f746400"; spread 210 / 240 ~28,600 through `n->slot->FUN_00266220`; 116070, 116129, 116122). Gone with
  `HULK_COOP_STREAM=0` (116098). Three causes, all in the co-op streaming rules (section 19), none in tree source:
  - *A load started with all 20 room slots held.* The pump completes a load and starts the next wanted room's load in
    the same update (0x002089f0: 0x00207410 then 0x00207850 -> 0x00207580), and 0x00207580 takes the first slot with
    +4 clear without checking there is one: with none it writes the room's name through the null slot (low memory,
    hence the odd call targets) and its completion's lookup by name (0x00204540) finds nothing. The caps keep the
    rooms holding or wanting a slot (states 1, 2, 3) to 20, but wstream1's cap loop gave up whenever a load was in
    flight and the next victim was a wanted room (`break`), leaving 22 (debug hooks, 116152: room 245's load at 16,903
    with 20 slots active, "DONE dt_night_r245 slot -1"). Now the room being loaded (state 2 and holding its named
    slot) is skipped and every other wanted room of ours is dropped even while a load is in flight, so the caps hold
    whenever an apply returns. An entry hook on 0x00207580 (`ffh_hulk_app_stream_load`) also makes an asynchronous load
    of a room whose district is resident wait an update when no room slot is free, while co-op Hulks stream (log
    `hulk: stream: WARNING ... waits`; never seen in the runs below).
  - *A district freed under a load in flight.* A room load keeps its district's inventory (district slot +0x38) as
    its parent (0x00207580's `ref`), even after the main actor's transition cancelled it (0xaf0 busy, room state 0);
    the completion disposes the stream through it (0x00263e90 -> 0x000382a0 -> 0x00266900). A forced unload of the
    district's last room (0x00207080 -> 0x00205860) freed the district while room 370's cancelled load was in flight:
    a pure call on the destroyed inventory at 28,609 (spread 240; lldb on 116175's app, debug log 116190). The game
    itself unloads only after the completion. Now, while a load is in flight, the caps never unload a district's last
    room.
  - *A room of the main actor's set unloaded for good* (the field fall's path, below). A room an extra Hulk asked for
    first is "ours"; when the main actor's transition then loaded it (state 3 -> 1) it stayed ours, and the caps
    unloaded it as the least wanted. No later transition of his loads it again while he stays among the rooms whose
    sets hold it: a transition into a room lists only the rooms its set adds (the location's table: 279 -> 278 loads
    246 276 337 338, never 278; 248 / 277 / 307 / 308 / 309 -> 278 likewise, 116174). In the old rules at spread 210
    room 278 (downtown, centre (-1480.9, 53.9, -877.5)) was unloaded at 16,183 (state 1, ours), asked for again for
    the extra Hulk and dropped, and stayed out of the main actor's set (anchors 280, then 310) from ~16,300 for 12,000+
    updates until the crash (debug hole detector, 116173); with the new
    rules no room of his set is out for 30 updates in the same run (116172). Now the entry's loads stop being ours
    after each transition. Also after a transition the set the rules protect is the entry's to-room's: the anchor
    +0x59c moves only after 0x00208040 -> 0x00207a00 returns (0x00208920), so the old rules used the room he left.
- **The field fall: a path, not reproduced.** The third cause above is a way to "a street with no collision under the
  host's Hulk": if the main actor had walked into room 278 it would have stayed unloaded (state 0) under him, and he
  would drop to the sea plane (y -10) and bob as reported. In these runs he never walked into such a room (the main
  actor's-room detector never fired), so the field report is not reproduced; the crash's own null-slot writes could
  also corrupt low memory in a field session. Both are closed now.
- **Checks (app build 116191, control 116171 = HEAD ed60f4117):** play3:30000 records identical (116191, gate 0); views
  0 / 1 identical from 0 to 30,000 (116192/116193) and with spread 210 from 13,000 (116194/116195); every spread from 200
  to 310 in steps of 10 from 13,000 runs to 30,000 (116194-116206; 210, 240 and 250 crashed before), spread 250 from
  15,000 to 30,000 and from 38,000 to 45,000 (116207/116208), with no `hulk: stream:` or `hulk: floor:` warning;
  coop:12000:2 with MISPREDICT=5 (116209) and coop-sprint:24000:3 with MISPREDICT=5 and `HULK_COOP_TAGS=1` (116210)
  agree throughout.
- **The ambients' blocks (fixed, coop.c `amb_prune`, an entry hook on CAmbientsManager's update 0x00080b70; wdesync6's
  open NaN trap).** The ambient manager keeps pedestrians and traffic for seven city blocks around the main actor (block
  keys at +0x1920 + 0x3f0 g, rewritten by 0x0007da70 from the stream pump 0x002089f0, before the update). When a block
  leaves, 0x0007da70 itself removes the vehicles of blocks no longer kept (0x0007b880), but not the pedestrians: those go
  by their distance to the main actor first. A pedestrian remembers its block (+0xbc) and the game looks it up without
  checking (0x0007a200 -> -1): the walk 0x0007bf80 then takes its next waypoint from block -1 and the removal
  0x0007b3e0 drops counts there. With the multi-Hulk rules' nearest-Hulk distance a pedestrian near a guest outlived
  its block: play3 + the second Hulk from 13,000 walked one to a garbage waypoint, its CAnimState transform went NaN
  (0x7febab2b) and FUN_0022ca90's NaN contract trapped (traced with entry hooks and an lldb watchpoint: 0x0007bf80+692
  stores the waypoint into the vdc at +0xdc, then 0x00081b20's orientation and root motion). A real co-op bug, not a
  replay artifact: the block keys come from the game's own streaming. Now, while co-op Hulks exist, a pedestrian whose
  block is gone is removed before the update, as 0x0007da70 removes vehicles (block word cleared first; never-despawn
  ones, +0x28 bit 8, left), on every peer alike (game state only). A pedestrian near a guest but outside the main actor's
  seven blocks now vanishes. `HULK_COOP_AMBPRUNE=0` turns it off (A/B). With contracts on (the default, pre.h) the NaN
  trapped in the field too: a crash, not the fall. Not yet seen firing in an online session (none of the session tests
  above removed one), so untested under rollback; it reads and writes game state only.
- **Checks (app build 116099, control 116059 at HEAD 3c8ac5139):** play3:30000 records identical (116100, gate 0); the
  trap's setup runs on from 13,000 / 15,000 (116109 / 116111; 14 / 12 removals) and traps at 15,870 with the fix off
  (116110); views 0 / 1 identical from 0 to 30,000 (116103/116106), from 14,000 to 21,000, past the old trap
  (116104/116107), spread 200 (116105/116108) and from 38,000 to 45,000 (116112/116113); coop:12000:2 with
  `HULK_COOP_MISPREDICT=5` (116116) and coop-sprint:24000:3 with MISPREDICT=5 and `HULK_COOP_TAGS=1` (116117) agree
  throughout; with `HULK_COOP_LOG=1` (the new ground queries live) and with spread 250 no desync either
  (116101/116102, 116127/116128), though with the log on the harness counts 0 hashes and fails its verdict, as it does
  on HEAD (116114).
- **More room slots (wslots1).** With scaled heaps the manager has 40 room slots (section 19 "Streaming"), so the
  evictions under slot pressure that led to wstream3's holes in the main actor's set are much rarer: in the walk test
  from 13,000 the second Hulk was never put back by the streaming (17 times with 20 slots; 116338).
- **Next, for the fall:** a field log or co-op report with the floor lines from a build with wstream3's rules; failing
  that, the report could carry each Hulk's place, room and room state and the ground query's hit every few seconds.

## 27. Partner damage filter and the guest's HUD (waudit3, 2026-12-02)

- **Thrown props and any other damage between Hulks.** The smart prop's collision with a character (0x001da540) calls the
  damage wrapper 0x00043ae0 with the prop's instigator (+0x1fc), which reaches the damage entry 0x00043350 (this: the
  victim; second argument a Target, kind +0xc == 1, unit +8: the attacker). Both are entry-hooked (`coop_dmg`,
  `coop_dmg2`, coop.c): in a session, a damage whose victim is one Hulk of the session and whose attacker (the word, or a
  Target's unit) is another Hulk is not applied (log line "a Hulk's damage to his partner ignored"; the session's own
  respawn and a Hulk hitting himself are untouched). `HULK_COOP_FF=1` turns it off for tests. Outside a session the
  hooks pass straight through (play3 records identical to the control, job 115619 against 115525). Seen working in
  play3 co-op (job 115612: two prop hits on the partner ignored). Not shown: a hand-staged thrown-car hit, and the
  filter has no test that fails without it (the test knob that called 0x00043350 from the module bypassed the hook, so it
  was dropped).
- **The guest's own HUD: not landed.** The HUD (HUDOverlay::vfunc_3 0x000d0240 update, vfunc_4 0x000d05f0 draw) follows
  the main actor (+0x14). A picture-only pass that retargets it to the local Hulk for the draw and puts every written
  byte back is possible in principle (the health update alone writes 193 bytes in 8 ranges, the whole update 283 in 12,
  pure3d controller state included), but the spike did not give a clean picture: with the whole update retargeted the
  health bar rendered broken (jumbled segment at the top of its frame) and the save/restore check found writes outside
  the ranges (HUD screen-space globals near 0x004dde78, controller blocks beside the ranges). The spike was removed;
  the guest still sees the host's health, rage and score. Rumble and the audio listener were not touched.

  **Why the spike failed, and the smallest game-state change (wguest2).** HUDOverlay (0x000d0240 update, 0x000d05f0 draw)
  is a set of game objects, not a view: it keeps its own tweened copies of the numbers (health `f154/f158/f174/f178`, the
  ghost bar `f18c..f194`, timers, `lastValue`, `b0/b4`) in the heap that every peer hashes and the ring saves, and it reads
  the main actor from `parent->target->ref` and `+0x14`. Retargeting the read for one draw also moves those tweens (they
  step toward the new number, `FUN_000cb7d0` by `dt * 100`), so the bar drawn depends on when it was last retargeted, and the
  update's other writes (screen-space globals near 0x004dde78, controller blocks) are shared with the host's draw; putting
  every byte back needs the full write set, which the spike never closed. The smallest change that makes a per-peer HUD
  real is to keep the HUD overlay's per-frame state (one HUDOverlay's block and the globals it writes) out of the hash, the
  snapshot and the ring as per-peer host state, rebuilt each frame from the local Hulk, so game state no longer holds a
  number only one peer reads. Until then a guest's own bar is the runner's panel (section 26).

  **Landed: each player's own gauge (whud1, 2026-12-07).** The guest's real HUD shows his own health bar, ghost (damage)
  bar and rage segments in their normal place. The actor-dependent part of the HUD is small: the gauge's update
  `FUN_000cbc40` (called from vfunc_3) and its draw `FUN_000cc7e0` (from vfunc_4) are the only code that reads HUDOverlay
  +0x14 (health +0x1b0c, `FUN_00036090`, the rage mode +0x1b28, the range `FUN_000360b0` and the thresholds); the score
  (`lastValue` from the timer), the boss bar (`FUN_000cf4b0`, by names), the button hint and the screen-space globals
  (from 0x4de600/604 only) are the same on every peer and stay untouched. `gfx/hud_coop.c`: an entry hook on 0x000cbc40
  and a site hook on vfunc_4's call of 0x000cc7e0 put this peer's own Hulk in +0x14 for the call and the word back right
  after (coop.c `hulk_wasm_coop_hud_actor`: the local view's extra Hulk while his actor is in the level, down or dying
  included, so the bar empties; once his Hulk is removed and until it is made again the update is skipped, the gauge holds,
  and the draw reads the main actor's range; before his Hulk is first made, the main actor's gauge as before). vfunc_3's counted reference (`FUN_00025960` on `parent->target->ref`) never sees the swap,
  so no character reference count moves (that would move frees and the heap). The host (view 0), faithful runs and
  replays pass straight through; `HULK_HUD_COOP_OFF=1` is the control, `HULK_HUD_COOP_LOG=N` prints the gauge.

  *Not the exclusion the earlier note proposed, and why.* The gauge's bytes (HUDOverlay +0x14c..+0x1a4, the alpha flag
  0x004dde78, the gauge parts' frame state in the lists at +0x168 / +0x19c) stay in game memory and simply differ between
  peers, which is safe because nothing of the simulation reads them: (1) an XBE scan of every instruction touching
  HUDOverlay +0x14c..+0x1a0 finds only the HUD's own constructor 0x000d1720, set-up 0x000d2c30 / 0x000d3170, teardown
  0x000cb870, vfunc_3 and the two gauge functions (FEBackground's hits are another class); 0x004dde78 is referenced only
  by 0x000cbc40; the gauge parts are loaded into those lists by the set-up and dropped by the teardown. (2) The HUD's
  value-returning Lua bindings (`hud_GetVisibility` +0xb8 and the overlay manager's flags, `hud_GetButtonHintID` +0x214,
  `hud_triggerButtonHintBegin`, the icon / arrow handles) read none of the gauge's fields, so no script reads them back;
  `hud_glowHealth` / `hud_glowRage` only write. (3) The desync digest (`ff_probe_digest`, coop.c's props and poses) and
  the checkpoint records never walk the overlay. (4) The gauge update allocates nothing, plays no sound and draws no
  random number (its calls are the tween 0x000cb7d0, the fade 0x000caa60, the unlock query 0x00092940 and the gauge
  parts' own frame-controller slots). A rollback restores this peer's own gauge with the rest of its memory (the ring
  holds each peer's own pages) and the resimulated frames make the same calls (the choice reads game state and the
  local view only, never host state that a restore would leave behind); a join or resync hands the guest the host's gauge
  bytes, and the tween eases them to his own numbers (`f154` is set from his health every update, the ghost bar follows
  at `dt * 200`). Excluding the bytes from the ring and the join would have needed restore-time patching and
  resimulation special cases for no gain.

  *Tests.* Final build 115885 on 4e77287b9 against control 115884 (HEAD): play3:30000 identical to the control (115886),
  coop-sprint:9000:2 MISPREDICT=5 with the guest damaged (115885). Build 115866 on 474c4bb9d, control 115865, with
  `test --exe 115866 --control 115865`: play3:30000 records identical to the control's (115873, gate ok). Records of the developer's two Hulks in play3
  (`HULK_SETTINGS=developer=1,dev_coop_local=2`) identical to the control's at each view over the common records:
  from frame 1,600 to 7,000 at view 0 (115875) and view 1 (115877), and from 14,000 (`HULK_COOP_FROM`) to 16,000 at view 0
  (115874) and view 1 (115876). So the change adds nothing to the records at either view. **This section's view 0/1 check
  does not hold on HEAD any more:** without this change, views 0 and 1 part at frame 1,337 (particle) and 4,399 (the Hulk,
  camera) in the first replay and at 14,451 (particle) in the second (also 115832/115833 on cb297f2d2). The wdesync3 fix
  of the render function's particle leftovers is session-only, so a replay with the developer's Hulks still carries
  them; not followed further here. Co-op, with the guest's health set by `HULK_COOP_TEST_GUESTHP` (new test knob, coop.c:
  `F:HP,...` sets player 1's health through SetHealth at frame F, every pass of it) while the host's stays full:
  - coop:9000:2 with `HULK_COOP_MISPREDICT=5` (115866);
  - on the first build (115817, cb297f2d2): coop:9000:2 (115817), coop-sprint:9000:2 (115825), MISPREDICT=5 (115826,
    ~200 rollbacks a peer), coop:9000:3 (115827);
  - on 80fc9fb93: coop:6000:2 (115862).
  In every one, every tag agrees, there is no DESYNC and the game's events match. The guest's log shows his gauge at his
  own health (e.g. 900/852 after 400), the host's at 1,350.
  A/B of the HUD change alone (115850, 115851: hooks on and off in the second replay, view 1, the Hulk's health set three
  times): byte-identical records while the gauges differed from 14,400 on. Metal: play3 at 16,000-16,300 with that Hulk's
  health set to 300 (115849, against HEAD's build): the guest's HUD shows his low bar and the red ghost bar draining where
  HEAD shows the host's full bar; no other pixel differs.
  The down case (115878, `GUESTHP=14600:0`): the gauge reads him at 0 and the ghost bar drains. But the knob's SetHealth(0)
  starts the game's own death sequence (the Hulk falls, then a hint screen and a reload, with no HUD drawn), so the empty
  bar is in the log only. After the reload it holds until his Hulk is made again (15,770), then reads him. The same knob
  in the tutorial takes every peer out of gameplay (115853, no desync). How a session's guest goes down by damage
  (wguest1) was not shot.
  A resync (`HULK_COOP_TEST_RESYNC=1`, 115854) agrees after the restore (38 hashes), and the gauge returns to the guest's
  Hulk once it is made again. The test's verdict is false on HEAD too (115859, every hash agreeing).
  Not shot: a rage-mode (+0x1b28) difference between peers.

  **The panel.** The wguest2 panel's own-health bar is gone. A guest's bottom-left panel is now the small partner
  indicator (Metal shots 115881 / 115882, `HULK_STATUS_SHOW`): the host's health ("HOST", "HOST - DOWN" during wguest1's host down; `hulk_wasm_coop_local_vitals` keeps its
  name and bytes 18..29 of the frame notes, so netplay.c and netplay.cpp are unchanged), shown once the guest's Hulk was
  made; the leash flag stays. The host sees no partner panel: netplay.cpp feeds the panel to guests only (`R_GUEST`); a
  host-side panel of the guests' health needs that line and a second slot's numbers.

## 28. The soak bot (wbot1, 2026-12-03)

A Hulk AI that drives one peer's pad, for soak tests of the lockstep / rollback session. `src/platform/wasm/gfx/bot.c`;
off unless `HULK_BOT=1`, app builds only, never while a recording is open (`ff_replay_active()`), never in a resimulated
frame, and only in the remastered build (`hulk_remastered_build`).

**Where it sits.** The bot produces pad bytes and nothing else. `host/frame.c`'s frame end (the end the game's own d3d layer
on the null device uses, and which gfx.c's `hulk_wasm_gfx_frame_end` also calls) asks `hulk_wasm_bot_pad` after
`HULK_INPUT`'s items and again after the runner's live pad; it overwrites `SIM->pads[0]` (asked twice in one frame, it
answers the same pad). From there it is any other pad: `netplay.c` publishes `SIM->pads[0]` as this peer's input, the
session exchanges and records it, a rollback replays the exchanged value. It reads game state (positions, the collision
manager's characters and props, the game-flow state, the camera) only to decide, so nothing it knows reaches the
simulation except through the pad. Its own state (stuck counters, RNG, macro timers) is host state, outside the snapshot and
never rewound.

**What it does.** Outside play (front end, press-start, a cutscene or letterbox, a dead or uncontrolled Hulk, GS_POSTGAME,
GS_PAUSE) it taps A every `HULK_BOT_TAP` (24) frames, START on the press-start screen, and for a pause START for its
first three taps and then A only (and after 1,500 frames also B and stick-down: a Mission Failed / Success screen is
GS_PAUSE too, and START backs out of the confirm A opens: an A / START alternation looped for 17,000 frames in one soak).
**A guest never presses START**: it opens his own co-op menu, and the bot's A taps chose Leave Game (the first soak ended
its session at 13,585). In play: the nearest living hostile character (the collision manager's kind 1, another team, health
under 5,000) within 70 units is the target; else a guest follows the host's Hulk; else the host walks
`HULK_BOT_WAYPOINTS="x,z;x,z"` (looped) or wanders (a heading kept 4-10 s). The target's direction is turned into the left
stick through the local camera's right and forward rows (`hulk_wasm_coop_local_cam`: the game camera for the host's view,
the player's own simulated camera for a guest's). Stuck detection: under 0.8 units in 40 frames with the stick pushed:
back up, then sidestep and hop, longer each time. Within 4.5 units: X, Y, jump + X, left trigger, and B (grab) then X
(throw) after 30-60 frames; with no enemy near, a smart prop (kind 5, a car) within 28 units is approached, grabbed with B
and thrown.

**Knobs.** `HULK_BOT=1`, `HULK_BOT_FROM=F` (not before frame F; a test's own script takes the front end), `HULK_BOT_SEED`,
`HULK_BOT_TAP`, `HULK_BOT_WAYPOINTS`, `HULK_BOT_LOG=1` (a line per 120 frames, game-state changes with the bot's last pad,
every stuck, target, grab and long pause) or 2 (every attack). The co-op harness (`wasm_build_run.py`):
`HULK_COOP_BOT_HOST` / `_GUEST1` / `_GUEST2` = 1 (or a seed) makes that peer's pad the bot's (`HULK_BOT_FROM` defaults to
1,900, after the scripted front end and the join; use `--test-env HULK_BOT_FROM=0` with `HULK_COOP_PLAY3_AT`).

**Soak results** (studio, null renderer, `wasm_build_job.py test --exe BUILD --test coop:FRAMES:PEERS`; job ids in the commit):
2 and 3 peers, 20,000-60,000 frames, the bot on the guest, the host, and every peer, in the tutorial (`coop:30000:3`) and in
play3's mission combat (`HULK_COOP_PLAY3_AT=36000`, live from GameClock 36,000, play3's first mission to the next one's
start): no desync, every state hash and per-tag record agreed, 1,200-3,300 rollbacks a peer per 30,000 frames (deepest 32
frames), Hulks of the guests downed and respawned, mission change at 55,630 crossed. Found and fixed:
- the guest bot opening his co-op menu and leaving (above);
- a pause the bot could not leave (above);
- `coop.c`'s "damage to his partner ignored" log carried a running count (and capped at five lines), which differs between
  peers with different rollbacks: the harness reported `game events differ` on a correct run. The line is now printed per
  call with no count, through `hulk_coop_logf` (rolled-back frames' lines are dropped, settled ones printed).
Seeds 5-33 and a longer one (coop:64000:2 from GameClock 44,000, job 115731: 2,900 rollbacks, no desync) pass too. A guest-only
bot in play3 needs the host's pause cleared and is not run (a host without a bot stays in GS_PAUSE, below); the guest-only
bot passed in the tutorial (coop:20000:2, job 115698).
A harness limit, not a bug: `HULK_COOP_PLAY3_AT` with no host bot never spawns the guest's Hulk (the game pauses itself
about 270 frames after the drop and the host's START has to land after that: `HULK_COOP_HOST_INPUT` at 36,300 did not,
jobs 115732/115733); and a guest started while the host still replays burns its own `HULK_FRAMES` waiting for the room
(`HULK_COOP_GUEST1_FRAMES` larger, job 115731).

## 29. The co-op matrix, impairment knobs and the join's config digest (wmatrix1, 2026-12-03)

**The matrix** (`tools/coop_matrix.py`, `wasm_build_job.py ... --test coop-matrix:FRAMES[:CELLS]`). One test kind that
expands to a `coop` test per cell (named `matrix-CELL`), each with settings, executable and pad script of its own per
peer: `peer_env` (HULK_SETTINGS, HULK_STR_CAP, HULK_HEAP_SCALE, HULK_COOP_SHIM, HULK_COOP_FREEZE, `HULK_INPUT_EXTRA`
= more pad items after the peer's script), `peer_exe` (`x86`: the Intel build under `arch -x86_64`, shipped with
`--x86-app PATH` as wbrun/x86/hulk-app; without it the cell reports `skipped`, never a pass), `rejoin` (guest 1 runs to
its present N and leaves; a new guest 1 joins the same room, role `guest1b`), `expect_drop` and `expect_refused`.
CELLS is a comma list of cell names and groups (`quick`, `all`, `nightly`); `tools/coop_matrix.py list` prints them:
Remastered On/Off per peer (`on-on`, `off-off`, `on-off`, `off-on`), the guest's string capacity and heap scale
(`strcap`, `heapscale`), Tutorial Skip and Traversal Moves differing per peer, seeded pad scripts (`play`), 3 players
(`three`, `three-mixed`), arm64 host with an x86-64 guest and the reverse (`x86-guest`, `x86-host`), a guest that leaves
and rejoins (`rejoin`), 5% loss with jitter, reordering and duplicates (`loss`), a frozen guest that catches up
(`freeze`) and one the host's watchdog drops (`freeze-drop`), and the strict boot-config cells below. A cell fails on a
DESYNC line, any state hash that differs from the host's after the join, any probe tag that differs (the result names the
first: frame, probe (`legacy flow clock rng hulk camera actors mission sound particle props poses`), host and guest
values: `first_diverging_tag`), a stall watchdog line (`sent no set / no pad for`, `stopped responding`) unless the cell
expects the drop, and the earlier coop test's checks (guests joined, game events agree, Hulks spawned).
`HULK_COOP_TAGS` is on in every test (netplay.c prints the tags with each state hash).

**Soak wrapper.** `tools/coop_soak.py run --exe JOB|PATH [--cells all] [--frames 9000] [--hosts studio,mac2]
[--x86-app PATH]` splits the cells round-robin over the hosts (one `wasm_build_job.py test` job each), waits, and prints
one table (ok / FAILED with the cause and the first diverging tag / SKIP); exit status 1 when a cell failed. `summarize
JOB...` prints it for finished jobs. A nightly runs it on the day's build.

**Impairment knobs** (netplay.cpp; per peer through `peer_env`, or HULK_COOP_SHIM in any run, including
`tests/net/coop_loop.sh`'s SHIM argument): `HULK_COOP_SHIM=seed=S,delay=MS,jitter=MS,loss=PCT,reorder=PCT[,reorder_ms=MS],
dup=PCT,rate=KBPS` (reorder holds a share of datagrams 0.5-1.5 x reorder_ms longer, so later ones overtake them; dup sends
a share twice) and `HULK_COOP_FREEZE=FRAME:MS` (this game's thread sleeps once at that frame while its network thread keeps
answering pings: the peer-freeze the watchdogs are for; `HULK_COOP_STALL_MS` shortens the host's watchdog).

**The join's config digest** (protocol 6). The module hands the app its boot facts once (`hulk_net_menu` what 9, from
`ff_coop_frame_end`: `r=<Remastered switch at boot>,h=<heap scale %>,s=<string-table entries>`, stream.c
`hulk_wasm_boot_config`); the guest's hello carries them and the host compares. What can change in a running game
(Tutorial Skip, Traversal Moves and every settings row) travels in the host's settings line and is the guest's for the
session; the build id and the XBE hash were checked already. A differing boot (what cannot change mid-run) is logged
(`boot config differs (host ..., guest ...)`) and, with `HULK_COOP_CFG=strict`, refused before any state is sent, the
guest's Online Co-op row saying what to do: `Host runs Remastered Edition: turn it On and restart`, `Host runs the original
game: turn Remastered Edition Off and restart`, or the heap / string-table variants. **The default is lenient**: the
first matrix, on current main, joined every pairing (On/Off both ways, heap scale 200% against 300%, string table
4,096 against 3,000, Tutorial Skip and Traversal Moves apart) with every hash and tag agreeing for 9,000 frames, so a
refusal would turn a working join away (`kCfgStrict` in netplay.cpp flips the default if a longer run finds a pairing that
desyncs; the cells `refuse-on-off` and `refuse-off-on` keep the refusal path tested, `strict-on-on` and `strict-off-off`
that equal boots are untouched).

**Results (studio).** First matrix on main at b312219ef (job 115662, harness only): every cell passed (the x86 cells
skipped); the `loss` cell failed once in the next run on a log artefact, not state (the damage filter's "ignored (N so
far" line, which a rollback logs again: not compared any more). The x86 cells passed on 115684's wasm built for
x86-64 (`HULK_APP_ARCH=x86_64`, build/wdesync5's SDL3 and bgfx libs; guest 91 and host 119 hashes agreeing, every tag
too; job 115713). With the digest and rebased on 38f481a1a: `coop-matrix:9000:all` job 115738 all cells ok (x86 cells
skipped: no `--x86-app`), `play3:30000` records identical to control 115725 (main without the change), gate 0. A
deliberate DESYNC (`--test-env HULK_COOP_FORCE_DESYNC=2400`) fails `on-on` ("guest1: DESYNC", job 115724).
Rebased again onto 3e973f5a1 (the soak bot, the status overlay): job 115745, `play3:30000` records identical to control
115741 (gate 0) and the quick, loss, rejoin, freeze, freeze-drop, play and strict cells ok.

**The Android emulator as a co-op peer** (wandemu1, 2026-12-03; `sh tests/android/coop_emu.sh OUTDIR SECONDS [RENDERER]`).
The APK takes every `HULK_*` string extra of the launch intent (`am start -n org.thunderclap.hulkud/.SetupActivity --es
HULK_BOT 1 --es HULK_COOP_JOIN CODE --es HULK_MOVIES 0 ...`), so no hook was needed. Steps: boot the arm64 AVD (`avdmanager
create avd -k "system-images;android-35;google_apis_ps16k;arm64-v8a"`; `emulator -avd NAME -no-window -no-audio -no-snapshot
-gpu swiftshader_indirect`), `wasm_android.py install --apk A --game PACK` (`disc_pack.py build isos/extracted P --level 3`
takes seconds), then the script starts a Mac host with the bot and a code file, joins from the emulator, waits, and compares
the per-tag `co-op: frame N tags` lines of the host log and logcat (exit 1 on DESYNC or a differing tag). Both peers must use
the same kind of renderer: a `null` host refuses a rendered guest and the reverse ("a headless game and one with a renderer
cannot play together"). Result (build 248bb93, both `null`): host + emulator 7.5 min, ~405,000 frames at 650-1,000 frames/s,
6,442 tag lines compared, none differ, no DESYNC or stall; a second Mac guest joined at frame 355,000 (3 peers, 835 lines,
none differ). With a rendered guest (`gles` on swiftshader, host on Metal) the emulator makes under 1 frame/s: the host's 15 s
watchdog drops it (`HULK_COOP_STALL_MS=200000` keeps it, with rollbacks of 17-32 frames): a rendered emulator soak needs a
GPU-backed AVD. Not exercised on the emulator: touch (none: gamepad only), a real controller (the bot's pad bytes replace it),
audio (`-no-audio`, `SDL_AUDIO_DRIVER dummy`), the device's thermal and CPU speed.

## 30. A five-second window (wroll4, 2026-12-07)

The user (12-07): "Can we support farther roll back? A few seconds rather than a few frames." Until now a peer predicted
at most 30 frames (1 s) past the newest confirmed set and then stalled; a real session (a Bazzite guest over a TURN
relay, ~1,650 rollbacks, mostly 2 deep) stalled 16 times for ~9 s in all, once for ~3.5 s. The simulation runs at 30
updates a second at every display rate (60/120 fps are interpolated presents, D228a), so the window is in updates:
**150 frames, 5 s, is the default now** (`HULK_COOP_WINDOW=1..300` overrides it), and a dead link of up to 5 s plays on
and is corrected when it comes back.

### 30.1 What a longer window costs (measured)

`HULK_ROLLDEEP` at every frame end of its windows (the app, null renderer unless said; studio/mac2), all identical:

| depth D | run | rollbacks | resimulation, a frame (saves included) | slowest rollback | ring peak (state 54-58 MB) |
|---|---|---|---|---|---|
| 90 | play3 10,000-10,600 (115930) | 601 | 1.46 ms | 274 ms | 62.9 MB |
| 150 | play3 10,000-10,600 + 17,300-17,450 (a room load; 115931) | 752 | 1.52 ms | 399 ms (the load) | 85.0 MB |
| 300 | play3 10,000-10,500 (115932) | 501 | 1.42 ms | 677 ms | 135.0 MB |
| 150 | play4 with Metal: 60,000-60,300, 70,000-70,300, 80,000-80,300, 88,000-88,300 (outskirts, c02m01's fights; 115933) | 1,204 | 2.07 ms | 450 ms | 106.6 MB |

(play4's first segment replays only with Metal past 64,475, so its deep test ran in a Metal replay; its records stayed
play4.self.ckref's, `records_ok`.) Memory is not the limit: the ring holds the keyframes back to the oldest unsettled
frame only (below), so steady play pays little and a long gap up to ~85-135 MB while it is open (the final build's
co-op run with Remastered On and 1/2.5/4 s gaps, 116008: 26 MB at the session's end, 55 MB at most; the stats line
prints both). The sets, pads and digests are small; `kRing` (8,192) was always enough.

Time is the cost: a rollback of d frames is d x ~1.5-2.1 ms of resimulation on a Mac (more where the frames cross a
load). Estimates for the slower targets with section 21.5's factors (Z2 Extreme ~1.6x measured, Deck / Android
handhelds ~2.5x guessed):

| a gap of | frames played again | studio / mac2 | Z2 Extreme | Deck / Android handheld |
|---|---|---|---|---|
| 1 s | 30 | ~60 ms | ~100 ms | ~150 ms |
| 2.5 s | 75 | ~150 ms | ~240 ms | ~380 ms |
| 4 s | 120 | ~250 ms | ~400 ms | ~620 ms |
| 5 s (the window) | 150 | ~310 ms | ~500 ms | ~780 ms |

Played-again frames never render, so the picture is held on the last frame shown while they run: the per-tick budget
`HULK_COOP_RESIM_MS` (wroll3's, 20 ms) is **28 ms** now, of a 33 ms tick (nothing else needs the tick while the picture
is held; the window still gets its pace and events every tick). In the paced Metal co-op runs below a 4 s gap's
120-frame rollback took 193-236 ms over 7-8 ticks: the picture holds ~0.2 s on a Mac, an estimated ~0.6-0.8 s on a
handheld, once, after a gap that before stalled play for all but its first second. Showing the frames as they are played
again was considered and left out: it would rewind the local player's own Hulk by the gap's length and fast-forward it,
which reads worse than a held frame and a snap (GGPO-style games hold too).

### 30.2 What changed

- **Window** (run/app/netplay.cpp): `kWindow` 150, `kMaxWindow` 300; the record of played sets (`played[]`, `part[]`)
  is 512 frames (`kPlay`, 64 before), the host's held guest digests 512 (`kGhash`). The rollback depth histogram has
  33-64, 65-128 and 129+ buckets and the deepest rollback.
- **The ring** (gfx/netplay.c, host/ring.c): 64 keyframe slots (10 before), and after each keyframe the ones older than
  the newest keyframe at or before the newest settled frame are let go (`ff_ring_forget_before`): a rollback never goes
  back past a settled frame. The digests kept by frame (`g_dig`, `g_tags`) are 512 (128 before; an overwritten digest
  was silently never sent: `rollbacks:` lines now say `digests lost N`, 0 in every run). `HULK_ROLLDEEP` takes D up to 511.
- **A stale frame advantage** (`advantage()`): a T_SYNC older than 100 ms (they come every 15 ms) counts the remote on at
  30 frames a second from its arrival. Before, a dead link froze the remote's frame where it was, the advantage grew a
  frame a frame, and the throttle (34 ms a frame) halved this game's speed for the whole outage. A frozen game's network
  thread still sends T_SYNC (`HULK_COOP_FREEZE`, the matrix's `freeze` cells), so it is still throttled against.
  `HULK_COOP_SYNC_STALE=0` gives the old rule.
- **Catching up after a gap**: pads (guest), sets and partial sets (host) went one datagram a send from the peer's
  acknowledgement, so a 150-frame backlog would take 5-9 round trips (by construction: 32 pads / 18 sets a datagram) and
  as many rollbacks. A backlog past one datagram now
  goes as a burst of datagrams covering it (at most `kMaxWindow` frames), at most once a round trip (100 ms at least).
  The wire format is unchanged (every datagram already carried its first frame): no protocol bump.
- **Predictions for long gaps** (`HULK_COOP_PREDICT=last|decay|release[:N]`, 30.3): `last` (wroll3's) stays the default
  (until wpredict2, 30.8: the learnt `model` is the default now).
- **Corrections measured** (gfx/netplay.c, coop.c `hulk_wasm_coop_hulk_pos`): each rollback compares every remote
  Hulk's place at the frontier before the restore with his place once the frames are played again (`rollback at frame
  F: ... remote Hulks moved X` at HULK_COOP_LOG=2) and `corrections` lines give count, mean, largest and over-a-unit
  by depth.
- **Test knob**: `HULK_COOP_SHIM=...,blackout=FRAME/MS` (repeatable, up to 8): from this peer's frame FRAME nothing it
  sends gets through for MS (a dead link, both games still playing). With every peer given the same list both
  directions die together.

### 30.3 Predicting a long gap

wroll3's guess repeats each remote player's last known pad. Over a second that is right about half the time; over
several it holds an attack, a jump or a run the player let go of. Three policies (the guess is a pure function of the
known pad and its age, so a frame is played again only when real input differs; each peer guesses for itself and only
confirmed sets settle frames, so a guess cannot desync):

- `last`: the pad again (wroll3).
- `decay:N`: the pad for N frames, then its buttons released (sticks held) for N more, then the sticks centred.
- `release:N`: buttons released at once, sticks held for N frames, then centred.
(The Co-op Skin bits of the buttons word are kept.)

**Offline, on recorded players** (`build/wroll4/bench/predict.py`: play4's live segment, 34,954 frames at 2.1 polls a
frame; play3, the xemu recording; sticks quantised as sessions do; a gap of L frames started at every 7th frame with a
stick or button in use): the share of gaps needing a rollback, its mean depth, the left stick's drift (|sum of stick
error| over the gap, in frames of full-stick running) and phantom button frames (a button guessed held that the player
did not hold):

| gap | policy | play4: rollback / depth / drift / phantom | play3: rollback / depth / drift / phantom |
|---|---|---|---|
| 30 | last | 48% / 28 / 7.4 / 5.3 | 87% / 27 / 8.8 / 6.1 |
| 30 | decay:15 | 100% / 21 / 7.4 / 2.0 | 87% / 27 / 8.8 / 2.8 |
| 30 | release:15 | 100% / 30 / 7.0 / 0.0 | 100% / 26 / 4.9 / 0.0 |
| 90 | last | 49% / 86 / 25.6 / 21.4 | 97% / 81 / 27.9 / 21.2 |
| 90 | decay:15 | 100% / 81 / 19.5 / 2.0 | 100% / 83 / 10.1 / 2.7 |
| 90 | release:15 | 100% / 90 / 21.7 / 0.0 | 100% / 86 / 8.5 / 0.0 |
| 150 | last | 51% / 142 / 44.2 / 39.4 | 100% / 138 / 47.2 / 36.9 |
| 150 | decay:15 | 100% / 141 / 32.7 / 2.0 | 100% / 143 / 12.8 / 2.7 |
| 150 | release:15 | 100% / 150 / 35.4 / 0.0 | 100% / 146 / 12.2 / 0.0 |

On play3 nearly every gap needs a rollback whatever is guessed. On play4 `last` needs none in about half the gaps,
while `decay` and `release` need one in all of them: half of play4's sampled gaps are the pad `A held at full
pressure, nothing else` unchanged for 3+ s (1,815 of 3,586; whether the player rested a finger on A or the pad
reported it, a guess that lets go of a held button is then wrong at once). `decay:15` equals `last` for gaps up to
half a second, but from there on it makes every gap a rollback where `last` was often right. On long gaps it cuts the
phantom actions from 21-39 frames to 2 and the drift by a quarter (play4) to two thirds (play3). `release` removes
phantom buttons altogether but changes short gaps too (a held block or charge mispredicted at once).

**In the game** (paced Metal co-op, `coop:5200:2`, bots on both peers, eight 2 s blackouts from frame 2,400 every 300
frames; the remote Hulk's move at the correction, rollbacks 33-64 deep, i.e. each gap's, guest / host):

| policy | job | gaps' corrections: count, mean, largest (units) | shallow (1-16) mean | stalls |
|---|---|---|---|---|
| last | 115953 | 14, 4.4, 15.1 / 8, 10.4, 31.9 | 0.07-0.13 | 45 / 40 ms |
| decay:15 | 115954 | 12, 11.3, 30.3 / 8, 11.9, 23.5 | 0.07-0.20 | 0 / 0 |
| release:15 | 115955 | 12, 9.7, 16.5 / 8, 17.2, 38.9 | 0.05-0.16 | 63 / 29 ms |

Those buckets also hold each gap's follow-up rollbacks (the rest of the gap's pads arriving a round trip later).
Taking only the first rollback of each gap (16 a policy, both peers): `last` moved the remote Hulk 8.9 units on
average (median 8.3, largest 31.9), `decay:15` 12.8 (11.1, 29.2), `release:15` 15.3 (14.2, 38.9). The bot holds a stick
almost all the time and runs between waypoints, which `last` guesses well and a decay to centre does not; the recorded
players stop, turn and let go more, which is where `decay` wins offline. **`last` stays the default**: it has the
smallest correction in the game, and on play4 it needs no rollback at all in half the gaps. `decay:15` is the policy to
try with real players (`HULK_COOP_PREDICT=decay:15`; compare the `corrections` lines, which print at the session's
end and every 200 rollbacks).

### 30.4 Gates and runs

The measurements ran on builds 115927 / 115942 (HEAD 5bb42d351 plus this change, `decay:15` as their default
predictor; control 115926). The final build is 116002 (on 1646ab0b1, `last` the default, the ring's size in the stats
line; control 116003, HEAD):

- play3:30000 records identical to the control, gate 0 (115929, on the first build 115927; RESIM_MS's default and the
  predictor default changed only co-op code after it). 115942: identical (115988). The final build 116002: play3:30000 records identical to 116003, gate 0 (116005); a
  paced Metal co-op run with Remastered On (doubled heaps), the 1/2.5/4 s blackouts and the default predictor (116008):
  no stall, deepest rollback 96 in 137 ms over 5 ticks (longest tick 32 ms), no DESYNC, digests lost 0;
  null `coop:9000:2` MISPREDICT=7 with 60 ms + 20 jitter + 3% loss and 1.5 / 3 s blackouts (116006): deepest 150, no
  DESYNC; `coop-matrix:9000` quick, loss, rejoin, freeze, freeze-drop and three all ok (116007).
- Deep tests at 90/150/300 (play3) and 150 (play4, Metal): above, all identical.
- Paced Metal co-op, `coop:6000:2`, bots on both peers, shim 40 ms + 10 jitter + 1% loss and blackouts of 1, 2.5 and
  4 s at frames 2,600, 3,400 and 4,500 (115942 for both, the "old" run with `HULK_COOP_WINDOW=30 HULK_COOP_SYNC_STALE=0
  HULK_COOP_PREDICT=last HULK_COOP_RESIM_MS=20`):

  | | old (115944) | new (115945) |
  |---|---|---|
  | stalls over 300 ms | guest 1,131 ms at 3,428; host 2,429 ms at 4,531 | none |
  | stalls in all (host / guest) | 2,676 / 1,307 ms | 47 / 171 ms |
  | deepest rollback (host / guest) | 30 / 27 | 119 / 120 |
  | the 4 s gap's rollback | (stalled) | 119-120 frames in 193-207 ms, 7 ticks |
  | remote Hulk moved by the correction, 65-128 deep | | mean 9.4 / 14.9 units, largest 16.3 |
  | DESYNC | none | none |

  `coop:7000:3` (guest 2 leaves at 4,000), the same shim: old (115949) stalled 1,466-1,479 ms at 1,912 (host and guest
  1) and 1,356 ms at 3,428 (guest 2), deepest 30; new (115948) only the join's 909 ms wait for its set on the host,
  deepest 121, corrections of the 65-128-deep rollbacks 10-18 units on average; no DESYNC in either.
- Predictor runs (30.3): 115953-115955, no stall over 63 ms, no DESYNC.
- Null co-op (unpaced, ~130 frames/s, so a blackout in ms is ~4x as many frames): `coop:12000:3` MISPREDICT=5 under
  80 ms + 40 jitter + 8% loss (115956): 2,164 rollbacks, deepest 153, no DESYNC; `coop:12000:2` MISPREDICT=7, bots,
  blackouts 1.5/3/4 s (115957): deepest 154, no DESYNC, digests lost 0.
- Matrix (null): `coop-matrix:9000:quick,loss,rejoin,freeze,freeze-drop,three` all ok (115959): on-on, off-off,
  on-off, off-on, three-mixed, refuse-on-off, loss, rejoin, freeze, freeze-drop, three.
- The resync test (`HULK_COOP_TEST_RESYNC=1`) fails its verdict on this build (115960) as on HEAD (115962, and 115859
  before): every hash agrees before the drop and after the restore; the verdict is the harness's (wguest2's open item).

### 30.5 What a deep correction looks like

A remote Hulk who kept running during a 2.5-4 s gap is corrected by up to ~15-30 units in one frame when the gap
closes (bots run most of the time; table above): he jumps to where he really is, and enemies he was fighting jump
with him. Shallow rollbacks (the 1-16 deep ones that are all of normal play) move him 0.1 units on average. That snap
is the price of playing on; the alternative was the stall. Smoothing it (drawing the remote Hulk eased from his old
place over a few frames, picture only) is a runner pass that was not built.

### 30.6 Open

- Measured on Macs only: the handheld numbers are section 21.5's guesses x the measured per-frame cost. Run a co-op
  session with a blackout on the Deck / Ally / an Android handheld when one is available.
- A gap that spans a load or the menus stalls as before (those frames are never predicted).
- Easing the remote Hulks' snap (30.5).
- A peer whose game hangs while its network thread still answers (the matrix's `freeze`) is now played ahead of for up
  to 150 frames (at about half speed under the throttle, ~10 s) before the others stall and the 15 s stall watchdog
  starts: such a peer is dropped ~10 s later than before (`freeze-drop` still passes: its watchdog is shortened).
- The "old" co-op runs are this build with wroll3's knobs (`HULK_COOP_WINDOW=30 HULK_COOP_SYNC_STALE=0
  HULK_COOP_PREDICT=last HULK_COOP_RESIM_MS=20`): they still have the burst sends.
- Not run: a blackout at 60/120 fps (the window is in updates at every display rate, D228a, so nothing changes there
  by design).

### 30.7 A learnt guess (wpredict1, 2026-12-08)

The user (12-07): "Can we have a simple AI predict the next second of input?" `HULK_COOP_PREDICT=model[:PARTS]` is a
small model fitted to recorded play (`run/app/netplay.cpp` `predict_k`, tables `run/app/coop_predict_model.h`, harness
`tools/coop_predict.py`). **It was a knob, `last` the default**: it beat `last` offline on held-out play and in
one set of in-game runs, and tied it in a second set on other recorded play and with bots (below). wpredict2 (30.8)
found its training pads mistimed, refitted it on the game's own pads with the last 8 frames as inputs, and made it the
default (parts 5).

**What it guesses.** Under 8 frames past the newest known pad (`kPmMinAge`) the guess is that pad, so normal play's
guesses (1-4 frames old) are `last`'s exactly and its rollbacks per second cannot change. Past that, from the newest
known pad and that player's history (the host's received pads, a guest's confirmed and relayed sets):
- each held analog button is let go at an age picked by how long it has been held (a table over 21 run-length
  buckets; a long hold, e.g. a finger resting on A, is never let go), and the right stick centred the same way (PARTS
  bit 1 buttons, 2 right stick);
- a left stick in use becomes `sum C[i] * f_i` on the session's lattice, by age bucket (10, up to 191+ frames), over
  14 vectors: the stick, its means over the last 10/30/90 frames, the stick by its run-length class (floor log2), by
  right trigger held and by A held (PARTS bit 4; a rotation-equivariant ridge regression). Players steer about a general
  heading: the 90-frame mean carries about half the weight from a second on.
The plan is made once per newest known pad and slot (`pm[]`, runner state, never in a snapshot; microseconds: a
run-length walk of at most 601 frames, a 90-frame mean and 280 multiply-adds), then each guess is table lookups. Like
`decay` it is a pure function of the known pads and the age, so a frame is played again only when real input differs,
each peer guesses for itself and only confirmed sets settle frames: **a guess cannot desync** (no DESYNC in any run
below, 3-peer MISPREDICT runs and lossy links included). `HULK_COOP_PREDICT_LOG=1` prints each plan used past 15
frames; the C plans equal the Python model's byte for byte on the same history (116086, 6 of 8 plans; the other two
were logged a frame off the script).

**Data.** The player's own recorded pads: play4.hrp's live segment (34,954 frames, ~19 minutes; its first 56,564
frames are play3's) quantised as sessions publish them; play3 (the xemu recording) is mostly idle (the stick in use 2.6%
of frames) and was not used. The shipped tables are fitted on all of play4 (`coop_predict.py fit --out ...`); every
number below comes from tables fitted without the scored half (`--hold-out 0|1`: contiguous halves, 160-frame guard).
The recordings and the fitted data stay local (build/; the cache is build/coop_predict/); the header holds only the
fitted numbers.

**Offline** (`coop_predict.py eval`; gaps from every 7th active frame; `sim` plays the session with 1-3 frames of
latency and blackouts of 1/2/3/5 s every 10 s; correction = the left stick's |sum of the change| over the frames played
again, in frames of full-stick running):

| held-out half | policy | drift 1 s / 3 s / 5 s | gaps needing a rollback (5 s) | sim: correction a gap, gaps with none | rollbacks/s |
|---|---|---|---|---|---|
| first | last | 6.5 / 21.2 / 36.3 | 41% | 22.8, 29 of 56 | 3.83 |
| first | decay:15 | 6.5 / 13.3 / 20.7 | 100% | 16.6, 3 | 3.83 |
| first | model | 4.8 / 10.9 / 17.0 | 42% | 15.1, 29 | 3.83 |
| second | last | 8.2 / 29.9 / 52.1 | 61% | 29.5, 25 | 5.34 |
| second | decay:30 | 8.2 / 23.6 / 39.1 | 100% | 26.4, 9 | 5.34 |
| second | model | 7.2 / 19.9 / 31.4 | 61% | 21.0, 25 | 5.34 |

So offline it takes `decay`'s cut in drift and more, and keeps `last`'s gaps that need no rollback. Short hiccups (8-20
frames every ~100) come out even (7.6 / 9.1 a hiccup for `last`, 7.1 / 9.1 for `model`). Tried and dropped: a
run-length rule with no age (consistent by construction; 12% more rollbacks in normal play), the button table alone
(phantom buttons halved, drift unchanged), a 32-unit MLP on the same features (no better than the linear model on the
stick sum: 52 vs 46 frames at 5 s).

**In the game** (paced Metal co-op, `coop:5200:2`; both peers' pads are stretches of play4 as `HULK_INPUT` items:
left stick and analog buttons; correction = `remote Hulks moved` summed over a blackout's rollbacks; tables fitted
without the stretches played):

| runs | gaps | last | model | decay:15 | model vs last |
|---|---|---|---|---|---|
| bots, three seeds (116038-116040, 116045-116050) | 48 | 7.1 | 7.1 | 10.3 | even (first rollback 6.3 vs 6.7) |
| play4 0-3200 / 13800-17000, 2 s blackouts every 300 frames (116041-116043) | 6 with the stick in use | | | | 2 better, 4 worse |
| the same stretches, 1/2/3 s blackouts where the stick is in use, roles swapped, then the blackouts moved (116085-116096, 116145-116150) | 32 | 21.7 (median 18.5) | 16.9 (12.7) | 20.6 | 20 better, 7 worse |
| play4 23000-26200 / 25700-28900, tables from the first half, both peers measured (116156-116163) | 32 | 16.2 (11.5) | 16.0 (12.0) | | 11 better, 14 worse |

The fourth set also ran `last` twice: 15.2 (9.1) against 16.2, 14 gaps better and 8 worse, so one run's per-gap
noise is about as large as the model's effect. Parts (third set): the stick model alone (`model:4`) 11 better / 1
worse of 16, the buttons alone (`model:1`) 3 / 3; in the fourth set the stick model alone was 13 / 16. Lossy links
with no blackouts (60 + 20 ms 3%, 80 + 40 ms 8%; 116164-116167): rollback counts within noise of `last`'s; under 8%
loss the model had 3 rollbacks 17-32 deep (5.6 units mean) where `last` had none.

**Why it does not carry over.** The offline loss is the stick's sum, a proxy for the remote Hulk's place: the game's
stick is camera-relative and the camera turns, the Hulk has momentum and walks below a threshold, the tutorial arena's
walls clip a wrong guess, and the scripts are played out of their own context (the guesses' signs agree with the proxy
on 5 of 7 gaps in the second row, the sizes do not). A better target is the game's own response: fit the Hulk's
displacement to stick, trigger and A from the co-op runs' `player N at (x, y, z)` lines, and score against that.

**Knobs.** `HULK_COOP_PREDICT=model` (parts 7; 5 since wpredict2, 30.8), `model:N` (1 buttons, 2 right stick, 4 left stick),
`HULK_COOP_PREDICT_LOG=1`. Harness: `tools/coop_predict.py eval [--data play3]`, `fit --out H [--hold-out K]`,
`script FROM TO AT` (play4 frames as HULK_INPUT items), `gaps DIR...` (per-blackout corrections from fetched co-op
logs, pooled by predictor).

**Gates** (final build 116184 with the all-data tables, control 116185 = HEAD ed60f4117): play3:30000 records identical
to the control (116186; `last` is still the default, and only runner code changed); null `coop:12000:3` with `model`,
bots on every peer, MISPREDICT=7, 60 + 20 ms and 3% loss, blackouts of 1.5 / 3 / 4 s (116187): deepest 150-151, no
DESYNC (the third peer's guesses use the relayed partial sets); `coop-matrix:9000:quick` with `model` (116188): on-on,
off-off, on-off, off-on, three-mixed, refuse-on-off all ok; a paced Metal co-op run with `model` and 1-3 s blackouts
(116189): ok, no DESYNC.

### 30.8 The game's own pads, more inputs, a fair test; the model is the default (wpredict2, 2026-12-08)

The user (12-08): "Does it just need more inputs about the state or the world or the hulk? I think it should get access
to the last 8 frames of input." Then: every frame a start, scenario labels, blocked 5-fold cross-validation with guards,
intervals from a block bootstrap, a verdict per fold and per scenario. **`HULK_COOP_PREDICT=model` (parts 5: the analog
buttons and the left stick) is now the default**; `last` is `HULK_COOP_PREDICT=last`.

**wpredict1's data were mistimed.** `coop_predict.py` built the pads by spreading a recording's polls evenly over its
frames. A replay with a logger shows what the game read each frame (bot.c `HULK_STATELOG=FROM[:TO]`, below; host/input.c
`ff_pad_seen`): the same pad changes in the same order, at other frames: in play4's live segment the stick is in use on
60% of the frames, not 30%, and play3 (the xemu recording, "2.6% in use") has 30,119 in-play frames with the stick in
use, more than play4's 21,768. wpredict1's tables, scored on the game's own pads, guessed worse than `last` over the first
second (the Hulk's place 15 / 30 frames on: 1.72 / 4.63 units against 1.46 / 4.17) and better only later; refitted on the
same structure they no longer lose early. Its weak in-game result was most likely this.

**Data now.** `HULK_STATELOG` replays of play4 (from game frame 56,000) and play3 (from 1), ingested as `play4log` and
`play3log` (`coop_predict.py ingest LOG --name N`; build/coop_predict/, local, never committed): per frame the pad, the
Hulk's place, velocity, camera yaw, hostiles within 10 / 30 units, the nearest hostile and smart prop. 92,653 frames,
65,372 in play, 51,930 of them with the stick in use; heavily overlapping windows, so about 346 independent 5-second
stretches, 124 blocks of 25 s. One player's play, two sessions. (The play4 replay differs from play4.self.ckref at 64,475
on HEAD, eight `legacy`/`clock` records; the `hulk`, `camera` and `rng` tags agree to the end, so the Hulk's state is the
recorded session's.)

**Scenario labels** (`coop_predict.scenarios`, from the state; approximate): out (not in play: menus, cutscenes, dead)
29%, idle 5%, move 15%, sprint (right trigger, moving fast) 17%, air (vertical speed nonzero) 23%, climb (rising with
little ground speed) 1.3%, combat (a hostile within 10 units) 10%. The character's grounded byte +0x1a39 reads 1
throughout a replay and is not used; grabbing and carrying have no decoded field and are not labelled.

**The target.** The left stick only matters through where it takes the Hulk: the displacement error at a horizon H is
|sum over the guessed frames of gain x camera-turned (guess - real stick)|, gain the units a frame a full stick gives in
the frame's scenario (least squares of the velocity 3 frames on: move 6.0 units/s, sprint 18.1, air 10.9, combat 4.9,
climb 1.2). As a stand-in for the real displacement it explains R^2 0.7-0.83 of it at 60-150 frames for idle, move,
sprint, air and climb, but only 0.35-0.39 in combat (and under 0.5 at 15 frames in the air): there the offline numbers
are weak and the in-game runs decide.

**Offline** (`coop_predict.py cv`: 5 folds of 25-second blocks, stratified so each fold's scenario mix matches the
whole; 240 frames of guard around each held-out block; every in-play frame a start; 95% block-bootstrap intervals).
Displacement error in units at 15/30/60/90/150 frames, starts with the stick in use:

| model | 15 | 30 | 60 | 90 | 150 | vs last at 60 | at 150 |
|---|---|---|---|---|---|---|---|
| last | 1.52 | 4.25 | 10.12 | 15.47 | 24.67 | | |
| wpredict1's features, refitted | 1.56 | 4.27 | 9.43 | 13.67 | 20.78 | -0.69 [-0.99, -0.39] | -3.88 [-4.94, -2.84] |
| + the raw last 8 frames (shipped) | 1.54 | 4.23 | 9.39 | 13.63 | 20.74 | -0.73 [-1.03, -0.43] | -3.93 [-4.98, -2.88] |
| + the Hulk's state | 1.54 | 4.21 | 9.27 | 13.38 | 20.19 | -0.85 [-1.16, -0.54] | -4.47 [-5.50, -3.41] |

- The raw history (the sticks of the 7 frames before the newest known pad, 7 more vectors) is a small, consistent gain
  over wpredict1's features (paired, -0.05 units at 30/60/150 frames, intervals +-0.01) and costs nothing at run time: it
  ships.
- The Hulk's state (his velocity in the camera's frame on the ground and in the air; the stick x airborne, x combat, x
  speed; the 90-frame mean x combat) adds -0.15 [-0.22, -0.08] at 60 frames and -0.63 at 150 on play4 alone. Not
  shipped: the runner would need each remote Hulk's state at the newest known frame from the module (a ring filled at
  every frame end, captured into the plan once so the guess stays a pure function of the known pads), and the scripted
  in-game runs cannot credit it (their pads do not react to the run's world). A 64-unit MLP on all of it (pads, state,
  enemy distances, camera turn) is no better than the linear state model (-0.10 [-0.45, +0.23] at 60 frames): the rest
  of a human's next seconds is not in these inputs. Fitting in the camera-turned (world) frame instead of the stick's
  was worse (-0.15 at 60 frames, interval across 0).
- Nothing beats `last` over the first second (the guess is `last` under 8 frames, and from 8 to 30 frames all models
  are within 0.1 unit): the gain is from 2 seconds on, 7% at 60 frames and 16% at 150.
- Per fold at 60 frames: -0.44, -0.17, -1.18, -0.75, -1.09 (the first two intervals cross 0). Per scenario: move -1.34
  [-1.83, -0.83], sprint -0.28 [-0.87, +0.35], air -0.63 [-1.02, -0.24], combat -1.21 [-2.06, -0.40], climb -0.45 [-1.43,
  +0.44] (1,015 starts in 50 blocks, about 40 s of climbing in all: too rare to judge; 5-10 times as much, several more
  sessions of play, would). No scenario loses.
- Across sessions: fitted on play4 and scored on play3, -0.76 [-1.17, -0.36] at 60 frames; fitted on play3 and scored
  on play4, -0.57 [-1.05, -0.04].

**In the game** (paced Metal co-op, `coop:7400:2`, both peers' pads stretches of the recordings as `HULK_INPUT` items,
each peer measuring the other's Hulk; `HULK_COOP_SHIM`'s new frame-denominated blackouts `blackout=FRAME/Nf` (up to 32)
of 60/90/120/150 frames at frames where a stick is in use, at least 150 frames apart; a gap's correction is `remote Hulks
moved` summed over its rollbacks to 120 frames past its end; `HULK_COOP_PREDICT_TABLES=FILE` loads tables fitted without
the stretches played). Paired: the same stretches, roles and blackouts under `last` and `model`; intervals resample
runs (`bench/paired3.py`) or chunks (5 per set):

| set | gaps | last | model | model - last | better / worse |
|---|---|---|---|---|---|
| `last` against `last` (116258/116259) | 48 | 15.35 | 15.24 | -0.11 [-0.42, +0.21] | 9 / 10 |
| play4, 5 chunks, tables without the chunk (116264-116283) | 304 | 27.91 | 25.12 | -2.79 [-4.35, -1.36]; chunk means -6.4, -2.4, -2.0, -2.9, -0.2 | 140 / 94 |
| play3, 5 chunks, tables from play4 only (116361-116380) | 328 | 27.99 | 23.21 | -4.78 [-6.00, -3.65]; chunk means -5.4, -3.5, -4.4, -6.5, -4.2 | 155 / 92 |

Over the ten chunks: -3.79 [-5.22, -2.36] (t, 9 df), 14% of `last`'s corrections. By gap length, play3 set: 60 frames
-2.5, 90 -4.6, 120 -5.8, 150 -6.5, every interval below 0; play4 set: -1.3, -2.8, -2.9, -4.4, every interval just
across 0. By the scenario the remote's pads came from (the label of the
recording, not of the run's world): sprint -6.7 / -6.0, air -2.9 / -8.5, combat -3.2 / -3.6, move -1.2 / -3.1, idle
+0.1 / +1.4 (14 gaps each: too few to say). Frame blackouts were the fix for the noise: wpredict1's millisecond
blackouts landed on other input frames each run (its `last` against `last`: 14 better, 8 worse); now the noise is a
tenth of the effect. Lossy links, no blackouts (60 + 20 ms 3%, 80 + 40 ms 8%, two stretches each, 116284-116291): no
rollback deeper than 16 frames for either predictor (wpredict1's three 17-32-deep ones under 8% did not recur under
either, so these runs cannot show whether the model adds deep rollbacks: the short gaps below do), rollback counts and
corrections within run noise, no DESYNC anywhere. Short gaps, where the model departs from `last` (from age
8) but a held stick or button that `last` repeats would have cost nothing: 12/20/30/45-frame blackouts, 22-23 a run,
play3 stretches with play4-only tables, the final build (116413-116420; `bench/shortgap.py`, intervals resample runs),
184 paired gaps: rollbacks in a gap's window 12.7 against 13.6 (-0.87 [-2.23, +0.30]), corrections 4.65 against 5.00
(-0.35 [-0.77, -0.00]; by length -0.09, -0.11, -0.52, -0.75, every interval across 0), gaps corrected at all 139
against 137, but the deepest rollback a gap 0.8 frames deeper (+0.79 [+0.23, +1.35]; 45-frame gaps +2.2, the deepest
68 against 55): the model's stick guess changes at age 8, so a wrong guess starts a frame or two earlier. Offline the
same shows (the stick guess differs from the real one within 12 frames on 82% of starts against `last`'s 70%), and
starting the stick's guess at 24-31 frames instead of 8 is better at every horizon on both sessions (2 s: -1.08 against
-0.81 units, the reverse fit -0.79 against -0.54) and adds nothing to gaps under a second; it was not run in a game, so
the default ships the tested onset 8 and the later onset is the next step (`kPmMinAge` for the stick only).

Limits: every run starts where the scripted front end puts the host (the Hulks then roam about 550 units); a set hosted
from play3's mission combat (`HULK_COOP_PLAY3_AT=36000`, job 116381) was cancelled after 17 minutes unread (its guest's frame
budget, 80,000 under pacing, kept it running whatever happened), so the brief's "varied places" was not met: other
places are untested (wbot1's recipe: `HULK_COOP_PLAY3_AT=60000` with START at 60,250, the guest's frames the host's). The right stick's rule (part 2) never ran in a game (the scripts carry no right stick): it is
not in the default (`model:7` turns it on). The scripted pads do not react to the run's world, so a learnt guess is
judged on human pads played out of context; real co-op play will tell.

**Knobs and tools.** `HULK_COOP_PREDICT=last|decay|release[:N]|model[:PARTS]` (the default `model:5`);
`HULK_COOP_PREDICT_TABLES=FILE` (tests); `HULK_STATELOG=FROM[:TO]` (bot.c; log only, runs in replays: a play4 replay
with it on gave the same records as one without, 116214 / 116213); `HULK_COOP_SHIM` `blackout=FRAME/Nf`.
`coop_predict.py ingest`, `cv`,
`fit --tables-out F --chunk K/N --data play4log[,play3log]`. The shipped tables are fitted on both sessions.

**Gates** (final build 116406 = 751d8cc3a with this change, control 116407 = 751d8cc3a): play3:30000 records identical to
the control (116408); `coop:12000:3` with the default predictor (`predict 3:5`), bots on every peer, MISPREDICT=7,
60 + 20 ms and 3% loss, blackouts of 1.5 s / 90 frames / 4 s (116409): no DESYNC, deepest 150; `coop-matrix:9000:quick`
with the default (116410): every cell ok; a paced Metal co-op run with the default and 16 frame blackouts (116411): ok,
no DESYNC, and the C plans equal the Python model's (`bench/parity2.py`) on all 14 plans whose newest pad lines up with
the script (two were logged a frame off it). In-game sets 1 and 2 ran on 116260 (dc75bc27c with the change, tables from
files).

### 30.9 The first real session; retraining does not help, the shipped guess carries over (wpdata1, 2026-12-12)

The first Share Play Data session (18.4): 51,341 records, 46,126 in play (40,411 frames in play by the scenario labels'
rule), about 22 minutes of chapter 6 (c06m00, c06m01 in the dusk outskirts, then c06m02 at the church), on the Linux app
of 7ab5599. It was ingested with `play_data.py ingest` and is the third session beside play4log and play3log. Its pads
are what the game read on the player's own device, so it is the first data in the conditions co-op will be played in.

**Method.** The same scoring as 30.8: the Hulk's displacement error in units at 15/30/60/90/150 frames, starts with
the stick in use, 25-second blocks, 240-frame guards and 95% block-bootstrap intervals. The folds are dealt within each
session (stratified by scenario), so every fold holds stretches of all three. Arms:
- `last`;
- the shipped tables, fixed (fitted on all of play3 and play4: in-sample there, wholly out of sample on the session);
- `old`: the shipped structure refitted on the training folds of play3 and play4 only (the fair stand-in for shipped);
- `new`: refitted on the training folds of all three sessions;
- the session alone; the session counted twice; the state model of 30.8 (not shippable);
- the stick's onset moved from 8 to 16 / 24 / 32 frames. The age buckets below the onset get identity rows (the
  guess is `s0` re-quantised, exactly `last`), so a later onset needs only new tables and no runner change.
(Scratch scripts are local in build/wpdata1/. `cv --data` now accepts `pd-` sessions, below.)

| held-out starts | arm | 15 | 30 | 60 | 90 | 150 | vs last at 60 | at 150 |
|---|---|---|---|---|---|---|---|---|
| session (36,234; 61 blocks) | last | 1.87 | 5.27 | 12.77 | 19.35 | 30.27 | | |
| | shipped | 1.84 | 4.91 | 10.46 | 14.69 | 21.10 | -2.31 [-2.95, -1.64] | -9.17 [-11.43, -6.83] |
| | new | 1.84 | 4.91 | 10.49 | 14.70 | 21.03 | -2.28 [-2.93, -1.60] | -9.24 [-11.52, -6.95] |
| | the session alone | 1.87 | 5.03 | 10.71 | 14.96 | 21.30 | -2.05 | -8.97 |
| | state (reference) | 1.83 | 4.88 | 10.32 | 14.33 | 20.34 | -2.45 | -9.93 |
| play3 + play4 (51,930; 119 blocks) | last | 1.52 | 4.27 | 10.17 | 15.58 | 24.89 | | |
| | old | 1.54 | 4.25 | 9.43 | 13.70 | 20.83 | -0.74 [-1.06, -0.40] | -4.06 [-5.20, -2.88] |
| | new | 1.57 | 4.36 | 9.70 | 14.09 | 21.45 | -0.47 [-0.84, -0.08] | -3.44 [-4.73, -2.15] |

Paired differences:
- **new - shipped on the session**: -0.00 [-0.01, +0.01], +0.01 [-0.02, +0.03], +0.03 [-0.03, +0.09],
  +0.01 [-0.09, +0.11] and -0.07 [-0.24, +0.11] at the five horizons. Nothing.
- **new - old on play3 + play4**: +0.03 to +0.62, every interval above 0. The pooled fit is worse on the older play.
- The session alone is worse than shipped even on the session (+0.25 [+0.07, +0.45] at 60 frames), and counting the
  session twice does not help either.
- **The shipped guess carries over.** It never saw this player's device, this chapter or this session, and it cuts
  the 2 s error by 18% and the 5 s error by 30% against `last`, more than on the play it was fitted on (7% and 16%).
  Per scenario at 60 frames on the session, shipped - last: move -0.71 [-2.40, +0.55], sprint -2.49, air -3.07,
  climb -2.72, combat -2.86, every interval but move's below 0. No scenario is significantly worse at any horizon from 30 frames on.
- The proxy holds less well on the session (R^2 at 60 frames: sprint 0.65 against 0.82-0.84 on play3/4, air 0.37
  against 0.56-0.60, combat 0.12 against 0.28). The session's numbers are therefore the less certain ones in
  sprint, air and combat.
- **Stick onset** (the known weak point: the guess leaves `last` at age 8). A later onset helps on play3/4 and hurts
  slightly on the session:
  - fair refit, onset 24 - 8, on play3 + play4: -0.02 / -0.16 / -0.21 / -0.18 / -0.16, every interval below 0;
  - the same on the session: +0.05 [+0.01, +0.08] at 15 frames, then +0.05 / +0.07 / +0.11 / +0.16 [+0.05, +0.28];
  - onset 16 on the session: +0.04 [-0.00, +0.07] at 15 frames, -0.04 [-0.08, -0.01] at 30 frames, then about 0;
    over all three sessions it is -0.00 / -0.09 / -0.07 / -0.05 / -0.03 against shipped (in-sample on play3/4).

  The cost of onset 8 shows on starts where the real stick holds for 12 frames (4,028 of the session's 36,234; 7,680 of
  play3/4's 51,930). On those, the shipped guess leaves `last` within 12 frames on every start, and every later onset on
  none. That is the earlier, deeper rollback that 30.8's short gaps measured.

  This player's early stick guesses (ages 8-15) are worth keeping, and those in the older sessions are not. Onset 16
  is the most even of the variants but no clear win on the session. A tables-only `HULK_COOP_PREDICT_TABLES` A/B with
  short-gap runs (30.8's `bench/shortgap.py`) would decide it.
- **Buttons** (`kPmRel`). Held-wrongly frames of each button held at the start, at gaps of 15-150 frames:
  - shipped against `last` on the session: -0.07 / -1.12 / -5.80 / -12.25 / -26.01;
  - refitted on all three against the fair `old`: session -0.18 / -0.37 / -0.45 / -1.13 / -1.73, every interval below 0;
    play3 + play4 +0.05 [+0.00, +0.09] / +0.08 / +0.13 / -0.08 / -0.73.

  The session holds the left trigger far longer (33% of play against 1% in play3 and 21% in play4). Against the
  shipped tables on the session the refit is -0.18 / -0.33 at 15 / 30 frames and within noise from 60. The gain is small,
  measured on a proxy that showed no in-game effect in wpredict1, and comes from one session.

**Verdict: nothing ships.** The rule, fixed before scoring, was that a new model ships only if its paired difference
against shipped is below 0 on the session's held-out blocks at 60 frames and beyond, with no scenario or short horizon
significantly worse. No arm meets it. The linear stick model is saturated: more of the same pads do not move it.
The step that does move it is still the Hulk's state (30.8: -0.17 [-0.23, -0.10] at 60 frames and -0.69 at 150 on the
session against `new`), which needs each remote Hulk's state at the newest known frame in the runner. Retrain
again (`play_data.py fetch-all`, `ingest`, `coop_predict.py cv --data pd-...,play4log,play3log`) when several more
sessions of other chapters, players or devices are in.

**Tool.** `coop_predict.py` took only names ending in `log` as ingested sessions: `cv --data <a pd- session>` (what
`play_data.py ingest` prints) silently fell back to wpredict1's poll-mapped play4 pads with no state. `pd-` names are
now ingested sessions too (`logged()`). The unused `cv --train` option is gone.

## 31. Challenges (wchal1, 2026-12-08)

The question was whether the guest comes with the host into the chapter 10 challenges ("minigames"). Read from the
missions' scripts (local listings only) and tested with the developer's second Hulk and online.

**How a challenge runs.** Each challenge has a marker and a trigger volume in its location's scenario
(`c10mNN_marker`, `c10mNN_vol`); `tvm_IsActorInTriggerVolume("hulk", vol)` shows the button hint and the press runs
`gfm_SetNextMission("c10mNN"); sm_SetMissionState(MISSION_NEXT)`: a level load of the challenge's own mission. Only
the main actor entering the volume counts (9.1: still "the Hulk" by name). Scores are the scripts' own Lua counters
(`c10m5.enemy.total_killed`, `c10m11.destroyed_count` / `damaged_count`, ...) bumped by event chunks keyed on the
victim (a soldier's death, a prop's destruction), then `c10.ProcessScore` and `c10.MissionSuccess` (XP, the summary
screen); a failure is `sm_SetMissionState(MISSION_FAILING)` (the timer, or the Hulk's death where
`missionHandlesHulkDeath`). Retry on the summary screen reloads the challenge; its end loads the city again. Both
reloads bring the main actor's object back at the same address.

| Class | Challenges | Co-op |
|---|---|---|
| Kills / destruction counted by the victim's event | 02 House of Cars, 03 Point Defense, 04 Desert Dogfight, 05 Puny Humans, 11/12 Hulk Smash, 13 Downtown Dogfight, 14 Hulk's Rooftop, 17 Soldier Seeker, 19 Lights Out, 25 Unfriendly Fire, 28 Long Bomb, 29 Air Supremacy, 31 Smashing Spree, 42 S.W.A.T.; 35 Hulk Soccer probably | shared: the guest's kills and wrecks count, nothing to add |
| The host's place or carried prop decides (races, rooftops, deliveries, surfing) | 06-10, 21, 22 Fast Mover; 15/16 Rooftop Jumping; 20 To The Rescue; 23/34 Surf; 26 My Car!; 30 Fare Play | the host plays it, the guest tags along: the scripts measure only the main actor, so his checkpoints do not count and, by the same reading, cannot spoil the host's (not played through with a guest driving). Since wtrig1 (32) the volume, distance and carried-prop checks answer for either Hulk, so where a challenge uses them the guest's place counts too, for and against the host (not played through) |
| Solo: a second Hulk breaks the rules | 01 Casualty (carry the ambulance undamaged), 24/27 Hulk Float (one jump into the flares), 32/40 golf, 37 Hulk Juggle, 38 Kick the Can, 39/45 Wide Right / Field Goal (`am_SetActorPosition("hulk")` back to the tee each kick), 41 Batter Up | the guest watches the host |

**Found** (HEAD, local developer co-op): at a challenge's start the guest was made beside the host (a level load, as
for any mission). A retry or the end, though, removed his Hulk with the level while the host's came back at the same
address: coop.c took that for a down, and he came back 150 frames later behind the host with 3 s of invulnerability
(play3's c10m21 retry; 116351). The guest's kills counted (c10m05: the score rose 116 to 2,981 while the host stood
still; 116345). His punches threw the host about: the damage was refused (27) but the hit's reaction still ran, and in
c10m05 the knock-backs walked an idle host about the arena (11 in 1,700 frames). A scripted move of the main actor
(`am_SetActorPosition`, `CharacterReset`) left the guest where he was until the leash or the soft zone (60 units: never).

**Changed** (coop.c, combat.c; remastered co-op only: nothing runs with one Hulk, so faithful runs are unchanged):
- A level reload is not a down: an extra whose actor is gone while alive is made again at the main actor's side once
  he is in play (SETTLE), as after any load ("player N went with the level").
- A scripted move brings the extras along: the main actor moving more than 20 units (+100 units/s of the update's dt)
  in one update puts them beside him that update, and so does control coming back after a cutscene with one more than
  25 units away ("player N brought along").
- Solo challenges (the list above, coop.c `k_solo`, from the flow manager's chapter 10 and mission) remove the extras
  while they run; their players watch the host (their picture falls back to the game camera and their HUD to the
  host's, as for a downed player) and are made beside him when the game leaves the mission. Removing them is the least
  surprising choice: a Hulk held at the tee or invulnerable beside the host can still block a kick, a swing or a
  landing, catch the ball or touch the ambulance.
- Races (Fast Mover) and the other host-only challenges stay shared, though a race looks like a solo game: their
  checkpoints and goals test only the main actor (`am_GetActorLocatorDistance("hulk", ...)`, `tvm_...("hulk")`), so a
  guest running along cannot take one for the host or stop his from counting, and he is set beside the host at each start and retry.
  (Since wtrig1 (32) those checks answer for either Hulk in remastered co-op: where a race uses them, a guest's place
  counts too, for and against the host; no race was played through with a guest.)
  Removing him would cost him the whole run for no gain to the host.
- A partner's hit has no reaction either: combat.c's hook on 0x000437a0 returns "not landed" for it (as the juggle
  breaker does for an armoured Hulk). This applies to all co-op play, not only challenges, and `HULK_COOP_CHAL=0`
  does not turn it off (`HULK_COOP_FF=1` does, as for the damage filter of 27).
- All of it decides from game state (the main actor's place and controller slot, the flow manager's chapter and
  mission), so every peer agrees. `HULK_COOP_CHAL=0` turns it off (A/B). Test knobs: `HULK_COOP_TEST_MOVE=F:DX:DZ`
  (move the main actor once), `HULK_COOP_TEST_PROBE=N` (every N updates the mission, its script state, the score and
  the counters above, and every Hulk's place; it runs Lua, so never in a gate; `-N` without Lua),
  `HULK_COOP_TEST_LUA=F:TEXT[|F:TEXT...]` (the script handler runs TEXT once at frame F). Reach a challenge
  with `HULK_COMBAT_WARP=c10mNN:F` and `HULK_COMBAT_LOG=1`.

**Tests** (local developer co-op unless said): c10m21 retry and end in play3 from 23,300: made beside the host 75 and 30
frames after each reload (116348; HEAD-like with CHAL=0: down and respawned behind, 116351); c10m05 with the guest
walking out and fighting: killed = score 37 to 1,237 from his kills 50-80 units from the host, retry reload, made
beside (116358); no partner knock-backs (116350); c10m39 Field Goal: "a solo challenge", no guest Hulk (116352; CHAL=0:
the guest stood 2.5 units in front of the host at the tee, 116353); a 60-unit scripted move in the city: brought along
the same update (116356; CHAL=0: left 60 units behind, 116357). Online and gates: see the journal entry.

**Left.**
- Checks that name "the Hulk" (trigger volumes, locator distance, attached props) still mean the main actor (9.1): a
  guest cannot start a challenge from its marker, reach a race's checkpoint or deliver the cab. That is 9.2 (a), the
  binding layer, for all missions; not done here. **Since wtrig1 (32) they answer for either Hulk** in remastered co-op:
  a guest in a marker's volume counts as the Hulk there (untested; the press is still the host's pad), and a challenge
  that measures "the Hulk" with those checks counts the guest too (no challenge was played through with a guest).
- A guest's punch combo locks onto the nearest character, which is often the host (the hits do nothing now, but the
  guest wastes them): the target choice could skip partners.
- No notice tells a solo challenge's watcher why his Hulk went (the status overlay is netplay.cpp's).
- Solo by list: a challenge the list misses plays as shared. The kicks of 39/45, golf's swings and the juggle were not
  played through (the scripted pad cannot aim them).

## 32. Mission triggers: either Hulk counts (wtrig1, 2026-12-11)

The user's goal: in co-op, either Hulk counts for a mission's triggers. The scripts ask about "the Hulk" by name, and
every `am_*` / `tvm_*` binding resolves that name to one actor, the main actor (the host's Hulk), so a guest standing
in a volume, at a locator or carrying a prop did nothing. Option (a) of 9.2 is built: coop.c's entry hooks on the
bindings' C++ (no tree edit) ask one question, "does this name resolve to the main actor?", and when it does answer
for the party. A partner is asked by his own actor name (`coop_p1` / `coop_p2`): the original runs again with that
name, so each answer is the game's own code's. Counts below are aggregate scans of the disc's script listings (local
only): calls whose argument is the literal "hulk", of all calls of the binding.

| Binding (C++) | Calls on "hulk" | Co-op meaning | Seen in a test |
|---|---|---|---|
| `tvm_IsActorInTriggerVolume` 0x001fcc00 | 524 of 560 (32 scripts) | any living Hulk inside | yes |
| `am_GetActorLocatorDistance` 0x0002b4f0 | 94 of 103 (20) | the nearest living Hulk's distance | yes |
| `am_GetActorActorDistance` 0x0002b450 | 47 of 47 (either argument) | the same (a partner is not measured against himself) | yes |
| `am_SetTarget(actor, "hulk")` 0x00029500 | 644 of 746 (17) | the living Hulk nearest that actor | yes |
| `am_UpdateKnownPlayerPos` / `...NoAttack` 0x000290a0 / 0x000290f0 | (an enemy's name) 555 calls (40) | the enemy learns the nearest living Hulk's place (as `ffh_hulk_app_coop_acquire`: the main actor slot +0x124 holds that Hulk while the original runs) | yes |
| `am_GetPropAttachedWeaponizableType` 0x0002a2b0 | 16 of 16 | the host's prop, else the first partner's who carries one | yes (soak) |
| `am_GetPropAttachedUID` 0x0002a1a0, `...NameDangerous` 0x0002a200 | 28 of 28 | the same | built, not exercised |
| `am_IsPropAttachedName` 0x0002a250 | 3 of 3 | any living Hulk carries it | built, not exercised |
| `am_GetEnemyCount` 0x00024800, `am_GetEnemyName` 0x000248e0 | 155 calls (all scripts' calls; no name argument) | the partners are not enemies (below; in faithful co-op too, wprop1) | yes |

**The enemy list.** Both bindings walk every actor of the actor manager and skip only the main actor, so before this a
guest's Hulk counted as an enemy: with one in the world the count never reached 0 and enemy 0 could be the guest
(seen: the count was one higher and named `coop_p1`, 116580). They skip the partners now (by actor name, living or
not). The one engine caller, CTimeManager's 0x00086cb0, calls the count and drops the answer (the hook only reads). `am_GetEnemyCountByTeam` matches a team name (not changed); `am_KillEnemy` skips Hulks already (the guest
survived `am_KillEnemy(100)` with and without wtrig1; 116579/116580).

**Engine side.** The trigger volumes track every actor: their update 0x001fc6a0 runs each volume's
`CTriggerVolume::vfunc_12` for every unit, so a guest's entry and exit are recorded (`tvm_IsActorInTriggerVolume
("coop_p1", ...)` answers truly) and posted as enter / exit events naming him. The scripts register no OnEnter /
OnExit / OnInside handlers (0 in the listings); whether every scenario condition on those events accepts a guest's
event was not established (`Event_TriggerVolumeNameCondition` 0x001ab330 matches the volume's name only, but other
conditions were not read): open. The one main-actor-only test found there is the encounter generator's: 0x001fc6a0
calls it (0x001fa7d0) for the main actor only, whose area test (Area 0x001f9040) now passes for any living Hulk inside
the area's radius. The encounter stays keyed to the main actor (its source), so starting and stopping it stay
consistent; where its spawns go is the generator's own rule. This hook decides often (about 15,500 of 24,000 frames of
the soak's mission combat: whenever the Hulks are apart); its effect on the number of spawns and the actor caps was
not measured.

**Not changed, and why.**
- `am_GetActorPosition("hulk")` (274 calls in 50 scripts; about 62 of them, in 28 scripts, feed a distance computed in
  the script), `...Orientation` (101) and `...Velocity` (9): there is no point to be nearest to, so they stay the
  host's; distances the scripts compute from them still mean the host (option (c) per mission).
- Health and life (`am_GetCharacterHealth` 149 on "hulk", `am_SetCharacterHealth` 131): the host's death still fails a
  mission (wguest1's revive window first); a party health would change mission fails. 9.1's "party" meaning for health
  is not built.
- The controller hand-off (wcoop1), teleports (wchal1 brings the partners along when the main actor moves more than 20
  units in one update; smaller scripted moves leave them), `am_SetActorInvulnerable` and the like: actions on the main
  actor stay his.
- Button presses (`ctrl_IsButtonPressed`) still read the host's pad, so a guest in a challenge marker's volume should
  bring up the hint but the host presses (not tested).
- The leash (300 units; 400 with 40 room slots, 800 with the scaled heaps since wslots2) and stream.c's residency rule
  bound how far from the host a guest can trigger anything.

**Either way: a guest can now also trip the bad checks.** "Any Hulk inside" and "nearest Hulk" apply to every check on
the Hulk, whatever the script does with the answer, so a wandering guest can now set off what the host avoids (a
place he must not enter, an actor he must not get near), and a check that wants the Hulk *out* or *far* is true only
when every Hulk is. Sizes (aggregate, from the listings' comparison after each call): of the volume checks on the
Hulk, 14 of 540 are negated; of the distance checks, 62 compare "closer than" (27 locator, 35 actor) and 27 "farther
than" (20 locator, 7 actor), and the rest are used elsewhere. Which of them lead to a fail was not classified. The prop
rule counts the host's prop first even when the guest holds the mission's (the guest's counts while the host carries
nothing).

**Gate.** Remastered co-op only: the hooks pass straight through with one Hulk, in a faithful session
(`hulk_remastered()`: a session's peers run the host's settings, so every peer agrees) and with `HULK_COOP_TRIG=0`
(A/B). The enemy list is the exception (wprop1, user 2026-12-13): it skips the partners in every session with two or
more Hulks, faithful (the original game's) co-op too, because a guest's Hulk is never one of a goal's enemies; one Hulk
and `HULK_COOP_TRIG=0` still pass straight through. Every answer comes from game state (the Hulks' places, life and actor names), so a rollback replays it alike.
`HULK_COOP_TRIG_LOG=1` logs each answer a partner decided (`trig: <what>: player k`, through `hulk_coop_logf`: settled
frames only, so peers' lines can be compared). `HULK_COOP_TEST_PROBE_LUA=TEXT` (tests) replaces the probe's own Lua.

**Tests** (build 116572 = a90f23191 + this, control 116449 = a90f23191; the earlier build 116450 lacked the enemy
list and the self-pair rule; rebased onto wslots2 af0ed2807: build 116584, control 116583):
- play3:30000 against the control: ok, records identical (rebased 116585; 116572's own test; earlier 116467 for
  116450), only play3's known camera@5875 / particle@14584.
- Bindings, play3's tutorial with the developer's second Hulk from 3,000 (remastered), the guest put 90-150 units from
  the host, a test Lua printing both Hulks' answers every 100 frames (116579; `HULK_COOP_TRIG=0` 116580): the Hulk's
  locator distance was the nearer Hulk's (91.9, the guest's, with the host at 180), the actor distance and the target
  the nearer Hulk's, the enemy count one lower and without the guest; with TRIG=0 each was the host's own.
- A trigger volume decided by the guest: same setup, the guest standing in a volume of the tutorial while the host is
  about 145 units off: one check of the Hulk on that volume came while he stood there (frame 6,074, answered by
  the guest: `trig: in volume: player 1`) and the mission's script state advanced at once (116540). With TRIG=0 the
  guest stood in it from 4,200 to 7,775 and nothing advanced (116541); the host's path differs from about 4,177 there,
  so that run is not a frame-for-frame control, and what prompts the script's check (it came about 1,850 frames after
  the guest arrived) is not known.
- Online: coop:12000:2 MISPREDICT=5 remastered ok, no DESYNC, partner-decided encounter areas logged alike on both
  peers (116468; 116581; rebased 116586); coop-sprint:24000:3 MISPREDICT=5 ok (116470); the soak bot in play3's mission
  combat (`HULK_COOP_PLAY3_AT=36000`, bots on both peers, coop:60000:2, MISPREDICT=5, 116478): no DESYNC, 385 tag
  records agreed, 1,661 rollbacks; partner-decided answers on both peers identical line for line (3 known places, 70
  carried prop types; encounter areas from the same frame); the harness marked it failed only for "0 hashes compared"
  (the play3-hosted mode prints no game hashes). rolltest:3000:9000 with the second Hulk, remastered: ok (116471). The
  co-op matrix at 9,000 frames, 22 cells: all ok (116542; 116572: 116582). On the rebased build 116584: the soak again
  (116587: no DESYNC, 382 tag records agreed, 1,758 rollbacks, partner-decided lines identical on both peers: 8 known
  places, 28 carried prop types, 1 locator distance; failed only for "0 hashes compared"), rolltest:3000:9000 ok
  (116588), coop-sprint:24000:3 ok (116589); the remastered-on cells log the hooks'
  answers alike on every peer, the faithful ones (off-off, off-on: the host's settings) none (before wprop1; the enemy
  list now answers there too, see below). `tests/net/coop_loop.sh`
  is the transport without the game module, so it does not reach these hooks (not run).
- wprop1 (the enemy list in faithful co-op; build 116660, control 116659 = 322e64bc3): play3:30000 records identical
  (116660). Faithful bindings probe (`HULK_SETTINGS=remastered=0,developer=1,dev_coop_local=2`, `HULK_COOP_FROM=3000`,
  a probe Lua printing the count and names): the control counted `coop_p1` from 3,200 on, the candidate one fewer and
  without him, records identical to the control through 7,357 (116661); `HULK_COOP_TRIG=0` as the control (116662).
  coop:12000:2 MISPREDICT=5 faithful (116663) and remastered (116664), coop-sprint:24000:3 (116665),
  rolltest:3000:9000 (116666): ok, no DESYNC; coop-matrix:9000 all 22 cells ok (116667).
- Not done: a story mission played through to its end by the guest alone (scripted pads cannot do a mission's earlier
  steps, and forcing a mission's script state from a test leaves its event-driven rules unarmed: c01m02's last
  objective did not complete for the host either, 116517); a race or challenge with a guest.
