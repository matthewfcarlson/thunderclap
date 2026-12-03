/* Rumble, the module's side (wrumble1, D257c; port_settings.c `rumble` / `rumble_strength`, Gameplay Options;
 * run/app/rumble.cpp mixes and plays it on the pad thread; docs/rumble.md; HULK_WASM_GFX=1 builds only).
 *
 * Original: the game's own two motors. XInputSetState (host/input.c) keeps the feedback's motor words per port
 * (ff_xinput_motor; it writes nothing back, as before), and each frame end hands the changed values to the runner.
 * Enhanced (remastered only) layers short, shaped effects on them, one per event the game's own code reports, read
 * here after the original runs:
 *
 *   HIT        the collision damage formula 0x00013f20 (traversal.c's hook calls hulk_wasm_rumble_hit after the
 *              original and its own charge scaling): a Hulk's punch or kick connecting, by the damage it deals
 *   SMASH      the world-hit dispatcher 0x001f6cd0 (debris.c's hook calls hulk_wasm_rumble_world_hit): a Crush or
 *              Crack world hit (stomps, ground pounds, shockwaves, wall smashes) near a Hulk, by its scale; one
 *              a Hulk per SMASH_GAP frames (a stomp is a ring of hits)
 *   STEP       the same dispatcher's Footprint hits under a Hulk that is sprinting or wall running (climbing)
 *   LAND       a Hulk's motion state (+0x140, 3 Air) leaving Air (as traversal.c follows it), by the fastest fall
 *              speed of the jump (velocity +0x84)
 *   PICKUP     CSmartPropAttachAction::vfunc_6 0x0001ead0 (a prop picked up or wielded; the action's owner +0x1c)
 *   THROW      the fight script's PropThrowAction::vfunc_3 0x00182490 (it raises the character's +0x1f51 throw flag;
 *              the Hulk's throws in play3) and CSmartPropThrowAction::vfunc_6 0x00016120 (the CAction system's)
 *   BREAK      a state prop's transition 0x0027d4f0 (debris.c's hook calls hulk_wasm_rumble_prop) breaking it near a
 *              Hulk (a car crushed, a lamp post felled)
 *   BLAST      the explosion pool's start FUN_001b4620 (thiscall: position by value, type, entity, entity; every
 *              exploding car, barrel, tank shell and CExplosionAction), by the distance to each Hulk
 *   HURT       a Hulk's health (+0x1b0c) falling between two updates, by how much
 *
 * plus a continuous word per pad: the Hulk's sprint (horizontal speed over the walk's) and the charging sprint's
 * charge (traversal.c), which the runner turns into a hum and, on a DualSense, the right trigger's resistance.
 *
 * Whose pad: an event names its Hulk k (wcoop1). In an online session (hulk_net_mask) only this peer's own Hulk (the
 * local view, hulk_wasm_coop_local_view) reaches pad 0; with local co-op Hulk k is pad k; alone, Hulk 0 is pad 0. A
 * blast reaches every local Hulk's pad by its own distance. The game's motor words follow the same rule by port.
 *
 * Picture/feel only: nothing here writes game memory. The hooks call the game's getters (an action's owner to its
 * character, 0x000592a0 / 0x00059a30, as traversal.c does) only with Enhanced on. The polled history (health, motion,
 * fall speed per Hulk) lives in hulk_game_state and is updated every update whatever the setting, so it is a function
 * of game state alone and a restore puts it back with the game (a rollback does not read a stale health as a hit).
 *
 * Rollback (wroll3, HULK_ROLLTEST, HULK_ROLLDEEP): a resimulated frame's hooks run again. Every event has a key
 * (frame, kind, identity: the prop, face, target or Hulk) kept in a ring of recent keys outside the game state; a key
 * seen once is never queued again, so a frame played twice rumbles once. The queue goes to the runner only at a frame
 * end that is not a resimulation (sched.c ff_frame_checkpoint), so nothing is felt early from a frame that is played
 * again. A resimulation whose outcome differs (a mispredicted pad) can add an event late; one more than RUMBLE_LATE
 * frames old is dropped instead of played late.
 *
 * Words to the runner (gfx_quality, caught in app.cpp; not rm::Quality rows):
 *   0x120  an event: bits 0..7 the kind (RB_* below), 8..9 the pad, 16..23 the strength 0..255
 *   0x121  its frame (commits the event)
 *   0x122  the continuous word of pad p: bits 0..1 p, 8..15 the sprint 0..255, 16..23 the charge 0..255
 *   0x123  the game's motors for pad p: bits 0..1 p, 8..15 the left (large) motor, 16..23 the right, 0..255
 *   0x124  the setting: bits 0..7 the mode (0 off, 1 original, 2 enhanced), 8..15 the strength in percent
 *
 * HULK_RUMBLE_LOG=1 logs each event queued (and each duplicate dropped), 2 also the continuous words and the game's
 * motor changes, 3 also every damage formula call and footprint. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

void hulk_wasm_quality_apply(int what, int value);     /* gfx.c */
uint32_t hulk_wasm_coop_player(int k);                 /* coop.c: Hulk k's character (0: none) */
int hulk_wasm_coop_local_view(void);
uint32_t hulk_net_mask(void);                          /* netplay.c: the online session's slots (0: none) */
float hulk_wasm_traversal_charge_of(uint32_t ch);      /* traversal.c: the charging sprint's charge 0..1 */
extern uint16_t ff_xinput_motor[4][2];                 /* host/input.c: the game's last XInputSetState per port */
int ff_ring_resim(void);

