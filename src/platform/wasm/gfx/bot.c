/* A Hulk AI bot that drives one peer's pad for soak tests (wbot1; docs/multiplayer.md §28; HULK_WASM_GFX=1 builds
 * only, off unless HULK_BOT=1, never during a replay).
 *
 * The bot produces only pad bytes: each frame end (gfx.c hulk_wasm_gfx_frame_end, after the runner's pad, HULK_INPUT's
 * script or a replay's) it overwrites SIM->pads[0] with the pad it wants for the next frame, which then travels as any
 * real pad does (netplay.c publishes SIM->pads[0] as this peer's input for the frame, the session exchanges and records
 * it, a rollback replays the exchanged value, never the bot). It reads game state (positions, the collision manager's
 * characters and props) only to decide, so nothing it knows can reach the simulation except through the pad; its own
 * state (stuck counters, the RNG, macro timers) is host state, never rewound, and it does not run in a resimulated frame.
 *
 * What it does (a pad's view; no game writes):
 *   - outside play (front end, press-start, the pause menu, a cutscene or letterbox, the Hulk dead or uncontrolled, the
 *     Mission Success screen): taps A (START on the press-start screen and in the pause menu) every HULK_BOT_TAP frames
 *   - in play: the nearest living hostile character within ENGAGE units is the target, else the bot's own objective:
 *     a guest (local view > 0) follows the host's Hulk, the host (or a solo player) walks the waypoint list
 *     (HULK_BOT_WAYPOINTS="x,z;x,z;...", looped) or wanders (a heading kept for a while, turned on a stuck)
 *   - steering: the target's direction is turned into the left stick through the local camera's right and forward rows
 *     (the stick is camera-relative, coop.c); stuck detection: under STUCK_MIN units of progress in STUCK_N frames while
 *     the stick pushes: back up, then sidestep with jumps, longer each time
 *   - combat: within 4.5 units a mix of punches (X), kicks (Y), jump attacks (A + X), a ground pound (left trigger), a
 *     grab (B) followed by a throw (X); with no enemy near, a car (a smart prop, collision kind 5) within PROP_R units is
 *     approached, grabbed with B and thrown (X) toward the nearest enemy or straight ahead.
 * Knobs: HULK_BOT=1; HULK_BOT_FROM=F (not before frame F: a test's own pad script takes the front end); HULK_BOT_SEED=N;
 * HULK_BOT_TAP=N (frames between menu taps, 24); HULK_BOT_WAYPOINTS; HULK_BOT_LOG=1 (a line per 120 frames, and every
 * stuck/unstick, engagement and grab), 2 (more). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

int ff_replay_active(void);
int ff_ring_resim(void);
uint32_t hulk_wasm_coop_player(int k);
int hulk_wasm_coop_local_view(void);
int hulk_wasm_coop_local_cam(float cam[16]);
int hulk_remastered_build(void);

#define GAME_PTR 0x004dd6ecu
#define WORLD_PTR 0x004dd700u
#define VIEW_PTR 0x004e231cu
#define COLL_MGR 0x004e2158u
#define CH_HEALTH 0x1b0c
#define CH_SLOT 0x20a8
#define CH_LIFE 0x20b0
#define ENGAGE 70.0f
#define MELEE 4.5f
#define PROP_R 28.0f
#define STUCK_N 40
#define STUCK_MIN 0.8f
#define BTN_START 0x0010
enum { A_, B_, X_, Y_, BLACK_, WHITE_, LT_, RT_ };
enum { GS_FRONTEND = 1, GS_PRESSSTART = 3, GS_GAME = 4, GS_POSTGAME = 5, GS_PAUSE = 6, GS_FMV = 7 };

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return *(float*)PTR(a); }

static struct {
    int inited, on, from, tap, log, nwp, wp_i;
    float wp[16][2];
    uint32_t rng;
    /* steering */
    float last[3];
    int have_last;
    float hist[STUCK_N][2];
    int hist_n, hist_i;
    int unstick;                        /* frames left of an unstick maneuver */
    int unstick_len, stuck_n, side;
    float heading;                      /* the wander heading (radians, x/z plane) */
    int head_t;
    /* combat */
    int btn_t[8];                       /* frames each button is still held */
    int macro_t, jx_t, grab_t, carry_t, throw_t;
    uint32_t prev_target;
    uint8_t last_pad[18];
    uint32_t frames, taps, kills_seen;
    uint32_t st_stuck, st_atk, st_grab, st_menu;
} B;

