/* Missile Defense (wmiss1; port_settings.c `missile_defense`, Gameplay Options; docs/combat.md; HULK_WASM_GFX=1 builds
 * only). Remastered only: with the row off every hook passes straight through and nothing here touches game memory.
 *
 * The user (11-29): "It seems really easy to get juggled by missiles ... punch back and catch doesn't work well when
 * there are sixty headed your way." Three assists, each through the game's own mechanism:
 *
 * - The Sonic Clap clears missiles. A clap's release runs a WorldConeDamageAction (vfunc_5 0x00143df0, event 1: its
 *   cone of world-damage rays in front of the character), as do many other charged releases and landings, so the clap
 *   is told by its animation (AnimationLinkedAction::vfunc_3 0x0013e070: the clap's name hash). Both hooked after the
 *   original: a cone of a Hulk whose clap animation began within CLAP_ANIM_WINDOW starts a clap wave at his position
 *   along his facing. For CLAP_TIME seconds every live
 *   ProjectileMissile (rockets, tank shells, helicopter and MLRS missiles: every fireMissile track's projectile) inside
 *   the wave (CLAP_NEAR all round, out to the wave's front inside the CLAP_COS cone, CLAP_RANGE at most) is detonated
 *   at the start of its update (ProjectileMissile::vfunc_4 0x0019e910, before the original): its owner id (+0x44)
 *   becomes the clapping Hulk's, as the original's own deflection (move_84, Missile Punchback) does, and its life
 *   (+0x0c) 0, so the original's update explodes it where it is with its effect, sound and decal, and its blast skips
 *   the Hulk (the area damage passes over the missile's owner). A missile being carried (its prop's holder +0x114)
 *   or owned by a Hulk already (thrown or deflected) is left alone. When another Hulk is inside the blast, the blast's
 *   damage and force are 0 for that call (the missile's config is put back after it), so no Hulk is hurt by a clap.
 * - Air recovery gives brief invulnerability. The air recovery node (hulk.fig's hit reaction, gated on move_4 Air
 *   Recovery and a press of Jump) runs a StatTrack "action_air_recovery"; StatAction::vfunc_3 0x0012f9b0 is hooked
 *   after the original: its owner, when a Hulk, gets RECOVER_TIME seconds on the game's own timers, the invulnerable
 *   one (+0x110: the CInvulnerableTrack's linger, read by 0x000360f0: no hit reaction, no knock-back) and the
 *   invincible one (+0x1b18: 0x0003b1c0 keeps the health), which the character's update 0x00040970 counts down.
 * - A wider punch-back window. The punch-back is the character's shield arc (+0x1b58 count, +0x1b5c arc, +0x1b60 a held
 *   reference; 0x0003b580(on, arc, ref)), raised by the missilePunch tracks (MissilePunchAction 0x00194d90 / 0x00194dd0)
 *   and by collision tracks with their missilePunch flag (0x0001a150 / 0x0001a690, CWeaponCollisionAction 0x0001b3a0 /
 *   0x0001cea0) for their window; a missile that meets a Hulk with the arc up and facing it (0x0003b4f0) is sent back
 *   (with move_84 bought). 0x0003b580 is hooked: for a Hulk, the arc is PUNCH_ARC times wider, and the last drop
 *   (count 1 -> 0) is held back PUNCH_EXTRA times the window it closes (PUNCH_MIN..PUNCH_MAX seconds) and made from the
 *   update hook then (or at the next raise, first), so the window is about twice as long. The original sends back only a
 *   missile that strikes his body; most go off at his feet, so with the arc up a missile passing within PUNCH_REACH of
 *   his chest inside the arc is sent back too (punch_back: the deflection's own changes), with Missile Punchback his.
 *
 * Game state: the clock, the claps, the held shields and the counters live in hulk_game_state; everything is computed
 * from game state and the game's dt (no RNG, no host time), so the same input gives the same game, a rollback
 * resimulates it alike and every co-op Hulk (hulk_wasm_coop_player) gets the same rules. The row changes the game: per
 * session (changes_game, playthrough.py SIM_KEYS); replays and tests pin it off.
 *
 * HULK_COMBAT_LOG=1 logs claps, missiles detonated, recoveries, punch-back windows held, deflections and missile hits
 * on a Hulk (with the juggle count); 2 also every shield raise and drop and a line per 600 frames with live missiles.
 * The hit accounting runs (read only: no game call, no game write) with the row off too while the log is on, so a
 * faithful run can be compared. Test knobs: HULK_COMBAT_FROM=F (the row counts as off before frame F: a replay keeps
 * the recording's path to a busy place), HULK_COMBAT_TEST_CLAP=P[:F0] (a clap wave at the main Hulk every P frames from
 * frame F0: the detonation path without the clap move), HULK_COMBAT=near,range,speed,cosHalf,time,recover,extra,arc
 * (tuning). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

int ff_ring_resim(void);                       /* ring.c: a frame played again after a rollback */
uint32_t hulk_wasm_coop_player(int k);         /* coop.c: Hulk k's character (0: the main actor), 0 none */

