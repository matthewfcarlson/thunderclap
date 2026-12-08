/* Online co-op, the module's side (wnet1, D246; docs/multiplayer.md section 18; HULK_WASM_GFX=1 builds only). The
 * network is the runner's (run/app/netplay.cpp); this file is where the game meets it.
 *
 * Sets keyed by presented frames: every peer runs the whole game, and at each frame end the pads in effect for the
 * next frame are the session's set for it, the same on every peer once confirmed (the host's pad and each guest's);
 * every poll within a frame reads the same pads. Since wroll3 (docs/multiplayer.md §22) a frame is played at once with
 * the remote pads predicted and played again after a rollback when a confirmed set differs (below); menus, loads and
 * the front end still wait for the set, their pads sent a few frames ahead. Slot k's pad (the host 0, the guests 1 and 2)
 * goes into SIM->pads[k], where the co-op Hulks read it (coop.c, wcoop1: pad port k drives Hulk k; wnet2: Hulk k
 * exists while slot k is in the session's mask, hulk_net_mask, so hosting needs no developer setting); a peer's own controller is its pad 0 locally (the runner's, or HULK_INPUT's) and its slot's pad in the session.
 * Each guest's picture follows its own Hulk (hulk_wasm_coop_set_local_view: host state, never sent).
 *
 * A guest joins mid-game: at a frame end (every fiber suspended) the host writes its state (sched.c ff_snap_write, the
 * playthrough snapshot; free blocks zeroed first), the runner sends it with the host's save folder and settings, and
 * the guest puts it back at one of its own frame ends (ff_snap_read), its saves going to a throwaway folder. Both then
 * run on from the frame after the snapshot.
 *
 * What lives where: the session's shared state (the pads in effect, the mask of peers, the flags) is game state, the
 * same on every peer, in the hulk_game_state section (snapshots carry it, the module hash covers it); this peer's own
 * (its role, a pending command, host paths) is host state in plain statics, never on the game's stacks. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "port_settings.h"
#include "../host/room_code.h"
#include "../host/hulk_io.h"

#define GI(name) __attribute__((import_module("hulk"), import_name(#name)))
#define GAME_STATE __attribute__((section("hulk_game_state")))
#define STATE_DATA_LO 0x0048ca80u         /* (frame.c's: the image's data) */

/* the runner's (run/app/netplay.cpp) */
typedef struct {
    uint32_t mask;              /* the peers in the session (bit k: slot k; bit 0 the host) */
    uint32_t flags;             /* COOP_F_* (the host's, the same for every peer) */
    uint32_t hash_every;        /* report the state hash every so many updates (0: never) */
    uint32_t spare;
    uint8_t pads[3][20];        /* XINPUT_GAMEPAD (18 bytes) per slot */
} coop_set;
GI(net_frame) int32_t gi_net_frame(const uint8_t* local18, uint32_t update);
GI(net_step) int32_t gi_net_step(uint32_t frame, uint32_t how, coop_set* out, uint32_t* info);
GI(net_seed) void gi_net_seed(uint32_t frame, const coop_set* set);
GI(plat_pace) void gi_pace_np(uint32_t fields);     /* (gfx.c's import: a deep rollback's tick) */
GI(net_host_snap) int32_t gi_net_host_snap(char* path, uint32_t cap);
GI(net_host_ready) void gi_net_host_ready(int32_t ok, uint32_t next_update, const char* settings,
                                          const uint8_t* pad18);
GI(net_guest_snap) int32_t gi_net_guest_snap(char* path, uint32_t cap, char* save_dir, uint32_t cap2, char* settings,
                                             uint32_t cap3);
GI(net_guest_ready) void gi_net_guest_ready(int32_t ok, uint32_t next_update);
GI(net_hash) void gi_net_hash(uint32_t update, uint64_t hash);
GI(net_menu) void gi_net_menu(uint32_t what, const char* code);
GI(net_status) uint32_t gi_net_status(char* buf, uint32_t cap);

int ff_snap_write(const char* path);
int ff_snap_read(const char* path);
uint32_t ff_replay_frame(void);
uint32_t ff_arena_scrub(void);
void ff_gfx_foreign_restore(void);
void ff_audio_restored(void) __attribute__((weak));
int ff_replay_active(void);
int ff_stack_ranges(uint32_t* out, int cap);
uint32_t ff_sched_dead_ranges(uint32_t* out, int cap);
void hulk_wasm_coop_set_local_view(int k);         /* coop.c (wcoop1) */
uint32_t hulk_wasm_net_status(char* buf, uint32_t cap);
void hulk_wasm_boot_config(char* buf, int cap);   /* stream.c */
void hulk_wasm_net_label(const char* text);        /* fe_options.c */
/* ring.c (wroll2): keyframes and rollbacks */
void ff_ring_config(int slots);
int ff_ring_save(void);
long ff_ring_restore(uint32_t frame);
void ff_ring_forget_after(uint32_t frame);
void ff_ring_forget_before(uint32_t frame);
uint64_t ff_ring_bytes(void);
uint64_t ff_ring_peak_bytes(void);
int ff_ring_resim(void);
void ff_ring_set_resim(int on);
double ff_now_ms(void);

/* ------------------------------------------------------------------------------------------- the session's state */
static struct {
    uint32_t active;            /* a session's set is in effect */
    uint32_t mask, flags;
    uint8_t pads[3][20];        /* the last set's pads (slots not in the session: zeros) */
    uint64_t digest;            /* the probe's digest at the last update (ff_coop_update) */
    uint32_t digest_frame;
    uint32_t digest_extra[2];   /* (wdesync4) its props and poses parts (coop.c) */
} G GAME_STATE;

static int snapstat_at(uint32_t f);
/* this peer's */
static int g_cmd;               /* the runner's command at the last frame end: 1 snapshot (host), 2 restore (guest),
                                   3 a HULK_SNAPSTAT_AT snapshot, 4 the guest left by its menu (wcoopmenu2) */
static char g_path[1024], g_save[1024], g_settings[2048];
/* (wcoopmenu2) a guest's own state, written to <join snapshot>.own just before the host's is restored over it, and put
 * back when it leaves by its menu: its front end as it was, its settings and its save folder (host state, not game state) */
static int g_own_ok, g_save_had;
static char g_save_prev[1024];

/* wcoop1's view: slot 0..2's pad in the session's last set (null: no session, or the slot is empty) */
const uint8_t* hulk_net_pad(int slot) {
    if (!G.active || slot < 0 || slot > 2 || !(G.mask & (1u << slot))) return 0;
    return G.pads[slot];
}
uint32_t hulk_net_mask(void) { return G.active ? G.mask : 0; }

