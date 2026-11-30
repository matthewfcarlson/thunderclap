/* The picture's camera (wcam1; docs/look.md "Field of view and camera shake", docs/photo-mode.md; HULK_WASM_GFX=1
 * builds only): the Field of View and Camera Shake rows (port_settings.c `fov`, `shake`) and Photo Mode.
 *
 * All three change only the camera the frame is drawn with. The game's render function 0x001c3e10 (the world, its
 * display lists and the letterbox bars; an entry hook, tools/wasm_port.py GFX_APP_HOOKS) draws with the logic view
 * (0x004e231c: 0x7c bytes, the camera-to-world matrix at +0x1c, rows right / up / forward / position, the horizontal
 * field of view at +0x5c in radians, a "derived values stale" flag at +0x6c that 0 asks to recompute), which
 * CCameraManager copies from the game camera near the end of every UpdateSimulation. On entry the view's bytes are kept
 * and the picture's camera written in; on exit they are put back exactly, unless someone else put the view back first
 * (coop.c's local view restores its own copy when World::Render returns). So the simulation, the checkpoint records'
 * camera tag, the audio listener, ambient despawn and streaming (all of which read the view outside the render
 * function) see the game's camera only. World::Render's own bookkeeping (the rooms drawn, visibility) follows the
 * picture, as for Draw Distance and the co-op local view.
 *
 * - Field of View (100 the original, 110 / 120 / 130 percent): the view's tangent of half the field of view scaled (so
 *   the frame shows that much more width and height), in play only (the game camera active, no letterbox: cutscenes
 *   keep their framing), capped at 150 degrees.
 * - Camera Shake (0 the original, 1 reduced to 35%, 2 off): CGameCamera::vfunc_35 0x000a97e0 shakes the camera by
 *   composing six damped sines (three translations, three rotations) onto the camera's matrix (pure3d::Camera +0x8c,
 *   the camera-to-world matrix vfunc_21 sets). lens.c's hook on it hands the camera's matrix before and after the
 *   original here (read directly from +0x8c while +0xcc says it is current: no game code is called). When the logic
 *   view holds exactly a shaken matrix of this update, the picture takes the unshaken one (off) or a blend (reduced:
 *   rows and position mixed, the rotation orthonormalised). The game camera, its shake timers and the view the
 *   simulation reads stay the game's.
 * - Photo Mode (remastered sessions, never in a replay or an online session): in the pause menu (GS_PAUSE) a click of
 *   the right stick (R3) freezes the picture on a free camera flown with the pad, the HUD and menus hidden (their
 *   draws withheld from the runner: gfx.c hulk_gfx_photo_drop, from the render function's exit to the present). The
 *   game stays paused and reads a neutral pad while photo mode is on (input.c's ff_pad_filter), and until every button
 *   is let go after it ends, so nothing it does reaches game state; R3 itself never reaches the game while it is paused.
 *   The camera starts as the picture was and stays within PHOTO_RADIUS of the Hulk.
 *     left stick   move (along the view)         right stick   look
 *     LT / RT      down / up                      LB / RB       slower / faster (held)
 *     d-pad        up/down a setting, left/right change it (held: repeats)
 *     A            take a photo (the runner writes <app dir>/photos/hulk-<date>-<time>.png at the present size)
 *     X            the camera back where it started   Y  the help shown / hidden     B  back to the pause menu
 *   Settings: field of view (degrees, horizontal), roll, focus (Auto: the Hulk, or a distance), blur (the depth of
 *   field's aperture: off, 1..8), exposure (-2 .. +2 EV), filter (none, black and white, sepia, warm, cool, vivid, noir),
 *   vignette (off, low, high), grain (off, on). The runner's photo pass (run/app/photo.cpp) gets them as words (what
 *   0x130 .. 0x133 through gfx_quality: not rm::Quality rows) at each present and draws the help line, the depth of
 *   field, exposure, filter, vignette and grain (lens.cpp) and the photo. Photo mode's state is host state (not in
 *   hulk_game_state): it never touches the game.
 *
 * Knobs: HULK_CAM_LOG=1 (shake corrections, photo mode's enter / leave and shots; 2: every frame's camera), HULK_FOV=P
 * and HULK_SHAKE=N force the rows (tests: runs whose settings are pinned compare the hooks alone), HULK_PHOTO=0 turns
 * photo mode's camera off (its input handling stays: tests compare the picture's effect alone). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define VIEW_PTR 0x004e231cu
#define VIEW_SIZE 0x7c
#define LV_MATRIX 0x1c
#define LV_FOV 0x5c
#define LV_STALE 0x6c
#define WORLD_PTR 0x004dd700u          /* +0x8 the camera manager, +0x20 the actor manager (+0x124 the main actor) */
#define GAME_PTR 0x004dd6ecu           /* CGame: +4 the game-flow state {current, previous} */
#define BAR_REST 0x003f32e0u
#define CAM_C2W 0x8c                   /* pure3d::Camera: the camera-to-world matrix, current while +0xcc is set */
#define CAM_C2W_OK 0xcc
#define GS_PAUSE 6
#define PHOTO_RADIUS 25.0f
#define DEG (3.14159265358979f / 180.0f)

