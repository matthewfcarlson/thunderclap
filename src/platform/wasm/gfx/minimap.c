/* The minimap in a co-op session (wmap1; docs/multiplayer.md "The minimap"; HULK_WASM_GFX=1 builds only).
 *
 * The HUD's map (CHudMap, drawn by Marker::FUN_000c8850 0x000c8850 from the HUD's render) is a one-player notion: it
 * turns by the logic view's forward row (the game camera, the main actor's), is centred on the main actor's mark
 * (updated by 0x000c9810, which gives the map point of the mark named "hulk" through 0x000c9720) and shows one Hulk
 * icon, the "hulk" mark's (the shots' id 0: position, heading). In a session every peer therefore saw a map that
 * turned with the host's camera, centred on the host, with no blip for the other players.
 *
 * An entry hook on the draw (tools/wasm_port.py GFX_APP_HOOKS) shows each peer its own map, picture only: while the
 * original draws, (1) the logic view's forward row is this peer's own camera, (2) the map's centre (+0x38, +0x3c) is
 * this peer's Hulk, (3) the "hulk" icon is this peer's Hulk (position and heading) and one more Hulk icon, tinted, is
 * each other player's, in free slots of the shot table. Everything is put back byte for byte when the original
 * returns, so game memory holds the original's at every other moment (snapshots, hashes, rollbacks). The tint is the
 * runner-side packets' (gfx.c: draws submitted while a tint is set are coloured by minimap_pkt.cpp): a site hook on the
 * heading's matrix call (0x0022cd50, once per id-0 icon, in the shots' order) says which icon is about to be drawn.
 * The second Hulk icons' colours: player 0 pink, player 1 purple, player 2 orange.
 *
 * Knobs: HULK_MAP_LOG=1 (what each map draw changed; 2: the icons' draw packets), HULK_MAP_OFF=1 (the original's map
 * in a session: the control). */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define MAXP 3
#define MK_F10 0x10                     /* ready (0: nothing is drawn) */
#define MK_FOLLOW 0x20                  /* byte: the map follows the Hulk's mark */
#define MK_CX 0x38                      /* the map's centre */
#define MK_CY 0x3c
#define MK_SHOTS 0x258                  /* 128 shots of 0x40 bytes */
#define SH_SIZE 0x40
#define SH_N 128
#define SH_ID 0x00
#define SH_X 0x10                       /* the shot's map point */
#define SH_Y 0x14
#define SH_W 0x18                       /* the heading's vector */
#define SH_FADE 0x34
#define SH_B3C 0x3c
#define SH_B3D 0x3d
#define FN_MAP_POINT 0x000c9460u        /* (this: the map, out, x, y, z) -> out: the world point's map point */
#define FN_MAP_TARGET 0x000c9720u       /* (this, x, y, z): the map's centre at the world point, clamped */
#define FN_FACING 0x00035550u           /* CCharacter: (vec3*) his facing */
#define FN_MAT_IDENT 0x0022b980u
#define FN_MAT_ROT 0x0022bab0u          /* (this, angle) */
#define FN_VEC_XFORM 0x0022d260u        /* (this: a vec3, mat*) */
#define NODE_POS 0x00059a50u
#define VIEW_PTR 0x004e231cu
#define LV_FORWARD 0x3c
#define HEADING_ROT 4.712389f           /* 0x000c9810's rotation of a heading */

int hulk_wasm_coop_map_info(uint32_t ch[MAXP], int* local, float fwd[3]);   /* coop.c */

/* gfx.c: draws submitted while g_scope is set go through minimap_pkt.cpp with the tint of the icon being drawn */
int hulk_gfx_map_scope;
uint32_t hulk_gfx_map_tint;                                     /* 0xRRGGBB, 0: the icon as the game draws it */