/* the state hash compared between peers: ff_game_hash's ranges (the image's data, the sim block, the arena without
 * the stacks), word-wise (faster than its FNV: ~40 MB every couple of seconds) */
static uint64_t mixw(uint64_t h, uint64_t w) {
    h ^= w * 0x9e3779b97f4a7c15ull;
    h = (h << 27 | h >> 37) * 0xbf58476d1ce4e5b9ull;
    return h;
}
static uint64_t hash_range(uint64_t h, uint32_t lo, uint32_t hi) {
    if (hi <= lo) return h;
    const uint8_t* p = PTR(lo);
    uint32_t n = hi - lo, i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = mixw(h, w);
    }
    for (; i < n; i++) h = mixw(h, p[i]);
    return mixw(h, n);
}
static int by_lo(const void* a, const void* b) {
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}
uint32_t ff_arena_top(void);
static uint64_t coop_hash(void) {
    static uint32_t r[2 * 512];
    int n = ff_stack_ranges(r, 512);
    qsort(r, (size_t)n, 8, by_lo);
    uint64_t h = 0x484b4f4f50ull;       /* "HKOOP" */
    h = hash_range(h, STATE_DATA_LO, XBE_END);
    h = hash_range(h, 0x00F00000u, 0x00F00000u + (uint32_t)sizeof(hulk_sim));
    uint32_t at = ARENA_LO, top = ff_arena_top();
    for (int i = 0; i < n; i++) {
        if (r[2 * i] > at) h = hash_range(h, at, r[2 * i] < top ? r[2 * i] : top);
        if (r[2 * i + 1] > at) at = r[2 * i + 1];
    }
    return hash_range(h, at, top);
}

static int whole_state(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_COOP_HASH") && !strcmp(getenv("HULK_COOP_HASH"), "state");
    return on;
}

/* ------------------------------------------------------------------------------------------- the hooks */
/* ------------------------------------------------------------------------------------------- rollback (wroll3)
 * docs/multiplayer.md §22. In a session every frame is played at once: the runner hands the set for frame F+1 at the
 * end of frame F with each remote pad it lacks predicted (that player's last known pad again; never in menus, loads
 * and the front end, where the runner waits as the lockstep did), and remembers what it played. Keyframes (ring.c)
 * every 5 frames at the frame-end switch. When a confirmed set differs from the one a frame was played with, the
 * runner says so at a frame end (net_step 3, the first frame played wrong, G): at the switch this restores the newest
 * keyframe at or before G-1, forgets the later ones, and plays the frames again to the frontier with ring.c's
 * resimulation flag set, which keeps them from presenting, pacing, mixing (audio.c) and logging twice; the mixer is
 * made again from the model after the last one. A long resimulation is spread over ticks (HULK_COOP_RESIM_MS of it a
 * tick: the picture stays on the last frame shown meanwhile). What the session reports of a frame (the desync check's
 * digest, coop.c's event lines) waits until the frame is settled (played with its confirmed set): earlier it could
 * still be played again. */
#define RING_EVERY 5
#define RING_SLOTS 64           /* (wroll4: the 300-frame window's ceiling plus up to 4 frames to the keyframe before
                                 * it, and spares; keyframes before the newest one at or before the settled frame are
                                 * let go at each save, so only unsettled frames cost memory. 10 until wroll4) */
#define DIG_N 512               /* (wroll4) digests kept by frame: more than the longest window (128 until wroll4) */
static int g_ring_on;           /* this peer's ring is configured (a session with rollback) */
static int g_kf;                /* the frame end asked the switch for a keyframe */
static uint32_t g_rb;           /* the frame end asked the switch for a rollback: the first frame played wrong */
static uint32_t g_target;       /* the frontier a resimulation plays to */
static uint32_t g_published;    /* the newest frame whose end published this peer's pad */
static uint32_t g_hash_last;    /* the newest settled frame whose digest went (or had no turn) */
static uint32_t g_every;
static struct { uint32_t f; uint64_t d; } g_dig[DIG_N];     /* each frame's digest, by frame (the last pass's) */
static uint32_t g_settled;      /* (wroll4) the newest settled frame the runner named */
static uint64_t g_dig_missing;  /* (wroll4) settled check frames with no digest kept (must stay 0) */
/* (wroll4) how far a rollback's correction moved each Hulk: his place at the frontier before the restore against after
 * the frames were played again (coop.c's cached places), the remote Hulks' largest move by the rollback's depth */
int hulk_wasm_coop_hulk_pos(int k, float* out);
int hulk_wasm_coop_local_view(void);
static float g_snap_pos[3][3];
static int g_snap_ok[3];
static double g_snap_sum[6], g_snap_max[6];
static uint64_t g_snap_n[6], g_snap_big[6];   /* (by depth 1-4, 5-16, 17-32, 33-64, 65-128, 129+; big: over 1 unit) */
static double g_tick_t0, g_resim_t0, g_resim_tick_max;
static uint32_t g_resim_frames, g_resim_ticks, g_from;
static uint64_t g_rb_n, g_rb_frames, g_rb_ticks;
static double g_rb_ms, g_rb_max_ms, g_rb_tick_max;
static uint32_t g_rb_max_frames;

/* coop.c's event lines (and anyone's "hulk: coop: frame" lines): printed once their frame is settled; a rollback
 * drops the ones its frames had made, and frames played again do not print what was printed */
static struct { uint32_t f; char* s; } *g_lines;
static uint32_t g_nlines, g_caplines, g_printed = 0;
static int g_lines_on;
static void lines_flush(uint32_t upto) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_nlines; i++) {
        if (g_lines[i].f <= upto) {
            fputs(g_lines[i].s, stderr);
            free(g_lines[i].s);
            if (g_lines[i].f > g_printed) g_printed = g_lines[i].f;
        } else g_lines[k++] = g_lines[i];
    }
    g_nlines = k;
}
static void lines_drop_from(uint32_t f) {
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_nlines; i++) {
        if (g_lines[i].f >= f) free(g_lines[i].s);
        else g_lines[k++] = g_lines[i];
    }
    g_nlines = k;
}
static void rb_stats(void);
static void lines_atexit(void) {
    lines_flush(~0u);
    rb_stats();
}
void hulk_coop_logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!g_lines_on) {
        fputs(buf, stderr);
        return;
    }
    uint32_t f = SIM->frame;
    if (f <= g_printed && g_printed) return;           /* (a frame played again: printed already) */
    if (g_nlines == g_caplines) {
        if (g_caplines >= 8192) lines_flush(g_lines[0].f);
        else {
            g_caplines = g_caplines ? 2 * g_caplines : 256;
            g_lines = realloc(g_lines, g_caplines * sizeof *g_lines);
        }
    }
    g_lines[g_nlines].f = f;
    g_lines[g_nlines].s = strdup(buf);
    g_nlines++;
}

