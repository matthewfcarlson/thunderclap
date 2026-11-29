// Rumble, the runner's side (wrumble1, D257c; docs/rumble.md): the module's words (gfx/rumble.c, gfx_quality
// 0x120..0x124, caught in app.cpp) become each pad's motor levels, mixed here and played by input.cpp (on macOS from
// the "hulk-pad" thread, wpad1; elsewhere from the main thread). Host state only: nothing here reaches the module.
//
// A pad's output is the larger of the game's own two motors (Original and Enhanced) and the sum of the Enhanced
// effects still playing, plus a continuous hum while the Hulk sprints and a pulse while the charging sprint charges;
// then the Rumble Strength scale. Each effect is an envelope (attack, hold, decay) on the low (large) and high (small)
// motors and on the impulse triggers, its length and level by the event's strength. The right trigger's DualSense
// resistance follows the charge (input.cpp sends it only to a PS5 pad).
//
// HULK_RUMBLE_LOG=1 (the runner reads the same knob as the module) logs each effect started and the setting.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mutex>

#include <SDL3/SDL.h>

#include "rumble.h"

namespace {

enum { RB_HIT = 1, RB_SMASH, RB_STEP, RB_LAND, RB_PICKUP, RB_THROW, RB_BREAK, RB_BLAST, RB_HURT, RB_KINDS };
const char* const kNames[] = {"?", "hit", "smash", "step", "land", "pickup", "throw", "break", "blast", "hurt"};

// per kind: low, high motor, left, right trigger (0..1 at strength 1); attack, hold, decay (ms at strength 1); how
// much the strength stretches the hold and decay (0: fixed length)
struct Shape {
    float lo, hi, tl, tr;
    float attack, hold, decay, stretch;
};
const Shape kShapes[RB_KINDS] = {
    {0, 0, 0, 0, 0, 0, 0, 0},
    {0.45f, 0.90f, 0.25f, 0.55f, 0, 25, 70, 0.3f},      // hit: a sharp knock
    {1.00f, 0.50f, 0.45f, 0.45f, 0, 60, 260, 0.8f},     // smash: a heavy thud
    {0.40f, 0.05f, 0.00f, 0.00f, 0, 18, 40, 0.0f},      // step: a tick
    {1.00f, 0.35f, 0.30f, 0.30f, 0, 40, 220, 0.9f},     // land: by the fall
    {0.60f, 0.20f, 0.30f, 0.30f, 40, 60, 150, 0.0f},    // pickup: a heave
    {0.50f, 0.85f, 0.00f, 0.70f, 0, 30, 140, 0.0f},     // throw: a snap
    {0.70f, 0.60f, 0.20f, 0.20f, 0, 40, 160, 0.4f},     // break: a crunch
    {1.00f, 0.60f, 0.35f, 0.35f, 10, 120, 600, 0.9f},   // blast: a long roll
    {0.80f, 1.00f, 0.60f, 0.10f, 0, 50, 200, 0.5f},     // hurt: a jolt
};

struct Effect {
    uint64_t t0;
    float s;
    int kind;
};
enum { MAXFX = 24 };

struct Pad {
    Effect fx[MAXFX];
    int nfx;
    float game_lo, game_hi;     // the game's motors, 0..1
    float sprint, charge;       // the continuous word, 0..1
};

std::mutex g_mu;
Pad g_pad[HULK_RUMBLE_PADS];
int g_mode = 1;                 // 0 off, 1 original, 2 enhanced
float g_scale = 1.0f;
uint32_t g_head;                // an event's first word, until its frame commits it
uint64_t g_plays;

int log_on()
{
    static int l = -1;
    if (l < 0)
        l = getenv("HULK_RUMBLE_LOG") ? atoi(getenv("HULK_RUMBLE_LOG")) : 0;
    return l;
}

float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

float envelope(const Effect& e, uint64_t now, float* done)
{
    const Shape& sh = kShapes[e.kind];
    float st = 1.0f + sh.stretch * (e.s - 0.5f);
    float a = sh.attack, h = sh.hold * st, d = sh.decay * st, t = (float)(now - e.t0);
    *done = t >= a + h + d;
    if (t < a)
        return a > 0 ? t / a : 1.0f;
    if (t < a + h)
        return 1.0f;
    if (t < a + h + d) {
        float x = 1.0f - (t - a - h) / d;
        return x * x;           // (a quick fall, then a tail)
    }
    return 0.0f;
}

} // namespace

