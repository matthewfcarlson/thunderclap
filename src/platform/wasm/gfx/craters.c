/* Ground Craters, the module's side (wcrater1, docs/destruction.md "Craters"; port_settings.c `craters`, Gameplay
 * Options > Ground Craters, remastered default On; run/app/craters.cpp draws them; HULK_WASM_GFX=1 builds only).
 *
 * A Hulk landing from a height leaves a crater where he lands: its radius and depth grow with the root of the fall
 * (crater_geom.h's shape). The crater is real ground: breakable.c's room copies (the layer wbreak1 built over the two
 * queries every collision test of a room mesh goes through, the box query Range::FUN_002fa1f0 and the segment query
 * FUN_00307240) drop the room faces reaching the crater's square and append them cut by its grid and moved down by the
 * profile, so characters (their ground FUN_00202560 is a box query), props, cars, rays and the camera all meet the bowl.
 *
 * - Landings: each update (tutorial_skip.c's UpdateSimulation hook, after the original) every Hulk (the main actor and
 *   co-op Hulks: hulk_wasm_coop_player) is followed: the highest point of his time in the air (motion state +0x140 = 3)
 *   and, when it ends standing or prone, the game's own ground result of that update (FUN_000418f0: hit flag +0x1a39,
 *   point +0x1a60, normal +0x1a6c). A fall of at least h0 units onto ground facing up (normal y > 0.8) makes a crater.
 *   A crater close to another one deepens and widens it instead.
 * - The craters: a ring of CR_MAX in hulk_game_state, each with the game clock it was made at; one goes after `life`
 *   seconds of game time (the slot clean-up crews will take over), all of them when the location changes or the game
 *   enters its front end (breakable.c's FUN_000865d0 hook: session only, nothing reaches the save). They outlive their
 *   rooms: a room that loads again takes the craters in its bounds at its first query.
 * - State: everything that moves the game (the ring, the followed Hulks, the clock) is in hulk_game_state, computed from
 *   game state only, so rollbacks, HULK_ROLLTEST and co-op peers agree; HULK_CRATER_LOG's state lines carry its hash.
 * - The runner gets the craters at each present (gfx_quality 0x113: the address of a block, crater_geom.h) and cuts and
 *   moves the room draws by the same rule (picture only).
 *
 * Knobs: HULK_CRATER_LOG=1 (landings, craters, state every 300 updates) / 2 (every landing, with its fall);
 * HULK_CRATER_TEST=F[:X:Y:Z[:R[:D]]],... (tests): at present F (uF: the row's update F, which co-op peers and rollbacks
 * agree on) a crater under the main actor (or at X, Y, Z), radius R (default 5) and depth D (default 0.22 R); HULK_CRATER_FROM=F (tests): landings make craters only from present F (a
 * replay keeps its path to a place); HULK_CRATER=h0,kr,kd,rmax,life (tuning; every peer must run the same values). */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "crater_geom.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))
void hulk_wasm_quality_apply(int what, int value);     /* gfx.c */
int hulk_wasm_coop_players(void);                      /* coop.c */
uint32_t hulk_wasm_coop_player(int k);
void hulk_wasm_break_rooms_changed(void);              /* breakable.c: the room copies follow the craters */

#define WORLD_PTR 0x004dd700u
#define CH_MOTION 0x140                 /* the character's motion state: 0 none, 1 standing, 2 prone, 3 air, 4 climbing */
#define MOTION_AIR 3
#define CH_GROUNDED 0x1a39              /* FUN_000418f0: this update's ground query hit */
#define CH_GROUND_P 0x1a60              /* its point */
#define CH_GROUND_N 0x1a6c              /* its normal */
#define MAXH 4
#define FN_ACTOR_OF 0x00059c10u         /* the actor registry's (World +0x44) actor of an id */
#define CH_GCACHE 0x1ea8                /* FUN_00038660's three cached ground results (0x38 bytes: the query point first) */

