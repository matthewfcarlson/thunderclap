/* Weather's view of the game (wrain1, D255; run/app/weather.cpp, docs/weather.md; HULK_WASM_GFX=1 builds only).
 *
 * The game has no weather; the runner's rain needs one fact it cannot see in the draw stream: which location is
 * loaded (the desert never rains). It is read here, in the module, and handed to the runner at each present as one
 * word through the gfx_quality import (what 0x10e, caught in app.cpp; not an rm::Quality row), as lens.c's are.
 * Picture only: nothing here writes game memory, and the word's last value is host state.
 *
 *   bits 0..1   0 no world (the front end), 1 a dry location (the desert tutorial, the proving ground, interiors and
 *               facilities), 2 an open sky that may rain (downtown in any light, the outskirts, the church, the
 *               crossroads, the dam, Banner's cabin)
 *   bits 8..31  the location's name, FNV-1a (the high 24 bits): the runner's schedule differs by location
 *
 * The name is CWorldStreamManager's (CGame's +0x28, CGame the World's +0x54: FUN_000862a0) char[32] at +4, the
 * location's folder name (`downtown_night`, `outskirts_day`, `desert_tutorial_dusk`: docs/playthrough.md).
 * HULK_WEATHER_LOG=1 logs it.
 *
 * (wweather2) The schedule's clock is the game's virtual clock, SIM->clock (game state: every co-op peer has the same
 * at a frame, and a restore puts it back), sent at each present as word 0x10f: its milliseconds, low 32 bits (the
 * runner unwraps it by the signed difference). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define WORLD_PTR 0x004dd700u          /* the World: +0x54 CGame (+0x28 the stream manager) */

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }

static int open_sky(const char* s) {
    static const char* const wet[] = {"downtown", "outskirts", "church", "crossroads", "dam", "cabin"};
    for (unsigned i = 0; i < sizeof wet / sizeof wet[0]; i++)
        if (strstr(s, wet[i])) return 1;
    return 0;
}

uint32_t hulk_wasm_weather_location(void) {
    uint32_t w = rd(WORLD_PTR), g = w ? rd(w + 0x54) : 0, m = g ? rd(g + 0x28) : 0;
    if (!m) return 0;
    const unsigned char* p = (const unsigned char*)PTR(m + 4);
    char name[33];
    int n = 0;
    for (; n < 32 && p[n]; n++) {
        if (p[n] < 0x20 || p[n] > 0x7e) return 0;
        name[n] = (char)(p[n] >= 'A' && p[n] <= 'Z' ? p[n] + 32 : p[n]);
    }
    if (!n) return 0;
    name[n] = 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) h = (h ^ (unsigned char)name[i]) * 16777619u;
    uint32_t v = (h & 0xffffff00u) | (open_sky(name) ? 2u : 1u);
    static uint32_t logged;
    if (v != logged && getenv("HULK_WEATHER_LOG") && atoi(getenv("HULK_WEATHER_LOG")) > 0) {
        fprintf(stderr, "hulk: weather: frame %u: location '%s' (%s)\n", SIM->frame, name,
                (v & 3) == 2 ? "open sky" : "dry");
        logged = v;
    }
    return v;
}

uint32_t hulk_wasm_weather_clock(void) { return (uint32_t)(SIM->clock / (HULK_TSC_HZ / 1000)); }
