/* Play data (wplay1; docs/multiplayer.md 18.4 "Play data"; HULK_WASM_GFX=1 builds only): a record a frame of this
 * player's own play, for the co-op input predictor and, later, a Hulk that plays (a stand-in for a player who dropped,
 * an AI partner). The runner (run/app/playdata.cpp) packs the records into chunks (columns of deltas, zstd), keeps a
 * bounded queue of them on disk and uploads them to the lobby Worker (POST /playdata) in the background.
 *
 * Read only: each frame end (gfx.c and frame.c, beside bot.c's HULK_STATELOG; once a frame) this reads game memory
 * (the local player's Hulk, the camera, the collision manager's characters and props, the game flow's mission) and
 * the pad the game read from his port (host/input.c ff_pad_seen), and hands the record to the runner through the
 * `play_data` import. It calls no game function and writes nothing the game reads: its own state (the enemy slots,
 * the frame it last recorded) is host state in plain statics, never in hulk_game_state or the arena.
 *
 * When: the player's Share Play Data row (port_settings.c "play_share", remastered only; default On only in a build whose
 * netplay.local.json says play_data_default) is On. Never in a frame played again after a rollback (ff_ring_resim), in a
 * replay, a HULK_INPUT or HULK_ROLLTEST run (their settings are pinned faithful, the row Off) or while the bot drives
 * the pad (not a human's). HULK_PLAYDATA=1 (tests) records in any run, a replay's included, and the runner then keeps
 * the chunks in HULK_PLAYDATA_DIR and never uploads them unless HULK_PLAYDATA_UPLOAD=1 (with HULK_NET_WORKER).
 * Only this peer's own player (the local view: slot 0 alone or the host, slot k a guest) and his own controller's pad:
 * never a remote player's pad, which may be a guess. In a session a frame is recorded as first played, what the player
 * saw: its other Hulks may stand where predicted pads put them (a rollback's frames played again are not recorded).
 *
 * The record (PD_FIELDS int32 fields, version PD_VERSION; tools/play_data.py FIELDS names them, docs/multiplayer.md
 * 18.4 lists them): quantised integers, so the runner's column deltas stay small. Positions are world units x 64 for
 * the Hulk, x 16 relative to him for the rest; velocities x 256; angles x 10000; health x 16. The fields marked
 * "undecoded" are raw words whose meaning is not settled (+0x1b14, +0x1b28): kept raw for later analysis. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "break_mission.h"

#define GI(name) __attribute__((import_module("hulk"), import_name(#name)))
/* the runner's (run/app/playdata.cpp): what 0 asks for the flags (bit 0: the row defaults On in this build, bit 1:
 * a lobby is configured, or a test); 1 hands over a record (PTR, LEN's low half bytes, its high half PD_VERSION); 2 ends the chunk (a save: LEN is the reason);
 * 3 / 4 the row Off / On (Off drops the unsent chunks and the install id) */
GI(play_data) uint32_t gi_play_data(uint32_t what, const void* ptr, uint32_t len);

int ff_replay_active(void);
int ff_ring_resim(void);
int hulk_wasm_bot_active(void);
uint32_t hulk_wasm_coop_player(int k);
int hulk_wasm_coop_local_view(void);
float hulk_wasm_coop_cam_yaw(int k);
uint32_t hulk_net_mask(void);
int hulk_setting(const char* key);
extern uint8_t ff_pad_seen[4][18];

#define PD_VERSION 1
#define PD_FIELDS 59
#define GAME_PTR 0x004dd6ecu
#define WORLD_PTR 0x004dd700u
#define VIEW_PTR 0x004e231cu
#define COLL_MGR 0x004e2158u
#define CH_HEALTH 0x1b0c
#define CH_HEALTH_MAX 0x1b10
#define CH_1B14 0x1b14                  /* (undecoded: FUN_00036090's value; the HUD's second bar is health minus it) */
#define CH_1B28 0x1b28                  /* (undecoded: whud1 calls it the rage mode) */
#define CH_SLOT 0x20a8
#define CH_LIFE 0x20b0
#define NEAR_R 40.0f                    /* hostiles kept in the enemy slots within this many units */
#define N_EN 4