static void ring_start(void) {
    if (g_ring_on) return;
    ff_ring_config(RING_SLOTS);
    g_ring_on = 1;
    static int ex;
    if (!ex) ex = 1, atexit(lines_atexit);
    g_lines_on = 1;
    g_printed = 0;
}
static void ring_stop(void) {
    if (!g_ring_on) return;
    if (ff_ring_resim()) ff_ring_set_resim(0);
    ff_ring_config(0);
    g_ring_on = 0;
    lines_flush(~0u);
    g_lines_on = 0;
}
extern uint64_t hulk_gfx_resim_presents, hulk_gfx_resim_paces, hulk_gfx_resim_draws;     /* gfx.c */
static void rb_stats(void) {
    if (!g_rb_n) return;
    fprintf(stderr, "hulk: co-op: rollbacks: %llu, %llu frames played again (%.2f ms a frame), deepest %u frames, "
            "slowest %.1f ms in all; %llu ticks, the longest tick %.1f ms; withheld while playing again: %llu presents, "
            "%llu paces, %llu draws\n", (unsigned long long)g_rb_n,
            (unsigned long long)g_rb_frames, g_rb_frames ? g_rb_ms / (double)g_rb_frames : 0.0, g_rb_max_frames,
            g_rb_max_ms, (unsigned long long)g_rb_ticks, g_rb_tick_max, (unsigned long long)hulk_gfx_resim_presents,
            (unsigned long long)hulk_gfx_resim_paces, (unsigned long long)hulk_gfx_resim_draws);
    /* (wroll4) the corrections' size: the remote Hulks' largest move per rollback, by its depth */
    static const char* names[6] = {"1-4", "5-16", "17-32", "33-64", "65-128", "129+"};
    char line[512];
    int n = snprintf(line, sizeof line, "hulk: co-op: corrections (remote Hulk moved, units; depth: count mean max over-1):");
    for (int b = 0; b < 6 && n < (int)sizeof line; b++)
        if (g_snap_n[b])
            n += snprintf(line + n, sizeof line - n, " %s: %llu %.2f %.2f %llu;", names[b], (unsigned long long)g_snap_n[b],
                          g_snap_sum[b] / (double)g_snap_n[b], g_snap_max[b], (unsigned long long)g_snap_big[b]);
    fprintf(stderr, "%s digests lost %llu; ring %.1f MB now, %.1f MB at most\n", line, (unsigned long long)g_dig_missing,
            (double)ff_ring_bytes() / 1048576.0, (double)ff_ring_peak_bytes() / 1048576.0);
}

/* Each frame end (sched.c pt_frame_end, on the host's stack; SIM->frame is the frame just ended, F). The frame end
 * has written this peer's own pad into SIM->pads[0] (the runner's, or HULK_INPUT's): that is the sample the runner
 * publishes. In a session the pads in effect for frame F+1 are the session's set for it (played, or predicted: above),
 * in every slot. Frames, not GameClock updates: the pause menu and the front end read the pad with no update running
 * (a session keyed by updates froze in the pause menu, its pads no longer moving). Presents are the same count on
 * every peer with the same renderer (the pddi front end, or every peer null): the runners check it at the hello. */
void hulk_wasm_skin_session_end(void);                  /* skins.c (wskin4) */
static void session_end(uint32_t f) {
    fprintf(stderr, "hulk: co-op: the session ends at frame %u\n", f);
    rb_stats();
    g_settled = 0;
    memset(&G, 0, sizeof G);
    hulk_wasm_skin_session_end();
    memset(SIM->pads[1], 0, 18), memset(SIM->pads[2], 0, 18);
    hulk_wasm_coop_set_local_view(0);
    ring_stop();
}
/* (wskin1, D248) each player's Co-op Skin rides in bits 8..11 of his pad's wButtons (XINPUT_GAMEPAD has no buttons
 * there): set on the pad this peer publishes, read from every slot of the set (skins.c), cleared from what the game
 * reads */
#define SKIN_BITS 0x0f00u
int hulk_wasm_skin_local_request(void);                 /* skins.c */
void hulk_wasm_skin_session_request(int k, int req);
static void pads_to_game(void) {
    for (int k = 0; k < 3; k++) {
        memcpy(SIM->pads[k], G.pads[k], 18);
        uint16_t b;
        memcpy(&b, SIM->pads[k], 2);
        b &= (uint16_t)~SKIN_BITS;
        memcpy(SIM->pads[k], &b, 2);
    }
}
/* the set in effect from the next frame on (game state: G, the sim block's pads) */
static void apply_set(const coop_set* s) {
    G.active = 1;
    G.mask = s->mask | 1u;
    G.flags = s->flags;
    memcpy(G.pads, s->pads, sizeof G.pads);
    for (int k = 0; k < 3; k++)
        if (!(G.mask >> k & 1)) memset(G.pads[k], 0, sizeof G.pads[k]);
    for (int k = 0; k < 3; k++) {           /* (wskin4: the host's slot too; -1: the slot is not in the set) */
        uint16_t b;
        memcpy(&b, G.pads[k], 2);
        hulk_wasm_skin_session_request(k, (G.mask >> k & 1) ? (int)((b & SKIN_BITS) >> 8) : -1);
    }
    pads_to_game();
    SIM->pads_in |= G.mask & 7u;            /* (wnet2: a guest's pad port; coop.c gives him a Hulk) */
}
/* (wroll3) sticks and triggers as recordings quantise them (hybrid/hooks.cpp's quant: 1024 steps of the stick past a
 * dead zone of 3072, triggers by 32, each changing only past a step): a live stick otherwise changes nearly every frame,
 * and every change is a misprediction for the remotes. The pad this peer publishes is what everyone plays, its own
 * instance included. Host state (the steps' memory follows only this peer's samples). */
static int16_t g_q_thumb[4];
static uint8_t g_q_press[8];
static void quantise(uint8_t* pad) {
    for (int i = 0; i < 8; i++) {
        int v = pad[2 + i], cur = g_q_press[i], d = v - cur;
        if (d < 0) d = -d;
        if (v < 16) g_q_press[i] = 0;
        else if (v > 255 - 16) g_q_press[i] = 255;
        else if (d >= 32) g_q_press[i] = (uint8_t)((v + 16) / 32 * 32);
        pad[2 + i] = g_q_press[i];
    }
    for (int i = 0; i < 4; i++) {
        int16_t v;
        memcpy(&v, pad + 10 + 2 * i, 2);
        int raw = v > -3072 && v < 3072 ? 0 : v, cur = g_q_thumb[i], d = raw - cur;
        if (d < 0) d = -d;
        if (d >= 1024 || raw == 0) {
            int q = raw >= 0 ? (raw + 512) / 1024 * 1024 : -((-raw + 512) / 1024 * 1024);
            g_q_thumb[i] = (int16_t)(q > 32767 ? 32767 : q < -32768 ? -32768 : q);
        }
        memcpy(pad + 10 + 2 * i, &g_q_thumb[i], 2);
    }
}
/* the frame may be predicted: gameplay (the game flow's GS_GAME, 4). The front end, the pause menu, loads, movies and
 * the mission's ends stall instead (a frame there costs ~11 ms to play again, and saves are written there) */