static uint32_t A(const void* p) { return (uint32_t)(uintptr_t)p; }
static uint32_t F(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static int log_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_MAP_LOG") ? atoi(getenv("HULK_MAP_LOG")) : 0;
    return v;
}
static int off(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_MAP_OFF") && atoi(getenv("HULK_MAP_OFF")) != 0;
    return v;
}
/* (a draw in every 300th frame) */
int hulk_wasm_map_log(void) { return SIM->frame % 300 == 0 ? log_on() : 0; }

static const uint32_t k_colour[MAXP] = {0xff4fc3u /* pink */, 0xa04dffu /* purple */, 0xffa600u /* orange */};

/* the icons the map draws this time, in the shots' order: the player each shows (-1: the main actor's mark as it is) */
static struct {
    int n;
    int who[SH_N];
    int next;                           /* the next id-0 icon's turn (the site hook's count) */
} g_m;
static int g_armed;                      /* the icon's tint was set by the heading call just now */

/* the world point of a character's node and his facing */
static int node_pos(uint32_t ch, float out[3]) {
    uint32_t node = *(uint32_t*)PTR(ch + 0x10);
    uint32_t p[3] = {0, 0, 0};
    if (!node || !(ff_call_this(NODE_POS, node, 1, A(p)) & 0xff)) return 0;
    memcpy(out, p, sizeof p);
    return 1;
}
static int facing(uint32_t ch, float out[3]) {
    uint32_t p[3] = {0, 0, 0};
    if (!(ff_call_this(FN_FACING, ch, 1, A(p)) & 0xff)) return 0;
    memcpy(out, p, sizeof p);
    return 1;
}

/* Hulk `ch`'s shot fields: his map point (unclamped, as 0x000c9810 stores it) and the heading vector it keeps */
static int fill(uint32_t map, uint8_t* sh, uint32_t ch, int copy_fade_from) {
    float p[3], f[3];
    if (!node_pos(ch, p) || !facing(ch, f)) return 0;
    float pt[2] = {0, 0};
    ff_call_this(FN_MAP_POINT, map, 4, A(pt), F(p[0]), F(p[1]), F(p[2]));
    float mat[16] __attribute__((aligned(16)));
    float w[3] = {f[0], f[2], 0.0f};
    ff_call_this(FN_MAT_IDENT, A(mat), 0);
    ff_call_this(FN_MAT_ROT, A(mat), 1, F(HEADING_ROT));
    ff_call_this(FN_VEC_XFORM, A(w), 1, A(mat));
    (void)copy_fade_from;
    memcpy(sh + SH_X, pt, 8);
    memcpy(sh + SH_W, w, 12);
    return 1;
}