#define MAXK 3
#define CH_VELOCITY 0x80
#define CH_MOTION 0x140
#define CH_HEALTH 0x1b0c
#define CH_SLOT 0x20a8
#define MOTION_STAND 1
#define MOTION_AIR 3
#define MOTION_CLIMB 4
#define FN_OWNER_CTX 0x000592a0u
#define FN_CTX_CHAR 0x00059a30u
#define DMG_TYPES 0x004c8070u
#define HULK_PROP_VFT 0x00422f3cu
#define RUMBLE_LATE 6                   /* frames: an event this much older than the newest delivered is dropped */

enum { RB_HIT = 1, RB_SMASH, RB_STEP, RB_LAND, RB_PICKUP, RB_THROW, RB_BREAK, RB_BLAST, RB_HURT };
static const char* const k_names[] = {"?", "hit", "smash", "step", "land", "pickup", "throw", "break", "blast", "hurt"};

static int g_mode = 0;                  /* the effective setting: 0 off, 1 original, 2 enhanced */
static int g_strength = 100;
static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_RUMBLE_LOG") ? atoi(getenv("HULK_RUMBLE_LOG")) : 0;
    return l;
}
static int enhanced(void) { return g_mode == 2; }

static int ok(uint32_t a) { return a >= XBE_BASE && a < ARENA_HI - 64u; }
static uint32_t rd(uint32_t a) { return ok(a) ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return ok(a) ? *(float*)PTR(a) : 0.0f; }
static int finite3(const float* v) {
    for (int i = 0; i < 3; i++)
        if (!(fabsf(v[i]) < 1e6f)) return 0;
    return 1;
}
static uint32_t u8of(float x) { return x <= 0 ? 0u : x >= 1 ? 255u : (uint32_t)(x * 255.0f + 0.5f); }

/* a character's position (lens.c's reading of its scene node); 0: none */
static int char_pos(uint32_t ch, float out[3]) {
    uint32_t node = ch ? rd(ch + 0x10) : 0;
    if (!node) return 0;
    uint32_t t = rd(node + 0x18), at = t ? t + 0x40 : node + 4;
    for (int i = 0; i < 3; i++) out[i] = rf(at + 4u * (uint32_t)i);
    return finite3(out);
}
/* the Hulk index of a character (-1: not a Hulk) */
static int hulk_of(uint32_t ch) {
    if (!ch) return -1;
    for (int k = 0; k < MAXK; k++)
        if (hulk_wasm_coop_player(k) == ch) return k;
    return -1;
}
/* the physical pad Hulk k's effects go to (-1: not felt here) */
static int pad_of(int k) {
    if (k < 0 || k >= MAXK) return -1;
    if (hulk_net_mask()) return k == hulk_wasm_coop_local_view() ? 0 : -1;
    return k;
}
static uint32_t char_of_owner(uint32_t owner) {
    if (!ok(owner)) return 0;
    uint32_t ctx = ff_call_this(FN_OWNER_CTX, owner, 0);
    return ok(ctx) ? ff_call_this(FN_CTX_CHAR, ctx, 0) : 0;
}