static int gameplay(void) {
    uint32_t game = *(uint32_t*)PTR(0x004dd6ecu), st = game ? *(uint32_t*)PTR(game + 4) : 0;
    return st && *(uint32_t*)PTR(st) == 4;
}
/* (wdesync2) HULK_COOP_TAGS=1: with each settled digest its probe tags (replay.cpp; ckpt_probe.h's order: legacy,
 * flow, clock, rng, hulk, camera, actors, mission, sound, particle; then wdesync4's props and poses, coop.c; ffffffff
 * not taken), so two peers' logs show which
 * part of the simulation parted first. Host state. */
void ff_probe_digest_tags(unsigned* out);       /* replay.cpp */
static unsigned g_tags[DIG_N][12];
static void digest_note(uint32_t f) {
    if (!G.active) return;
    ff_probe_digest_tags(g_tags[f % DIG_N]);
    g_tags[f % DIG_N][10] = G.digest_extra[0], g_tags[f % DIG_N][11] = G.digest_extra[1];
    uint64_t d = G.digest ^ G.digest_frame;
    if (whole_state()) d = g_every && f % g_every == 0 ? coop_hash() : 0;
    g_dig[f % DIG_N].f = f, g_dig[f % DIG_N].d = d;
}
/* at the end of frame F, the settled frames' digests (every hash_every frames) and event lines: a frame's digest is
 * taken at its own end, so only up to F (frame F+1 can be settled already: a set confirmed before it is played) */
static void settled_to(uint32_t s, uint32_t f) {
    if (s > f) s = f;
    if (s > g_settled) g_settled = s;
    for (uint32_t x = g_hash_last + 1; x <= s && g_hash_last; x++)
        if (g_every && x % g_every == 0 && g_dig[x % DIG_N].f != x) {
            if (!g_dig_missing++)
                fprintf(stderr, "hulk: co-op: frame %u settled with no digest kept (its check is lost)\n", x);
        } else if (g_every && x % g_every == 0) {
            gi_net_hash(x, g_dig[x % DIG_N].d);
            /* (wdesync5) always: a DESYNC in the field (two machines' logs) then names the first part of the state
             * that parted; one short line a check. HULK_COOP_TAGS=0 turns it off */
            if (!getenv("HULK_COOP_TAGS") || strcmp(getenv("HULK_COOP_TAGS"), "0")) {
                unsigned* t = g_tags[x % DIG_N];
                fprintf(stderr, "hulk: co-op: frame %u tags", x);
                for (int k = 0; k < 12; k++) fprintf(stderr, " %08x", t[k]);
                fprintf(stderr, "\n");
            }
        }
    if (s > g_hash_last) g_hash_last = s;
    if (g_lines_on && s) lines_flush(s - 1);       /* (a line made after frame x's end used frame x+1's set) */
}
int hulk_wasm_coop_local_vitals(float*, float*, int*, int*);   /* coop.c (wguest2) */
int hulk_wasm_photo_replaying(void);            /* camera.c (wcam1): photo mode's hidden replay of a frame */
int ff_coop_frame_end(void) {
    if (hulk_wasm_photo_replaying()) return 0; /* (photo mode is never on in a session: its replays are its own) */
    if (ff_replay_active()) {                   /* (recordings and playthroughs: never a session) */
        if (snapstat_at(SIM->frame)) return g_cmd = 3, 1;
        return 0;
    }
    static uint8_t local[32];       /* (wguest2: bytes 18..31 are the runner's picture-only notes, below) */
    static coop_set s;
    static uint32_t info[2];
    {                                           /* (wmatrix1) the boot config the guest's hello carries and the host checks */
        static int cfg_sent;
        if (!cfg_sent) {
            char b[64];
            hulk_wasm_boot_config(b, sizeof b);
            gi_net_menu(9, b);
            cfg_sent = 1;
        }
    }
    uint32_t f = SIM->frame;
    int resim = ff_ring_resim();
    if (resim) {
        g_resim_frames++;
        double now = ff_now_ms();
        if (f >= g_target) {                    /* the frontier again: the mixer follows the model from here */
            ff_ring_set_resim(0);
            resim = 0;
            if (ff_audio_restored) ff_audio_restored();
            double ms = now - g_resim_t0, tick = now - g_tick_t0;
            if (tick > g_resim_tick_max) g_resim_tick_max = tick;
            g_rb_n++, g_rb_frames += g_resim_frames, g_rb_ms += ms, g_rb_ticks += g_resim_ticks + 1;
            if (ms > g_rb_max_ms) g_rb_max_ms = ms;
            if (g_resim_frames > g_rb_max_frames) g_rb_max_frames = g_resim_frames;
            if (g_resim_tick_max > g_rb_tick_max) g_rb_tick_max = g_resim_tick_max;
            double snap = -1;
            int me = hulk_wasm_coop_local_view();
            for (int k = 0; k < 3; k++) {
                float p[3];
                if (k == me || !g_snap_ok[k] || !(G.mask >> k & 1) || !hulk_wasm_coop_hulk_pos(k, p)) continue;
                double dx = p[0] - g_snap_pos[k][0], dy = p[1] - g_snap_pos[k][1], dz = p[2] - g_snap_pos[k][2];
                double d = sqrt(dx * dx + dy * dy + dz * dz);
                if (d > snap) snap = d;
            }
            if (snap >= 0) {
                uint32_t dep = g_target - g_from;
                int b = dep <= 4 ? 0 : dep <= 16 ? 1 : dep <= 32 ? 2 : dep <= 64 ? 3 : dep <= 128 ? 4 : 5;
                g_snap_n[b]++, g_snap_sum[b] += snap;
                if (snap > g_snap_max[b]) g_snap_max[b] = snap;
                if (snap > 1.0) g_snap_big[b]++;
            }
            if (getenv("HULK_COOP_LOG") && atoi(getenv("HULK_COOP_LOG")) >= 2)
                fprintf(stderr, "hulk: co-op: rollback at frame %u: from frame %u, %u frames again in %.1f ms (%u "
                        "ticks, the longest %.1f ms); remote Hulks moved %.2f\n", g_target, g_from, g_resim_frames, ms,
                        g_resim_ticks + 1, g_resim_tick_max, snap);
            if (g_rb_n % 200 == 0) rb_stats();
        } else {
            /* (a deep one over several ticks: the picture stays on the last frame shown) */
            static double budget = -1;
            /* (wroll4: 28 ms of a 33 ms tick, 20 before: the picture is held while playing again, so nothing else
             * needs the tick; a deeper window's catch-up holds it for less) */
            if (budget < 0) budget = getenv("HULK_COOP_RESIM_MS") ? atof(getenv("HULK_COOP_RESIM_MS")) : 28.0;
            if (now - g_tick_t0 > budget) {
                if (now - g_tick_t0 > g_resim_tick_max) g_resim_tick_max = now - g_tick_t0;
                gi_pace_np(2);
                g_resim_ticks++;
                g_tick_t0 = ff_now_ms();
            }
        }
    }
    memcpy(local, SIM->pads[0], 18);
    {
        uint16_t b;
        memcpy(&b, local, 2);
        b = (uint16_t)((b & ~SKIN_BITS) | ((uint32_t)hulk_wasm_skin_local_request() << 8 & SKIN_BITS));
        memcpy(local, &b, 2);
    }
    if (G.active) {
        pads_to_game();                         /* (frame F's pads again: the state hash covers the sim block) */
        quantise(local);
        digest_note(f);
    }
    g_cmd = 0;
    if (!resim && (f > g_published || !G.active)) {
        /* (wguest2) the local Hulk's vitals for the runner's overlay (picture only; the runner reads 18..31 and never
         * the game): word 18 flags (bit 0 valid, 1 down, 2 the leash is drawing him back), then health and maximum */
        {
            float hp = 0, mx = 0;
            int dn = 0, te = 0;
            uint32_t w = hulk_wasm_coop_local_vitals(&hp, &mx, &dn, &te) ? 1u | (dn ? 2u : 0u) | (te ? 4u : 0u) : 0u;
            memcpy(local + 18, &w, 4), memcpy(local + 22, &hp, 4), memcpy(local + 26, &mx, 4);
        }
        g_cmd = gi_net_frame(local, f);
        g_published = f;
    }
    if (g_cmd != 2 && g_cmd != 4) {
        int r = gi_net_step(f, (gameplay() ? 1u : 0u) | (resim ? 2u : 0u), &s, info);
        if (r == 1) {
            if (s.hash_every) g_every = s.hash_every;
            apply_set(&s);
            if (!resim) settled_to(info[0], f);
        } else if (r == 3 && G.active && g_ring_on) {
            g_rb = info[1];                     /* (the switch rolls back; this frame's set comes after it) */
            g_target = f;
            settled_to(info[0], f);
        } else if (G.active) {
            session_end(f);                     /* (this peer plays on alone) */
        }
    }
    if (G.active && g_ring_on && !g_rb && f % RING_EVERY == 0) g_kf = 1;
    if (!g_cmd && snapstat_at(f)) g_cmd = 3;
    return g_cmd == 1 || g_cmd == 2 || g_cmd == 3 || g_cmd == 4 || g_kf || g_rb;
}