void ffgo_000c8850(uint32_t, uint32_t, void*, void*);           /* the map's draw (the hook's original) */
void ffh_hulk_app_map_draw(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t chs[MAXP] = {0, 0, 0};
    int local = 0;
    float fwd[3] = {0, 0, 0};
    uint8_t* map = (uint8_t*)PTR(ecx);
    uint32_t view = *(uint32_t*)PTR(VIEW_PTR);
    if (off() || !view || !*(uint32_t*)(map + MK_F10) || hulk_wasm_coop_map_info(chs, &local, fwd) < 2 ||
        !chs[local]) {
        ffgo_000c8850(ecx, edx, st, rb);
        return;
    }
    uint8_t* shots = map + MK_SHOTS;
    /* what we change: the view's forward row, the centre, the hulk shot and the free slots we fill */
    float v0[3], c0[2];
    memcpy(v0, PTR(view + LV_FORWARD), 12);
    memcpy(c0, map + MK_CX, 8);
    struct { int idx; uint8_t save[SH_SIZE]; } undo[MAXP + 1];
    int nu = 0;
    g_m.n = 0;
    g_m.next = 0;
    if (local) {                        /* this peer's camera, centre: his own */
        memcpy(PTR(view + LV_FORWARD), fwd, 12);
    }
    float lp[3];
    if (local && map[MK_FOLLOW] == 1 && node_pos(chs[local], lp))
        ff_call_this(FN_MAP_TARGET, ecx, 3, F(lp[0]), F(lp[1]), F(lp[2]));
    int hulk = -1, slot_who[SH_N];
    for (int i = 0; i < SH_N; i++) slot_who[i] = -1;
    for (int i = 0; i < SH_N; i++)
        if (*(int32_t*)(shots + i * SH_SIZE + SH_ID) == 0) { hulk = i; break; }
    if (hulk >= 0) {
        uint8_t* h = shots + hulk * SH_SIZE;
        uint8_t main_copy[SH_SIZE];
        memcpy(main_copy, h, SH_SIZE);
        undo[nu].idx = hulk;
        memcpy(undo[nu++].save, h, SH_SIZE);
        if (local) fill(ecx, h, chs[local], 0);      /* his icon, as the game draws the main actor's */
        slot_who[hulk] = local;
        /* the others' icons, in the free slots (the original draws a shot's slot in index order) */
        int free_i = 0;
        for (int j = 0; j < MAXP; j++) {
            if (j == local || !chs[j]) continue;
            while (free_i < SH_N && *(int32_t*)(shots + free_i * SH_SIZE + SH_ID) != -1) free_i++;
            if (free_i >= SH_N) break;
            uint8_t* e = shots + free_i * SH_SIZE;
            undo[nu].idx = free_i;
            memcpy(undo[nu++].save, e, SH_SIZE);
            memcpy(e, main_copy, SH_SIZE);               /* the id, fade and flags of the real icon */
            if (j == 0 && local) {
                /* the main actor's own icon (the game's data), unchanged */
            } else if (!fill(ecx, e, chs[j], 0)) {
                memcpy(e, undo[nu - 1].save, SH_SIZE);
                nu--;
                continue;
            }
            slot_who[free_i] = 100 + j;
            *(uint8_t*)(e + SH_B3C) = 0;
            *(uint8_t*)(e + SH_B3D) = 0;
            free_i++;
        }
        /* the shots' order and who each id-0 icon is */
        for (int i = 0; i < SH_N; i++)
            if (*(int32_t*)(shots + i * SH_SIZE + SH_ID) == 0) g_m.who[g_m.n++] = slot_who[i];
    }
    if (hulk_wasm_map_log())
        fprintf(stderr, "hulk: map: frame %u: local %d players %u/%u/%u icons %d (hulk slot %d)\n", SIM->frame, local,
                chs[0], chs[1], chs[2], g_m.n, hulk);
    hulk_gfx_map_scope = 1;
    hulk_gfx_map_tint = 0;
    g_armed = 0;
    ffgo_000c8850(ecx, edx, st, rb);
    hulk_gfx_map_scope = 0;
    hulk_gfx_map_tint = 0;
    for (int u = 0; u < nu; u++) memcpy(shots + undo[u].idx * SH_SIZE, undo[u].save, SH_SIZE);
    memcpy(map + MK_CX, c0, 8);
    memcpy(PTR(view + LV_FORWARD), v0, 12);
}

/* the heading's matrix call (once per id-0 icon, just before its draw): the icon about to be drawn gets its tint; the
 * next icon's position call (0x00293d00, before every icon's draw and the map's own) takes it off again, so the icons
 * the shots' order draws after id 0 (id 1's) keep the game's colours */
void ffg_0022cd50(uint32_t, uint32_t, void*, void*);            /* the site hooks' originals */
void ffg_00293d00(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_map_icon(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (hulk_gfx_map_scope) {
        int who = g_m.next < g_m.n ? g_m.who[g_m.next] : -1;
        g_m.next++;
        hulk_gfx_map_tint = who >= 100 && who - 100 < MAXP ? k_colour[who - 100] : 0;
        g_armed = 1;
    }
    ffg_0022cd50(ecx, edx, st, rb);
}
void ffh_hulk_app_map_pos(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (hulk_gfx_map_scope) {
        if (!g_armed) hulk_gfx_map_tint = 0;
        g_armed = 0;
    }
    ffg_00293d00(ecx, edx, st, rb);
}