/* ------------------------------------------------------------------------------------------- keys and the queue */
#define SEEN 2048
static struct { uint32_t frame, key; } g_seen[SEEN];
static int g_seen_head;
static uint32_t g_dups;
static uint32_t mix(uint32_t h) {
    h ^= h >> 16, h *= 0x7feb352du, h ^= h >> 15, h *= 0x846ca68bu, h ^= h >> 16;
    return h;
}
/* 1: the key is new (and is now remembered) */
static int fresh(uint32_t frame, uint32_t key) {
    for (int i = 0; i < SEEN; i++)
        if (g_seen[i].key == key && g_seen[i].frame == frame) return 0;
    g_seen[g_seen_head].frame = frame;
    g_seen[g_seen_head].key = key;
    g_seen_head = (g_seen_head + 1) % SEEN;
    return 1;
}

typedef struct { uint32_t head, frame; } event;
#define QN 64
static event g_q[QN];
static int g_qn;
static uint32_t g_newest;               /* the newest frame delivered */

/* an event of Hulk k (its pad by pad_of), identity id, strength 0..1 */
static void push(int kind, int k, uint32_t id, float s) {
    int pad = pad_of(k), quiet = kind < 0;     /* (a negative kind: remember the key, play nothing) */
    if (quiet) kind = -kind;
    if (pad < 0 || !(s > 0.02f)) return;
    if (s > 1.0f) s = 1.0f;
    uint32_t f = SIM->frame;
    uint32_t key = mix(id ^ mix((uint32_t)kind * 0x9e3779b1u ^ (uint32_t)k * 0x85ebca6bu));
    if (!fresh(f, key)) {
        g_dups++;
        if (log_level())
            fprintf(stderr, "hulk: rumble: frame %u: %s for hulk %d again (a frame played twice): dropped (%u so far)\n",
                    f, k_names[kind], k, g_dups);
        return;
    }
    if (quiet || g_qn >= QN) return;
    g_q[g_qn].head = (uint32_t)kind | (uint32_t)pad << 8 | u8of(s) << 16;
    g_q[g_qn].frame = f;
    g_qn++;
    if (log_level())
        fprintf(stderr, "hulk: rumble: frame %u: %s hulk %d pad %d strength %.2f%s\n", f, k_names[kind], k, pad,
                (double)s, ff_ring_resim() ? " (resimulated)" : "");
}

/* (wguest1) a tug on the pad of an extra Hulk k the co-op leash is drawing back (coop.c) */
void hulk_wasm_rumble_leash(int k, uint32_t key, float s) {
    if (enhanced()) push(RB_HURT, k, key, s);
}

/* ------------------------------------------------------------------------------------------- the polled history */
static struct {
    uint32_t ch[MAXK];
    float health[MAXK];
    uint32_t motion[MAXK];
    float fall[MAXK];                   /* the fastest downward speed of the current air time */
    float air_t[MAXK];                  /* seconds in the air */
    float sprint[MAXK], charge[MAXK];   /* this update's continuous values (0..1) */
} g_rh GAME_STATE;

