/* The app's audio, the module's half (docs/wasm-port.md "The macOS app"): dsound_null.c is the one model of the voices
 * the game reads (status, positions on the virtual clock: D222); this observer hands each DirectSound call, once done,
 * and each advance of the voices, before it happens, to the runner's mixer (src/platform/sdl/audio/hulk_audio.cpp in
 * run/app/audio.cpp: `hulk` imports aud_*). The mixer keeps a mirror of the voices that the same calls and the same
 * advances drive (the same cursor arithmetic), renders the frames of each advance (aud_tick) and queues them to the
 * device: it produces the samples the model played and nothing flows back. HULK_AUDIO_CHECK=1 compares the mirror
 * with the model before every advance and logs (and repairs) a difference.
 *
 * The shapes are audio_dsound.cpp's (the radsound HAL's call sites): DSBUFFERDESC {size, flags, bytes, format*,
 * mixbins*}, WAVEFORMATEX {u16 tag (1 PCM, 0x69 Xbox ADPCM), u16 channels, u32 rate, ..., u16 bits at +14}, mixbins
 * {u32 count, pairs*}, pair {u32 bin, s32 volume (mB)}, the I3DL2 listener as 12 words. A voice is named by the
 * buffer's handle (its address in the arena). On only with the pddi front end and outside replays (HULK_AUDIO=0:
 * off; =1: on without a renderer too, e.g. HULK_GFX_RENDERER=null; =2: in replays too, below). */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define GI(name) __attribute__((import_module("hulk"), import_name(#name)))
GI(aud_create) void ga_create(uint32_t voice, int32_t codec, int32_t channels, int32_t bits, uint32_t rate,
                              const uint32_t* bins, uint32_t nbins);
GI(aud_release) void ga_release(uint32_t voice);
GI(aud_data) void ga_data(uint32_t voice, const void* data, uint32_t bytes);
GI(aud_play) void ga_play(uint32_t voice, int32_t loop);
GI(aud_stop) void ga_stop(uint32_t voice);
GI(aud_position) void ga_position(uint32_t voice, uint32_t bytes);
GI(aud_frequency) void ga_frequency(uint32_t voice, uint32_t hz);
GI(aud_headroom) void ga_headroom(uint32_t voice, uint32_t mb);
GI(aud_bins) void ga_bins(uint32_t voice, const uint32_t* bins, uint32_t nbins);
GI(aud_listener) void ga_listener(const uint32_t* words12);
GI(aud_tick) void ga_tick(uint32_t frames);
GI(aud_status) uint32_t ga_status(uint32_t voice);
GI(aud_resync) void ga_resync(uint32_t phase, uint32_t voice, const uint32_t* words9);
GI(aud_where) uint32_t ga_where(uint32_t voice);
GI(aud_spatial) void ga_spatial(uint32_t voice, const uint32_t* words8);

int hulk_wasm_gfx_on(void);
int ff_replay_active(void);

static uint32_t rd32(uint32_t a, uint32_t off) {
    uint32_t v;
    memcpy(&v, (const uint8_t*)PTR(a) + off, 4);
    return v;
}
static uint32_t rd16(uint32_t a, uint32_t off) {
    uint16_t v;
    memcpy(&v, (const uint8_t*)PTR(a) + off, 2);
    return v;
}
/* mixbins -> {bin, volume} pairs (at most 16) */
static uint32_t bins(uint32_t mixbins, uint32_t* out) {
    if (!mixbins) return 0;
    uint32_t n = rd32(mixbins, 0), pairs = rd32(mixbins, 4);
    if (!pairs) return 0;
    if (n > 16) n = 16;
    for (uint32_t i = 0; i < n; i++) {
        out[2 * i] = rd32(pairs, 8 * i) & 15;
        out[2 * i + 1] = rd32(pairs, 8 * i + 4);
    }
    return n;
}

int ff_replay_live(void);       /* replay.cpp: a playthrough session's live segment (it plays sound) */
int ff_ring_resim(void);        /* ring.c */
uint32_t ff_replay_frame(void); /* replay.cpp: GameClock::Update calls so far */
void ff_audio_restored(void);
/* (waudio1, tests only) HULK_AUDIO=2 mixes a replay too, between replay frames HULK_AUDIO_FRAMES=A:B (default all):
 * an offline render of a stretch of a recording (HULK_AUDIO_CAPTURE=FILE.wav, the mixer's capture). Replays run the
 * model's replay clock (800 frames a DoWork, dsound_null.c), so the stretch plays its sounds at their own pitch but
 * spread over ~1.5x their game time. The mirror is made from the model when the window opens (as after a restore). */
static int replay_window(void) {
    static int mode = -1;
    static uint32_t a, b;
    static int was;
    if (mode < 0) {
        const char* e = getenv("HULK_AUDIO");
        const char* w = getenv("HULK_AUDIO_FRAMES");
        mode = e && *e == '2';
        a = 0, b = 0xffffffffu;
        if (w && *w) {
            a = (uint32_t)strtoul(w, 0, 10);
            const char* c = strchr(w, ':');
            if (c) b = (uint32_t)strtoul(c + 1, 0, 10);
        }
    }
    if (!mode) return 0;
    uint32_t f = ff_replay_frame();
    int in = f >= a && f < b;
    if (in && !was) {
        was = 1;                    /* (the window opens: the mirror from the model) */
        fprintf(stderr, "audio: replay mixing from frame %u (HULK_AUDIO=2)\n", f);
        ff_audio_restored();
    } else if (!in && was) {
        was = 0;
        fprintf(stderr, "audio: replay mixing ends at frame %u\n", f);
    }
    return in;
}
static int audio_on(void) {
    static int on = -1;
    if (on < 0) {
        const char* r = getenv("HULK_GFX_RENDERER");
        const char* e = getenv("HULK_AUDIO");
        on = (hulk_wasm_gfx_on() || (e && (*e == '1' || *e == '2'))) && !(r && !strcmp(r, "noop")) && !(e && *e == '0');
    }
    /* (wroll3) frames played again after a rollback are not mixed: ff_audio_restored makes the mirror again from the
     * model at the frontier (netplay.c) */
    return on && (!ff_replay_active() || ff_replay_live() || replay_window()) && !ff_ring_resim();
}

/* HULK_AUDIO_CHECK=1: the mirror against the model before each advance, when both stand at the same time (the
 * model's voices: its live list) */
int ff_ds_peek(uint32_t buffer, uint32_t* status, uint32_t* pos);
static void check(void) {
    static int on = -1;
    static unsigned long long diffs;
    if (on < 0) on = getenv("HULK_AUDIO_CHECK") && getenv("HULK_AUDIO_CHECK")[0] == '1';
    if (!on) return;
    for (uint32_t v = SIM->ds_voices; v; v = *(const uint32_t*)PTR(v + 8)) {
        uint32_t st, pos;
        if (!ff_ds_peek(v, &st, &pos)) continue;
        uint32_t ms = ga_status(v) & 1, mp = ga_where(v);
        if (ms != (st & 1) || mp != pos) {
            if (diffs++ < 20)
                fprintf(stderr, "audio check: voice %08x model %u@%u mirror %u@%u (frame %u)\n", v, st & 1, pos, ms,
                        mp, SIM->frame);
            if (!(st & 1)) ga_stop(v);
            else ga_play(v, (int32_t)(st >> 2 & 1));
            ga_position(v, pos);
        }
    }
}

/* ------------------------------------------------------------------------------------------------ Spatial Audio */
/* Spatial Audio (waudio1, D257c; port_settings.c `spatial_audio`, docs/audio.md): 0 Original, 1 Headphones (binaural),
 * 2 Speakers. The game pans its positional sounds itself (radsound's Xbox HAL, src/platform/xbox/audio/unk_258f40.cpp
 * 0x00258f90): each sound player's channel (a DirectSound buffer, mono) takes up to four sources, kinds 8..15 being a
 * positional emitter (player +0x64 + 4 * (kind - 8); 0x0024c810 sets one up: position +0, the emitter's distance
 * gain +0x54, its pan +0x58 and front/back +0x5c, made by 0x0024d140 from the listener *0x004e6200: position +0,
 * forward +0x18, up +0x24) whose pan becomes the channel's four speaker bins' volumes (power pan, SetMixBinVolumes on
 * the channel's mix bin record, channel +0x24). The direction itself never reaches DirectSound. So here, as the game
 * hands a channel's volumes over (the observer below), the channel's emitter is looked up (the players' list,
 * *0x004e5ce0 +0x1c; channel n of a player at +0x20 + 4n) and its direction from the listener, in the listener's frame
 * (x right = up x forward, the game's pan: 0x0024cf20 takes (listener - emitter) . (forward x up); y up; z forward), and its distance go to the runner's mixer with the
 * voice (aud_spatial), which renders that voice's speaker bins' power as one source there (run/app/audio.cpp). Every
 * read is of game memory as the game left it; nothing is written, and the model (dsound_null.c) never hears of it.
 * With a co-op local view on another player's Hulk (coop.c) the listener is moved with the picture's camera (the
 * game's listener in the game camera's frame, put in the local camera's), and the voice's gain follows the emitter's
 * distance and behind factors (0x0024cdd0, 0x0024ce50) from there; the game's own volumes stay the host camera's.
 * (wsnd1) There the voice's positional power is made again from the local listener (w[1] = 2, absolute: the HAL's own
 * sum 0x00258f90 with each emitter's gain from there), so a sound past its max distance from the host's camera (the
 * guest's own blows 80 units away: -40 to -100 dB) is heard as near as it is to the guest; and with the row at
 * Original the runner pans such voices as the game would from the local listener (mode 3: Speakers' pan, no air or
 * behind filter). */
static int g_spatial, g_spatial_sent = -1;      /* the row's value; what the runner was last told (host state) */
void hulk_wasm_spatial_apply(int value) { g_spatial = value >= 0 && value <= 2 ? value : 0; }
int hulk_wasm_coop_listen_xform(float game[16], float local[16]);  /* coop.c */
/* the co-op local listener (host state), looked up once a frame: 1 and the game camera's and the local camera's
 * matrices while this peer's picture follows another player's Hulk */
static int g_lx_ok;
static float g_lx_game[16], g_lx_local[16];
static uint32_t g_lx_frame = 0xffffffffu;
static int listen_local(void) {
    if (g_lx_frame != SIM->frame) {
        g_lx_frame = SIM->frame;
        g_lx_ok = hulk_wasm_coop_listen_xform(g_lx_game, g_lx_local);
    }
    return g_lx_ok;
}
/* the runner's mode: the row's, or 3 (Original's pan from the local listener) at Original with a co-op local view */
static int sp_mode(void) { return g_spatial ? g_spatial : listen_local() ? 3 : 0; }

#define DS_STATE 0x004e5ce0u        /* the radsound Xbox HAL's state: +0x1c the players' list, +0x38 the I3DL2 words */
#define LISTENER_PTR 0x004e6200u    /* the positional listener */
static int okp(uint32_t a, uint32_t n) {
    uint32_t top = (uint32_t)__builtin_wasm_memory_size(0) * 65536u;
    return a >= 0x1000 && a < top && n <= top - a;
}
static float rdf(uint32_t a, uint32_t off) {
    float v;
    memcpy(&v, (const uint8_t*)PTR(a) + off, 4);
    return v;
}
/* the sound player one of whose channels is CH (by channel pointer), or whose channel's buffer is BUF; 0 */
static uint32_t player_of(uint32_t ch, uint32_t buf, uint32_t* chan) {
    uint32_t st = okp(DS_STATE, 4) ? rd32(DS_STATE, 0) : 0;
    if (!okp(st, 0x40)) return 0;
    uint32_t p = rd32(st, 0x1c);
    for (int guard = 0; p && guard < 4096; guard++) {
        if (!okp(p, 0x88)) return 0;
        uint32_t sample = rd32(p, 0x60), count = okp(sample, 0x18) ? (rd32(sample, 0x14) >> 4) & 31 : 0;
        for (uint32_t n = 0; n < count && n < 16; n++) {
            uint32_t c = rd32(p, 0x20 + 4 * n);
            if (c && (c == ch || (buf && okp(c, 0x80) && rd32(c, 0x7c) == buf))) {
                *chan = c;
                return p;
            }
        }
        p = rd32(p, 0);
    }
    return 0;
}
static float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void norm3(float* a) {
    float l = sqrtf(dot3(a, a));
    if (l > 1e-12f) a[0] /= l, a[1] /= l, a[2] /= l;
}
/* a point / direction in the game camera's frame put in the local camera's (camera-to-world rows: right, up,
 * forward, position) */
static void xform(const float* g, const float* l, const float* in, float* out, int point) {
    float d[3] = {in[0], in[1], in[2]};
    if (point) d[0] -= g[12], d[1] -= g[13], d[2] -= g[14];
    float c[3] = {dot3(d, g), dot3(d, g + 4), dot3(d, g + 8)};
    for (int i = 0; i < 3; i++) out[i] = c[0] * l[i] + c[1] * l[4 + i] + c[2] * l[8 + i] + (point ? l[12 + i] : 0.0f);
}
/* the emitter's distance (0x0024cdd0) and behind (0x0024ce50) factors from a listener at P facing F */
static float emitter_gain(uint32_t e, const float* P, const float* F) {
    float d[3] = {rdf(e, 0) - P[0], rdf(e, 4) - P[1], rdf(e, 8) - P[2]};
    float dist = sqrtf(dot3(d, d)), mn = rdf(e, 0x3c), mx = rdf(e, 0x40), ro = rdf(e, 0x44), g;
    if (dist <= mn) g = 1.0f;
    else if (dist >= mx) g = 0.0f;
    else g = powf(ro, (dist - mn) / (mx - mn));
    float fl = sqrtf(dot3(F, F));
    if (dist > 0 && fl > 0) {
        float r = dot3(d, F) / (dist * fl);           /* (0x0024ce50: the cosine of the angle to the forward) */
        if (!(r > 0.0f)) g *= r > -0.58f ? 1.0f - r * -0.862069f : 0.5f;
    }
    return g;
}
/* the spatial words of the voice whose channel is CH (in player P): W = {mode, 1, x, y, z, distance, gain ratio}; 0
 * when the channel has no positional source */
static int spatial_words(uint32_t p, uint32_t ch, uint32_t* w) {
    memset(w, 0, 8 * 4);
    w[0] = (uint32_t)sp_mode();
    uint32_t e = 0;
    float best = 0;
    if (!okp(ch, 0x80)) return 0;
    for (int j = 0; j < 4; j++) {
        uint32_t kind = rd32(ch, 4 * j);
        float amount = rdf(ch, 0x10 + 4 * j);
        if (kind >= 8 && kind <= 15 && amount > best) {
            uint32_t h = rd32(p, 0x64 + 4 * (kind - 8));
            if (okp(h, 0x64)) e = h, best = amount;
        }
    }
    uint32_t L = okp(LISTENER_PTR, 4) ? rd32(LISTENER_PTR, 0) : 0;
    if (!e || !okp(L, 0x30)) return 0;
    float P[3] = {rdf(L, 0), rdf(L, 4), rdf(L, 8)}, F[3] = {rdf(L, 0x18), rdf(L, 0x1c), rdf(L, 0x20)},
          U[3] = {rdf(L, 0x24), rdf(L, 0x28), rdf(L, 0x2c)};
    float ratio = 1.0f;
    int absolute = 0;
    if (listen_local()) {                               /* (a co-op local view: the picture's listener) */
        const float *gm = g_lx_game, *lm = g_lx_local;
        float P2[3], F2[3], U2[3];
        xform(gm, lm, P, P2, 1), xform(gm, lm, F, F2, 0), xform(gm, lm, U, U2, 0);
        /* (wsnd1) the channel's positional power as 0x00258f90 sums it (stereo: each emitter's left and right
         * shares add up to its gain^2 x (1 - occlusion +0x48) x amount^4 x (1 - +0x4c), times base^4 x scale^4),
         * each emitter's gain from the local listener: distance and behind, its cone kept from the game's own */
        float bs = rdf(ch, 0x20), sc = rdf(p, 0x14), pw = 0;
        for (int j = 0; j < 4; j++) {
            uint32_t kind = rd32(ch, 4 * j), h;
            if (kind < 8 || kind > 15 || !okp(h = rd32(p, 0x64 + 4 * (kind - 8)), 0x64)) continue;
            float am = rdf(ch, 0x10 + 4 * j), g0 = rdf(h, 0x54), b0 = emitter_gain(h, P, F), cone = 1.0f;
            if (b0 > 1e-4f) cone = g0 / b0;
            if (!(cone >= 0.0f)) cone = 0.0f;
            if (cone > 1.0f) cone = 1.0f;
            float g1 = emitter_gain(h, P2, F2) * cone;
            pw += g1 * g1 * (1.0f - rdf(h, 0x48)) * am * am * am * am * (1.0f - rdf(h, 0x4c));
        }
        pw *= bs * bs * bs * bs * sc * sc * sc * sc;
        ratio = pw > 2.0f ? 2.0f : pw;                  /* (two bins at 0 dB at most) */
        absolute = 1;
        memcpy(P, P2, 12), memcpy(F, F2, 12), memcpy(U, U2, 12);
    }
    norm3(F);
    float k = dot3(U, F);
    U[0] -= k * F[0], U[1] -= k * F[1], U[2] -= k * F[2];
    norm3(U);
    float R[3] = {U[1] * F[2] - U[2] * F[1], U[2] * F[0] - U[0] * F[2], U[0] * F[1] - U[1] * F[0]};  /* up x forward */
    float d[3] = {rdf(e, 0) - P[0], rdf(e, 4) - P[1], rdf(e, 8) - P[2]};
    float v[5] = {dot3(d, R), dot3(d, U), dot3(d, F), sqrtf(dot3(d, d)), ratio};
    for (int i = 0; i < 5; i++)
        if (!(v[i] == v[i]) || v[i] > 1e7f || v[i] < -1e7f) return 0;     /* (no NaN or wild words to the mixer) */
    w[1] = absolute ? 2 : 1;
    memcpy(&w[2], v, sizeof v);
    return 1;
}
/* the runner's mode follows the row (checked at each advance) */
static void spatial_mode(void) {
    int m = sp_mode();
    if (m == g_spatial_sent) return;
    uint32_t w[8] = {(uint32_t)m};
    ga_spatial(0, w);
    g_spatial_sent = m;
}
/* SetMixBinVolumes(buffer, &channel->mixbins) was observed: the voice's direction with it */
static void spatial_obs(uint32_t buffer, uint32_t mixbins) {
    if (!mixbins || !sp_mode()) return;
    spatial_mode();
    uint32_t ch = mixbins - 0x24, c, w[8] = {0};
    uint32_t p = player_of(ch, 0, &c);
    if (!p || !spatial_words(p, ch, w)) w[1] = 0;
    w[0] = (uint32_t)sp_mode();
    ga_spatial(buffer, w);
}

/* a snapshot was put back (sched.c HULK_ROLLTEST; rollback): the mirror is made again from the model's voices (a
 * voice the mirror lacks is created with the default mix bins; the mirror's voices the model lacks are released).
 * (waudio1) Then each voice whose sound player is found takes its channel's mix bin volumes and its spatial words as
 * the game left them, and the reverb its I3DL2 words (the HAL's current set), so no voice plays a frame at the
 * default volumes or another voice's place. */
int ff_ds_describe(uint32_t buffer, uint32_t* w);
void ff_audio_restored(void) {
    if (!audio_on()) return;
    uint32_t w[9];
    ga_resync(0, 0, w);
    for (uint32_t v = SIM->ds_voices; v; v = *(const uint32_t*)PTR(v + 8))
        if (ff_ds_describe(v, w)) ga_resync(1, v, w);
    ga_resync(2, 0, w);
    uint32_t st = okp(DS_STATE, 4) ? rd32(DS_STATE, 0) : 0;
    if (okp(st, 0x68)) ga_listener(PTR(st + 0x38));
    g_spatial_sent = -1;
    if (sp_mode()) spatial_mode();
    for (uint32_t v = SIM->ds_voices; v; v = *(const uint32_t*)PTR(v + 8)) {
        uint32_t ch, pairs[32], sw[8];
        uint32_t p = player_of(0, v, &ch);
        if (!p) continue;
        uint32_t n = bins(ch + 0x24, pairs);
        if (n) ga_bins(v, pairs, n);
        if (sp_mode()) {
            if (!spatial_words(p, ch, sw)) sw[1] = 0;
            ga_spatial(v, sw);
        }
    }
}

/* the voices are about to move on by FRAMES (dsound_null.c): the mixer renders them from its mirror, which is the
 * model as it is now */
void ff_audio_tick(uint32_t frames) {
    if (!audio_on()) return;
    check();
    spatial_mode();
    ga_tick(frames);
}

void ff_audio_obs(uint32_t fn, const uint32_t* a) {
    if (!audio_on()) return;
    uint32_t pairs[32];
    switch (fn) {
    case 0x003c9ea7: {          /* CreateSoundBuffer(ds, desc, buffer**, unk) */
        uint32_t desc = a[1], fmt = desc ? rd32(desc, 12) : 0, mix = desc ? rd32(desc, 16) : 0;
        int codec = 0, channels = 1, bits = 16;
        uint32_t rate = 48000;
        if (fmt) {
            codec = rd16(fmt, 0) == 0x69;
            channels = (int)rd16(fmt, 2);
            rate = rd32(fmt, 4);
            bits = (int)rd16(fmt, 14);
        }
        uint32_t n = bins(mix, pairs);
        ga_create(rd32(a[2], 0), codec, channels, bits, rate, mix ? pairs : 0, n);
        break;
    }
    case 0x003c4737: ga_release(a[0]); break;
    case 0x003c93c9: ga_data(a[0], PTR(a[1]), a[1] ? a[2] : 0); break;
    case 0x003c6bbe: ga_play(a[0], (int32_t)(a[3] & 1)); break;
    case 0x003c6c06: ga_stop(a[0]); break;
    case 0x003c6cde: ga_position(a[0], a[1]); break;
    case 0x003c89b1: ga_frequency(a[0], a[1]); break;
    case 0x003c6b86: ga_headroom(a[0], a[1]); break;
    case 0x003c6ba2: {
        uint32_t n = bins(a[1], pairs);
        ga_bins(a[0], pairs, n);
        spatial_obs(a[0], a[1]);
        break;
    }
    case 0x003ca02f: if (a[1]) ga_listener(PTR(a[1])); break;
    }
}