typedef struct {
    float h0;                   /* the least fall (units) that makes a crater */
    float kr, kd;               /* radius kr sqrt(fall), depth kd sqrt(fall) ... */
    float rmin, rmax;           /* ... the radius clamped to these */
    float dmax;                 /* the depth at most this share of the radius (slopes stay walkable: normal y > 0.5) */
    float rim;                  /* the rim's height, a share of the radius */
    float life;                 /* seconds of game time a crater lasts */
} cr_tune;
static const cr_tune* tune(void) {
    static cr_tune t;
    static int done;
    if (done) return &t;
    done = 1;
    static const cr_tune k_def = {15.0f, 1.0f, 0.13f, 2.5f, 7.0f, 0.24f, 0.07f, 600.0f};
    t = k_def;
    const char* e = getenv("HULK_CRATER");
    if (e && *e) {
        float* v[] = {&t.h0, &t.kr, &t.kd, &t.rmax, &t.life};
        for (int i = 0; i < 5 && e && *e; i++) {
            if (*e != ',') *v[i] = (float)atof(e);
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    return &t;
}

typedef struct {
    uint32_t used, id;
    float born;                 /* the game clock it was made at (seconds) */
    cr_crater c;
} cr_slot;

static struct {
    int32_t on;
    uint32_t updates, next_id, version;
    float clock;                /* game seconds (UpdateSimulation's dt) */
    uint32_t loc;               /* the location's name hash the craters belong to (0: none yet) */
    cr_slot ring[CR_MAX];
    int32_t n;                  /* the live craters, oldest first (made again at every change) */
    cr_crater list[CR_MAX];
    uint32_t list_id[CR_MAX];
    struct {
        uint32_t ch, motion;
        int32_t air;
        float apex;
    } h[MAXH];
    uint32_t tests_done;        /* HULK_CRATER_TEST items already made (a bit each) */
    uint32_t made, merged;
} C GAME_STATE;

static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_CRATER_LOG") ? atoi(getenv("HULK_CRATER_LOG")) : 0;
    return l;
}
static void clog_(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void clog_(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}
static int from_frame(void) {
    static int f = -1;
    if (f < 0) f = getenv("HULK_CRATER_FROM") ? atoi(getenv("HULK_CRATER_FROM")) : 0;
    return f;
}
static int ok(uint32_t a) { return a >= XBE_BASE && a < (1536u << 20) - 64u; }
static uint32_t rd(uint32_t a) { return ok(a) ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return ok(a) ? *(float*)PTR(a) : 0.0f; }
static int finite3(const float* p) {
    for (int k = 0; k < 3; k++)
        if (!(fabsf(p[k]) < 1e6f)) return 0;
    return 1;
}

/* the location the game plays: CWorldStreamManager's name (CGame = the World's +0x54, its +0x28; char[32] at +4), hashed;
 * 0 when there is none */
static uint32_t game_loc(void) {
    uint32_t w = rd(WORLD_PTR), g = w ? rd(w + 0x54) : 0, m = g ? rd(g + 0x28) : 0;
    if (!ok(m)) return 0;
    uint32_t h = 2166136261u;
    int n = 0;
    for (; n < 32; n++) {
        char c = *(const char*)PTR(m + 4 + (uint32_t)n);
        if (!c) break;
        h = (h ^ (uint32_t)(uint8_t)(c >= 'A' && c <= 'Z' ? c + 32 : c)) * 16777619u;
    }
    return n ? (h ? h : 1u) : 0u;
}
static int char_pos(uint32_t ch, float out[3]) {
    uint32_t node = ch ? rd(ch + 0x10) : 0;
    if (!node) return 0;
    uint32_t t = rd(node + 0x18), at = t ? t + 0x40 : node + 4;
    for (int i = 0; i < 3; i++) out[i] = rf(at + 4u * (uint32_t)i);
    return finite3(out);
}

/* ------------------------------------------------------------------------------------------------- the ring */
static void relist(void) {
    /* the live craters by age (id), the version moved: the room copies are made again at their next update */
    C.n = 0;
    for (;;) {
        int best = -1;
        for (int i = 0; i < CR_MAX; i++) {
            if (!C.ring[i].used) continue;
            int taken = 0;
            for (int j = 0; j < C.n && !taken; j++) taken = C.list_id[j] == C.ring[i].id;
            if (!taken && (best < 0 || C.ring[i].id < C.ring[best].id)) best = i;
        }
        if (best < 0) break;
        C.list[C.n] = C.ring[best].c;
        C.list_id[C.n++] = C.ring[best].id;
    }
    C.version++;
    hulk_wasm_break_rooms_changed();
}
static void clear_all(const char* why) {
    int any = 0;
    for (int i = 0; i < CR_MAX; i++) any |= (int)C.ring[i].used;
    memset(C.ring, 0, sizeof C.ring);
    if (any) {
        if (log_level()) clog_("hulk: crater: update %u (present %u): every crater gone (%s)\n", C.updates, SIM->frame, why);
        relist();
    }
}
static uint32_t state_hash(void) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < C.n; i++) {
        uint32_t w[6];
        memcpy(w, &C.list[i], sizeof w);
        h = (h ^ C.list_id[i]) * 16777619u;
        for (int k = 0; k < 6; k++) h = (h ^ w[k]) * 16777619u;
    }
    for (int k = 0; k < MAXH; k++) {
        uint32_t a;
        memcpy(&a, &C.h[k].apex, 4);
        h = (h ^ (uint32_t)C.h[k].air ^ a) * 16777619u;
    }
    return h ^ C.loc;
}
/* the characters standing within a crater's reach forget their cached ground (FUN_00038660 reuses a result while the
 * query point stays within 0.4 units, 0.01 for the main actor): the slot's query point is moved far away, so the next
 * query misses and asks the room copies again (the slot itself, and its reference, stay the game's) */