/* every update (tutorial_skip.c's UpdateSimulation hook, after the original); kind 6/7: no simulation step */
void hulk_wasm_rumble_update(int kind, float dt) {
    if (kind == 6 || kind == 7) return;
    for (int k = 0; k < MAXK; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        if (!ok(ch)) {
            g_rh.ch[k] = 0;
            g_rh.sprint[k] = g_rh.charge[k] = 0;
            continue;
        }
        float h = rf(ch + CH_HEALTH);
        uint32_t m = rd(ch + CH_MOTION);
        float vx = rf(ch + CH_VELOCITY), vy = rf(ch + CH_VELOCITY + 4), vz = rf(ch + CH_VELOCITY + 8);
        if (ch == g_rh.ch[k]) {
            float drop = g_rh.health[k] - h;
            if (drop > 0.5f && drop < 1e5f && h > -1e5f && enhanced())
                push(RB_HURT, k, ch ^ 0x48555254u, 0.25f + drop / 120.0f);
            if (g_rh.motion[k] == MOTION_AIR && m != MOTION_AIR) {
                float v = g_rh.fall[k];         /* units/s downward at the fastest */
                if (enhanced() && v > 8.0f && g_rh.air_t[k] > 0.2f)
                    push(RB_LAND, k, ch ^ 0x4c414e44u, (v - 8.0f) / 45.0f + 0.15f);
                if (log_level() > 1)
                    fprintf(stderr, "hulk: rumble: frame %u: hulk %d lands, falling at %.1f after %.2f s\n",
                            SIM->frame, k, (double)v, (double)g_rh.air_t[k]);
            }
        }
        if (m == MOTION_AIR) {
            if (g_rh.motion[k] != MOTION_AIR || ch != g_rh.ch[k]) g_rh.fall[k] = 0, g_rh.air_t[k] = 0;
            if (-vy > g_rh.fall[k] && -vy < 1e4f) g_rh.fall[k] = -vy;
            if (dt > 0 && dt < 1) g_rh.air_t[k] += dt;
        }
        float hs = sqrtf(vx * vx + vz * vz);
        g_rh.sprint[k] = (m == MOTION_STAND && hs > 14.0f && hs < 1e4f) ? fminf((hs - 14.0f) / 22.0f, 1.0f) : 0.0f;
        g_rh.charge[k] = hulk_wasm_traversal_charge_of(ch);
        g_rh.ch[k] = ch;
        g_rh.health[k] = h;
        g_rh.motion[k] = m;
    }
}

/* ------------------------------------------------------------------------------------------- hook entry points */
/* traversal.c's damage-formula hook (CCollisionAction: +0x1c its owner; (k, target, &damage, &force)), after the
 * original and the charge's scaling */
void hulk_wasm_rumble_hit(uint32_t action, uint32_t target, uint32_t damage_p) {
    if (!enhanced()) return;
    int k = hulk_of(char_of_owner(rd(action + 0x1c)));
    float d = ok(damage_p) ? rf(damage_p) : 0.0f;
    if (log_level() > 2)
        fprintf(stderr, "hulk: rumble: frame %u: damage formula 0x%08x target 0x%08x damage %.1f hulk %d\n", SIM->frame,
                action, target, (double)d, k);
    if (k < 0 || !(d > 0) || !(d < 1e5f)) return;
    push(RB_HIT, k, target ^ action, 0.3f + d / 60.0f);
}

#define SMASH_GAP 4
static uint32_t g_smash_at[MAXK];       /* host state: the last smash felt per Hulk */

/* debris.c's world-hit hook (face, object, &point, &normal, &direction, damage type, scale), after the original */
void hulk_wasm_rumble_world_hit(uint32_t face, uint32_t pp, uint32_t type, float scale) {
    if (!enhanced() || !ok(pp) || type > 8) return;
    char tn[12];
    uint32_t s = rd(DMG_TYPES + 4u * type);
    int i = 0;
    for (; i < 11 && ok(s + (uint32_t)i) && *(const char*)PTR(s + (uint32_t)i); i++) tn[i] = *(const char*)PTR(s + (uint32_t)i);
    tn[i] = 0;
    int step = !strcmp(tn, "Footprint"), smash = !strcmp(tn, "Crush") || !strcmp(tn, "Crack");
    if (!step && !smash) return;
    float p[3];
    for (int j = 0; j < 3; j++) p[j] = rf(pp + 4u * (uint32_t)j);
    if (!finite3(p)) return;
    float sc = scale > 0 && scale < 100 ? scale : 1.0f;
    for (int k = 0; k < MAXK; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float h[3];
        if (!ok(ch) || !char_pos(ch, h)) continue;
        float dx = p[0] - h[0], dy = p[1] - h[1], dz = p[2] - h[2], d2 = dx * dx + dy * dy + dz * dz;
        if (step) {
            if (log_level() > 2)
                fprintf(stderr, "hulk: rumble: frame %u: footprint %.1f units from hulk %d (motion %u, sprint %.2f)\n",
                        SIM->frame, (double)sqrtf(d2), k, g_rh.motion[k], (double)g_rh.sprint[k]);
            if (d2 > 4.0f * 4.0f) continue;
            if (g_rh.motion[k] == MOTION_CLIMB) push(RB_STEP, k, face ^ 0x57414c4cu, 0.45f);
            else if (g_rh.sprint[k] > 0.2f) push(RB_STEP, k, face ^ 0x53544550u, 0.15f + 0.3f * g_rh.sprint[k]);
        } else {
            if (d2 > 25.0f * 25.0f) continue;
            float near = 1.0f - sqrtf(d2) / 25.0f;
            /* (one smash a Hulk per SMASH_GAP frames: a stomp's ring of hits is one thud; the later ones keep their
             * keys, so a frame played again stays quiet the same way) */
            uint32_t f = SIM->frame;
            int quiet = f >= g_smash_at[k] && f - g_smash_at[k] < SMASH_GAP;
            if (!quiet) g_smash_at[k] = f;
            push(quiet ? -RB_SMASH : RB_SMASH, k, face ^ type * 0x9e3779b1u,
                 (0.3f + 0.5f * fminf(sc, 1.5f)) * (0.4f + 0.6f * near));
        }
    }
}

