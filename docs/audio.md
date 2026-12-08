# Spatial Audio (waudio1, D257c)

The remastered edition's **Spatial Audio** row (Gameplay Options; `spatial_audio`): **Original** (0, the game's own
pan), **Headphones** (1, binaural), **Speakers** (2, the game's pan with distance and behind filtering). Remastered
only; the default is Original. Sound only: it never reaches game state, is not per session, and in online co-op each
player keeps their own (`hulk_settings_line` leaves it out, like `coop_skin`).

## What the game gives us

The game never uses DirectSound3D: radsound's Xbox HAL pans every positional sound itself.

- A sound player (0x00259610, pool 0x004e76e8; 0x88 bytes: list links +0 / +4, channels +0x20 [16], sample +0x60,
  emitters +0x64 [8], callback +0x84) has one mono DirectSound buffer per channel (channel +0x7c). A channel has four
  sources (`kind` +0x00 [4], `amount` +0x10 [4]); kinds 8..15 are positional emitters (player +0x64 + 4 (kind - 8)).
- An emitter (0x0024c810, 25 words): position +0, velocity +0xc, cone +0x24..+0x38, min / max distance +0x3c / +0x40,
  rolloff +0x44, then the game's results: distance gain +0x54 (0x0024cdd0 distance x 0x0024cc00 cone x 0x0024ce50
  behind), pan +0x58 and front/back +0x5c (0x0024cf20), Doppler pitch +0x60 (0x0024ccb0).
- The listener *0x004e6200 (= 0x004e6298): position +0, velocity +0xc, forward +0x18, up +0x24 (set from
  CSoundVoiceManager's transform, 0x001f64c0).
- The HAL's per-frame update 0x00240f50 walks the players' list (*0x004e5ce0 +0x1c) and calls 0x00258f90 for each,
  which turns pan and front/back into a power pan over four speaker bins (FL, FR, BL, BR; `10 log10` of p^4-weighted
  powers, so the bins' amplitudes are an equal-power pan) and hands them over with SetMixBinVolumes(buffer,
  &channel->mixbins), the mix bin record being channel +0x24.

So the direction itself never reaches DirectSound. The module (gfx/audio.c `spatial_obs`) sees each SetMixBinVolumes,
takes the channel (`mixbins - 0x24`), finds its player on the list and its positional emitter (the largest `amount`),
and sends the runner `aud_spatial(voice, {mode, 1, x, y, z, distance, gain ratio})`: the emitter's direction from the
listener in the listener's frame (x = up x forward, the game's pan sign: 0x0024cf20 takes (listener - emitter) . (forward x up); y up; z forward) and its distance. Every read is
of game memory as the game left it; nothing is written and dsound_null.c (the model the game reads, D222) never hears
of it. With the row at Original the module sends nothing and the runner renders exactly as before (`hulk_audio_render`).

## The renderer (run/app/audio_spatial.h)

Included by run/app/audio.cpp after the SDL layer's mixer, which it reads but never changes (the Wine build's mixer and
hulk_sdl.lib stay byte-identical). With the row on, `spatial_render` is render_locked's mix with each positional mono
voice rendered by us:

1. The voice's mono signal by mix_voice's own cursor arithmetic (the mirror still moves exactly as the model).
2. Gain: the power of its speaker bins (`sqrt(FL^2 + FR^2 + BL^2 + BR^2)`, the game's equal-power pan summed back to
   one source, so the game's distance, cone, behind and mix levels are kept); centre / LFE bins and the I3DL2 send
   (bin 10, the game's reverb) as before.
3. Air absorption and the back: one pole whose cutoff falls with distance (20 kHz / (1 + d / 22): 10 kHz at 22 units,
   ~3.6 kHz at 100) and a share removed for a source behind (up to 60% straight behind).
4. **Headphones**: a spherical-head structural model (C. P. Brown and R. O. Duda, "A structural model for binaural
   sound synthesis", IEEE Trans. Speech and Audio Processing 6(5), 1998), per ear:
   - interaural time delay of a sphere (Woodworth; head radius 8.75 cm: up to 0.66 ms, 31 samples);
   - head shadow, a one-pole / one-zero filter (bilinear) with high-frequency gain `alpha(theta) = 1.05 + 0.95
     cos(theta * 180 / 150)` of the angle to the ear's axis (+6 dB facing the ear, about -20 dB in its shadow);
   - five pinna echoes (gains 0.5, -1, 0.5, -0.25, 0.25 at half strength; delays `A cos(az / 2) sin(D (90 - el)) + B`
     from the paper's table): the elevation cue (helicopters overhead), with the back filter for front/back;
   - each ear at 0.707 of the voice's gain (a frontal source has the original's power);
   - plus a shared bus of eight early reflections (8-37 ms, alternate sides, lowpassed, send 0.12) for
     externalisation; the game's own I3DL2 reverb stays the room.
5. **Speakers**: the game's power pan (`sqrt((1 -+ x) / 2)`) from the same direction with the air / behind pole.

Parameters glide across each render call (sub-blocks of 32 frames; delays and gains ramp per sample), so moving sources
and the listener's turns don't step or click. A voice's filters start afresh when the mode changes; a voice the module
stops calling positional (`w[1] = 0`) goes back to the plain mix.

### Why a model, not measured HRTFs

A measured set (MIT's KEMAR, CIPIC, SADIE...) means vendoring data under its licence and convolving 128-512 taps per ear
per voice (play3's fights run 20-40 positional voices: a 128-tap convolution is ~500 M multiply-adds a second, far past
the handheld budget without partitioned FFT convolution). The structural model needs no data (nothing to license: it
is the paper's formulas and coefficient table), costs ~40 operations a sample a voice, and gives the cues that matter
for a third-person game: lateral position (ITD, head shadow), front/back (shadow, back filter) and elevation (pinna).
A measured set could be added later as another choice, behind the same `aud_spatial` words.

### Co-op

With a local view on another player's Hulk (coop.c; online guests), `hulk_wasm_coop_listen_xform` gives the game
camera's and the local camera's camera-to-world matrices; the module moves the game's listener with the picture's camera
(the listener in the game camera's frame, put in the local camera's). The game's own volumes stay the host camera's
(they are game state), so since wsnd1 the module makes each positional voice's power again from the local listener and
sends it absolute (`aud_spatial` positional word 2; the last word the power, not a ratio): the HAL's own sum
(0x00258f90, stereo: per emitter gain^2 x (1 - +0x48) x amount^4 x (1 - +0x4c), times the channel's base^4 and the
player's scale^4; checked against the game's bins from the game's listener to 0.01 dB) with each emitter's distance and
behind factors from the local listener and its cone factor kept from the game's. The runner takes the voice's gain as
that power's root times its volume. With the row at Original such a peer's runner is in mode 3: Speakers' pan (the
game's own power pan) from the local direction, with no air or behind filter. A guest's own blows 85 units from the
host's camera: -97 dB in the game's bins (silent before), -9 dB from his own camera (co-op test, job 115852). Centre /
LFE bins and the I3DL2 send stay the game's. Before wsnd1 the voice was scaled by the ratio of the factors (at most
x16), and a sound past its max distance from the host's camera stayed silent.

### Rollback, restores

Resimulated frames skip the mirror (`ff_ring_resim`, as before). `ff_audio_restored` now also gives every restored voice
its channel's mix bin volumes and spatial words and the reverb the HAL's current I3DL2 words (*0x004e5ce0 +0x38), so no
voice plays a frame at the default volumes (0 dB front pair) or at another place after a restore (both modes).

## Knobs and tests

- `HULK_SETTINGS=remastered=1,spatial_audio=1|2` pins the row.
- `HULK_SPATIAL=pinna,er,air,rear,level` (defaults 0.5, 0.12, 22, 0.6, 0.707); `HULK_SPATIAL_LOG=1` logs mode changes.
- `HULK_AUDIO_LOG=1`: every 5 s of audio also `audio: mix X% of a core (mode M, N spatial voices)`: the mixer's render
  time over the audio time it rendered.
- Offline renders (tests only): `HULK_AUDIO=2` mixes in replays too, within `HULK_AUDIO_FRAMES=A:B` (replay frames;
  the mirror is made from the model when the window opens), with `HULK_AUDIO_CAPTURE=FILE.wav`. Replays run the model's
  replay clock (800 frames a DoWork), so a stretch keeps its pitch but plays ~1.5x longer than its game time. Game audio
  is derived content: WAVs stay under build/.

## Measurements (2026-11-29, app builds 113220 / control 113221 at 6887c73ec)

- **Game state.** play3 to 60,000 with the mixer on in the replay (`HULK_AUDIO=2`) and `spatial_audio=1`: records
  byte-identical to the HEAD control's (113225); with `spatial_audio=2` and the replay's usual no-mix: identical (113226).
  The module only reads game memory; the row is sound only.
- **Restores.** rolltest 900:2500 with Headphones and `HULK_AUDIO_CHECK=1`: identical after the restore (113230); co-op
  4000 frames with `HULK_COOP_MISPREDICT=7` (145 / 160 rollbacks on host / guest1): ok (113231). The mirror-vs-model check
  reports the same 2-byte position offsets on HEAD's control (113235, from frame 901: an older mirror rounding, not this
  change).
- **Free play.** A scripted free run (input:6000, the Hulk running from 2,200) renders 1.5-6 positional voices once in
  the city (113238); play3 1,500-5,000: 2-14 (113237); 15,000-17,400: 6.6 on average, 19 at most (5 s windows).
- **Left / right.** Over play3 15,000-17,400 (100 ms windows), the channel balance of Speakers correlates 1.00 with
  Original's (the same pan law and sign) and Headphones' 0.77 (its own cues); mean levels within 0.05 dB of Original.
- **Cost** (the mixer's render time over the audio rendered, a share of one core at real time):

  | | Original | Speakers | Headphones |
  |---|---|---|---|
  | play3 15,000-17,400 on studio (M2 Ultra), mean / max of 5 s windows | 0.29 / 0.46% | 0.34 / 0.57% | 0.61-0.87 / 1.1-1.5% |
  | 20 looping voices, laptop M3 (loaded), same process | 0.35% | 0.50% | 1.05% |
  | 40 looping voices, laptop M3 (loaded), same process | 0.73% | 1.03% | 2.06% |

  (studio's numbers come from separate jobs on a shared host: the Headphones row is the range of two runs; the laptop
  rows are build/waudio1/t/b.cpp, one process.) Headphones adds ~0.034% of an M3 core a positional voice. On the
  Ally X class (Zen 5, scalar SSE code of about the M3's speed a clock) expect about the same: under 1% in play3's busy
  stretches and ~2-2.7% with 40 positional voices at once, inside the 3% target. The rendering runs on the main thread
  (aud_tick), not a mixer thread.
- **Renders** (local only, never committed: game audio): build/waudio1/audio/play3-15000-17400-{original,headphones,
  speakers}.wav (121 s each: the replay clock spreads 2,400 frames over ~1.5x their game time; pitch is right).
