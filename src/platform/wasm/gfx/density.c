/* Density and Military Response (port_settings.c `density` / `military`, wcrowd1, D257c; docs/density.md;
 * HULK_WASM_GFX=1 builds only).
 *
 * Density raises the city's ambient caps, Military Response the heat (ERS) waves and the character cap, both through
 * the game's own tuning: the values the location and mission scripts hand the game are scaled on their way in, and
 * the game's spawners do the rest. Nothing is spawned behind the game's back.
 *
 *   amb_SetMaxActiveCivilianCount 0x00079370 (__stdcall int): DAT_004dd040, the original refuses above 20 (the civilian
 *     list is 20 entries, CAmbientsManager +0x354c); downtown asks 10.
 *   amb_SetMaxTotalVehicleCount 0x00079440 (thiscall int): +0x3748, at most 20 (the vehicle list, +0x374c); downtown 18.
 *   amb_SetMaxActiveVehicleCount 0x00079420 (thiscall int): +0x3744, at most the total; downtown 7.
 *   amb_SetMaxActiveCattleCount 0x0007abc0 (__stdcall int): DAT_004dd044, at most 10 (the cows' list).
 *   CEncounterGenerator's add 0x001f93e0 (thiscall: template, min, max, total, ...; tvm_AddCharacterToEncounterGenerator
 *     0x001fdc90 is its only caller, from another TU): for the heat response's generators only ("cloud" and
 *     "strike_team", which every location script builds; c00m10 its own strike team), min / max / total grow. A
 *     mission's own generators keep their counts (its objectives count them).
 *   CActorManager +0x32c, the character cap (9 from the constructor 0x00025a90, never set by a script): 0x0002b590,
 *     after every spawn, kills the lowest-priority expendable while more characters live. It grows with the waves (and
 *     by the co-op session's extra Hulks, which are never expendable), and the civilians' share of it
 *     (DAT_0049b894 = 8: 0x00080900 thins the civilians by characters / 8) follows it. Written before each
 *     UpdateSimulation (tutorial_skip.c's hook), and put back to 9 / 8 when the row returns to Original.
 *
 * The scaled values: round(v * k) (k = 1.5 More, 2 Lots), never above the original's own limits; 0 stays 0 (a
 * mission that turns the city off keeps it off). The hooks remember each script value (game state), so a change of
 * Density re-sends them through the bindings before the next update, and the character cap follows at once; a change
 * of Military Response reaches the waves the next time the heat adds one.
 *
 * Both change the simulation, so they are per session (port_settings.c changes_game): replays and tests pin them
 * Original, netplay guests take the host's. With both at Original every hook passes the values through untouched.
 * The hooks read only the settings (the same on every peer and in a resimulation); what they wrote into the game is
 * game state, and ours (the scripts' values, the level applied, the cap flag) lives in hulk_game_state.
 * HULK_DENSITY_LOG=1 logs every scaled value and cap change, 2 the live counts too, 3 every encounter add. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

#define WORLD_PTR 0x004dd700u           /* +0x20 the actor manager */
#define AM_COUNT 0x0c                   /* the live characters (ids at +0x10, 69 of them) */
#define AM_LIMIT 0x32c                  /* the character cap */
#define AM_IDS_MAX 69
#define ORIGINAL_LIMIT 9
#define ALLOWED_CHARS 0x0049b894u       /* amb_SetAllowedCharacterCount's word (8) */
#define ORIGINAL_ALLOWED 8
#define ENC_TITLE 0x41c                 /* CEncounterGenerator's name (decls/encounter.h title) */

static int g_density, g_military;       /* 0 Original, 1 More, 2 Lots (the settings: every peer's the same) */
/* game state: the scripts' own values (what they last asked, before scaling), the manager they went to, the Density
 * level they are in force at, and whether the character cap is ours */
GAME_STATE static struct {
    int32_t civ, total, active, cattle;
    int32_t have;                       /* bits: 1 civ, 2 total, 4 active, 8 cattle */
    uint32_t amb;                       /* CAmbientsManager (the vehicle bindings' this) */
    int32_t applied;                    /* the Density level the ambient caps were last set at */
    int32_t cap_set;
} g_d;