int ff_replay_active(void);
uint32_t hulk_net_mask(void);           /* netplay.c */
int hulk_remastered(void);              /* port_settings.c */
int hulk_wasm_lens_subject(float out[3]);       /* lens.c: the main actor's position */
void hulk_wasm_quality_apply(int what, int value);  /* gfx.c: a word to the runner (gfx_quality) */
int hulk_gfx_photo_drop;
/* host/ring.c: the rollback ring's keyframes (photo mode's frames are played twice: ff_photo_switch) */
void ff_ring_config(int slots);
int ff_ring_save(void);
long ff_ring_restore(uint32_t frame);
void ff_ring_forget_after(uint32_t frame);
int ff_ring_resim(void);
void ff_ring_set_resim(int on);
void ff_audio_restored(void) __attribute__((weak));                /* gfx.c: draws submitted while set are not passed to the runner */

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return *(float*)PTR(a); }

static int log_on(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_CAM_LOG") ? atoi(getenv("HULK_CAM_LOG")) : 0;
    return l;
}

/* ------------------------------------------------------------------------------------------------ the settings */
static int g_fov = 100, g_shake;
void hulk_wasm_fov_apply(int value) {
    const char* f = getenv("HULK_FOV");
    if (f && *f) value = atoi(f);
    g_fov = value >= 100 && value <= 200 ? value : 100;
}
void hulk_wasm_shake_apply(int value) {
    const char* f = getenv("HULK_SHAKE");
    if (f && *f) value = atoi(f);
    g_shake = value >= 0 && value <= 2 ? value : 0;
}

/* in play: the game camera active (the camera manager's flags, none of 0x5e) and no letterbox (tutorial_skip.c's) */
static int game_camera(uint32_t view) {
    uint32_t w = rd(WORLD_PTR), cmgr = w ? rd(w + 8) : 0, lb = view ? rd(view + 0x14) : 0;
    int letterbox = lb && rf(lb + 0x28) != rf(BAR_REST) && rf(lb + 0x18) != rf(BAR_REST);
    return cmgr && (rd(cmgr + 4) & 0x5e) == 0 && !letterbox;
}
static uint32_t game_state(void) {
    uint32_t g = rd(GAME_PTR), st = g ? rd(g + 4) : 0;
    return st ? rd(st) : ~0u;
}

/* ------------------------------------------------------------------------------------------------ the shake */
/* this update's shaken cameras: the matrix before vfunc_35 and after it */
typedef struct { uint32_t cam; float base[16], shaken[16]; } shake_rec;
static shake_rec g_sr[4];
static int g_srn, g_pre_ok;
static uint32_t g_pre_cam;
static float g_pre[16];
static unsigned g_shake_fixed, g_shake_missed;

/* lens.c's hook on CGameCamera::vfunc_35, before and after the original */
void hulk_wasm_shake_pre(uint32_t cam) {
    g_pre_ok = 0;
    if (!g_shake || !cam || !*(uint8_t*)PTR(cam + CAM_C2W_OK)) return;
    int any = 0;
    for (uint32_t i = 0; i < 6; i++) any |= rf(cam + 0xf8u + 16u * i) > 0.0f;
    if (!any) return;
    memcpy(g_pre, PTR(cam + CAM_C2W), 64);
    g_pre_cam = cam;
    g_pre_ok = 1;
}
void hulk_wasm_shake_post(uint32_t cam) {
    if (!g_pre_ok || cam != g_pre_cam) return;
    g_pre_ok = 0;
    if (!*(uint8_t*)PTR(cam + CAM_C2W_OK) || !memcmp(PTR(cam + CAM_C2W), g_pre, 64)) return;
    int k = 0;
    while (k < g_srn && g_sr[k].cam != cam) k++;
    if (k == g_srn) {
        if (g_srn == 4) return;
        g_srn++;
    }
    g_sr[k].cam = cam;
    memcpy(g_sr[k].base, g_pre, 64);
    memcpy(g_sr[k].shaken, PTR(cam + CAM_C2W), 64);
}
/* UpdateSimulation's start (tutorial_skip.c's hook): last update's shakes are history */
void hulk_wasm_camera_pre_update(void) { g_srn = 0; }