/* the rollback, at the frame-end switch (every fiber suspended): the newest keyframe at or before G-1 back in place,
 * the later ones forgotten, the restored frame's next set as known now, and the frames played again */
static void rollback(void) {
    uint32_t g = g_rb;
    g_rb = 0;
    for (int k = 0; k < 3; k++) g_snap_ok[k] = hulk_wasm_coop_hulk_pos(k, g_snap_pos[k]);
    ff_ring_set_resim(1);                       /* (before the restore: its mixer rebuild waits for the frontier) */
    long k = ff_ring_restore(g - 1);
    if (k < 0) {
        ff_ring_set_resim(0);
        fprintf(stderr, "hulk: co-op: no keyframe at or before frame %u: this game leaves the session\n", g - 1);
        session_end(SIM->frame);
        return;
    }
    ff_ring_forget_after((uint32_t)k);
    lines_drop_from((uint32_t)k);
    g_from = (uint32_t)k;
    g_resim_frames = g_resim_ticks = 0;
    g_resim_tick_max = 0;
    g_resim_t0 = g_tick_t0 = ff_now_ms();
    static coop_set s;
    static uint32_t info[2];
    if (gi_net_step((uint32_t)k, 2, &s, info) == 1) apply_set(&s);
    if ((uint32_t)k >= g_target) {              /* (nothing to play again: the keyframe is the frontier) */
        ff_ring_set_resim(0);
        if (ff_audio_restored) ff_audio_restored();
    }
}

/* HULK_SNAPSTAT=DIR (wjoin3, measurements only): beside each join snapshot a map of what its bytes are (PATH.map:
 * records {tag, lo, hi}: 1 a dl heap's arena, 2 a free dl chunk's body (and the top chunk's), 3 a dl arena above its
 * break, 4 a fiber's live stack ranges (ff_stack_ranges), 5 dead stack (sched.c ff_sched_dead_ranges), 6 an audio
 * voice), and at HULK_SNAPSTAT_AT=F[,F...] this peer's own snapshot DIR/snap-F.snap (free blocks zeroed as a join's
 * are) with its map, also in a replay (play3), for the fresh-level-load estimate. The runner writes the join's package
 * beside them (netplay.cpp make_package). Off unless named; tests/net/snapbench.c reads them. */