int ff_ring_resim(void);                /* ring.c (wroll2): frames played again after a rollback log nothing */
static int log_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_DENSITY_LOG") ? atoi(getenv("HULK_DENSITY_LOG")) : 0;
    return ff_ring_resim() ? 0 : v;
}
static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }

void hulk_wasm_density_apply(int value) { g_density = value >= 0 && value <= 2 ? value : 0; }
void hulk_wasm_military_apply(int value) { g_military = value >= 0 && value <= 2 ? value : 0; }

/* HULK_DENSITY_FROM=F (tests): both rows count as Original before frame F (a replay keeps the recording's path to a
 * busy place, then the rows take hold there) */
static int levels_from(void) {
    static int f = -1;
    if (f < 0) f = getenv("HULK_DENSITY_FROM") ? atoi(getenv("HULK_DENSITY_FROM")) : 0;
    return f;
}
static int density_level(void) { return (int)SIM->frame >= levels_from() ? g_density : 0; }
static int military_level(void) { return (int)SIM->frame >= levels_from() ? g_military : 0; }

/* v scaled for level (1: x1.5, 2: x2), rounded half up, at most cap; values <= 0 stay */
static int scaled(int v, int level, int cap) {
    if (v <= 0 || level <= 0) return v;
    int s = level == 1 ? (3 * v + 1) / 2 : 2 * v;
    return s > cap ? (v > cap ? v : cap) : s;
}

static void scale_arg(void* st, int i, int level, int cap, const char* what) {
    int v = (int)ARG(i), s = scaled(v, level, cap);
    if (s == v) return;
    ARG(i) = (uint32_t)s;
    if (log_on()) fprintf(stderr, "hulk: density: frame %u: %s %d -> %d\n", SIM->frame, what, v, s);
}