/* the record's fields (tools/play_data.py FIELDS: the same order) */
enum {
    F_FRAME, F_FLAGS, F_BUTTONS, F_ANALOG_ABXY, F_ANALOG_BWLR, F_LX, F_LY, F_RX, F_RY,
    F_PX, F_PY, F_PZ, F_VX, F_VY, F_VZ, F_YAW, F_HEALTH, F_HEALTH_MAX, F_1B14, F_1B28, F_MISSION, F_MSTATE,
    F_N10, F_N30, F_PROP_DX, F_PROP_DY, F_PROP_DZ, F_PROP_ENT,
    F_EN0 = 28,                         /* N_EN x {dx, dy, dz, health x 4, vftable, team} */
    F_HULK0 = F_EN0 + 6 * N_EN,         /* 2 x {dx, dy, dz}: the other Hulks in a session */
    F_PITCH = F_HULK0 + 6,
};
_Static_assert(F_PITCH + 1 == PD_FIELDS, "play data fields");
/* flags */
#define FL_INPLAY 0x1u                  /* the game's camera (no letterbox), the Hulk alive and his own */
#define FL_HULK 0x2u                    /* the local player's Hulk was found (else his fields are 0) */
#define FL_SESSION 0x4u                 /* an online co-op session runs */
#define FL_FORCED 0x8u                  /* HULK_PLAYDATA=1 (a test or a replay: not a player's own choice) */
#define FL_PROP 0x10u
#define FL_SLOT_SHIFT 5                 /* 2 bits: the local player's slot */
#define FL_EN_SHIFT 8                   /* N_EN bits: enemy slot k holds a hostile */
#define FL_HULKS_SHIFT 12               /* 2 bits: other Hulk k present */
#define FL_GS_SHIFT 16                  /* 8 bits: the game flow's state (GS_GAME 4, GS_PAUSE 6 ...) */

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return *(float*)PTR(a); }
static int32_t q(float v, float s) {
    float x = v * s;
    if (!(x > -2.0e9f)) return x != x ? 0 : -2000000000;
    if (x > 2.0e9f) return 2000000000;
    return (int32_t)lrintf(x);
}

static int actor_pos(uint32_t ch, float out[3]) {
    uint32_t node = rd(ch + 0x10), t = node ? rd(node + 0x18) : 0, at = t ? t + 0x40 : node + 4;
    if (!node) return 0;
    memcpy(out, PTR(at), 12);
    return fabsf(out[0]) < 1e6f && fabsf(out[1]) < 1e6f && fabsf(out[2]) < 1e6f;
}
static int in_game_camera(void) {
    uint32_t view = rd(VIEW_PTR), w = rd(WORLD_PTR), cmgr = w ? rd(w + 8) : 0, lb = view ? rd(view + 0x14) : 0;
    int letterbox = lb && rf(lb + 0x28) != rf(0x003f32e0u) && rf(lb + 0x18) != rf(0x003f32e0u);
    return view && cmgr && (rd(cmgr + 4) & 0x5e) == 0 && !letterbox;
}
static int hulk_ok(uint32_t ch) {
    int32_t slot = ch ? (int32_t)rd(ch + CH_SLOT) : -1;
    return slot >= 0 && slot < 4 && rd(ch + CH_LIFE) == 0;
}

static struct {
    int inited, forced, row, avail, on;
    uint32_t done;                      /* the frame last recorded */
    uint32_t en[N_EN];                  /* the hostile each enemy slot follows (host state) */
    int32_t r[PD_FIELDS];
} P = {.done = ~0u};

static void init_once(void) {
    if (P.inited) return;
    P.inited = 1;
    const char* e = getenv("HULK_PLAYDATA");
    P.forced = e && *e == '1';
    P.avail = (gi_play_data(0, 0, 0) & 2u) != 0;
    if (P.forced) fprintf(stderr, "hulk: play data: recording (HULK_PLAYDATA=1)\n");
}

/* (port_settings.c) the row's default in this build: On when netplay.local.json said play_data_default */
int hulk_wasm_play_data_default(void) {
    if (ff_replay_active()) return 0;
    return (gi_play_data(0, 0, 0) & 1u) != 0;
}
/* (port_settings.c) the Share Play Data row's applier: every change, and once at load with the starting value */
void hulk_wasm_play_share_apply(int value) {
    init_once();
    if (ff_replay_active()) return;
    /* in a session every peer's menu follows the host's pad: a guest's row then moves with the host's keys, never by
     * the guest's own choice, so a guest's recording keeps the choice he came with (his own saved row is not touched) */
    if (P.on && hulk_net_mask() && hulk_wasm_coop_local_view() > 0) {
        fprintf(stderr, "hulk: play data: the session's Share Play Data change is the host's: this guest's own choice "
                        "(%s) stands\n", P.row ? "On" : "Off");
        return;
    }
    int on = value != 0;
    if (on != P.row || !P.on) gi_play_data(on ? 4 : 3, 0, 0);
    P.row = on;
    P.on = 1;                           /* (the runner has heard the row once) */
}
/* (host/xapi.c) the game opened a save (XCreateSaveGame): the chunk ends at this frame's end */
static int g_saved;
void hulk_wasm_play_data_saved(void) { g_saved = 1; }