#define HEAP_SLOTS 0x00527c60u
#define DL_VFTABLE 0x0042b36cu
static uint32_t rd32(uint32_t a) { return *(uint32_t*)PTR(a); }
static uint32_t snapstat_n, snapstat_cap;
static uint32_t* snapstat_r;
static void snapstat_add(uint32_t tag, uint32_t lo, uint32_t hi) {
    if (hi <= lo) return;
    if (snapstat_n + 3 > snapstat_cap) {
        snapstat_cap = snapstat_cap ? 2 * snapstat_cap : 4096;
        snapstat_r = realloc(snapstat_r, snapstat_cap * 4);
    }
    snapstat_r[snapstat_n++] = tag, snapstat_r[snapstat_n++] = lo, snapstat_r[snapstat_n++] = hi;
}
static void snapstat_collect(void) {     /* (before ff_arena_scrub) */
    snapstat_n = 0;
    uint32_t top = ff_arena_top();
    for (uint32_t id = 0; id < 46; id++) {
        uint32_t a = rd32(HEAP_SLOTS + 16 * id);
        if (!a || a < ARENA_LO || a >= top || rd32(a) != DL_VFTABLE) continue;
        uint32_t lo = rd32(a + 0x0c), hi = lo + rd32(a + 0x14), brk = rd32(a + 0x18), st = a + 0x1c;
        if (lo < ARENA_LO || hi > top || brk < lo || brk > hi) continue;
        snapstat_add(1, lo, hi);
        snapstat_add(3, brk, hi);
        uint32_t t = rd32(st + 0x2c);
        if (t >= lo && t < brk) snapstat_add(2, t + 8, brk);
        for (uint32_t b = 1; b < 128; b++) {      /* (the bins: doubly linked free chunks, next at +8) */
            uint32_t bin = st + 0x34 + 8 * b - 8, c = rd32(bin + 8), k = 0;
            while (c != bin && c >= lo && c < brk && k++ < 1000000) {
                uint32_t sz = rd32(c + 4) & ~7u;
                if (sz < 16 || c + sz > brk) break;
                snapstat_add(2, c + 16, c + sz);
                c = rd32(c + 8);
            }
        }
    }
    static uint32_t s[2 * 512];
    int n = ff_stack_ranges(s, 512);
    for (int i = 0; i < n; i++) snapstat_add(4, s[2 * i], s[2 * i + 1]);
    n = (int)ff_sched_dead_ranges(s, 512);
    for (int i = 0; i < n; i++) snapstat_add(5, s[2 * i], s[2 * i + 1]);
    for (uint32_t v = SIM->ds_voices, k = 0; v && k < 4096; v = rd32(v + 8), k++) snapstat_add(6, v, v + 72);
}
static void snapstat_write(const char* snap) {
    char p[1100];
    snprintf(p, sizeof p, "%s.map", snap);
    int32_t f = hio_open(p, HIO_CREATE);
    if (f < 0) return;
    hio_write(f, snapstat_r, snapstat_n * 4, 0);
    hio_close(f);
}
static const char* snapstat_dir(void) {
    const char* d = getenv("HULK_SNAPSTAT");
    return d && *d ? d : 0;
}
static int snapstat_at(uint32_t f) {    /* a frame in HULK_SNAPSTAT_AT */
    const char* e = getenv("HULK_SNAPSTAT_AT");
    if (!e || !snapstat_dir()) return 0;
    while (*e) {
        char* q;
        unsigned long v = strtoul(e, &q, 10);
        if (q == e) break;
        if (v == f) return 1;
        e = *q ? q + 1 : q;
    }
    return 0;
}

/* the scheduler with every fiber suspended (sched.c, after the frame end asked for it) */
void ff_coop_switch(void) {
    int cmd = g_cmd;
    g_cmd = 0;
    uint32_t f = SIM->frame;
    if (cmd == 3) {                             /* (HULK_SNAPSTAT_AT) */
        char p[1100];
        snprintf(p, sizeof p, "%s/snap-%u.snap", snapstat_dir(), f);
        snapstat_collect();
        ff_arena_scrub();
        int ok = ff_snap_write(p);
        snapstat_write(p);
        fprintf(stderr, "hulk: snapstat: %s at frame %u: %s\n", p, f, ok ? "written" : "FAILED");
    } else if (cmd == 1) {                             /* host: a guest is joining */
        int slot = gi_net_host_snap(g_path, sizeof g_path);
        int first = !G.active && slot > 0;
        if (first) {                            /* the first guest: the session starts with frame F+1, whose set
                                                   is the pads in effect now (the runner stores the same) */
            /* (wdesync1) applied in full, as every later frame end applies the next set before its keyframe: a
             * rollback to this, the session's first keyframe, applies the set again (rollback()), and the guest
             * plays on from the snapshot. Setting only G's words left the guest's pad port out of SIM->pads_in, so
             * the host's resimulated frame F+1 saw port 1 inserted a frame before its first pass and the guest did
             * (XGetDeviceChanges): a join followed within a keyframe's frames by a misprediction desynced
             * (mac2 joins at ~1,800, where play3's input presses A) */
            coop_set s0;
            memset(&s0, 0, sizeof s0);
            s0.mask = 1u | 1u << slot;
            memcpy(s0.pads[0], SIM->pads[0], 18);
            apply_set(&s0);
        }
        if (snapstat_dir()) snapstat_collect();
        uint32_t scrubbed = ff_arena_scrub();
        int ok = slot > 0 && ff_snap_write(g_path);
        if (ok && snapstat_dir()) snapstat_write(g_path);
        hulk_settings_line(g_settings, sizeof g_settings);
        fprintf(stderr, "hulk: co-op: snapshot for player %d at frame %u (%u free bytes zeroed): %s\n", slot + 1, f,
                scrubbed, ok ? "written" : "FAILED");
        gi_net_host_ready(ok, f + 1, g_settings, SIM->pads[0]);
        if (!ok && G.mask == (1u | 1u << slot)) {
            memset(&G, 0, sizeof G);            /* (waudit1: and what apply_set gave the game: the pads, the skin requests; the pad port stays inserted: harmless) */
            hulk_wasm_skin_session_end();
            memset(SIM->pads[1], 0, 18), memset(SIM->pads[2], 0, 18);
        }
        if (first && ok) {                      /* (wroll3: the session's first keyframe, its state settled) */
            ring_start();
            g_hash_last = f + 1;
            g_published = f;
            g_settled = 0;
            g_kf = 1;
        }
    } else if (cmd == 2) {                      /* guest: the host's state has arrived */
        int slot = gi_net_guest_snap(g_path, sizeof g_path, g_save, sizeof g_save, g_settings, sizeof g_settings);
        int ok = slot > 0;
        if (ok) {
            char own[1100];
            snprintf(own, sizeof own, "%s.own", g_path);
            if (!g_own_ok) {            /* (wguest2: a resync restores again over the host's game: the first own state stays) */
                g_own_ok = ff_snap_write(own);
                const char* sd = getenv("HULK_SAVE_DIR");
                g_save_had = sd != 0;
                snprintf(g_save_prev, sizeof g_save_prev, "%s", sd ? sd : "");
            }
            setenv("HULK_SAVE_DIR", g_save, 1);         /* (xapi.c and the settings read it at every use) */
            hulk_settings_session(g_settings);
            ff_gfx_foreign_restore();
            ok = ff_snap_read(g_path);
            if (ok && ff_audio_restored) ff_audio_restored();
            if (ok) {                                   /* (this instance's picture: its own Hulk) */
                /* (wweather2, tests: HULK_COOP_TEST_VIEW=k follows Hulk k instead, so two peers' shots show one place;
                 * picture only, as the local view always is) */
                const char* tv = getenv("HULK_COOP_TEST_VIEW");
                hulk_wasm_coop_set_local_view(tv && *tv ? atoi(tv) : slot);
            }
        }
        if (!ok && slot > 0) {                  /* (waudit1: the snapshot did not read, nothing restored: this game's own save
                                                   folder and settings back, as leaving by the menu does) */
            if (g_save_had) setenv("HULK_SAVE_DIR", g_save_prev, 1);
            else unsetenv("HULK_SAVE_DIR");
            hulk_settings_session_end();
            g_own_ok = 0;
        }
        fprintf(stderr, "hulk: co-op: the host's state %s at frame %u\n", ok ? "restored" : "NOT restored", SIM->frame);
        gi_net_guest_ready(ok, SIM->frame + 1);
        if (ok && G.active) {                   /* (wroll3: the set the snapshot holds is the frame after's, settled) */
            coop_set s0;
            memset(&s0, 0, sizeof s0);
            s0.mask = G.mask;
            memcpy(s0.pads, G.pads, sizeof s0.pads);
            gi_net_seed(SIM->frame + 1, &s0);
            ring_stop();
            ring_start();
            g_hash_last = SIM->frame + 1;
            g_published = SIM->frame;
            memset(g_dig, 0, sizeof g_dig);
            g_settled = 0;
            g_kf = 1;
        }
    }
    if (cmd == 4) {                             /* guest: it left by its menu (the runner has left the room) */
        session_end(f);
        int ok = 0;
        if (g_own_ok) {
            char own[1100];
            snprintf(own, sizeof own, "%s.own", g_path);
            if (g_save_had) setenv("HULK_SAVE_DIR", g_save_prev, 1);
            else unsetenv("HULK_SAVE_DIR");
            ff_gfx_foreign_restore();
            ok = ff_snap_read(own);
            if (ok && ff_audio_restored) ff_audio_restored();
            g_own_ok = 0;
        }
        if (ok) hulk_settings_session_end();
        fprintf(stderr, "hulk: co-op: left the game: %s at frame %u (save folder %s)\n",
                ok ? "back in this player's own game, its settings and save" : "no own state to go back to (playing on alone)",
                SIM->frame, getenv("HULK_SAVE_DIR") ? getenv("HULK_SAVE_DIR") : "(default)");
        g_rb = g_kf = 0;
    }
    if (g_rb) rollback();
    else if (g_kf) {
        ff_ring_save();
        ff_ring_forget_before(g_settled);       /* (wroll4: a rollback never goes back past the settled frame) */
    }
    g_kf = 0;
}