static uint32_t rnd(void) {
    B.rng ^= B.rng << 13, B.rng ^= B.rng >> 17, B.rng ^= B.rng << 5;
    return B.rng;
}
static float frnd(void) { return (float)(rnd() & 0xffff) / 65536.0f; }

static void init_once(void) {
    if (B.inited) return;
    B.inited = 1;
    const char* e = getenv("HULK_BOT");
    B.on = e && e[0] && e[0] != '0';
    B.from = getenv("HULK_BOT_FROM") ? atoi(getenv("HULK_BOT_FROM")) : 0;
    B.tap = getenv("HULK_BOT_TAP") ? atoi(getenv("HULK_BOT_TAP")) : 24;
    if (B.tap < 4) B.tap = 4;
    B.log = getenv("HULK_BOT_LOG") ? atoi(getenv("HULK_BOT_LOG")) : 0;
    B.rng = 0x9e3779b9u ^ (uint32_t)(getenv("HULK_BOT_SEED") ? atoi(getenv("HULK_BOT_SEED")) : 1) * 2654435761u;
    if (!B.rng) B.rng = 1;
    const char* w = getenv("HULK_BOT_WAYPOINTS");
    while (w && *w && B.nwp < 16) {
        float x, z;
        if (sscanf(w, "%f,%f", &x, &z) != 2) break;
        B.wp[B.nwp][0] = x, B.wp[B.nwp][1] = z, B.nwp++;
        w = strchr(w, ';');
        if (w) w++;
    }
    B.heading = frnd() * 6.2831853f;
    if (B.on) fprintf(stderr, "hulk: bot: on (from frame %d, %d waypoints, seed %s)\n", B.from, B.nwp,
                      getenv("HULK_BOT_SEED") ? getenv("HULK_BOT_SEED") : "1");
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

typedef struct { uint32_t ent; float pos[3], d; } cand;
/* the collision manager's characters (kind 1) of another team, alive, and its smart props (kind 5) */
static void scan(uint32_t me, const float p[3], cand* enemy, cand* prop) {
    enemy->ent = prop->ent = 0, enemy->d = prop->d = 1e30f;
    uint32_t mgr = rd(COLL_MGR), vec = mgr ? rd(mgr + 8) : 0, mt = rd(me + 0x11c) ? rd(rd(me + 0x11c) + 0x1b0) : 0;
    if (!vec) return;
    uint32_t end = rd(vec + 4), n = 0;
    for (uint32_t it = rd(vec); it && it < end && n < 2048; it += 4, n++) {
        uint32_t el = rd(it), obj = el ? rd(el + 0x18) : 0;
        if (!obj) continue;
        uint32_t kind = rd(obj + 0xc), ent = rd(obj + 8);
        if ((kind != 1 && kind != 5) || !ent || ent == me) continue;
        uint32_t f70 = rd(obj + 0x70), pa = f70 ? f70 + 0x98 : obj + 0x40;
        float q[3] = {rf(pa), rf(pa + 4), rf(pa + 8)};
        if (!(fabsf(q[0]) < 1e6f && fabsf(q[2]) < 1e6f)) continue;
        float dx = q[0] - p[0], dz = q[2] - p[2], d = sqrtf(dx * dx + dz * dz);
        if (kind == 1) {
            float h = rf(ent + CH_HEALTH);
            uint32_t tm = rd(ent + 0x11c);
            if (!(h > 0) || h >= 5000 || !tm || rd(tm + 0x1b0) == mt || d < 0.3f) continue;
            if (d < enemy->d) enemy->ent = ent, memcpy(enemy->pos, q, 12), enemy->d = d;
        } else if (d < prop->d && d > 0.3f && fabsf(q[1] - p[1]) < 6.0f) {
            prop->ent = ent, memcpy(prop->pos, q, 12), prop->d = d;
        }
    }
}

static void press(int b, int frames) { if (B.btn_t[b] < frames) B.btn_t[b] = frames; }

/* the stick for a world direction (dx, dz) at magnitude m (0..1), through the local camera */
static void steer(const float cam[16], float dx, float dz, float m, int16_t* lx, int16_t* ly) {
    float rl = sqrtf(cam[0] * cam[0] + cam[2] * cam[2]), fl = sqrtf(cam[8] * cam[8] + cam[10] * cam[10]);
    float dl = sqrtf(dx * dx + dz * dz);
    if (rl < 1e-3f || fl < 1e-3f || dl < 1e-4f) { *lx = *ly = 0; return; }
    dx /= dl, dz /= dl;
    float sx = dx * cam[0] / rl + dz * cam[2] / rl, sy = dx * cam[8] / fl + dz * cam[10] / fl;
    *lx = (int16_t)(sx * m * 32767.0f), *ly = (int16_t)(sy * m * 32767.0f);
}

/* A pause that stays: START resumes a pause menu the game opened, but a Mission Failed / Success screen (also GS_PAUSE)
 * and its confirms take A, and START there backs out of the confirm A opened (an A / START alternation looped for 17,000
 * frames in a 3-player soak). So a pause gets START for its first three taps, then only A, and after 1,500 frames
 * B and a stick press down as well. */
static void menu_pad(int gs, int guest, uint8_t pad[18]) {
    memset(pad, 0, 18);
    static uint32_t pause_t;
    pause_t = gs == GS_PAUSE ? pause_t + 1 : 0;
    if (B.log && gs == GS_PAUSE && pause_t % 600 == 0)
        fprintf(stderr, "hulk: bot: frame %u: paused for %u frames\n", SIM->frame, pause_t);
    int ph = (int)(B.frames % (uint32_t)B.tap);
    if (ph >= 3) return;
    /* (a guest never presses START: it opens his co-op menu, whose Leave Game ends his session; wbot1) */
    int start = !guest && (gs == GS_PRESSSTART || (gs == GS_PAUSE && pause_t < 3u * (uint32_t)B.tap));
    if (start) pad[0] = BTN_START;
    else if (gs == GS_PAUSE && pause_t > 1500 && (pause_t / (uint32_t)B.tap) % 4 == 1) pad[2 + B_] = 0xff;
    else if (gs == GS_PAUSE && pause_t > 1500 && (pause_t / (uint32_t)B.tap) % 4 == 2) {
        int16_t ly = -32000;
        memcpy(pad + 12, &ly, 2);
    } else pad[2 + A_] = 0xff;
    B.st_menu += ph == 0;
}

static int bot_decide(uint8_t pad[18]);
int hulk_wasm_bot_active(void) {
    init_once();
    return B.on;
}

/* the pad for the next frame into PAD (1: written) */
int hulk_wasm_bot_pad(uint8_t pad[18]) {
    init_once();
    if (!B.on || (int)SIM->frame < B.from || ff_replay_active() || ff_ring_resim() || !hulk_remastered_build()) return 0;
    static uint32_t done_frame = ~0u;   /* (asked twice a frame in the pddi build: frame.c's end, then gfx.c's) */
    static uint8_t done_pad[18];
    if (done_frame == SIM->frame) { memcpy(pad, done_pad, 18); return 1; }
    done_frame = SIM->frame;
    B.frames++;
    int r = bot_decide(pad);
    memcpy(done_pad, pad, 18), memcpy(B.last_pad, pad, 18);
    return r;
}

static int bot_decide(uint8_t pad[18]) {
    uint32_t game = rd(GAME_PTR), st = game ? rd(game + 4) : 0, gs = st ? rd(st) : 0;
    int k = hulk_wasm_coop_local_view();
    uint32_t me = hulk_wasm_coop_player(k);
    if (!me) k = 0, me = hulk_wasm_coop_player(0);
    float p[3], cam[16];
    static uint32_t last_gs = ~0u;
    if (gs != last_gs && B.log)
        fprintf(stderr, "hulk: bot: frame %u: game state %u (player %d; my last pad %02x%02x%02x%02x %02x%02x%02x%02x)\n",
                SIM->frame, gs, k, B.last_pad[1], B.last_pad[0], B.last_pad[2], B.last_pad[3], B.last_pad[4],
                B.last_pad[5], B.last_pad[6], B.last_pad[7]);
    last_gs = gs;
    if (gs != GS_GAME) { menu_pad(gs, k > 0, pad); B.have_last = 0; return 1; }
    if (!me || !hulk_ok(me) || !in_game_camera() || !actor_pos(me, p) || !hulk_wasm_coop_local_cam(cam)) {
        menu_pad(gs, k > 0, pad);              /* (a cutscene, a letterbox, dead or down: A moves a dialog on) */
        B.have_last = 0;
        return 1;
    }
    /* the target */
    cand en, pr;
    scan(me, p, &en, &pr);
    float tx = 0, tz = 0, want = 0;     /* where to go, and how fast (0..1) */
    int engaged = en.ent && en.d < ENGAGE, melee = en.ent && en.d < MELEE;
    const char* why = "wander";
    uint32_t host = k > 0 ? hulk_wasm_coop_player(0) : 0;
    float hp[3];
    if (engaged) {
        tx = en.pos[0], tz = en.pos[2], want = en.d > 2.0f ? 1.0f : 0.35f, why = "enemy";
    } else if (B.carry_t > 0 || (pr.ent && pr.d < PROP_R && B.grab_t == 0 && (rnd() & 3) == 0 && !B.throw_t)) {
        if (pr.ent) tx = pr.pos[0], tz = pr.pos[2], want = pr.d > 3.0f ? 1.0f : 0.3f, why = "prop";
    } else if (host && hulk_ok(host) && actor_pos(host, hp)) {
        float dx = hp[0] - p[0], dz = hp[2] - p[2], d = sqrtf(dx * dx + dz * dz);
        tx = hp[0], tz = hp[2], want = d > 10 ? 1.0f : d > 5 ? 0.5f : 0.0f, why = "follow";
    } else if (B.nwp) {
        float dx = B.wp[B.wp_i][0] - p[0], dz = B.wp[B.wp_i][1] - p[2];
        if (sqrtf(dx * dx + dz * dz) < 4.0f) B.wp_i = (B.wp_i + 1) % B.nwp;
        tx = B.wp[B.wp_i][0], tz = B.wp[B.wp_i][1], want = 1.0f, why = "waypoint";
    } else {
        if (--B.head_t <= 0) B.heading = frnd() * 6.2831853f, B.head_t = 240 + (int)(rnd() % 360);
        tx = p[0] + cosf(B.heading) * 50.0f, tz = p[2] + sinf(B.heading) * 50.0f, want = 1.0f;
    }
    /* stuck detection: progress over the last STUCK_N frames while the stick pushes */
    B.hist[B.hist_i][0] = p[0], B.hist[B.hist_i][1] = p[2];
    B.hist_i = (B.hist_i + 1) % STUCK_N;
    if (B.hist_n < STUCK_N) B.hist_n++;
    if (B.unstick > 0) B.unstick--;
    else if (B.hist_n == STUCK_N && want > 0.5f && !melee && B.macro_t == 0) {
        float ox = B.hist[B.hist_i][0], oz = B.hist[B.hist_i][1];
        if (sqrtf((p[0] - ox) * (p[0] - ox) + (p[2] - oz) * (p[2] - oz)) < STUCK_MIN) {
            B.stuck_n++;
            B.unstick_len = 40 + 20 * (B.stuck_n < 6 ? B.stuck_n : 6);
            B.unstick = B.unstick_len;
            B.side = (rnd() & 1) ? 1 : -1;
            B.hist_n = 0;
            B.st_stuck++;
            if (!k && !B.nwp) B.heading += 1.57f + frnd() * 3.0f;
            if (B.log) fprintf(stderr, "hulk: bot: frame %u: stuck at (%.1f, %.1f) going to %s, unstick %d (#%d)\n",
                               SIM->frame, (double)p[0], (double)p[2], why, B.unstick_len, B.stuck_n);
        } else if (B.stuck_n > 0 && (SIM->frame & 255) == 0) B.stuck_n--;
    }
    float dx = tx - p[0], dz = tz - p[2];
    int16_t lx = 0, ly = 0;
    if (B.unstick > 0) {                /* back up first, then sidestep and hop */
        int into = B.unstick_len - B.unstick;
        float bx = -dx, bz = -dz;
        if (into >= 14) bx = -dz * B.side, bz = dx * B.side;
        steer(cam, bx, bz, 1.0f, &lx, &ly);
        if (into >= 14 && (into % 18) == 0) press(A_, 3);
    } else if (want > 0.0f) {
        steer(cam, dx, dz, want, &lx, &ly);
    }
    /* combat macros */
    if (B.macro_t > 0) B.macro_t--;
    if (B.throw_t > 0 && --B.throw_t == 0) press(X_, 3), B.carry_t = 0;
    if (B.grab_t > 0 && --B.grab_t == 0) B.throw_t = 1;       /* (carried a while: now the throw) */
    if (melee && B.macro_t == 0 && !B.grab_t && !B.throw_t) {
        unsigned r = rnd() % 16;
        B.st_atk++;
        if (r < 6) press(X_, 3), B.macro_t = 10;
        else if (r < 9) press(Y_, 3), B.macro_t = 12;
        else if (r < 11) press(A_, 3), B.macro_t = 18, B.jx_t = 8;       /* a jump attack: A then X */
        else if (r < 12) press(LT_, 4), B.macro_t = 24;
        else if (r < 14) press(X_, 2), B.macro_t = 8;
        else press(B_, 3), B.grab_t = 30 + (int)(rnd() % 30), B.macro_t = 8, B.st_grab++;
        if (B.log >= 2) fprintf(stderr, "hulk: bot: frame %u: attack r=%u at %.1f units\n", SIM->frame, r, (double)en.d);
    }
    if (B.jx_t > 0 && --B.jx_t == 0) press(X_, 3);              /* (the X of a jump attack, in the air) */
    if (!engaged && pr.ent && pr.d < 4.0f && !B.grab_t && !B.throw_t && B.macro_t == 0) {
        press(B_, 3), B.grab_t = 45, B.macro_t = 10, B.carry_t = 60, B.st_grab++;      /* a car: grab it, carry, throw */
        if (B.log) fprintf(stderr, "hulk: bot: frame %u: grab prop %08x at %.1f\n", SIM->frame, pr.ent, (double)pr.d);
    }
    if (B.carry_t > 0) B.carry_t--;
    if (en.ent != B.prev_target && B.log && en.ent && engaged)
        fprintf(stderr, "hulk: bot: frame %u: target enemy %08x at %.1f (health %.0f)\n", SIM->frame, en.ent, (double)en.d,
                (double)rf(en.ent + CH_HEALTH));
    B.prev_target = engaged ? en.ent : 0;
    /* a jump now and then while running (over a low obstacle, and to look alive) */
    if (want > 0.5f && !melee && B.unstick == 0 && (rnd() % 150) == 0) press(A_, 3);
    memset(pad, 0, 18);
    for (int b = 0; b < 8; b++)
        if (B.btn_t[b] > 0) pad[2 + b] = 0xff, B.btn_t[b]--;
    memcpy(pad + 10, &lx, 2), memcpy(pad + 12, &ly, 2);
    if (B.log && SIM->frame % 120 == 0)
        fprintf(stderr, "hulk: bot: frame %u: player %d at (%.1f, %.1f, %.1f) %s, enemy %08x at %.1f, prop %.1f, "
                "stick %d,%d, stuck %u atk %u grab %u\n", SIM->frame, k, (double)p[0], (double)p[1], (double)p[2], why,
                en.ent, en.ent ? (double)en.d : -1.0, pr.ent ? (double)pr.d : -1.0, lx, ly, B.st_stuck, B.st_atk,
                B.st_grab);
    return 1;
}

/* (wpredict2) HULK_STATELOG=FROM[:TO]: a line a frame for each Hulk in play from game frame FROM (to TO), for the co-op
 * predictor's training data and scenario labels (tools/coop_predict.py; docs/multiplayer.md 30.7). Log only: it reads
 * game state (positions, velocity, a flag byte, the character's input block, the camera, the
 * collision manager's characters and props) and writes nothing; it runs in replays and free runs alike, never in a
 * frame played again. Fields: frame, slot, game state, in play (camera ours, no letterbox, the Hulk alive and his),
 * place, velocity, the byte +0x1a39 (taken for grounded, but it reads 1 throughout a replay: undecoded), camera yaw
 * (slot 0: the logic view's forward row; an extra Hulk: coop.c's camera), two stick-like pairs and a button word from
 * the character's input block +0x1f58 (undecoded: they do not follow the pad; use the pad below), the nearest hostile
 * character's distance and the hostiles within 10 / 30 units, the nearest smart prop's distance, health, and the pad
 * the game last read from his port (host/input.c ff_pad_seen: a replay's pad exactly, frame-aligned with the state). */
float hulk_wasm_coop_cam_yaw(int k);
extern uint8_t ff_pad_seen[4][18];      /* host/input.c: the pad each port's last XInputGetState gave the game */
static void scan_count(uint32_t me, const float p[3], int* n10, int* n30) {
    *n10 = *n30 = 0;
    uint32_t mgr = rd(COLL_MGR), vec = mgr ? rd(mgr + 8) : 0, mt = rd(me + 0x11c) ? rd(rd(me + 0x11c) + 0x1b0) : 0;
    if (!vec) return;
    uint32_t end = rd(vec + 4), n = 0;
    for (uint32_t it = rd(vec); it && it < end && n < 2048; it += 4, n++) {
        uint32_t el = rd(it), obj = el ? rd(el + 0x18) : 0;
        if (!obj || rd(obj + 0xc) != 1) continue;
        uint32_t ent = rd(obj + 8);
        if (!ent || ent == me) continue;
        uint32_t f70 = rd(obj + 0x70), pa = f70 ? f70 + 0x98 : obj + 0x40;
        float dx = rf(pa) - p[0], dz = rf(pa + 8) - p[2], d = sqrtf(dx * dx + dz * dz);
        float h = rf(ent + CH_HEALTH);
        uint32_t tm = rd(ent + 0x11c);
        if (!(h > 0) || h >= 5000 || !tm || rd(tm + 0x1b0) == mt || !(d < 30.0f)) continue;
        (*n30)++;
        if (d < 10.0f) (*n10)++;
    }
}
void hulk_wasm_statelog(void) {
    static int on = -1;
    static uint32_t from, to;
    if (on < 0) {
        const char* e = getenv("HULK_STATELOG");
        on = e && *e;
        if (on) {
            from = (uint32_t)strtoul(e, 0, 10);
            const char* c = strchr(e, ':');
            to = c ? (uint32_t)strtoul(c + 1, 0, 10) : ~0u;
        }
    }
    if (!on || SIM->frame < from || SIM->frame > to || ff_ring_resim()) return;
    static uint32_t done = ~0u;
    if (done == SIM->frame) return;
    done = SIM->frame;
    uint32_t game = rd(GAME_PTR), st = game ? rd(game + 4) : 0, gs = st ? rd(st) : 0;
    int cam_ok = in_game_camera();
    for (int k = 0; k < 4; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float p[3];
        if (!ch || !actor_pos(ch, p)) {
            if (k == 0) fprintf(stderr, "hulk: st %u 0 %u none\n", SIM->frame, gs);
            continue;
        }
        float yaw;
        if (k == 0) {
            uint32_t v = rd(VIEW_PTR);
            yaw = v ? atan2f(rf(v + 0x1c + 32), rf(v + 0x1c + 40)) : 0.0f;
        } else yaw = hulk_wasm_coop_cam_yaw(k);
        uint32_t in = ch + 0x1f58, bt = 0;
        for (int b = 0; b < 13; b++) bt |= (rd(in + 12 * b) & 3) << (2 * b);
        uint32_t ls = in + 0x9c, rs = in + 0x9c + 0x38;
        cand en, pr;
        int n10, n30;
        scan(ch, p, &en, &pr);
        scan_count(ch, p, &n10, &n30);
        char hex[37];
        for (int i = 0; i < 18; i++) snprintf(hex + 2 * i, 3, "%02x", ff_pad_seen[k][i]);
        fprintf(stderr, "hulk: st %u %d %u %d %.3f %.3f %.3f %.4f %.4f %.4f %d %.4f %.3f %.3f %.3f %.3f %x %.1f %d %d %.1f %.0f %s\n",
                SIM->frame, k, gs, cam_ok && hulk_ok(ch), (double)p[0], (double)p[1], (double)p[2], (double)rf(ch + 0x80),
                (double)rf(ch + 0x84), (double)rf(ch + 0x88), (int)*(uint8_t*)PTR(ch + 0x1a39), (double)yaw,
                (double)rf(ls + 8), (double)rf(ls + 12), (double)rf(rs + 8), (double)rf(rs + 12), bt,
                en.ent ? (double)en.d : -1.0, n10, n30, pr.ent ? (double)pr.d : -1.0, (double)rf(ch + CH_HEALTH), hex);
    }
}