/* the hostiles near ME: the nearest smart prop into PROP (its entity, 0 none), and N_EN slots that keep following the
 * same hostile while it stays within NEAR_R (a slot freed is refilled by the nearest one not yet held) */
static void scan(uint32_t me, const float p[3], uint32_t* prop, float prop_pos[3], int* n10, int* n30,
                 uint32_t en_ent[N_EN], float en_pos[N_EN][3]) {
    *prop = 0, *n10 = *n30 = 0;
    float prop_d = 1e30f;
    uint32_t cand[64];
    float cpos[64][3], cd[64];
    int nc = 0;
    uint32_t mgr = rd(COLL_MGR), vec = mgr ? rd(mgr + 8) : 0, mt = rd(me + 0x11c) ? rd(rd(me + 0x11c) + 0x1b0) : 0;
    if (vec) {
        uint32_t end = rd(vec + 4), n = 0;
        for (uint32_t it = rd(vec); it && it < end && n < 2048; it += 4, n++) {
            uint32_t el = rd(it), obj = el ? rd(el + 0x18) : 0;
            if (!obj) continue;
            uint32_t kind = rd(obj + 0xc), ent = rd(obj + 8);
            if ((kind != 1 && kind != 5) || !ent || ent == me) continue;
            uint32_t f70 = rd(obj + 0x70), pa = f70 ? f70 + 0x98 : obj + 0x40;
            float x[3] = {rf(pa), rf(pa + 4), rf(pa + 8)};
            if (!(fabsf(x[0]) < 1e6f && fabsf(x[1]) < 1e6f && fabsf(x[2]) < 1e6f)) continue;
            float dx = x[0] - p[0], dz = x[2] - p[2], d = sqrtf(dx * dx + dz * dz);
            if (kind == 5) {
                if (d < prop_d && d > 0.3f && fabsf(x[1] - p[1]) < 6.0f)     /* (as bot.c's statelog) */
                    *prop = ent, memcpy(prop_pos, x, 12), prop_d = d;
                continue;
            }
            float h = rf(ent + CH_HEALTH);
            uint32_t tm = rd(ent + 0x11c);
            if (!(h > 0) || h >= 5000 || !tm || rd(tm + 0x1b0) == mt || d < 0.3f) continue;
            if (d < 30.0f) (*n30)++;
            if (d < 10.0f) (*n10)++;
            if (d < NEAR_R && nc < 64) cand[nc] = ent, memcpy(cpos[nc], x, 12), cd[nc] = d, nc++;
        }
    }
    int taken[64] = {0};
    for (int s = 0; s < N_EN; s++) {                    /* slots keep their hostile while it is still near */
        int j = -1;
        for (int i = 0; i < nc && j < 0; i++)
            if (cand[i] == P.en[s]) j = i;
        if (j >= 0) taken[j] = 1, memcpy(en_pos[s], cpos[j], 12);
        else P.en[s] = 0;
    }
    for (int s = 0; s < N_EN; s++) {                    /* free slots take the nearest ones left */
        if (P.en[s]) continue;
        int j = -1;
        for (int i = 0; i < nc; i++)
            if (!taken[i] && (j < 0 || cd[i] < cd[j])) j = i;
        if (j < 0) break;
        taken[j] = 1, P.en[s] = cand[j], memcpy(en_pos[s], cpos[j], 12);
    }
    memcpy(en_ent, P.en, sizeof P.en);
}