/* GameClock::Update's entry (replay.cpp), on the game's stack: the session's digest of the simulation (the replay
 * probe's tags: the frame ends report the latest), and the Online Co-op row's label (game code: the menu's) */
uint64_t ff_probe_digest(uint32_t clock);       /* replay.cpp */
void hulk_wasm_coop_digest_extra(uint32_t out[2]);   /* coop.c (wdesync4) */
static void coop_label(void) {
    static char t[96], shown[96];
    hulk_wasm_net_status(t, sizeof t);
    hulk_wasm_net_label(t);
    if (strcmp(t, shown)) {                     /* (tests read the row's text from the log: HULK_COOP_LOG) */
        memcpy(shown, t, sizeof shown);
        if (t[0] && getenv("HULK_COOP_LOG") && atoi(getenv("HULK_COOP_LOG")) > 0)
            fprintf(stderr, "hulk: co-op: status row: %s\n", t);
    }
}
void ff_coop_update(uint32_t clock) {
    if (ff_replay_active()) return;
    if (G.active) {
        G.digest = ff_probe_digest(clock) ^ (uint64_t)ff_replay_frame() << 40;
        hulk_wasm_coop_digest_extra(G.digest_extra);   /* (wdesync4) the props and the Hulks' poses */
        G.digest = (G.digest ^ G.digest_extra[0]) * 0x100000001b3ull ^ (uint64_t)G.digest_extra[1] << 16;
        G.digest_frame = SIM->frame;
    }
    coop_label();
}
/* each frame's end on the game's stack (sched.c ff_frame_checkpoint, at the present), while no session runs: the
 * row's text follows this peer's own state also where no update runs (the pause menu, the front end), so a refusal
 * shows at once (wnet2). In a session only GameClock::Update sets it (the same update on every peer). */
void hulk_wasm_join_frame(void);                   /* fe_options.c (HULK_COOP_TYPE, tests) */
void ff_coop_frame_label(void) {
    if (ff_replay_active()) return;
    hulk_wasm_join_frame();
    if (G.active) return;
    coop_label();
}

/* ------------------------------------------------------------------------------------------- the menu
 * Gameplay Options' "Online Co-op" row (port_settings.c: Off, Host a Game, Join a Game) and the front end's code
 * keyboard (wjoin1: Story Mode's "Join Online Game", or Join a Game on the row, opens the Code Input screen in join mode;
 * fe_options.c). Choosing Host makes a room; Join opens the keyboard (in the pause menu, which has none, the row says
 * where to join); a code typed there joins that room (hulk_wasm_net_join); Off leaves or ends it. In a session every
 * peer's menus follow the host's pad, so every peer's runner hears the host's choice: a guest ignores Host / Join while
 * it is in a game and leaves on Off, which is what the host's Off means for it anyway. The menus show a room's code as
 * the 7 characters a player types (host/room_code.h); the Worker and the runner keep its eight digits. */
int hulk_wasm_join_keyboard(void);                 /* fe_options.c: 0 when there is no code keyboard to open */
static int g_join_hint;                            /* (host state) the row's Join a Game had no keyboard to open */
static int g_row_quiet;                            /* (host state, wjoin5) the row is set by a typed join, not chosen */
#define NET_PARTNERS 0x200u                        /* (wjoin5) the runner's status: someone else is in this peer's room */
void hulk_wasm_net_apply(int value) {
    if (ff_replay_active() || g_row_quiet) return;
    g_join_hint = 0;
    if (value == 2) {
        /* (wjoin5) in a session, or with a partner in this peer's room, the row shows the room's code (wjoin4); a
         * room nobody is in no longer stops it: the keyboard opens, saying the room closes when a code is entered */
        char st[160];
        uint32_t w = gi_net_status(st, sizeof st);
        if (G.active) {                         /* (in a session the row goes back to Host a Game: every peer's row
                                                   is 1 there, the host's settings, and the press is every peer's) */
            int i = hulk_settings_find("coop");
            g_row_quiet = 1;
            if (i >= 0) hulk_setting_choose(i, 1);
            g_row_quiet = 0;
            return;
        }
        if (w & NET_PARTNERS) return;           /* (hosting: hulk_wasm_net_row_mode puts the row back to Hosting) */
        g_join_hint = !hulk_wasm_join_keyboard();
        return;
    }
    gi_net_menu((uint32_t)value, "");
}
/* (wjoin5) the Online Co-op row's mode (fe_options.c coop_row_choices), outside a session only (the row's text is
 * game state in one): 1 while this peer hosts or makes a room, else 0. In mode 1 the row's value is Host a Game (shown
 * as "Hosting"), set here without applying it: a Join a Game chosen there (the keyboard opens) or a launch option's
 * room (the row still Off) never leaves the row saying something co-op is not doing. *CHANGED: the value was set. */