/* ---------------------------------------------------------------------------------------------- tuning */
static float k_tune[8] = {
    7.0f,    /* CLAP_NEAR: units all round the Hulk */
    30.0f,   /* CLAP_RANGE: the wave's reach in front */
    75.0f,   /* CLAP_SPEED: units/s the wave's front moves out (from CLAP_NEAR) */
    0.34f,   /* CLAP_COS: cos of the cone's half angle (70 degrees) round his facing */
    0.45f,   /* CLAP_TIME: seconds the wave lasts */
    1.25f,   /* RECOVER_TIME: seconds of invulnerability after an air recovery */
    1.0f,    /* PUNCH_EXTRA: the punch-back window is held open this share of its own length longer */
    1.5f,    /* PUNCH_ARC: the punch-back's arc times this (at most a full turn) */
};
#define CLAP_NEAR k_tune[0]
#define CLAP_RANGE k_tune[1]
#define CLAP_SPEED k_tune[2]
#define CLAP_COS k_tune[3]
#define CLAP_TIME k_tune[4]
#define RECOVER_TIME k_tune[5]
#define PUNCH_EXTRA k_tune[6]
#define PUNCH_ARC k_tune[7]
#define PUNCH_MIN 0.15f                 /* seconds a held window stays open at least ... */
#define PUNCH_MAX 0.60f                 /* ... and at most */
#define JUGGLE_GAP 2.5f                 /* an air hit this soon after the last hit continues a juggle */
#define MAXH 3                          /* Hulks (wcoop1) */

/* ---------------------------------------------------------------------------------------------- the game */
#define WORLD_PTR 0x004dd700u
#define FN_OWNER_CTX 0x000592a0u        /* an action's owner -> its context */
#define FN_CTX_CHAR 0x00059a30u         /* context -> the character */
#define FN_SHIELD 0x0003b580u           /* the shield arc: (on, arc, ref) */
#define FN_MISSILE_OWNER 0x00194ba0u    /* ProjectileMissile::vfunc_5: its prop (Node), held by +0x114 */
#define CH_SLOT 0x20a8                  /* the character's controller slot (-1: none) */
#define CH_MOTION 0x140                 /* motion state: 3 Air */
#define MOTION_AIR 3
#define CH_INVULN 0x110                 /* the invulnerable timer (s) */
#define CH_INVINC 0x1b18                /* the invincible timer (s) */
#define CH_HEALTH 0x1b0c
#define CH_SHIELD_N 0x1b58              /* the shield arc's count, its arc +0x1b5c */
#define MS_LIFE 0x0c                    /* ProjectileMissile: life (s), dead flag +0x10, cfg +0x3c, owner id +0x44 */
#define MS_DEAD 0x10
#define MS_CFG 0x3c
#define MS_SHOOTER 0x44
#define MS_POS 0x60
#define CFG_HIT_DAMAGE 0xd4             /* the missile config: direct damage, force, blast radius, damage, force */
#define CFG_FORCE 0xd8
#define CFG_RADIUS 0xfc
#define CFG_AREA_DAMAGE 0x10c
#define CFG_AREA_FORCE 0x110

static int g_on;
static int log_env(void) {                 /* the hit accounting runs while the log is asked for */
    static int l = -1;
    if (l < 0) l = getenv("HULK_COMBAT_LOG") ? atoi(getenv("HULK_COMBAT_LOG")) : 0;
    return l;
}
static int log_level(void) { return ff_ring_resim() ? 0 : log_env(); }   /* (a resimulated frame prints nothing) */
static int from_frame(void) {
    static int f = -1;
    if (f < 0) f = getenv("HULK_COMBAT_FROM") ? atoi(getenv("HULK_COMBAT_FROM")) : 0;
    return f;
}
static int on(void) { return g_on && (int)SIM->frame >= from_frame(); }

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return *(float*)PTR(a); }
static void wf(uint32_t a, float v) { *(float*)PTR(a) = v; }
static void wd(uint32_t a, uint32_t v) { *(uint32_t*)PTR(a) = v; }