static void norm3(float* v) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-8f) v[0] /= l, v[1] /= l, v[2] /= l;
}
static void cross3(const float* a, const float* b, float* o) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
}
static float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* the view's matrix m unshaken: 1 when it was a shaken matrix of this update */
static int unshake(float* m) {
    for (int k = 0; k < g_srn; k++) {
        if (memcmp(m, g_sr[k].shaken, 64)) continue;
        if (g_shake == 2) {
            memcpy(m, g_sr[k].base, 64);
            return 1;
        }
        const float t = 0.35f;
        for (int i = 0; i < 16; i++) m[i] = g_sr[k].base[i] + t * (g_sr[k].shaken[i] - g_sr[k].base[i]);
        /* the rows orthonormal again, the handedness kept: forward, then right from up x forward, then up */
        float r[3] = {m[0], m[1], m[2]}, u[3] = {m[4], m[5], m[6]}, f[3] = {m[8], m[9], m[10]}, c[3];
        float lr = sqrtf(dot3(r, r)), lu = sqrtf(dot3(u, u)), lf = sqrtf(dot3(f, f));
        cross3(r, u, c);
        float hand = dot3(c, f) < 0 ? -1.0f : 1.0f;
        norm3(f);
        cross3(u, f, r);
        norm3(r);
        if (hand < 0) r[0] = -r[0], r[1] = -r[1], r[2] = -r[2];
        cross3(f, r, u);
        if (hand < 0) u[0] = -u[0], u[1] = -u[1], u[2] = -u[2];
        for (int i = 0; i < 3; i++) m[i] = r[i] * lr, m[4 + i] = u[i] * lu, m[8 + i] = f[i] * lf;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------------ photo mode */
enum { P_FOV, P_ROLL, P_FOCUS, P_BLUR, P_EXPOSURE, P_FILTER, P_VIGNETTE, P_GRAIN, P_COUNT };
static const float k_focus[] = {0, 1, 1.5f, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 100};   /* 0: Auto (the Hulk) */
enum { N_FOCUS = sizeof k_focus / sizeof k_focus[0], N_FILTER = 7 };
static const int k_lo[P_COUNT] = {10, -45, 0, 0, -8, 0, 0, 0}, k_hi[P_COUNT] = {130, 45, N_FOCUS - 1, 8, 8, N_FILTER - 1, 2, 1};
static const int k_step[P_COUNT] = {5, 5, 1, 1, 1, 1, 1, 1};

static struct {
    int on, want, latch, help, row, shots;
    int v[P_COUNT];
    float pos[3], yaw, pitch, hand;
    float start_pos[3], start_yaw, start_pitch, start_fov;
    float centre[3];
    uint16_t prev_buttons;
    uint8_t prev_analog[8];
    float hold_t;               /* d-pad repeat: seconds held */
    int hold_dir;
    uint64_t last_clock;
    float focus_dist;
} P;
static float g_pic[16], g_pic_fov;      /* the picture's camera at the last render */
static int g_pic_ok, g_r3_down;

static int photo_allowed(void) {
    return hulk_remastered() && !ff_replay_active() && !hulk_net_mask();
}
static int photo_cam_on(void) {
    static int k = -1;
    if (k < 0) k = !(getenv("HULK_PHOTO") && atoi(getenv("HULK_PHOTO")) == 0);
    return k;
}

#define B_UP 0x01
#define B_DOWN 0x02
#define B_LEFT 0x04
#define B_RIGHT 0x08
#define B_R3 0x80
enum { A_A, A_B, A_X, A_Y, A_BLACK, A_WHITE, A_LT, A_RT };

static float stick(int16_t v) {
    float f = v / 32767.0f, dz = 7849.0f / 32767.0f;
    if (fabsf(f) < dz) return 0;
    f = (fabsf(f) - dz) / (1 - dz) * (f < 0 ? -1.0f : 1.0f);
    return f * fabsf(f);
}
static int pad_neutral(const uint8_t* pad) {
    uint16_t b;
    memcpy(&b, pad, 2);
    if (b) return 0;
    for (int i = 0; i < 8; i++)
        if (pad[2 + i] > 30) return 0;
    for (int i = 0; i < 4; i++) {
        int16_t s;
        memcpy(&s, pad + 10 + 2 * i, 2);
        if (s > 7849 || s < -7849) return 0;
    }
    return 1;
}

/* XInputGetState (input.c): what the game reads of pad `port` */
void ff_pad_filter(uint32_t port, uint8_t* pad) {
    if (port != 0) return;
    if (P.on || P.want || P.latch) {
        memset(pad, 0, 18);
        return;
    }
    if (g_r3_down) {                    /* (R3 while paused is photo mode's: the game never sees it) */
        uint16_t b;
        memcpy(&b, pad, 2);
        b &= (uint16_t)~B_R3;
        memcpy(pad, &b, 2);
    }
}

static void photo_matrix(float* m) {
    float cy = cosf(P.yaw), sy = sinf(P.yaw), cp = cosf(P.pitch), sp = sinf(P.pitch);
    float f[3] = {sy * cp, sp, cy * cp}, up[3] = {0, 1, 0}, r[3], u[3];
    cross3(up, f, r);
    norm3(r);
    cross3(f, r, u);
    if (P.hand < 0) r[0] = -r[0], r[1] = -r[1], r[2] = -r[2];
    float roll = (float)P.v[P_ROLL] * DEG, cr = cosf(roll), sr = sinf(roll);
    float r2[3], u2[3];
    for (int i = 0; i < 3; i++) r2[i] = r[i] * cr + u[i] * sr, u2[i] = u[i] * cr - r[i] * sr;
    for (int i = 0; i < 3; i++) m[i] = r2[i], m[4 + i] = u2[i], m[8 + i] = f[i], m[12 + i] = P.pos[i];
}

static void photo_enter(void) {
    memset(&P.v, 0, sizeof P.v);
    float* m = g_pic;
    float r[3] = {m[0], m[1], m[2]}, u[3] = {m[4], m[5], m[6]}, f[3] = {m[8], m[9], m[10]}, c[3];
    norm3(f);
    cross3(r, u, c);
    float up[3] = {0, 1, 0}, r0[3];
    cross3(up, f, r0);
    P.hand = dot3(r0, r) < 0 ? -1.0f : 1.0f;
    P.yaw = atan2f(f[0], f[2]);
    P.pitch = asinf(f[1] < -1 ? -1 : f[1] > 1 ? 1 : f[1]);
    memcpy(P.pos, m + 12, 12);
    float fov = g_pic_fov > 0.05f && g_pic_fov < 3.0f ? g_pic_fov : 70 * DEG;
    P.v[P_FOV] = (int)(fov / DEG + 0.5f);
    if (P.v[P_FOV] < k_lo[P_FOV]) P.v[P_FOV] = k_lo[P_FOV];
    if (P.v[P_FOV] > k_hi[P_FOV]) P.v[P_FOV] = k_hi[P_FOV];
    memcpy(P.start_pos, P.pos, 12);
    P.start_yaw = P.yaw, P.start_pitch = P.pitch, P.start_fov = (float)P.v[P_FOV];
    float h[3];
    if (hulk_wasm_lens_subject(h)) P.centre[0] = h[0], P.centre[1] = h[1] + 1.4f, P.centre[2] = h[2];
    else memcpy(P.centre, P.pos, 12);
    P.want = 1;                         /* (on from the next frame: this one's end keyframes the state, ff_photo_switch) */
    ff_ring_config(2);
    P.help = 1;
    P.row = 0;
    P.hold_t = 0, P.hold_dir = 0;
    P.last_clock = SIM->clock;
    if (log_on())
        fprintf(stderr, "hulk: photo: frame %u: photo mode on at %.2f %.2f %.2f yaw %.1f pitch %.1f fov %d\n",
                SIM->frame, (double)P.pos[0], (double)P.pos[1], (double)P.pos[2], (double)(P.yaw / DEG),
                (double)(P.pitch / DEG), P.v[P_FOV]);
}
static void photo_leave(const char* why) {
    P.on = 0;
    P.latch = 1;
    if (log_on()) fprintf(stderr, "hulk: photo: frame %u: photo mode off (%s; %d photos)\n", SIM->frame, why, P.shots);
}

static void change(int row, int dir) {
    int v = P.v[row] + dir * k_step[row];
    P.v[row] = v < k_lo[row] ? k_lo[row] : v > k_hi[row] ? k_hi[row] : v;
}

/* once a frame, at the render function's entry: the pad (raw, as the sim block holds it), the state */
static void photo_update(void) {
    const uint8_t* pad = SIM->pads[0];
    uint16_t b;
    memcpy(&b, pad, 2);
    uint16_t pressed = (uint16_t)(b & ~P.prev_buttons);
    uint8_t an[8];
    memcpy(an, pad + 2, 8);
    int apress[8];
    for (int i = 0; i < 8; i++) apress[i] = an[i] > 30 && P.prev_analog[i] <= 30;
    P.prev_buttons = b;
    memcpy(P.prev_analog, an, 8);
    int paused = game_state() == GS_PAUSE;
    g_r3_down = paused && photo_allowed();
    if (P.latch && pad_neutral(pad)) P.latch = 0;
    if (!P.on) {
        if (g_r3_down && (pressed & B_R3) && g_pic_ok && !P.latch && !P.want) photo_enter();
        return;
    }
    if (!paused || !photo_allowed()) {
        photo_leave(paused ? "not allowed" : "the game is not paused");
        return;
    }
    if (apress[A_B]) {
        photo_leave("B");
        return;
    }
    float dt = (float)((double)(SIM->clock - P.last_clock) / (double)HULK_TSC_HZ);
    P.last_clock = SIM->clock;
    if (!(dt > 0 && dt < 0.1f)) dt = dt >= 0.1f ? 0.1f : 0;
    if (apress[A_Y]) P.help = !P.help;
    if (apress[A_X]) {
        memcpy(P.pos, P.start_pos, 12);
        P.yaw = P.start_yaw, P.pitch = P.start_pitch;
        P.v[P_FOV] = (int)P.start_fov, P.v[P_ROLL] = 0;
    }
    if (apress[A_A]) {
        P.shots++;
        if (log_on()) fprintf(stderr, "hulk: photo: frame %u: photo %d\n", SIM->frame, P.shots);
    }
    if (pressed & B_UP) P.row = (P.row + P_COUNT - 1) % P_COUNT;
    if (pressed & B_DOWN) P.row = (P.row + 1) % P_COUNT;
    int dir = (b & B_LEFT) ? -1 : (b & B_RIGHT) ? 1 : 0;
    if (dir && dir != P.hold_dir) change(P.row, dir), P.hold_t = 0;
    else if (dir) {
        P.hold_t += dt;
        if (P.hold_t > 0.35f) change(P.row, dir), P.hold_t = 0.35f - 0.07f;
    }
    P.hold_dir = dir;
    int16_t s[4];
    memcpy(s, pad + 10, 8);
    float lx = stick(s[0]), ly = stick(s[1]), rx = stick(s[2]), ry = stick(s[3]);
    float speed = 7.0f * (an[A_WHITE] > 30 ? 0.25f : 1.0f) * (an[A_BLACK] > 30 ? 3.0f : 1.0f);
    float zoom = (float)P.v[P_FOV] / 70.0f;                    /* (looking slower when zoomed in) */
    P.yaw += rx * 100.0f * DEG * dt * zoom * P.hand;
    P.pitch += ry * 70.0f * DEG * dt * zoom;
    if (P.pitch > 85 * DEG) P.pitch = 85 * DEG;
    if (P.pitch < -85 * DEG) P.pitch = -85 * DEG;
    float m[16];
    photo_matrix(m);
    float rr[3] = {m[0], m[1], m[2]};
    norm3(rr);
    float vert = ((float)an[A_RT] - (float)an[A_LT]) / 255.0f;
    for (int i = 0; i < 3; i++) P.pos[i] += (m[8 + i] * ly + rr[i] * lx * P.hand) * speed * dt;
    P.pos[1] += vert * speed * dt;
    float d[3] = {P.pos[0] - P.centre[0], P.pos[1] - P.centre[1], P.pos[2] - P.centre[2]};
    float l = sqrtf(dot3(d, d));
    if (l > PHOTO_RADIUS)
        for (int i = 0; i < 3; i++) P.pos[i] = P.centre[i] + d[i] * PHOTO_RADIUS / l;
    if (P.v[P_FOCUS] == 0) {                                /* (Auto: the Hulk's chest) */
        float h[3];
        P.focus_dist = 0;
        if (hulk_wasm_lens_subject(h)) {        /* (when he is in the picture: ahead, within the field of view) */
            float e[3] = {h[0] - P.pos[0], h[1] + 1.4f - P.pos[1], h[2] - P.pos[2]}, fw[3] = {m[8], m[9], m[10]};
            float rt[3] = {m[0], m[1], m[2]}, upv[3] = {m[4], m[5], m[6]};
            norm3(fw), norm3(rt), norm3(upv);
            float z = dot3(e, fw), t = tanf((float)P.v[P_FOV] * DEG * 0.5f);
            if (z > 0.3f && fabsf(dot3(e, rt)) < z * t && fabsf(dot3(e, upv)) < z * t * 0.75f) P.focus_dist = z;
        }
        if (!(P.focus_dist > 0.3f)) P.focus_dist = 0;      /* (the Hulk not in the picture: the runner focuses on the scene) */
    } else {
        P.focus_dist = k_focus[P.v[P_FOCUS]];
    }
    if (log_on() >= 2)
        fprintf(stderr, "hulk: photo: frame %u: at %.2f %.2f %.2f yaw %.1f pitch %.1f\n", SIM->frame, (double)P.pos[0],
                (double)P.pos[1], (double)P.pos[2], (double)(P.yaw / DEG), (double)(P.pitch / DEG));
}

/* ------------------------------------------------------------------------------------------------ the render */
static struct {
    int saved;
    uint32_t view;
    uint8_t base[VIEW_SIZE], mine[VIEW_SIZE];
} R;
/* CRenderManager's framebuffer effect words (0x001b98e0 sets them, 0x001b93a0 hands them to the effects' slot 8 when
 * 0x4e2264 is set; 0x4e2265 set resets them first): amounts 0x4e2254 / 0x4e2258 / 0x4e225c / 0x4e2260, colours
 * 0x4c3bf0..0x4c3c04, 0x4c3c08 / 0x4c3c0c */
static const uint32_t k_fx[] = {0x004e2254u, 0x004e2258u, 0x004e225cu, 0x004e2260u, 0x004c3bf0u, 0x004c3bf4u,
                                0x004c3bf8u, 0x004c3bfcu, 0x004c3c00u, 0x004c3c04u, 0x004c3c08u, 0x004c3c0cu};
enum { N_FX = sizeof k_fx / sizeof k_fx[0] };
#define FX_DIRTY 0x004e2264u
#define FX_RESET 0x004e2265u
#define GS_GAME 4
static uint32_t g_fx[N_FX];
static int g_fx_ok;
#define FN_SET_BLUR 0x001c16e0u         /* the renderer's (this +0 of the render function) motion blur (x, y) */

void ffgo_001c3e10(uint32_t, uint32_t, void*, void*);   /* the render function (the hook's original) */
static void render_frame(uint32_t ecx, uint32_t edx, void* st, void* rb);
/* (wdesync2) The picture-only cameras of traversal.c (the pull-back at speed) and coop.c (this instance's local view)
 * are in the logic view only from the render function's entry (its projection, 0x001c1f30, is built from the view
 * there) to World::Render's end (draw_distance.c; here again as a backstop): never across the rest of the render
 * function, which advances pure3d's particle generators by what the view sees, nor CGame's tick, whose sound and
 * effects update after UpdateSimulation (0x001eb2a0) reads the view and draws from the gameplay RNG and the particle
 * generators by it (co-op peers whose pictures follow far-apart Hulks parted), nor GameClock::Update's checkpoint.
 * (Still open: what the render function builds from its context camera up to World::Render's end also parts far-apart
 * peers, later: docs/multiplayer.md "Local view".) The pull-back first, the local view taken from it, then this file's own (photo mode, field of view,
 * shake), which coop.c's put-back undoes with its own when a local view was in. */
void hulk_wasm_traversal_render_begin(void);
void hulk_wasm_traversal_render_end(void);
void hulk_wasm_coop_render_begin(void);
void hulk_wasm_coop_render_end(void);
/* (wdesync3, coop.c) in a session the particle generators the drawing steps are this peer's own, and the logic
 * view's frustum is built again from the game camera once the view is back */
void hulk_wasm_coop_ctx_rebuild(void);
void hulk_wasm_coop_prng_begin(void);
void hulk_wasm_coop_prng_end(void);
void hulk_wasm_coop_pose_begin(void);              /* coop.c (wdesync4): the drawing's pose state put back after it */
void hulk_wasm_coop_pose_restore(int end);
static int g_render_depth;
/* (wdesync4) 1 while the frame's render function runs */
int hulk_wasm_rendering(void) { return g_render_depth > 0; }
void ffh_hulk_app_render_frame(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int depth = g_render_depth;
    g_render_depth++;
    if (depth == 0) {
        hulk_wasm_coop_pose_begin();
        hulk_wasm_coop_prng_begin();
        hulk_wasm_traversal_render_begin();
        hulk_wasm_coop_render_begin();
    }
    render_frame(ecx, edx, st, rb);
    if (--g_render_depth == 0) {
        hulk_wasm_coop_render_end();
        hulk_wasm_traversal_render_end();
        hulk_wasm_coop_ctx_rebuild();
        hulk_wasm_coop_prng_end();
        hulk_wasm_coop_pose_restore(1);
    }
}
static void render_frame(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int outer = !R.saved, hidden = ff_ring_resim();
    uint32_t v = rd(VIEW_PTR);
    if (outer) hulk_gfx_photo_drop = 0;
    if (outer && v && hidden && P.on) {     /* (photo mode's hidden replay of the frame: the game's own camera) */
        ffgo_001c3e10(ecx, edx, st, rb);
        return;
    }
    if (outer && v && game_state() == GS_GAME) {   /* (play's framebuffer effect words, for photo mode's frames) */
        for (unsigned k = 0; k < N_FX; k++) g_fx[k] = rd(k_fx[k]);
        g_fx_ok = 1;
    }
    if (outer && v) {
        photo_update();
        float* m = (float*)PTR(v + LV_MATRIX);
        memcpy(R.base, PTR(v), VIEW_SIZE);
        int changed = 0;
        if (P.on && photo_cam_on()) {
            photo_matrix(m);
            *(float*)PTR(v + LV_FOV) = (float)P.v[P_FOV] * DEG;
            changed = 1;
            /* the pause menu's motion blur of the world (em_SetMotionBlur: the renderer's +0xd0 / +0xd4, handed to the
             * framebuffer effects each frame by 0x001c22f0 while +0xd0 is not 0, and kept by them for the present's
             * trail): off for a photo, as em_SetMotionBlur(0, 0) turns it off (the frame's hidden replay has the
             * game's own back) */
            uint32_t rr = rd(ecx);
            if (rr) ff_call_this(FN_SET_BLUR, rr, 2, 0u, 0u);
            /* and the pause menu's glow and colour (CRenderManager's framebuffer effect words, which the pause menu sets
             * to a grey, blurred wash): play's, as they last were, handed to the effects again by 0x001b93a0 (its
             * dirty flag set) */
            if (g_fx_ok) {
                for (unsigned k = 0; k < N_FX; k++) *(uint32_t*)PTR(k_fx[k]) = g_fx[k];
                *(uint8_t*)PTR(FX_DIRTY) = 1;
                *(uint8_t*)PTR(FX_RESET) = 0;
            }
        } else {
            if (g_shake && unshake(m)) {
                changed = 1;
                g_shake_fixed++;
            } else if (g_shake && g_srn) {
                g_shake_missed++;
            }
            if (g_fov != 100 && game_camera(v)) {
                float fov = rf(v + LV_FOV);
                if (fov > 0.05f && fov < 2.7f) {
                    float t = tanf(fov * 0.5f) * (float)g_fov / 100.0f, w = 2.0f * atanf(t);
                    if (w > 150 * DEG) w = 150 * DEG;
                    *(float*)PTR(v + LV_FOV) = w;
                    changed = 1;
                }
            }
        }
        if (changed) {
            *(uint8_t*)PTR(v + LV_STALE) = 0;
            memcpy(R.mine, PTR(v), VIEW_SIZE);
            R.view = v;
            R.saved = 1;
        }
        if (!P.on) {                    /* (the picture's camera: photo mode starts from it) */
            memcpy(g_pic, m, 64);
            g_pic_fov = rf(v + LV_FOV);
            g_pic_ok = 1;
        }
        if (log_on() && (g_shake_fixed + g_shake_missed) && SIM->frame % 300 == 0)
            fprintf(stderr, "hulk: camera: frame %u: shake taken out of %u frames, %u shaken frames not matched\n",
                    SIM->frame, g_shake_fixed, g_shake_missed);
    }
    ffgo_001c3e10(ecx, edx, st, rb);
    if (outer && R.saved) {
        R.saved = 0;
        uint32_t w = rd(VIEW_PTR);
        /* (the matrix and field of view still ours: the derived values after them were recomputed from ours) */
        if (w == R.view && !memcmp(PTR(w + LV_MATRIX), R.mine + LV_MATRIX, LV_FOV + 4 - LV_MATRIX))
            memcpy(PTR(w), R.base, VIEW_SIZE);
        else if (log_on())
            fprintf(stderr, "hulk: camera: frame %u: the view was put back by someone else\n", SIM->frame);
    }
    if (outer) hulk_gfx_photo_drop = P.on && photo_cam_on();   /* (the HUD and menus that follow, until the present) */
}

/* at each present (gfx.c): the runner's words, the draws let through again */
void hulk_wasm_photo_present(void) {
    hulk_gfx_photo_drop = 0;
    static uint32_t sent[4] = {~0u, ~0u, ~0u, ~0u};
    int hint = !P.on && g_r3_down;
    uint32_t w[4];
    w[0] = (uint32_t)P.on | (uint32_t)P.help << 1 | (uint32_t)hint << 2 | (uint32_t)P.row << 4 |
           (uint32_t)(P.shots & 0xff) << 8;
    w[1] = (uint32_t)P.v[P_FOV] | (uint32_t)(P.v[P_ROLL] + 64) << 8 | (uint32_t)P.v[P_FOCUS] << 16 |
           (uint32_t)P.v[P_BLUR] << 24;
    w[2] = (uint32_t)(P.v[P_EXPOSURE] + 64) | (uint32_t)P.v[P_FILTER] << 8 | (uint32_t)P.v[P_VIGNETTE] << 16 |
           (uint32_t)P.v[P_GRAIN] << 24;
    memcpy(&w[3], &P.focus_dist, 4);
    if (!P.on) w[1] = w[2] = w[3] = 0;
    for (int i = 3; i >= 0; i--)        /* (the state word last: the runner reads the others with it) */
        if (w[i] != sent[i]) hulk_wasm_quality_apply(0x130 + i, (int)(sent[i] = w[i]));
}

/* ------------------------------------------------------------------------------------------------ the hidden replay */
/* The render function writes render bookkeeping for the camera it draws with (rooms and objects drawn, transforms,
 * display lists), and some of it outlives the frame. So that photo mode leaves nothing behind, every photo frame is
 * played twice, as the online co-op rollback plays frames again (host/ring.c, sched.c's frame-end switch, every fiber
 * suspended): the frame as shown (the photo camera, its draws to the runner), then, from a keyframe of the state
 * before it, the same frame again hidden (ff_ring_resim: no passes, draws or presents; the game's camera; the pad
 * neutral both times), whose end state is kept and keyframed for the next. The game state therefore moves exactly as
 * in a pause where nobody touched the pad. The frame where photo mode starts is played once (the keyframe is taken at
 * its end: photo mode is on from the next), as is the one where it ends (B is read before the camera would be set). */
static uint32_t g_kf_frame = ~0u;
int hulk_wasm_photo_replaying(void) { return (P.on || P.want) && ff_ring_resim(); }
void ff_photo_switch(void) {
    if (!P.on && !P.want) {
        if (g_kf_frame != ~0u) {        /* (photo mode ended in a frame played once: the ring goes) */
            ff_ring_config(0);
            g_kf_frame = ~0u;
        }
        return;
    }
    uint32_t f = SIM->frame;
    if (ff_ring_resim()) {              /* the end of a hidden replay: the real state */
        ff_ring_set_resim(0);
        if (ff_audio_restored) ff_audio_restored();
        if (ff_ring_save()) g_kf_frame = f;
        return;
    }
    if (P.want) {                       /* the frame photo mode started in */
        P.want = 0;
        P.on = 1;
        if (ff_ring_save()) g_kf_frame = f;
        else photo_leave("no keyframe");
        return;
    }
    if (g_kf_frame + 1 != f) {          /* (no keyframe of the state before this frame: nothing to undo with) */
        if (ff_ring_save()) g_kf_frame = f;
        return;
    }
    ff_ring_set_resim(1);
    long k = ff_ring_restore(g_kf_frame);
    if (k != (long)g_kf_frame) {
        ff_ring_set_resim(0);
        fprintf(stderr, "hulk: photo: frame %u: no keyframe to play the frame again from\n", f);
        photo_leave("no keyframe");
        return;
    }
    ff_ring_forget_after((uint32_t)k);
}