int hulk_wasm_net_row_mode(int* changed) {
    *changed = 0;
    if (ff_replay_active() || G.active) return 0;
    char st[160];
    uint32_t kind = gi_net_status(st, sizeof st) & 0xffu;
    if (kind != 1 && kind != 2) return 0;
    int i = hulk_settings_find("coop");
    if (i >= 0 && !hulk_setting_locked(i) && hulk_setting("coop") != 1) {
        g_row_quiet = 1;
        hulk_setting_choose(i, 1);
        g_row_quiet = 0;
        *changed = 1;
    }
    return 1;
}
/* (wjoin5) what the Code Input screen's prompt says in join mode before a code is typed (fe_options.c join_mode,
 * join_status), "" for the usual prompt or status: in a session the refusal (from G alone, so every peer's menu says
 * the same), with a partner in this peer's room (outside a session) the refusal, and with a room nobody is in (or one
 * being made) that it closes when a code is entered */
void hulk_wasm_net_join_note(char* buf, uint32_t cap) {
    buf[0] = 0;
    if (ff_replay_active()) return;
    if (G.active) {
        snprintf(buf, cap, "You are in a co-op game: turn Online Co-op off first");
        return;
    }
    char st[160];
    uint32_t w = gi_net_status(st, sizeof st), kind = w & 0xffu;
    if (w & NET_PARTNERS) snprintf(buf, cap, "A player is in your room: turn Online Co-op off first");
    else if (kind == 1) snprintf(buf, cap, "Enter the host's room code (yours, still being made, closes)");
    else if (kind == 2 || kind == 4) {
        char code[24];
        if (room_code_typed(st, code)) {
            memmove(code + 4, code + 3, strlen(code + 3) + 1);
            code[3] = '-';
            snprintf(buf, cap, "Enter the host's room code (your room %s closes)", code);
        } else snprintf(buf, cap, "Enter the host's room code (your room closes)");
    }
}
/* (wlog1) the report rows (port_settings.c; docs/multiplayer.md 18.3): Send Co-op Report (the runner posts a report of
 * this peer's session log to the lobby: menu 10) and Share Co-op Reports (menu 11 off / 12 on: a DESYNC or a stall then
 * sends one by itself). Both are the player's own (never in hulk_settings_line), off at start, only a change calls. */
void hulk_wasm_report_send(void) {
    if (ff_replay_active()) return;
    gi_net_menu(10, "");
}
/* (wshare1) 1 when the runner has a lobby address compiled in (a build made with netplay.local.json: the maintainer's
 * own and family builds): Share Co-op Reports then defaults On, a stored choice still winning (port_settings.c). The
 * runner reports it in bit 8 of the status, so there is no new import. Never in a replay. */
int hulk_wasm_net_baked(void) {
    char t[16];
    if (ff_replay_active()) return 0;
    return (gi_net_status(t, sizeof t) & 0x100u) != 0;
}
void hulk_wasm_report_share_apply(int value) {
    static int last;
    if (ff_replay_active()) return;
    if ((value != 0) != (last != 0)) gi_net_menu(value ? 12 : 11, "");
    last = value;
}
/* a code typed on the keyboard in join mode (fe_options.c): 1 when it names a room (the join is under way), 0 not a
 * code, -3 in a session (G alone: every peer's menu takes the host's keys and must answer alike), -1 a partner is in
 * this peer's room outside a session. (wjoin4 refused -1 hosting / -2 joining after the code was typed; wjoin5: a room
 * nobody is in, one being made or a join under way is replaced: the runner ends it and joins the typed room, w2c_hulk_
 * net_menu. The Online Co-op row follows: Host a Game becomes Join a Game, so Off and Host stay real changes.) */
int hulk_wasm_net_join(const char* typed) {
    char digits[ROOM_DIGITS_LEN + 1];
    if (ff_replay_active() || !room_code_digits(typed, digits)) return 0;
    if (G.active) return -3;
    char st[160];
    uint32_t w = gi_net_status(st, sizeof st), kind = w & 0xffu;  /* (ST_*: 1 making, 2 hosting, 3 joining, 4 in a game) */
    if ((w & NET_PARTNERS) && kind != 5) return -1;
    if (kind >= 1 && kind <= 4)
        fprintf(stderr, "hulk: co-op: a code typed while %s: that %s for the typed room\n",
                kind == 3 ? "joining" : "this peer has a room", kind == 3 ? "join stops" : "room closes");
    int i = hulk_settings_find("coop");
    if (i >= 0 && hulk_setting("coop") == 1) {     /* (the row said Host a Game: it says Join a Game now) */
        g_row_quiet = 1;
        hulk_setting_choose(i, 2);
        g_row_quiet = 0;
    }
    g_join_hint = 0;
    gi_net_menu(2, digits);
    return 1;
}
/* the Online Co-op row's label while co-op is on (fe_options.c hulk_wasm_net_label, at every update): in a session
 * only what every peer knows alike (the room's code, how many play), so the menu's text, which is game state, stays
 * equal; before one (a host alone, a guest not yet in) the runner's own state */
uint32_t hulk_wasm_net_status(char* buf, uint32_t cap) {
    static char t[160];
    enum { ST_IDLE, ST_WORKING, ST_HOSTING, ST_JOINING, ST_IN, ST_FAILED };
    uint32_t st = ff_replay_active() ? ST_IDLE : gi_net_status(t, sizeof t) & 0xffu;
    char code[24];
    if (room_code_typed(t, code)) {             /* (wjoin3) in two groups, "ABC-DEFG": the typed form ignores the dash */
        memmove(code + 4, code + 3, strlen(code + 3) + 1);
        code[3] = '-';
    } else snprintf(code, sizeof code, "%.23s", t);
    int players = 0;
    for (int k = 0; k < 3; k++) players += (G.active && (G.mask >> k & 1)) ? 1 : 0;
    if (G.active) snprintf(buf, cap, "Co-op: room %s, %d players", code, players);
    else if (st == ST_WORKING) snprintf(buf, cap, "Co-op: making a room...");
    else if (st == ST_HOSTING || st == ST_IN) snprintf(buf, cap, "Co-op: room %s, waiting for players", code);
    else if (st == ST_JOINING) snprintf(buf, cap, "Co-op: joining %s...", code);
    else if (st == ST_FAILED) snprintf(buf, cap, "Co-op: %s", t);
    else if (st == ST_IDLE && t[0]) snprintf(buf, cap, "Co-op: %.120s", t);      /* (wlog1) "report sent: ID" for a minute */
    else if (g_join_hint) snprintf(buf, cap, "Co-op: join from the main menu (Story Mode)");
    else buf[0] = 0;
    return (uint32_t)strlen(buf);
}