static struct {
    float clock;                /* game seconds (UpdateSimulation's dt) */
    struct {                    /* a clap wave */
        uint32_t ch, act;       /* the Hulk, the cone action that started it */
        float t0, o[3], f[2];   /* its start, origin, facing (unit, x/z) */
        int32_t live;
    } clap[MAXH];
    float clap_anim[MAXH];      /* when Hulk k's clap animation last began (-1: not since his last wave) */
    struct {                    /* a Hulk's shield arc */
        uint32_t ch;
        float begun;            /* when the count left 0 */
        float until;            /* a held drop: made at this clock */
        int32_t held;
    } sh[MAXH];
    struct {                    /* a Hulk's hit history */
        uint32_t ch;
        float last_hit;
        float blast_at;         /* a missile went off beside him */
        float stood;            /* seconds on his feet since the last missile hit */
        float health;           /* at the last update */
        int32_t chain;          /* missile hits since he last stood half a second */
    } hx[MAXH];
    float pos[MAXH][3];         /* the Hulks' positions at the last update */
    uint32_t pos_ch[MAXH];
    /* counters (HULK_COMBAT_LOG) */
    int32_t n_claps, n_detonated, n_recover, n_held, n_deflect, n_deflect_held, n_hits, n_air_hits, n_juggles,
        n_blocked, max_chain, log_epoch, n_updates, n_exploded, n_near, n_reach;
    uint32_t test_last;         /* HULK_COMBAT_TEST_CLAP: the last frame a test clap started */
    uint32_t punch_last;        /* HULK_COMBAT_TEST_PUNCH: the last test punch's frame, 1 while its arc is up */
    int32_t punch_up;
} g_cb GAME_STATE;

void hulk_wasm_combat_apply(int value) {
    g_on = value != 0;
    static int once;
    const char* t = once++ ? 0 : getenv("HULK_COMBAT");
    for (int i = 0; t && *t && i < 8; i++) {   /* HULK_COMBAT=near,range,speed,cosHalf,time,recover,extra,arc */
        k_tune[i] = (float)atof(t);
        t = strchr(t, ',');
        if (t) t++;
    }
}

static uint32_t char_of_owner(uint32_t owner) {
    if (!owner) return 0;
    uint32_t ctx = ff_call_this(FN_OWNER_CTX, owner, 0);
    return ctx ? ff_call_this(FN_CTX_CHAR, ctx, 0) : 0;
}
/* Hulk k's character (0..MAXH-1), a controlled one */
static uint32_t hulk(int k) {
    uint32_t ch = hulk_wasm_coop_player(k);
    int32_t slot = ch ? (int32_t)rd(ch + CH_SLOT) : -1;
    return slot >= 0 && slot < 4 ? ch : 0;
}
static int hulk_index(uint32_t ch) {
    for (int k = 0; ch && k < MAXH; k++)
        if (hulk(k) == ch) return k;
    return -1;
}
static uint32_t actor_id(uint32_t ch) { return rd(rd(ch + 0x10)); }  /* the entity's id (the registry's, +0x44's) */
static int actor_pos(uint32_t ch, float out[3]) {   /* as 0x00059a50 reads it (debris.c, breakable.c): no game call */
    uint32_t node = rd(ch + 0x10), t = node ? rd(node + 0x18) : 0, at = t ? t + 0x40 : node + 4;
    if (!node) return 0;
    memcpy(out, PTR(at), 12);
    return 1;
}
static void facing(uint32_t ch, float f[2]) {      /* (traversal.c's: the scene node's z row) */
    uint32_t node = rd(ch + 0x10), m = node ? rd(node + 0x18) : 0;
    float x = m ? rf(m + 0x30) : 0, z = m ? rf(m + 0x38) : 0, l = sqrtf(x * x + z * z);
    f[0] = l > 1e-4f ? x / l : 0;
    f[1] = l > 1e-4f ? z / l : 0;
}
static void summary(const char* why) {
    if (!log_level()) return;
    fprintf(stderr, "hulk: combat: frame %u: %s: claps %d, detonated %d, air recoveries %d, windows held %d, deflected "
                    "%d (%d in a held window, %d by reach), missile hits %d (in the air %d, juggles %d, longest chain %d), blocked "
                    "%d; missile updates %d, explosions %d (%d within 15 units of a Hulk)\n", SIM->frame, why, g_cb.n_claps, g_cb.n_detonated, g_cb.n_recover, g_cb.n_held, g_cb.n_deflect,
            g_cb.n_deflect_held, g_cb.n_reach, g_cb.n_hits, g_cb.n_air_hits, g_cb.n_juggles, g_cb.max_chain, g_cb.n_blocked,
            g_cb.n_updates, g_cb.n_exploded, g_cb.n_near);
}

/* ---------------------------------------------------------------------------------------------- the clap */
static void clap_start(uint32_t ch, uint32_t act, const char* why) {
    int k = hulk_index(ch);
    if (k < 0) return;
    if (g_cb.clap[k].live && g_cb.clap[k].ch == ch && g_cb.clap[k].act == act && act &&
        g_cb.clock - g_cb.clap[k].t0 < CLAP_TIME)
        return;                                 /* (the same action again: one wave) */
    float o[3];
    if (!actor_pos(ch, o)) return;
    g_cb.clap[k].ch = ch;
    g_cb.clap[k].act = act;
    g_cb.clap[k].t0 = g_cb.clock;
    memcpy(g_cb.clap[k].o, o, sizeof o);
    facing(ch, g_cb.clap[k].f);
    g_cb.clap[k].live = 1;
    g_cb.n_claps++;
    if (log_level())
        fprintf(stderr, "hulk: combat: frame %u: Hulk %d %s at (%.1f, %.1f, %.1f) facing (%.2f, %.2f)\n", SIM->frame, k,
                why, (double)o[0], (double)o[1], (double)o[2], (double)g_cb.clap[k].f[0], (double)g_cb.clap[k].f[1]);
}