void hulk_wasm_play_data_frame(void) {
    init_once();
    if (ff_ring_resim() || P.done == SIM->frame) return;
    static int scripted = -1;
    if (scripted < 0) scripted = (getenv("HULK_INPUT") && *getenv("HULK_INPUT")) || (getenv("HULK_ROLLTEST") && *getenv("HULK_ROLLTEST"));
    int on = P.forced || (P.row && P.avail && !ff_replay_active() && !hulk_wasm_bot_active() && !scripted);
    if (!on) { g_saved = 0; return; }
    P.done = SIM->frame;
    int32_t* r = P.r;
    memset(r, 0, sizeof P.r);
    int k = hulk_wasm_coop_local_view();
    if (k < 0 || k > 2) k = 0;
    uint32_t game = rd(GAME_PTR), st = game ? rd(game + 4) : 0, gs = st ? rd(st) : 0;
    uint32_t fl = (P.forced ? FL_FORCED : 0) | (hulk_net_mask() ? FL_SESSION : 0) | ((uint32_t)k << FL_SLOT_SHIFT) |
                  ((gs & 0xffu) << FL_GS_SHIFT);
    r[F_FRAME] = (int32_t)SIM->frame;
    const uint8_t* pad = ff_pad_seen[k];
    uint16_t b;
    int16_t s4[4];
    memcpy(&b, pad, 2);
    r[F_BUTTONS] = b & 0xf0ffu;         /* (bits 8..11: a co-op skin request, never the player's: wskin1) */
    r[F_ANALOG_ABXY] = (int32_t)((uint32_t)pad[2] | (uint32_t)pad[3] << 8 | (uint32_t)pad[4] << 16 | (uint32_t)pad[5] << 24);
    r[F_ANALOG_BWLR] = (int32_t)((uint32_t)pad[6] | (uint32_t)pad[7] << 8 | (uint32_t)pad[8] << 16 | (uint32_t)pad[9] << 24);
    memcpy(s4, pad + 10, 8);
    r[F_LX] = s4[0], r[F_LY] = s4[1], r[F_RX] = s4[2], r[F_RY] = s4[3];
    r[F_MISSION] = bkm_game_key();
    r[F_MSTATE] = bkm_scenario_state();
    uint32_t v = rd(VIEW_PTR);
    if (k == 0) {
        r[F_YAW] = v ? q(atan2f(rf(v + 0x1c + 32), rf(v + 0x1c + 40)), 10000.0f) : 0;
    } else r[F_YAW] = q(hulk_wasm_coop_cam_yaw(k), 10000.0f);
    r[F_PITCH] = v ? q(rf(v + 0x1c + 36), 10000.0f) : 0;      /* (the forward row's y: the pitch's sine; no asinf,
                                                                * which the binding map takes for the game's 0x189c0) */
    uint32_t ch = hulk_wasm_coop_player(k);
    float p[3];
    if (ch && actor_pos(ch, p)) {
        fl |= FL_HULK;
        if (in_game_camera() && hulk_ok(ch)) fl |= FL_INPLAY;
        r[F_PX] = q(p[0], 64.0f), r[F_PY] = q(p[1], 64.0f), r[F_PZ] = q(p[2], 64.0f);
        r[F_VX] = q(rf(ch + 0x80), 256.0f), r[F_VY] = q(rf(ch + 0x84), 256.0f), r[F_VZ] = q(rf(ch + 0x88), 256.0f);
        r[F_HEALTH] = q(rf(ch + CH_HEALTH), 16.0f);
        r[F_HEALTH_MAX] = q(rf(ch + CH_HEALTH_MAX), 16.0f);
        r[F_1B14] = q(rf(ch + CH_1B14), 16.0f);
        r[F_1B28] = (int32_t)rd(ch + CH_1B28);
        uint32_t prop, en[N_EN];
        float pp[3], ep[N_EN][3];
        int n10, n30;
        scan(ch, p, &prop, pp, &n10, &n30, en, ep);
        r[F_N10] = n10, r[F_N30] = n30;
        if (prop) {
            fl |= FL_PROP;
            r[F_PROP_DX] = q(pp[0] - p[0], 16.0f), r[F_PROP_DY] = q(pp[1] - p[1], 16.0f);
            r[F_PROP_DZ] = q(pp[2] - p[2], 16.0f), r[F_PROP_ENT] = (int32_t)rd(prop);     /* (its vftable: a kind) */
        }
        for (int s = 0; s < N_EN; s++) {
            if (!en[s]) continue;
            int32_t* e = r + F_EN0 + 6 * s;
            uint32_t tm = rd(en[s] + 0x11c);
            fl |= 1u << (FL_EN_SHIFT + s);
            e[0] = q(ep[s][0] - p[0], 16.0f), e[1] = q(ep[s][1] - p[1], 16.0f), e[2] = q(ep[s][2] - p[2], 16.0f);
            e[3] = q(rf(en[s] + CH_HEALTH), 4.0f);
            e[4] = (int32_t)rd(en[s]);          /* (the character's vftable: his class) */
            e[5] = tm ? (int32_t)rd(tm + 0x1b0) : 0;      /* (his team) */
        }
        for (int j = 0, h = 0; j < 3 && h < 2; j++) {
            if (j == k) continue;
            uint32_t o = hulk_wasm_coop_player(j);
            float op[3];
            if (j > 0 && !(hulk_net_mask() >> j & 1)) continue;
            if (!o || !actor_pos(o, op)) { h++; continue; }
            fl |= 1u << (FL_HULKS_SHIFT + h);
            int32_t* e = r + F_HULK0 + 3 * h;
            e[0] = q(op[0] - p[0], 16.0f), e[1] = q(op[1] - p[1], 16.0f), e[2] = q(op[2] - p[2], 16.0f);
            h++;
        }
    } else memset(P.en, 0, sizeof P.en);
    r[F_FLAGS] = (int32_t)fl;
    gi_play_data(1, r, (uint32_t)sizeof P.r | (uint32_t)PD_VERSION << 16);
    if (g_saved) {
        g_saved = 0;
        gi_play_data(2, 0, 1);          /* (reason 1: a save) */
    }
}