extern "C" void hulk_app_rumble_word(uint32_t i, uint32_t w)
{
    std::lock_guard<std::mutex> lk(g_mu);
    switch (i) {
    case 0:
        g_head = w;
        break;
    case 1: {                   // the event's frame: commit
        int kind = (int)(g_head & 0xff), p = (int)(g_head >> 8 & 3);
        float s = (float)(g_head >> 16 & 0xff) / 255.0f;
        g_head = 0;
        if (kind <= 0 || kind >= RB_KINDS || p >= HULK_RUMBLE_PADS || g_mode != 2)
            break;
        Pad& pd = g_pad[p];
        if (pd.nfx == MAXFX) {          // (full: the oldest goes)
            memmove(pd.fx, pd.fx + 1, sizeof(Effect) * (MAXFX - 1));
            pd.nfx--;
        }
        pd.fx[pd.nfx++] = Effect{SDL_GetTicks(), s, kind};
        g_plays++;
        if (log_on())
            fprintf(stderr, "hulk-app: rumble: frame %u: pad %d %s %.2f (%llu played)\n", w, p, kNames[kind],
                    (double)s, (unsigned long long)g_plays);
        break;
    }
    case 2: {
        int p = (int)(w & 3);
        if (p < HULK_RUMBLE_PADS)
            g_pad[p].sprint = (float)(w >> 8 & 0xff) / 255.0f, g_pad[p].charge = (float)(w >> 16 & 0xff) / 255.0f;
        break;
    }
    case 3: {
        int p = (int)(w & 3);
        if (p < HULK_RUMBLE_PADS)
            g_pad[p].game_lo = (float)(w >> 8 & 0xff) / 255.0f, g_pad[p].game_hi = (float)(w >> 16 & 0xff) / 255.0f;
        break;
    }
    case 4:
        g_mode = (int)(w & 0xff);
        g_scale = (float)(w >> 8 & 0xff) / 100.0f;
        if (g_mode != 2)
            for (Pad& pd : g_pad)
                pd.nfx = 0, pd.sprint = pd.charge = 0;
        if (log_on())
            fprintf(stderr, "hulk-app: rumble: mode %d strength %.0f%%\n", g_mode, (double)(g_scale * 100.0f));
        break;
    }
}

extern "C" int hulk_rumble_mix(unsigned port, uint64_t now, HulkRumbleOut* o)
{
    memset(o, 0, sizeof *o);
    if (port >= HULK_RUMBLE_PADS)
        return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_mode == 0)
        return 0;
    Pad& pd = g_pad[port];
    float lo = 0, hi = 0, tl = 0, tr = 0;
    int n = 0;
    for (int i = 0; i < pd.nfx; i++) {
        float done;
        float e = envelope(pd.fx[i], now, &done);
        if (done)
            continue;
        const Shape& sh = kShapes[pd.fx[i].kind];
        float s = pd.fx[i].s;
        lo += sh.lo * s * e, hi += sh.hi * s * e, tl += sh.tl * s * e, tr += sh.tr * s * e;
        pd.fx[n++] = pd.fx[i];
    }
    pd.nfx = n;
    if (g_mode == 2) {
        float t = (float)(now % 100000) / 1000.0f;
        float pulse = 0.5f + 0.5f * sinf(t * 6.2831853f * 7.0f);
        lo += 0.10f * pd.sprint + pd.charge * (0.18f + 0.12f * pulse);
        hi += pd.charge * 0.15f * pulse;
        tr += pd.charge * (0.25f + 0.25f * pulse);
        o->resist_r = (uint8_t)(clamp01(pd.charge) > 0.02f ? 40.0f + 170.0f * clamp01(pd.charge) : 0.0f);
    }
    lo = fmaxf(clamp01(lo), pd.game_lo) * g_scale;
    hi = fmaxf(clamp01(hi), pd.game_hi) * g_scale;
    o->lo = (uint16_t)(clamp01(lo) * 65535.0f);
    o->hi = (uint16_t)(clamp01(hi) * 65535.0f);
    o->tl = (uint16_t)(clamp01(tl * g_scale) * 65535.0f);
    o->tr = (uint16_t)(clamp01(tr * g_scale) * 65535.0f);
    return o->lo || o->hi || o->tl || o->tr || o->resist_r;
}