/* the Sonic Clap's animation (hulk.fig's clap nodes: the ground and air claps' windup, hold and release, the clap
 * devastators): AnimationLinkedAction::vfunc_3 0x0013e070 (+0x1c the track: its animation's name hash +0x18/+0x1c;
 * +0x20 the owner), after the original */
#define CLAP_ANIM_LO 0x5216087eu
#define CLAP_ANIM_HI 0xcbca4861u
#define CLAP_ANIM_WINDOW 3.0f           /* a cone within this long of the clap's animation is the clap's */
void ffgo_0013e070(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_anim_linked(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_0013e070(ecx, edx, st, rb);
    if (!on()) return;
    uint32_t tr = rd(ecx + 0x1c);
    if (!tr || rd(tr + 0x18) != CLAP_ANIM_LO || rd(tr + 0x1c) != CLAP_ANIM_HI) return;
    uint32_t ch = char_of_owner(rd(ecx + 0x20));
    int k = hulk_index(ch);
    if (k < 0) return;
    g_cb.clap_anim[k] = g_cb.clock > 0 ? g_cb.clock : 1e-6f;
    if (log_level() >= 2) fprintf(stderr, "hulk: combat: frame %u: Hulk %d clap animation\n", SIM->frame, k);
}

/* WorldConeDamageAction::vfunc_5 (event, dt; +0x1c the track, +0x20 the owner): after the original, event 1: the cone of
 * world damage many charged releases and landings run; the clap's when his clap animation began just before */
void ffgo_00143df0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_clap_cone(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t ev = ARG(0);
    ffgo_00143df0(ecx, edx, st, rb);
    if (!on() || ev != 1) return;
    uint32_t ch = char_of_owner(rd(ecx + 0x20));
    int k = hulk_index(ch);
    if (k < 0 || !(g_cb.clap_anim[k] > 0) || g_cb.clock - g_cb.clap_anim[k] > CLAP_ANIM_WINDOW) return;
    g_cb.clap_anim[k] = -1;
    clap_start(ch, ecx, "claps");
}

/* the wave of clap k holds point p */
static int in_wave(int k, const float p[3]) {
    if (!g_cb.clap[k].live) return 0;
    float t = g_cb.clock - g_cb.clap[k].t0;
    if (t > CLAP_TIME) return 0;
    const float* o = g_cb.clap[k].o;
    float d[3] = {p[0] - o[0], p[1] - o[1], p[2] - o[2]};
    float r = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (r <= CLAP_NEAR) return 1;
    float front = CLAP_NEAR + CLAP_SPEED * (t + 1.0f / 30);   /* (the update the clap began in counts) */
    if (front > CLAP_RANGE) front = CLAP_RANGE;
    if (r > front) return 0;
    float along = d[0] * g_cb.clap[k].f[0] + d[2] * g_cb.clap[k].f[1];
    return along >= CLAP_COS * r;
}

/* ---------------------------------------------------------------------------------------------- the punch-back by reach */
/* The original sends a missile back only when it strikes the Hulk's own body with his arc up (vfunc_4's deflection);
 * most missiles go off on the ground or wall beside him (play3: 1-2 units from his feet), where the arc never sees
 * them. With the row on, a missile whose next step passes within PUNCH_REACH of his chest, inside his arc, while the
 * arc is up (the game's punch-back window, or the held part of it) and Missile Punchback is his (move 0x2b9 through the
 * manager's purchase read 0x00092940, so the cheat and the developer force count) is sent back as the original's
 * deflection does: it becomes his (+0x44), drops its target (+0x50, released), turns round (+0x6c) and gets the
 * config's fresh life (+0xb0). */
#define PUNCH_REACH 5.0f
#define MOVE_PUNCHBACK 0x2b9
static int punchback_bought(void) {
    uint32_t w = rd(WORLD_PTR), game = w ? rd(w + 0x54) : 0;
    uint32_t mgr = game ? ff_call_this(0x00086340u, game, 0) : 0;
    return mgr && (ff_call_this(0x00092940u, mgr, 1, (uint32_t)MOVE_PUNCHBACK) & 0xff);
}
static int punch_reach(uint32_t m, uint32_t ch, float dt) {
    int32_t n = (int32_t)rd(ch + CH_SHIELD_N);
    float arc = rf(ch + CH_SHIELD_N + 4);
    if (n <= 0 || !(arc > 0)) return 0;
    float c[3], f[2];
    if (!actor_pos(ch, c)) return 0;
    c[1] += 1.5f;                               /* (his chest) */
    facing(ch, f);
    float p[3] = {rf(m + MS_POS), rf(m + MS_POS + 4), rf(m + MS_POS + 8)};
    float sp = rf(m + 0x78) * (dt > 0 && dt < 1 ? dt : 1.0f / 30);
    float v[3] = {rf(m + 0x6c) * sp, rf(m + 0x70) * sp, rf(m + 0x74) * sp};
    float d[3] = {c[0] - p[0], c[1] - p[1], c[2] - p[2]}, vv = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    float t = vv > 1e-6f ? (d[0] * v[0] + d[1] * v[1] + d[2] * v[2]) / vv : 0;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    float q[3] = {p[0] + v[0] * t - c[0], p[1] + v[1] * t - c[1], p[2] + v[2] * t - c[2]};
    if (q[0] * q[0] + q[1] * q[1] + q[2] * q[2] > PUNCH_REACH * PUNCH_REACH) return 0;
    float hx = p[0] - c[0], hz = p[2] - c[2], hl = sqrtf(hx * hx + hz * hz);
    if (hl < 1.0f) return 1;                    /* (on top of him: any side) */
    float cosv = (hx * f[0] + hz * f[1]) / hl, half = arc * 0.5f;
    return half >= 3.1415927f || cosv >= cosf(half);
}
static void punch_back(uint32_t m, uint32_t id, uint32_t cfg) {
    uint32_t t = rd(m + 0x50);
    if (t) {
        ff_call_this(rd(rd(t) + 4), t, 0);       /* (its target's reference released, as vfunc_4 does) */
        wd(m + 0x50, 0);
    }
    for (int i = 0; i < 3; i++) wf(m + 0x6c + 4 * i, -rf(m + 0x6c + 4 * i));
    wd(m + MS_SHOOTER, id);
    wf(m + MS_LIFE, rf(cfg + 0xb0));
}

/* ---------------------------------------------------------------------------------------------- the missile */
/* ProjectileMissile::vfunc_4 (dt): the clap's detonation before the original (traversal.c's hook, the developer
 * forces' deflection, is the original here), the hit accounting around it */
void ffh_hulk_app_missile(uint32_t ecx, uint32_t edx, void* st, void* rb);   /* traversal.c */
void ffh_hulk_app_combat_missile(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int act = on(), lg = log_level();
    if (!act && !log_env()) {
        ffh_hulk_app_missile(ecx, edx, st, rb);
        return;
    }
    uint32_t h[MAXH], id[MAXH];
    for (int k = 0; k < MAXH; k++) {
        h[k] = hulk(k);
        id[k] = h[k] ? actor_id(h[k]) : 0;
    }
    int alive = !*(uint8_t*)PTR(ecx + MS_DEAD) && rf(ecx + MS_LIFE) > 0;
    uint32_t shooter = rd(ecx + MS_SHOOTER), cfg = rd(ecx + MS_CFG);
    int hulks_own = 0;
    for (int k = 0; k < MAXH; k++) hulks_own |= h[k] && shooter == id[k];
    int det = -1;
    float save[4];
    static const uint32_t cfg_off[4] = {CFG_HIT_DAMAGE, CFG_FORCE, CFG_AREA_DAMAGE, CFG_AREA_FORCE};
    int muted = 0;
    if (act && alive && !hulks_own && cfg) {
        float p[3] = {rf(ecx + MS_POS), rf(ecx + MS_POS + 4), rf(ecx + MS_POS + 8)};
        for (int k = 0; k < MAXH && det < 0; k++)
            if (h[k] && g_cb.clap[k].ch == h[k] && in_wave(k, p)) det = k;
        if (det >= 0) {
            uint32_t prop = ff_call_this(FN_MISSILE_OWNER, ecx, 0);
            if (prop && rd(prop + 0x114)) det = -1;     /* (carried: left alone) */
        }
        if (det >= 0) {
            wd(ecx + MS_SHOOTER, id[det]);
            wf(ecx + MS_LIFE, 0);
            float rad = rf(cfg + CFG_RADIUS) + 2;
            for (int k = 0; k < MAXH; k++) {            /* another Hulk inside the blast: a harmless blast */
                if (k == det || !h[k] || g_cb.pos_ch[k] != h[k]) continue;
                float dx = g_cb.pos[k][0] - p[0], dy = g_cb.pos[k][1] - p[1], dz = g_cb.pos[k][2] - p[2];
                if (dx * dx + dy * dy + dz * dz <= rad * rad) muted = 1;
            }
            if (muted)
                for (int i = 0; i < 4; i++) {
                    save[i] = rf(cfg + cfg_off[i]);
                    wf(cfg + cfg_off[i], 0);
                }
            g_cb.n_detonated++;
            if (lg) {
                float t = g_cb.clock - g_cb.clap[det].t0, dx = p[0] - g_cb.clap[det].o[0], dz = p[2] - g_cb.clap[det].o[2];
                fprintf(stderr, "hulk: combat: frame %u: clap of Hulk %d detonates missile %08x at (%.1f, %.1f, %.1f), "
                                "%.1f units out, %.2f s into the wave%s (detonated %d)\n", SIM->frame, det, ecx,
                        (double)p[0], (double)p[1], (double)p[2], (double)sqrtf(dx * dx + dz * dz), (double)t,
                        muted ? ", blast muted (another Hulk inside)" : "", g_cb.n_detonated);
            }
        }
    }
    int reached = -1;
    if (act && alive && !hulks_own && det < 0 && cfg) {
        for (int k = 0; k < MAXH && reached < 0; k++)
            if (h[k] && punch_reach(ecx, h[k], ARGF(0)) && punchback_bought()) reached = k;
        if (reached >= 0) {
            int held = g_cb.sh[reached].held && g_cb.sh[reached].ch == h[reached];
            punch_back(ecx, id[reached], cfg);
            g_cb.n_reach++;
            g_cb.n_deflect++;
            g_cb.n_deflect_held += held;
            if (lg)
                fprintf(stderr, "hulk: combat: frame %u: Hulk %d punches missile %08x back by reach%s (deflected %d, %d "
                                "in a held window)\n", SIM->frame, reached, ecx, held ? " in the held part of the window" : "",
                        g_cb.n_deflect, g_cb.n_deflect_held);
        }
    }
    ffh_hulk_app_missile(ecx, edx, st, rb);
    if (muted)
        for (int i = 0; i < 4; i++) wf(cfg + cfg_off[i], save[i]);
    if (!alive) return;
    g_cb.n_updates++;
    if (rf(ecx + MS_LIFE) <= 0) {               /* (it went off in this update) */
        g_cb.n_exploded++;
        float mp[3] = {rf(ecx + MS_POS), rf(ecx + MS_POS + 4), rf(ecx + MS_POS + 8)};
        for (int k = 0; k < MAXH; k++) {
            if (!h[k] || g_cb.pos_ch[k] != h[k]) continue;
            float dx = g_cb.pos[k][0] - mp[0], dy = g_cb.pos[k][1] - mp[1], dz = g_cb.pos[k][2] - mp[2];
            if (dx * dx + dy * dy + dz * dz <= 225) {
                g_cb.n_near++;
                break;
            }
        }
    }
    /* a deflection: the original made the missile a Hulk's */
    uint32_t now = rd(ecx + MS_SHOOTER);
    if (det < 0 && reached < 0 && now != shooter)
        for (int k = 0; k < MAXH; k++) {
            if (!h[k] || now != id[k]) continue;
            int held = g_cb.sh[k].held && g_cb.sh[k].ch == h[k];
            g_cb.n_deflect++;
            g_cb.n_deflect_held += held;
            if (lg)
                fprintf(stderr, "hulk: combat: frame %u: Hulk %d punches missile %08x back%s (deflected %d, %d in a held "
                                "window)\n", SIM->frame, k, ecx, held ? " in the held part of the window" : "",
                        g_cb.n_deflect, g_cb.n_deflect_held);
        }
    /* a blast or direct hit beside a Hulk: stamped; his health falling soon after is a missile hit (the hit's
     * reaction and damage are queued to his hit runner, so they land in his own update: hulk_wasm_combat_update) */
    if (rf(ecx + MS_LIFE) <= 0 && cfg)
        for (int k = 0; k < MAXH; k++) {
            if (!h[k] || g_cb.pos_ch[k] != h[k]) continue;
            float dx = g_cb.pos[k][0] - rf(ecx + MS_POS), dy = g_cb.pos[k][1] - rf(ecx + MS_POS + 4),
                  dz = g_cb.pos[k][2] - rf(ecx + MS_POS + 8), rad = rf(cfg + CFG_RADIUS) + 2.5f;
            if (dx * dx + dy * dy + dz * dz > rad * rad || det >= 0) continue;
            g_cb.hx[k].blast_at = g_cb.clock;
            if (lg >= 2) {                      /* (why no punch-back: distance, shield, facing against the flight) */
                float f[2], dir[2] = {rf(ecx + 0x6c), rf(ecx + 0x74)};
                facing(h[k], f);
                fprintf(stderr, "hulk: combat: frame %u: missile %08x went off %.1f units from Hulk %d (blast radius %.1f; "
                                "shield count %d arc %.2f active %d; team kind %d; facing . flight %.2f)\n", SIM->frame, ecx,
                        (double)sqrtf(dx * dx + dy * dy + dz * dz), k, (double)rf(cfg + CFG_RADIUS),
                        (int)rd(h[k] + CH_SHIELD_N), (double)rf(h[k] + CH_SHIELD_N + 4),
                        *(uint8_t*)PTR(h[k] + 0x1b91), rd(h[k] + 0x11c) ? (int)rd(rd(h[k] + 0x11c) + 0x14) : -1,
                        (double)(f[0] * dir[0] + f[1] * dir[1]));
            }
            if (rf(h[k] + CH_INVULN) > 0 || rf(h[k] + CH_INVINC) > 0) {
                g_cb.n_blocked++;
                if (lg)
                    fprintf(stderr, "hulk: combat: frame %u: Hulk %d invulnerable: missile %08x went off beside him "
                                    "(blocked %d)\n", SIM->frame, k, ecx, g_cb.n_blocked);
            }
        }
}

/* ---------------------------------------------------------------------------------------------- the punch-back */
static int g_dropping;                     /* (our own call of 0x0003b580 comes back through its hook) */
static void shield_drop(uint32_t ch) {      /* the held drop, made now */
    if ((int32_t)rd(ch + CH_SHIELD_N) <= 0) return;
    g_dropping = 1;
    ff_call_this(FN_SHIELD, ch, 3, 0u, 0u, 0u);
    g_dropping = 0;
}
/* the character's shield arc 0x0003b580 (thiscall (char on, float arc, ref)) */
void ffgo_0003b580(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_shield(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int k = on() && !g_dropping ? hulk_index(ecx) : -1;
    if (k < 0) {
        ffgo_0003b580(ecx, edx, st, rb);
        return;
    }
    int up = (ARG(0) & 0xff) != 0;
    int32_t n = (int32_t)rd(ecx + CH_SHIELD_N);
    if (g_cb.sh[k].ch != ecx) {
        g_cb.sh[k].ch = ecx;
        g_cb.sh[k].held = 0;
    }
    if (up) {
        if (g_cb.sh[k].held) {                  /* the held drop first, then the new window */
            g_cb.sh[k].held = 0;
            shield_drop(ecx);
            n = (int32_t)rd(ecx + CH_SHIELD_N);
        }
        if (n <= 0) g_cb.sh[k].begun = g_cb.clock;
        float arc = ARGF(1), wide = arc * PUNCH_ARC;
        if (wide > 6.2831855f && arc <= 6.2831855f) wide = 6.2831855f;
        ARGF(1) = wide;
        if (log_level() >= 2)
            fprintf(stderr, "hulk: combat: frame %u: Hulk %d shield up (count %d, arc %.3f -> %.3f)\n", SIM->frame, k, n,
                    (double)arc, (double)wide);
        ffgo_0003b580(ecx, edx, st, rb);
        ARGF(1) = arc;
        return;
    }
    if (n == 1 && !g_cb.sh[k].held) {           /* the last drop: held back */
        float win = g_cb.clock - g_cb.sh[k].begun, extra = win * PUNCH_EXTRA;
        if (extra < PUNCH_MIN && PUNCH_EXTRA > 0) extra = PUNCH_MIN;
        if (extra > PUNCH_MAX) extra = PUNCH_MAX;
        g_cb.sh[k].held = 1;
        g_cb.sh[k].until = g_cb.clock + extra;
        g_cb.n_held++;
        if (log_level() >= 2)
            fprintf(stderr, "hulk: combat: frame %u: Hulk %d punch-back window %.2f s held open %.2f s more\n", SIM->frame,
                    k, (double)win, (double)extra);
        return;
    }
    if (log_level() >= 2) fprintf(stderr, "hulk: combat: frame %u: Hulk %d shield down (count %d)\n", SIM->frame, k, n);
    ffgo_0003b580(ecx, edx, st, rb);
}

/* ---------------------------------------------------------------------------------------------- the air recovery */
/* StatAction::vfunc_3 (+0x1c the StatTrack: its name +0x10; +0x20 the owner): after the original */
void ffgo_0012f9b0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_stat(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_0012f9b0(ecx, edx, st, rb);
    if (!on()) return;
    uint32_t tr = rd(ecx + 0x1c), s = tr ? rd(tr + 0x10) : 0;
    static const char k_name[] = "action_air_recovery";
    if (!s || s < XBE_BASE || s >= ARENA_HI || memcmp(PTR(s), k_name, sizeof k_name)) return;
    uint32_t ch = char_of_owner(rd(ecx + 0x20));
    int k = hulk_index(ch);
    if (k < 0) return;
    float a = rf(ch + CH_INVULN), b = rf(ch + CH_INVINC);
    if (a < RECOVER_TIME) wf(ch + CH_INVULN, RECOVER_TIME);
    if (b < RECOVER_TIME) wf(ch + CH_INVINC, RECOVER_TIME);
    g_cb.n_recover++;
    if (log_level())
        fprintf(stderr, "hulk: combat: frame %u: Hulk %d air recovery: invulnerable %.2f s (timers were %.2f / %.2f; "
                        "recoveries %d)\n", SIM->frame, k, (double)RECOVER_TIME, (double)a, (double)b, g_cb.n_recover);
}

/* ---------------------------------------------------------------------------------------------- every update */
void hulk_wasm_combat_update(int kind, float dt) {
    int act = on(), lg = log_level();
    for (int k = 0; k < MAXH; k++)              /* held drops come due (or the row went off) */
        if (g_cb.sh[k].held && (!act || g_cb.clock >= g_cb.sh[k].until || hulk(k) != g_cb.sh[k].ch)) {
            g_cb.sh[k].held = 0;
            if (hulk(k) == g_cb.sh[k].ch) shield_drop(g_cb.sh[k].ch);
        }
    if (!act && !log_env()) return;
    if (kind == 6 || kind == 7) return;
    if (dt > 0 && dt < 1) g_cb.clock += dt;
    for (int k = 0; k < MAXH; k++) {
        uint32_t ch = hulk(k);
        if (g_cb.clap[k].live && (g_cb.clap[k].ch != ch || g_cb.clock - g_cb.clap[k].t0 > CLAP_TIME))
            g_cb.clap[k].live = 0;
        g_cb.pos_ch[k] = ch && actor_pos(ch, g_cb.pos[k]) ? ch : 0;
        if (!ch) continue;
        if (g_cb.hx[k].ch != ch) {
            g_cb.clap_anim[k] = -1;
            g_cb.hx[k].ch = ch;
            g_cb.hx[k].last_hit = g_cb.hx[k].blast_at = -100;
            g_cb.hx[k].chain = 0;
            g_cb.hx[k].health = rf(ch + CH_HEALTH);
            continue;
        }
        int air = rd(ch + CH_MOTION) == MOTION_AIR;
        if (!air && dt > 0 && dt < 1 && (g_cb.hx[k].stood += dt) >= 0.5f) g_cb.hx[k].chain = 0;
        if (air) g_cb.hx[k].stood = 0;
        float hp = rf(ch + CH_HEALTH), lost = g_cb.hx[k].health - hp;
        g_cb.hx[k].health = hp;
        if (!(lost > 0) || g_cb.clock - g_cb.hx[k].blast_at > 0.5f) continue;
        g_cb.n_hits++;                          /* a missile hit: health lost just after a blast beside him */
        g_cb.n_air_hits += air;
        int juggle = g_cb.hx[k].chain > 0 && g_cb.clock - g_cb.hx[k].last_hit <= JUGGLE_GAP;
        g_cb.n_juggles += juggle;
        g_cb.hx[k].chain++;
        if (g_cb.hx[k].chain > g_cb.max_chain) g_cb.max_chain = g_cb.hx[k].chain;
        g_cb.hx[k].last_hit = g_cb.clock;
        g_cb.hx[k].blast_at = -100;
        if (lg)
            fprintf(stderr, "hulk: combat: frame %u: missile hit on Hulk %d for %.1f%s%s (chain %d; hits %d, juggles %d)\n",
                    SIM->frame, k, (double)lost, air ? " in the air" : "", juggle ? ", a juggle" : "", g_cb.hx[k].chain,
                    g_cb.n_hits, g_cb.n_juggles);
    }
    /* test knobs: HULK_COMBAT_TEST_CLAP=P[:F0[:F1]] a clap wave at the main Hulk every P frames from F0 to F1;
     * HULK_COMBAT_TEST_PUNCH=P[:F0[:F1]] his shield arc (120 degrees, the common missilePunch track's) up for 3 frames
     * every P frames, through 0x0003b580 (its hook: the wider arc and the held drop) */
    static int tp = -1, tf, tt, pp, pf, pt;
    if (tp < 0) {
        const char* e = getenv("HULK_COMBAT_TEST_CLAP");
        tt = pt = 0x7fffffff;
        if (e) sscanf(e, "%d:%d:%d", &tp, &tf, &tt);
        if (tp < 0) tp = 0;
        e = getenv("HULK_COMBAT_TEST_PUNCH");
        if (e) sscanf(e, "%d:%d:%d", &pp, &pf, &pt);
    }
    int fr = (int)SIM->frame;
    uint32_t main_ch = hulk(0);
    if (act && tp > 0 && fr >= tf && fr <= tt && SIM->frame - g_cb.test_last >= (uint32_t)tp && main_ch) {
        g_cb.test_last = SIM->frame;
        clap_start(main_ch, 0, "test clap");
    }
    if (act && pp > 0 && main_ch) {
        if (g_cb.punch_up && SIM->frame - g_cb.punch_last >= 3) {
            g_cb.punch_up = 0;
            ff_call_this(FN_SHIELD, main_ch, 3, 0u, 0u, 0u);
        } else if (!g_cb.punch_up && fr >= pf && fr <= pt && SIM->frame - g_cb.punch_last >= (uint32_t)pp) {
            float arc = 2.0943952f;
            uint32_t bits;
            memcpy(&bits, &arc, 4);
            g_cb.punch_last = SIM->frame;
            g_cb.punch_up = 1;
            ff_call_this(FN_SHIELD, main_ch, 3, 1u, bits, 0u);
            if (lg) fprintf(stderr, "hulk: combat: frame %u: test punch\n", SIM->frame);
        }
    }
    if ((int32_t)(SIM->frame / 600) != g_cb.log_epoch) {   /* (game state: kept alike in a resimulation) */
        g_cb.log_epoch = (int32_t)(SIM->frame / 600);
        summary("so far");
    }
}