/* debris.c's prop-transition hook: a CSPHulkPropInstance's state changed by key (1 hit, 13 out of hit points, 7..9 a
 * collision) at p */
void hulk_wasm_rumble_prop(uint32_t prop, uint32_t key, int broke, const float* p) {
    if (!enhanced() || !broke) return;
    for (int k = 0; k < MAXK; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float h[3];
        if (!ok(ch) || !char_pos(ch, h)) continue;
        float dx = p[0] - h[0], dy = p[1] - h[1], dz = p[2] - h[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > 12.0f) continue;
        push(RB_BREAK, k, prop ^ key * 0x85ebca6bu, 0.55f * (1.0f - d / 16.0f));
    }
}
int hulk_wasm_rumble_wants_props(void) { return enhanced(); }

/* CSmartPropAttachAction::vfunc_6 0x0001ead0 (thiscall (arg) -> bool): a prop taken in hand */
void ffgo_0001ead0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_prop_attach(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_0001ead0(ecx, edx, st, rb);
    if (!enhanced() || !ok(ecx)) return;
    int k = hulk_of(char_of_owner(rd(ecx + 0x1c)));
    if (log_level() > 1)
        fprintf(stderr, "hulk: rumble: frame %u: attach action 0x%08x (arg %u) -> %u, hulk %d\n", SIM->frame, ecx,
                ARG(0), *(uint32_t*)rb & 0xff, k);
    if (k >= 0) push(RB_PICKUP, k, ecx, 0.55f);
}