static uint32_t s_watch[8];                /* (log only, host: characters met by forget_ground, for the walk test) */
static void forget_ground(const float* p, float r) {
    uint32_t w = rd(WORLD_PTR), am = w ? rd(w + 0x20) : 0, reg = w ? rd(w + 0x44) : 0;
    if (!am || !reg) return;
    int32_t n = (int32_t)rd(am + 0x0c);
    if (n <= 0 || n > 64) return;
    int done = 0;
    for (int32_t i = 0; i < n; i++) {
        uint32_t ch = ff_call_this(FN_ACTOR_OF, reg, 1, rd(am + 0x10 + 4u * (uint32_t)i));
        float q[3];
        if (!ok(ch) || !rd(ch) || !char_pos(ch, q)) continue;
        if (fabsf(q[0] - p[0]) > r + 1.0f || fabsf(q[2] - p[2]) > r + 1.0f || fabsf(q[1] - p[1]) > CR_BAND_OUT + 2.0f)
            continue;
        for (uint32_t k = 0; k < 3; k++) *(float*)PTR(ch + CH_GCACHE + 0x38u * k) = 1e30f;
        if (log_level() > 1 && ch != hulk_wasm_coop_player(0)) s_watch[done % 8] = ch;
        done++;
    }
    if (log_level() > 1) clog_("hulk: crater: %d characters forget their ground\n", done);
}

/* a crater (or a nearby one made bigger); `who` for the log */
static void make(const float* p, float r, float d, int who, float fall) {
    const cr_tune* T = tune();
    if (!finite3(p) || !(r > 0.5f)) return;
    if (d > T->dmax * r) d = T->dmax * r;
    for (int i = 0; i < CR_MAX; i++) {
        cr_slot* S = &C.ring[i];
        if (!S->used) continue;
        float dx = p[0] - S->c.x, dz = p[2] - S->c.z, rr = fmaxf(r, S->c.r);
        if (dx * dx + dz * dz < 0.25f * rr * rr && fabsf(p[1] - S->c.y) < 1.0f) {
            float rn = fminf(fmaxf(r, S->c.r) + 0.15f * fminf(r, S->c.r), T->rmax * 1.25f);
            float dn = fmaxf(d, S->c.d) + 0.25f * fminf(d, S->c.d);
            S->c.r = rn;
            S->c.d = fminf(dn, T->dmax * rn);
            S->c.h = T->rim * rn;
            S->born = C.clock;
            C.merged++;
            if (log_level())
                clog_("hulk: crater: update %u (present %u): Hulk %d fell %.1f: crater #%u grows to r %.2f d %.2f\n",
                      C.updates, SIM->frame, who, (double)fall, S->id, (double)S->c.r, (double)S->c.d);
            relist();
            forget_ground(&S->c.x, S->c.r);
            return;
        }
    }
    int s = -1;
    for (int i = 0; i < CR_MAX && s < 0; i++)
        if (!C.ring[i].used) s = i;
    if (s < 0) {                                 /* (the oldest goes) */
        s = 0;
        for (int i = 1; i < CR_MAX; i++)
            if (C.ring[i].id < C.ring[s].id) s = i;
    }
    cr_slot* S = &C.ring[s];
    S->used = 1;
    S->id = ++C.next_id;
    S->born = C.clock;
    S->c.x = p[0], S->c.y = p[1], S->c.z = p[2];
    S->c.r = r, S->c.d = d, S->c.h = T->rim * r;
    C.made++;
    if (log_level())
        clog_("hulk: crater: update %u (present %u): Hulk %d fell %.1f: crater #%u at %.2f %.2f %.2f, r %.2f d %.2f\n",
              C.updates, SIM->frame, who, (double)fall, S->id, (double)p[0], (double)p[1], (double)p[2], (double)r,
              (double)d);
    relist();
    forget_ground(p, r);
}