/* each binding: remember the script's value, scale it, run the original */
void ffgo_00079370(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_amb_civilians(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    g_d.civ = (int32_t)ARG(0);
    g_d.have |= 1;
    scale_arg(st, 0, density_level(), 20, "civilians");
    ffgo_00079370(ecx, edx, st, rb);
}
void ffgo_00079440(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_amb_vehicles_total(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    g_d.total = (int32_t)ARG(0);
    g_d.amb = ecx;
    g_d.have |= 2;
    scale_arg(st, 0, density_level(), 20, "vehicles (total)");
    ffgo_00079440(ecx, edx, st, rb);
}
void ffgo_00079420(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_amb_vehicles_active(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    g_d.active = (int32_t)ARG(0);
    g_d.amb = ecx;
    g_d.have |= 4;
    scale_arg(st, 0, density_level(), ecx ? (int)rd(ecx + 0x3748) : 20, "vehicles (active)");
    ffgo_00079420(ecx, edx, st, rb);
}
void ffgo_0007abc0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_amb_cattle(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    g_d.cattle = (int32_t)ARG(0);
    g_d.have |= 8;
    scale_arg(st, 0, density_level(), 10, "cattle");
    ffgo_0007abc0(ecx, edx, st, rb);
}

/* the Density level changed (the menu, or HULK_DENSITY_FROM): the scripts' last values go through the bindings again
 * (through ff_dispatch, so through the hooks above at the new level), the pool before the moving cap. The manager is
 * the one the scripts last addressed, while it still points at the live World (+0x382c). */
static void density_reapply(int level) {
    if (log_on()) fprintf(stderr, "hulk: density: frame %u: level %d -> %d\n", SIM->frame, g_d.applied, level);
    g_d.applied = level;
    uint32_t amb = g_d.amb && rd(g_d.amb + 0x382c) == rd(WORLD_PTR) ? g_d.amb : 0;
    if (amb && g_d.have & 2) ff_call_this(0x00079440u, amb, 1, (uint32_t)g_d.total);
    if (amb && g_d.have & 4) ff_call_this(0x00079420u, amb, 1, (uint32_t)g_d.active);
    if (g_d.have & 1) ff_call(0x00079370u, 1, (uint32_t)g_d.civ);
    if (g_d.have & 8) ff_call(0x0007abc0u, 1, (uint32_t)g_d.cattle);
}

/* the heat response's generators: every location's `ers.cloud` ("cloud": police at the first levels, then the army)
 * and `ers.strike_team` ("strike_team"; c00m10 builds its own) */
static int heat_generator(const char* title) {
    return !memcmp(title, "cloud", 6) || !memcmp(title, "strike_team", 12);
}

/* the add's arguments: template (a string), min, max, total, locator type, ... */
void ffgo_001f93e0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_enc_add(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int mil = military_level();
    if (log_on() >= 3 && ecx)
        fprintf(stderr, "hulk: density: frame %u: encounter add to %.31s: %s min %d max %d total %d\n", SIM->frame,
                (const char*)PTR(ecx + ENC_TITLE), ARG(0) ? (const char*)PTR(ARG(0)) : "?", (int)ARG(1), (int)ARG(2),
                (int)ARG(3));
    if (mil && ecx && heat_generator((const char*)PTR(ecx + ENC_TITLE))) {
        if (log_on())
            fprintf(stderr, "hulk: density: frame %u: %.31s wave %s: min %d max %d total %d\n", SIM->frame,
                    (const char*)PTR(ecx + ENC_TITLE),
                    ARG(0) ? (const char*)PTR(ARG(0)) : "?", (int)ARG(1), (int)ARG(2), (int)ARG(3));
        for (int i = 1; i <= 3; i++) scale_arg(st, i, mil, 64, i == 1 ? "  min" : i == 2 ? "  max" : "  total");
    }
    ffgo_001f93e0(ecx, edx, st, rb);
}

int hulk_wasm_coop_players(void);       /* coop.c: the session's Hulks (1 without co-op) */

/* HULK_DENSITY_LOG=2: the live counts every 600 frames */
static void log_live(uint32_t am) {
    if (log_on() < 2 || SIM->frame % 600) return;
    uint32_t amb = g_d.amb && rd(g_d.amb + 0x382c) == rd(WORLD_PTR) ? g_d.amb : 0;
    fprintf(stderr, "hulk: density: frame %u: live civilians %d/%d, vehicles %d (moving %d of pool %d), cows %d/%d, "
                    "characters %d/%d\n", SIM->frame, amb ? (int)rd(amb + 0x359c) : -1, (int)rd(0x004dd040u),
            amb ? (int)rd(amb + 0x379c) : -1, amb ? (int)rd(amb + 0x3744) : -1, amb ? (int)rd(amb + 0x3748) : -1,
            amb ? (int)rd(amb + 0x3828) : -1, (int)rd(0x004dd044u), am ? (int)rd(am + AM_COUNT) : -1, am ? (int)rd(am + AM_LIMIT) : -1);
}

/* before each UpdateSimulation (tutorial_skip.c): the character cap and the civilians' share of it */
void hulk_wasm_density_pre_update(void) {
    int lvl = density_level(), mil = military_level();
    if (lvl != g_d.applied) density_reapply(lvl);
    uint32_t w = rd(WORLD_PTR), am = w ? rd(w + 0x20) : 0;
    log_live(am);
    if (!mil && !g_d.cap_set) return;
    if (!am) return;
    int limit = ORIGINAL_LIMIT, allowed = ORIGINAL_ALLOWED;
    if (mil) {
        limit = 1 + scaled(ORIGINAL_LIMIT - 1, mil, 64) + (hulk_wasm_coop_players() - 1);
        if (limit > AM_IDS_MAX - 4) limit = AM_IDS_MAX - 4;
        allowed = limit - 1;
    }
    int32_t* cap = (int32_t*)PTR(am + AM_LIMIT);
    int32_t* share = (int32_t*)PTR(ALLOWED_CHARS);
    if (*cap != limit || *share != allowed) {
        if (log_on())
            fprintf(stderr, "hulk: density: frame %u: character cap %d -> %d (civilian share %d -> %d, %d live)\n",
                    SIM->frame, *cap, limit, *share, allowed, *(int32_t*)PTR(am + AM_COUNT));
        *cap = limit;
        *share = allowed;
    }
    g_d.cap_set = mil != 0;
}