/* CSmartPropThrowAction::vfunc_6 0x00016120 (thiscall (arg) -> bool): the held prop thrown */
void ffgo_00016120(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_prop_throw(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_00016120(ecx, edx, st, rb);
    if (!enhanced() || !ok(ecx)) return;
    int k = hulk_of(char_of_owner(rd(ecx + 0x1c)));
    if (log_level() > 1)
        fprintf(stderr, "hulk: rumble: frame %u: throw action 0x%08x (arg %u) -> %u, hulk %d\n", SIM->frame, ecx,
                ARG(0), *(uint32_t*)rb & 0xff, k);
    if (k >= 0) push(RB_THROW, k, ecx, 0.7f);
}

/* hulkfight::motion::PropThrowAction::vfunc_3 0x00182490 (thiscall (a, b) -> bool; the fight script's throw of the
 * held prop: it sets the character's +0x1f51 throw flag; the fight::Action's owner is +0x20) */
void ffgo_00182490(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_prop_throw_fight(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_00182490(ecx, edx, st, rb);
    if (!enhanced() || !ok(ecx) || !(*(uint32_t*)rb & 0xff)) return;
    int k = hulk_of(char_of_owner(rd(ecx + 0x20)));
    if (log_level() > 1) fprintf(stderr, "hulk: rumble: frame %u: fight throw 0x%08x, hulk %d\n", SIM->frame, ecx, k);
    if (k >= 0) push(RB_THROW, k, ecx ^ 0x46544852u, 0.75f);
}

/* FUN_001b4620 (thiscall: the explosion pool; (x, y, z, type, entity, entity) -> bool started) */
void ffgo_001b4620(uint32_t, uint32_t, void*, void*);
void hulk_wasm_break_explosion(const float* p, uint32_t type);                              /* breakable.c */
void ffh_hulk_app_explosion(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    float p[3] = {ARGF(0), ARGF(1), ARGF(2)};
    uint32_t type = ARG(3);
    ffgo_001b4620(ecx, edx, st, rb);
    if ((*(uint32_t*)rb & 0xff) && finite3(p)) hulk_wasm_break_explosion(p, type);    /* (wbreak3: buildings) */
    if (!enhanced() || !(*(uint32_t*)rb & 0xff) || !finite3(p)) return;
    uint32_t id;
    memcpy(&id, &p[0], 4);
    for (int k = 0; k < MAXK; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float h[3];
        if (!ok(ch) || !char_pos(ch, h)) continue;
        float dx = p[0] - h[0], dy = p[1] - h[1], dz = p[2] - h[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (log_level() > 1)
            fprintf(stderr, "hulk: rumble: frame %u: explosion type %u %.1f units from hulk %d\n", SIM->frame, type,
                    (double)d, k);
        if (d > 60.0f) continue;
        float s = d < 6.0f ? 1.0f : 1.0f - (d - 6.0f) / 54.0f;
        push(RB_BLAST, k, id ^ type, 0.2f + 0.8f * s * s);
    }
}

/* ------------------------------------------------------------------------------------------- to the runner */
static void send_mode(void) { hulk_wasm_quality_apply(0x124, g_mode | g_strength << 8); }
void hulk_wasm_rumble_apply(int value) {
    g_mode = value >= 0 && value <= 2 ? value : 1;
    if (!enhanced()) g_qn = 0;
    send_mode();
}
void hulk_wasm_rumble_strength_apply(int value) {
    g_strength = value >= 10 && value <= 200 ? value : 100;
    send_mode();
}

/* each frame end (sched.c ff_frame_checkpoint, with a renderer or the null one); nothing while resimulating */
void hulk_wasm_rumble_flush(void) {
    if (ff_ring_resim()) return;
    for (int i = 0; i < g_qn; i++) {
        uint32_t f = g_q[i].frame;
        if (f + RUMBLE_LATE < g_newest) {
            if (log_level())
                fprintf(stderr, "hulk: rumble: frame %u: %s from frame %u is late: dropped\n", SIM->frame,
                        k_names[g_q[i].head & 0xff], f);
            continue;
        }
        hulk_wasm_quality_apply(0x120, (int)g_q[i].head);
        hulk_wasm_quality_apply(0x121, (int)f);
    }
    g_qn = 0;
    if (SIM->frame > g_newest) g_newest = SIM->frame;
    /* the continuous words and the game's motors, per pad, on a change */
    static uint32_t cont[4] = {1, 1, 1, 1}, motors[4] = {1, 1, 1, 1};
    uint32_t c[4] = {0, 0, 0, 0}, mo[4] = {0, 0, 0, 0};
    for (int k = 0; k < MAXK && enhanced(); k++) {
        int pad = pad_of(k);
        if (pad < 0 || !g_rh.ch[k]) continue;
        c[pad] = u8of(g_rh.sprint[k]) << 8 | u8of(g_rh.charge[k]) << 16;
    }
    for (int port = 0; port < 4 && g_mode; port++) {
        int pad = hulk_net_mask() ? (port == hulk_wasm_coop_local_view() ? 0 : -1) : port;
        if (pad < 0) continue;
        mo[pad] = (uint32_t)(ff_xinput_motor[port][0] >> 8) << 8 | (uint32_t)(ff_xinput_motor[port][1] >> 8) << 16;
    }
    for (uint32_t p = 0; p < 4; p++) {
        if (c[p] != cont[p]) {
            hulk_wasm_quality_apply(0x122, (int)(p | (cont[p] = c[p])));
            if (log_level() > 1)
                fprintf(stderr, "hulk: rumble: frame %u: pad %u sprint %u charge %u\n", SIM->frame, p, c[p] >> 8 & 0xff,
                        c[p] >> 16 & 0xff);
        }
        if (mo[p] != motors[p]) {
            hulk_wasm_quality_apply(0x123, (int)(p | (motors[p] = mo[p])));
            if (log_level() > 1)
                fprintf(stderr, "hulk: rumble: frame %u: pad %u game motors %u %u\n", SIM->frame, p, mo[p] >> 8 & 0xff,
                        mo[p] >> 16 & 0xff);
        }
    }
}