/* ---------------------------------------------------------------------------------------------- the knobs */
static void test_knob(void) {
    static const char* e = (const char*)1;
    if (e == (const char*)1) e = getenv("HULK_CRATER_TEST");
    if (!e || !*e) return;
    int item = 0;
    for (const char* q = e; q && *q && item < 32; item++) {
        float v[6] = {0};
        int nv = 0;
        int by_update = *q == 'u';                /* (uN: at the row's Nth update, game state: co-op peers agree) */
        unsigned f = (unsigned)strtoul(q + by_update, NULL, 10);
        const char* end = strchr(q, ',');
        const char* c = strchr(q, ':');
        while (c && (!end || c < end) && nv < 6) {
            v[nv++] = (float)atof(c + 1);
            c = strchr(c + 1, ':');
        }
        if (!(C.tests_done >> item & 1u) && (by_update ? C.updates : SIM->frame) >= f) {
            C.tests_done |= 1u << item;
            float p[3];
            int have = 0;
            if (nv >= 3) {
                p[0] = v[0], p[1] = v[1], p[2] = v[2], have = 1;
            } else {
                uint32_t ch = hulk_wasm_coop_player(0);
                if (ch && (*(uint8_t*)PTR(ch + CH_GROUNDED))) {
                    for (int k = 0; k < 3; k++) p[k] = rf(ch + CH_GROUND_P + 4u * (uint32_t)k);
                    have = finite3(p);
                }
                if (!have) have = char_pos(ch, p);
            }
            float r = nv >= 4 && v[3] > 0 ? v[3] : 5.0f, d = nv >= 5 && v[4] > 0 ? v[4] : 0.22f * r;
            if (have) make(p, r, d, -1, 0);
            else if (log_level()) clog_("hulk: crater: test item %d: no place\n", item);
        }
        q = end ? end + 1 : 0;
    }
}

/* ----------------------------------------------------------------------------------------------- landings */
static void follow(int k, uint32_t ch) {
    const cr_tune* T = tune();
    if (C.h[k].ch != ch) {
        C.h[k].ch = ch, C.h[k].air = 0, C.h[k].motion = ch ? rd(ch + CH_MOTION) : 0;
        return;
    }
    if (!ch) return;
    uint32_t m = rd(ch + CH_MOTION);
    float p[3];
    int have = char_pos(ch, p);
    if (m == MOTION_AIR) {
        if (!C.h[k].air) C.h[k].air = 1, C.h[k].apex = have ? p[1] : -1e9f;
        else if (have && p[1] > C.h[k].apex) C.h[k].apex = p[1];
    } else if (C.h[k].air) {
        C.h[k].air = 0;
        int grounded = *(uint8_t*)PTR(ch + CH_GROUNDED) != 0;
        float g[3], n[3];
        for (int i = 0; i < 3; i++) g[i] = rf(ch + CH_GROUND_P + 4u * (uint32_t)i), n[i] = rf(ch + CH_GROUND_N + 4u * (uint32_t)i);
        float fall = C.h[k].apex - g[1];
        if (log_level() > 1)
            clog_("hulk: crater: update %u (present %u): Hulk %d lands (motion %u -> %u), fell %.2f, ground %d at %.2f %.2f "
                  "%.2f, normal y %.2f\n", C.updates, SIM->frame, k, C.h[k].motion, m, (double)fall, grounded,
                  (double)g[0], (double)g[1], (double)g[2], (double)n[1]);
        if ((m == 1 || m == 2) && grounded && finite3(g) && n[1] > 0.8f && fall >= T->h0 && (int)SIM->frame >= from_frame()) {
            float s = sqrtf(fall);
            float r = fminf(fmaxf(T->kr * s, T->rmin), T->rmax);
            make(g, r, T->kd * s, k, fall);
        }
    }
    C.h[k].motion = m;
}

/* ----------------------------------------------------------------------------------------------- the interface */
int hulk_wasm_craters_on(void) { return C.on; }
/* the live craters (oldest first) and the count; their version moves with every change */
int hulk_wasm_craters_get(const cr_crater** out) {
    *out = C.list;
    return C.on ? C.n : 0;
}
uint32_t hulk_wasm_craters_version(void) { return C.version; }

/* every update (tutorial_skip.c's UpdateSimulation hook, after the original) */
void hulk_wasm_craters_update(int kind, float dt) {
    if (!C.on || kind == 6 || kind == 7) return;
    C.updates++;
    if (dt > 0 && dt < 1) C.clock += dt;
    uint32_t loc = game_loc();
    if (loc && loc != C.loc) {
        if (C.loc) clear_all("a new location");
        C.loc = loc;
    }
    test_knob();
    int n = hulk_wasm_coop_players();
    if (n < 1) n = 1;
    for (int k = 0; k < MAXH; k++) follow(k, k < n ? hulk_wasm_coop_player(k) : 0);
    int aged = 0;
    for (int i = 0; i < CR_MAX; i++)
        if (C.ring[i].used && C.clock - C.ring[i].born > tune()->life) C.ring[i].used = 0, aged++;
    if (aged) {
        if (log_level()) clog_("hulk: crater: update %u: %d craters faded (age)\n", C.updates, aged);
        relist();
    }
    if (log_level() > 1 && C.n && C.updates % 10 == 0) {
        /* (tests: the main actor against the bowl under him: his place, the game's ground and crater_geom.h's) */
        uint32_t ch = hulk_wasm_coop_player(0);
        float p[3], g[3];
        if (ch && char_pos(ch, p)) {
            for (int i = 0; i < 3; i++) g[i] = rf(ch + CH_GROUND_P + 4u * (uint32_t)i);
            const cr_crater* c = &C.list[C.n - 1];
            float dx = p[0] - c->x, dz = p[2] - c->z, dist = sqrtf(dx * dx + dz * dz);
            if (dist < 2.0f * c->r)
                clog_("hulk: crater: update %u (present %u): main actor at %.2f %.2f %.2f (motion %u, ground %d y %.2f), "
                      "%.2f from crater #%u's centre, its surface there y %.2f\n", C.updates, SIM->frame, (double)p[0],
                      (double)p[1], (double)p[2], rd(ch + CH_MOTION), *(uint8_t*)PTR(ch + CH_GROUNDED), (double)g[1],
                      (double)dist, C.list_id[C.n - 1], (double)(c->y + cr_offset(C.list, C.n, (float[3]){p[0], c->y, p[2]})));
        }
    }
    if (log_level() > 1 && C.n && C.updates % 10 == 0) {
        /* (the walk test: other characters near a crater when it was made, against its surface) */
        for (int k = 0; k < 8; k++) {
            uint32_t ch = s_watch[k];
            float p[3];
            if (!ch || !ok(ch) || !rd(ch) || !char_pos(ch, p)) continue;
            for (int i = 0; i < C.n; i++) {
                const cr_crater* c = &C.list[i];
                float dx = p[0] - c->x, dz = p[2] - c->z, dist = sqrtf(dx * dx + dz * dz);
                if (dist >= c->r || fabsf(p[1] - c->y) > 3.0f) continue;
                clog_("hulk: crater: update %u (present %u): character %08x at %.2f %.2f %.2f (motion %u, ground %d y "
                      "%.2f), %.2f from crater #%u's centre, its surface there y %.2f\n", C.updates, SIM->frame, ch,
                      (double)p[0], (double)p[1], (double)p[2], rd(ch + CH_MOTION), *(uint8_t*)PTR(ch + CH_GROUNDED),
                      (double)rf(ch + CH_GROUND_P + 4u), (double)dist, C.list_id[i],
                      (double)(c->y + cr_offset(C.list, C.n, (float[3]){p[0], c->y, p[2]})));
                break;
            }
        }
    }
    if (log_level() && C.updates % 300 == 0)
        clog_("hulk: crater: update %u (present %u): state %08x, %d craters (%u made, %u merged)\n", C.updates, SIM->frame,
              state_hash(), C.n, C.made, C.merged);
}

/* the setting (port_settings.c `craters`): off forgets every crater (the rooms' own faces come back) */
void hulk_wasm_craters_apply(int value) {
    if (!value && C.on) clear_all("the row turned off");
    if (!value) memset(C.h, 0, sizeof C.h);
    C.on = value != 0;
}
/* (breakable.c's front-end hook: the session ends) */
void hulk_wasm_craters_session_end(void) {
    if (C.on) clear_all("the front end");
    memset(C.h, 0, sizeof C.h);
    C.loc = 0;
}

/* ------------------------------------------------------------------------------------------- to the runner */
static uint32_t s_block[CR_BLOCK_WORDS];
static uint32_t s_sent_hash, s_presents;
void hulk_wasm_craters_flush(void) {
    uint32_t* w = s_block;
    uint32_t n = 3, nc = 0;
    for (int i = 0; C.on && i < C.n && nc < CR_MAX; i++, nc++) {
        w[n++] = C.list_id[i];
        memcpy(&w[n], &C.list[i], 24);
        n += 6;
    }
    w[0] = n, w[1] = nc | (C.on ? 0x80000000u : 0u), w[2] = C.version;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
    if (h == s_sent_hash && ++s_presents % 120) return;
    if (!C.on && !nc && !s_sent_hash) return;
    s_sent_hash = C.on || nc ? h : 0;
    hulk_wasm_quality_apply(0x113, (int)(uint32_t)(uintptr_t)s_block);
}
