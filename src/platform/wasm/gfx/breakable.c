/* Breakable Buildings, the module's side (wbreak1, D258 stage 1; port_settings.c `dev_break`, developer mode >
 * Gameplay Options > Breakable Buildings; run/app/breakable.cpp draws it; docs/destructible-buildings.md;
 * HULK_WASM_GFX=1 builds only).
 *
 * The city's buildings are room geometry: one render mesh and one collision mesh (CollisionMesh, its SharedData at
 * +0x44) per room, with no building objects (docs/destruction.md 1.1). This file makes one building at a time per room
 * breakable, from the room's own collision faces, and keeps the collision the Hulk, the camera, the AI and the
 * physics touch in step with what breaks:
 *
 * - A building is found where the Hulk hits a wall (the world-hit dispatcher FUN_001f6cd0, through debris.c's hook):
 *   the collision faces joined to the hit face by their edge neighbours (walls, then anything above the walls' foot),
 *   bounded to 45 units. A grid of cells (break_geom.h) covers its bounds; a cell is solid when most of its column
 *   samples are inside (parity of the faces above). Every face of the building is cut into pieces, one per cell, once.
 * - The collision is replaced, not edited: the room's face and vertex arrays are copied into hulk_game_state with
 *   room for new faces after the room's own, and SharedData's pointers (+0x08 vertices, +0x18 faces) point at the copy
 *   (put back before the SharedData's destructor, SharedData::vfunc_2 0x002f3be0, so the game frees its own arrays).
 *   The building's own faces stay in the copy but every query drops them, and the pieces still standing, the walls
 *   of broken cells facing the cells still standing (the inside) and the rubble's heightfield are appended as faces
 *   n20.. of the same mesh. The two queries every collision test of a mesh goes through are hooked after the original:
 *   the box query Range::FUN_002fa1f0 (characters, props, cars, the ground height FUN_00202560 through vfunc_17) and the
 *   segment query FUN_00307240's top-level call (rays: the camera, climbing, line of sight, world hits). Their results
 *   are the shared buffer DAT_00555440 (0x400 face indices, the count at *DAT_0055543c).
 * - Damage: each world hit's damage (by type, times its scale) goes to the first solid cell behind the hit point,
 *   a little to its neighbours (the most per cell an update: a cone of rays of one punch counts once); a cell past its
 *   hit points is removed; cells no longer joined to the ground through cells still standing fall too. Once the ground
 *   floors are 35% gone, or the building half gone, it collapses: layer by layer from the top over ~3 s, into a rubble
 *   mound over its footprint (solid: the mound is faces like any other).
 * - State: everything above is in hulk_game_state (the copies too), computed from game state and the game's dt only, so
 *   rollbacks, HULK_ROLLTEST and co-op peers agree. A room that unloads keeps its building's damage: when the same
 *   room (its face and vertex counts and first vertices) is loaded again its SharedData is pointed at the copy again.
 * - The runner gets the grid and masks at each present (gfx_quality 0x110: a block of words in module memory,
 *   break_geom.h); it cuts the room's render triangles by the same rule and draws the inside, the falling chunks, dust
 *   and the rubble.
 *
 * Limits (stage 1): two buildings at a time (one per room mesh); a building's faces in another room's mesh do not
 * break; the far field (farfield.cpp) still draws the building from rooms.rcf beyond the loaded rooms; nothing is
 * saved; missions don't know (a mission's building can fall).
 *
 * Knobs: HULK_BREAK_LOG=1 (activations, removals, collapses, rebuilds), 2 (also query statistics every 300 updates);
 * HULK_BREAK_TEST=F[:G[:X:Y:Z]] (tests): from update F (counted while the row is on) the wall nearest the main actor (or
 * the point X, Y, Z) becomes a building and takes a hole, at G it collapses. */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "break_geom.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))
void hulk_wasm_quality_apply(int what, int value);     /* gfx.c */

#define WORLD_PTR 0x004dd700u
#define QBUF_PTR 0x00555440u            /* u16* the query buffer */
#define QCNT_PTR 0x0055543cu            /* u16* its count */
#define QMAX 0x400u
/* SharedData (the collision mesh's data) */
#define SD_VERTS 0x08
#define SD_FACES 0x18
#define SD_NV 0x1c
#define SD_NF 0x20
#define SD_LO 0x24
#define SD_INV 0x3c
/* CollisionMesh */
#define CM_KEY 0x40
#define CM_SD 0x44
#define CM_XFORM 0xcc
#define CM_VERSION 0xd0          /* its version stamp (the query caches' key) */
#define MESH_COUNTER 0x00555448u

#define BK_SLOTS 2
#define MAX_ORIGF 4096
#define MAX_REP 10000
#define MAXF (MAX_ORIGF + MAX_REP)
#define MAXV 24000
#define MAX_PIECES 8000
#define MAX_BFACES 1500
#define MAX_PENDING 64
#define CELL_HP 3.0f

typedef struct {
    uint16_t v0;            /* its first vertex in the static region (relative to the room's vertex count) */
    uint8_t nv, ground;
    uint16_t face;          /* the building's face it came from */
    int16_t cell[4];        /* the rule's sample cells */
    int16_t home;           /* the cell its centroid is in */
} bk_piece;

typedef struct {
    int32_t used, bound;
    uint32_t sd, mesh, key;
    uint32_t orig_verts, orig_faces;
    int32_t nf, nv;         /* the room's own counts */
    uint32_t sig[4];        /* nf | nv << 16, then a hash of the first vertices (rebinding) */
    bk_grid g;
    float lo[3], hi[3];     /* the building's bounds */
    int32_t state;
    float collapse_t;
    uint32_t version, built;
    uint32_t solid[BK_MASKW], removed[BK_MASKW];
    float hp[BK_CELLS];
    uint8_t rub[BK_NX * BK_NZ];
    uint32_t bface[MAX_ORIGF / 32];
    int32_t npieces, nsv;   /* pieces; vertices of the static region */
    bk_piece piece[MAX_PIECES];
    int32_t nrep, ndv;      /* replacement faces; vertices in all (static + this build's) */
    float rbox[MAX_REP][6];
    uint16_t rcell[MAX_REP];
    uint32_t bin[BK_CELLS + 1];
    uint16_t binf[MAX_REP];
    uint32_t stamp, fstamp[MAX_REP];
    uint8_t faces[4 + MAXF * 24];     /* the room's faces (after a count word), then ours */
    float verts[MAXV * 3];
} bk_slot;

static struct {
    int32_t on;
    uint32_t updates;
    int32_t test_seeded, test_collapsed;
    int32_t npending;
    struct { uint32_t mesh, face, type; float p[3], n[3], scale; } pending[MAX_PENDING];
    struct { uint32_t mesh, sd; } seen[32];
    uint32_t seen_at;
    uint32_t checked[32];   /* SharedData already compared with the detached buildings */
    uint32_t checked_at;
    bk_slot slot[BK_SLOTS];
} G GAME_STATE;

/* host-only: statistics, the export block */
static uint32_t s_box_q, s_seg_q, s_dropped, s_added;

static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_BREAK_LOG") ? atoi(getenv("HULK_BREAK_LOG")) : 0;
    return l;
}
/* (game memory and the module's own data above the arena: our copies of a room's arrays live there, 1..1.5 GB) */
static int ok(uint32_t a) { return a >= XBE_BASE && a < (1536u << 20) - 64u; }
static uint32_t rd(uint32_t a) { return ok(a) ? *(uint32_t*)PTR(a) : 0; }
static uint16_t rd16(uint32_t a) { return ok(a) ? *(uint16_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return ok(a) ? *(float*)PTR(a) : 0.0f; }
static uint32_t gaddr(const void* p) { return (uint32_t)(uintptr_t)p; }

/* ------------------------------------------------------------------------------------------------ geometry */
static void sub3(const float* a, const float* b, float* o) { for (int k = 0; k < 3; k++) o[k] = a[k] - b[k]; }
static void cross3(const float* a, const float* b, float* o) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
}
static float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static int norm3(float* v) {
    float l = sqrtf(dot3(v, v));
    if (!(l > 1e-9f)) return 0;
    for (int k = 0; k < 3; k++) v[k] /= l;
    return 1;
}
/* the game's face normal (FUN_002fa6b0: (a - b) x (a - c)) */
static int face_normal(const float* a, const float* b, const float* c, float* n) {
    float e1[3], e2[3];
    sub3(a, b, e1), sub3(a, c, e2);
    cross3(e1, e2, n);
    return norm3(n);
}

/* a face of a mesh's current arrays */
static const float* vtx(uint32_t verts, uint32_t i) { return (const float*)PTR(verts + 12u * i); }
static uint32_t face_at(uint32_t faces, uint32_t i) { return faces + 24u * i; }
static void face_info(uint32_t verts, uint32_t f, float* ctr, float* n, float* ymin, float* ymax) {
    const float* p[3];
    for (int k = 0; k < 3; k++) p[k] = vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k));
    for (int k = 0; k < 3; k++) ctr[k] = (p[0][k] + p[1][k] + p[2][k]) / 3.0f;
    if (!face_normal(p[0], p[1], p[2], n)) n[0] = n[2] = 0, n[1] = 1;
    *ymin = fminf(p[0][1], fminf(p[1][1], p[2][1]));
    *ymax = fmaxf(p[0][1], fmaxf(p[1][1], p[2][1]));
}

static int slot_of_sd(uint32_t sd) {
    for (int s = 0; s < BK_SLOTS; s++)
        if (G.slot[s].used && G.slot[s].bound && G.slot[s].sd == sd) return s;
    return -1;
}

/* --------------------------------------------------------------------------------------- the replacement */
static void add_face(bk_slot* B, uint32_t a, uint32_t b, uint32_t c, uint16_t flags, int cell) {
    if (B->nrep >= MAX_REP || B->nf + B->nrep >= MAXF) return;
    uint8_t* f = B->faces + 4 + 24 * (B->nf + B->nrep);
    for (int k = 0; k < 3; k++) {
        uint32_t w = 0xffffu;                            /* (no neighbour) */
        memcpy(f + 4 * k, &w, 4);
        f[0xc + k] = 0xff;
    }
    f[0xf] = 0;
    uint16_t v[3] = {(uint16_t)a, (uint16_t)b, (uint16_t)c};
    memcpy(f + 0x10, v, 6);
    memcpy(f + 0x16, &flags, 2);
    float* bx = B->rbox[B->nrep];
    for (int k = 0; k < 3; k++) {
        float x0 = B->verts[3 * a + k], x1 = B->verts[3 * b + k], x2 = B->verts[3 * c + k];
        bx[k] = fminf(x0, fminf(x1, x2)) - 0.01f;
        bx[3 + k] = fmaxf(x0, fmaxf(x1, x2)) + 0.01f;
    }
    B->rcell[B->nrep] = (uint16_t)(cell < 0 ? 0 : cell);
    B->nrep++;
}
static int add_vert(bk_slot* B, const float* p) {
    if (B->ndv >= MAXV) return -1;
    memcpy(&B->verts[3 * B->ndv], p, 12);
    return B->ndv++;
}
/* a quad a, b, c, d (in order round it) with its normal along want */
static void add_quad(bk_slot* B, const float q[4][3], const float* want, int cell) {
    int v[4];
    for (int k = 0; k < 4; k++)
        if ((v[k] = add_vert(B, q[k])) < 0) return;
    float n[3];
    face_normal(q[0], q[1], q[2], n);
    if (dot3(n, want) >= 0) {
        add_face(B, (uint32_t)v[0], (uint32_t)v[1], (uint32_t)v[2], 0, cell);
        add_face(B, (uint32_t)v[0], (uint32_t)v[2], (uint32_t)v[3], 0, cell);
    } else {
        add_face(B, (uint32_t)v[0], (uint32_t)v[2], (uint32_t)v[1], 0, cell);
        add_face(B, (uint32_t)v[0], (uint32_t)v[3], (uint32_t)v[2], 0, cell);
    }
}

static void rubble_heights(bk_slot* B) {
    const bk_grid* g = &B->g;
    float height = g->c[1] * (float)g->n[1];
    float hr = fminf(fmaxf(0.2f * height, 1.5f), 6.0f);
    float minext = fminf(g->c[0] * (float)g->n[0], g->c[2] * (float)g->n[2]);
    float prog = B->state == BK_RUBBLE ? 1.0f : B->state == BK_COLLAPSING ? fminf(B->collapse_t / 3.0f, 1.0f) : 0.0f;
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            int any = 0, gone = 0, bottom_gone = 0;
            for (int y = 0; y < g->n[1]; y++) {
                int c = bk_cell_at(g, x, y, z);
                if (!bk_bit(B->solid, c)) continue;
                any = 1;
                if (bk_bit(B->removed, c)) {
                    gone++;
                    if (!bottom_gone && y == 0) bottom_gone = 1;
                }
            }
            float h = 0;
            if (any) {
                /* (the partial pile under broken floors whose ground cell went too) */
                if (bottom_gone) h = fminf(0.25f * g->c[1] * (float)gone, 0.9f * g->c[1]);
                if (prog > 0) {
                    float ex = fminf((float)x + 0.5f, (float)g->n[0] - (float)x - 0.5f) * g->c[0];
                    float ez = fminf((float)z + 0.5f, (float)g->n[2] - (float)z - 0.5f) * g->c[2];
                    float edge = fminf(ex, ez);
                    uint32_t hsh = (uint32_t)(x * 73856093) ^ (uint32_t)(z * 19349663) ^ B->sig[1];
                    hsh ^= hsh >> 13, hsh *= 0x5bd1e995u, hsh ^= hsh >> 15;
                    float noise = 0.8f + 0.4f * (float)(hsh & 1023) / 1023.0f;
                    float m = hr * fminf(1.0f, (edge + 0.5f) / (0.35f * minext)) * noise;
                    h = fmaxf(h, m * prog);
                }
            }
            int q = (int)(h * 20.0f + 0.5f);
            B->rub[z * g->n[0] + x] = (uint8_t)(q > 255 ? 255 : q);
        }
}

static void rebuild(bk_slot* B) {
    const bk_grid* g = &B->g;
    B->nrep = 0;
    B->ndv = B->nv + B->nsv;
    rubble_heights(B);
    /* the pieces still standing */
    for (int i = 0; i < B->npieces; i++) {
        const bk_piece* P = &B->piece[i];
        int s[4] = {P->cell[0], P->cell[1], P->cell[2], P->cell[3]};
        if (bk_piece_dropped(B->state, s, P->ground, B->solid, B->removed)) continue;
        uint16_t flags;
        memcpy(&flags, B->faces + 4 + 24 * P->face + 0x16, 2);
        uint32_t base = (uint32_t)(B->nv + P->v0);
        for (int k = 1; k + 1 < P->nv; k++)
            add_face(B, base, base + (uint32_t)k, base + (uint32_t)k + 1, flags, P->home);
    }
    /* the inside: a broken cell's walls towards the cells still standing (their open side faces the broken cell) */
    if (B->state != BK_RUBBLE)
        for (int c = 0; c < BK_CELLS && c < g->n[0] * g->n[1] * g->n[2]; c++) {
            if (!bk_bit(B->solid, c) || !bk_bit(B->removed, c)) continue;
            int x, y, z;
            bk_cell_xyz(g, c, &x, &y, &z);
            static const int d6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            for (int d = 0; d < 6; d++) {
                int e = bk_cell_at(g, x + d6[d][0], y + d6[d][1], z + d6[d][2]);
                if (e < 0 || !bk_bit(B->solid, e) || bk_bit(B->removed, e)) continue;
                int ax = d6[d][0] ? 0 : d6[d][1] ? 1 : 2, u = (ax + 1) % 3, v = (ax + 2) % 3;
                int i3[3] = {x, y, z};
                float plane = g->o[ax] + g->c[ax] * (float)(i3[ax] + (d6[d][ax] > 0 ? 1 : 0));
                float q[4][3];
                static const int uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                for (int k = 0; k < 4; k++) {
                    q[k][ax] = plane;
                    q[k][u] = g->o[u] + g->c[u] * (float)(i3[u] + uv[k][0]);
                    q[k][v] = g->o[v] + g->c[v] * (float)(i3[v] + uv[k][1]);
                }
                float want[3] = {0, 0, 0};
                want[ax] = -(float)d6[d][ax];               /* (into the broken cell) */
                add_quad(B, q, want, c);
            }
        }
    /* the rubble: a heightfield over the footprint's columns */
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            float h[4] = {bk_rubble_corner(g, B->rub, x, z), bk_rubble_corner(g, B->rub, x + 1, z),
                          bk_rubble_corner(g, B->rub, x + 1, z + 1), bk_rubble_corner(g, B->rub, x, z + 1)};
            if (fmaxf(fmaxf(h[0], h[1]), fmaxf(h[2], h[3])) < 0.05f) continue;
            static const int cx[4] = {0, 1, 1, 0}, cz[4] = {0, 0, 1, 1};
            float q[4][3];
            for (int k = 0; k < 4; k++) {
                q[k][0] = g->o[0] + g->c[0] * (float)(x + cx[k]);
                q[k][1] = g->o[1] + h[k];
                q[k][2] = g->o[2] + g->c[2] * (float)(z + cz[k]);
            }
            float up[3] = {0, 1, 0};
            add_quad(B, q, up, bk_cell_at(g, x, 0, z));
        }
    /* the faces by cell (the queries' bins) */
    int ncell = g->n[0] * g->n[1] * g->n[2];
    memset(B->bin, 0, sizeof(uint32_t) * (size_t)(ncell + 1));
    for (int r = 0; r < B->nrep; r++) B->bin[B->rcell[r] + 1]++;
    for (int c = 0; c < ncell; c++) B->bin[c + 1] += B->bin[c];
    static uint32_t fill[BK_CELLS];                        /* (scratch, rewritten every build) */
    memcpy(fill, B->bin, sizeof(uint32_t) * (size_t)ncell);
    for (int r = 0; r < B->nrep; r++) B->binf[fill[B->rcell[r]]++] = (uint16_t)r;
    B->built = B->version;
    /* the mesh takes a new version stamp, as its constructor gives one (0x002f3530: the counter DAT_00555448 plus
     * 0x3d70000), so the objects' query caches (VisCache::FUN_002fa290, keyed by the mesh's +0xd0) ask again instead of
     * reusing face lists from before this build */
    if (B->bound && ok(B->mesh)) {
        uint32_t id = rd(MESH_COUNTER) + 0x3d70000u;
        *(uint32_t*)PTR(MESH_COUNTER) = id;
        *(uint32_t*)PTR(B->mesh + CM_VERSION) = id;
    }
    if (log_level())
        fprintf(stderr, "hulk: break: update %u: building %d rebuilt: state %d, %d faces of ours (%d vertices)\n",
                G.updates, (int)(B - G.slot), B->state, B->nrep, B->ndv - B->nv);
}

/* ---------------------------------------------------------------------------------------------- the queries */
static int boxes_meet(const float* a, const float* b) {   /* (lo xyz, hi xyz) each */
    for (int k = 0; k < 3; k++)
        if (a[k] > b[3 + k] || b[k] > a[3 + k]) return 0;
    return 1;
}
static int seg_meets_box(const float* p0, const float* p1, const float* bx) {
    float t0 = 0, t1 = 1;
    for (int k = 0; k < 3; k++) {
        float d = p1[k] - p0[k];
        if (fabsf(d) < 1e-9f) {
            if (p0[k] < bx[k] || p0[k] > bx[3 + k]) return 0;
            continue;
        }
        float a = (bx[k] - p0[k]) / d, b = (bx[3 + k] - p0[k]) / d;
        if (a > b) { float t = a; a = b; b = t; }
        t0 = fmaxf(t0, a), t1 = fminf(t1, b);
        if (t0 > t1) return 0;
    }
    return 1;
}
/* drop the building's own faces from buf[0..n), then append ours meeting the box (and the segment, when given);
 * the new count */
static uint32_t filter_append(bk_slot* B, uint16_t* buf, uint32_t n, uint32_t cap, const float* box, const float* p0,
                              const float* p1) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t f = buf[i];
        if ((int)f < B->nf && f < MAX_ORIGF && bk_bit(B->bface, f)) {
            s_dropped++;
            continue;
        }
        buf[m++] = f;
    }
    float bb[6] = {B->lo[0] - 1, B->lo[1] - 1, B->lo[2] - 1, B->hi[0] + 1, B->hi[1] + 8, B->hi[2] + 1};
    if (!B->nrep || !boxes_meet(box, bb)) return m;
    const bk_grid* g = &B->g;
    int lo[3], hi[3];
    for (int k = 0; k < 3; k++) {
        float a = floorf((box[k] - g->o[k]) / g->c[k]), b = floorf((box[3 + k] - g->o[k]) / g->c[k]);
        a = fminf(fmaxf(a, -2.0f), (float)g->n[k] + 1.0f), b = fminf(fmaxf(b, -2.0f), (float)g->n[k] + 1.0f);
        lo[k] = (int)a - 1;
        hi[k] = (int)b + 1;
        if (lo[k] < 0) lo[k] = 0;
        if (hi[k] > g->n[k] - 1) hi[k] = g->n[k] - 1;
        if (lo[k] > hi[k]) return m;
    }
    if (++B->stamp == 0) memset(B->fstamp, 0, sizeof B->fstamp), B->stamp = 1;
    for (int z = lo[2]; z <= hi[2]; z++)
        for (int y = lo[1]; y <= hi[1]; y++)
            for (int x = lo[0]; x <= hi[0]; x++) {
                int c = bk_cell_at(g, x, y, z);
                for (uint32_t j = B->bin[c]; j < B->bin[c + 1]; j++) {
                    uint16_t r = B->binf[j];
                    if (B->fstamp[r] == B->stamp) continue;
                    B->fstamp[r] = B->stamp;
                    if (!boxes_meet(box, B->rbox[r])) continue;
                    if (p0 && !seg_meets_box(p0, p1, B->rbox[r])) continue;
                    if (m >= cap) return m;
                    buf[m++] = (uint16_t)(B->nf + r);
                    s_added++;
                }
            }
    return m;
}

/* rebinding a building whose room was loaded again (its SharedData is new) */
static void signature(uint32_t sd, uint32_t out[4]) {
    uint32_t nf = rd16(sd + SD_NF), nv = rd16(sd + SD_NV), verts = rd(sd + SD_VERTS);
    out[0] = nf | nv << 16;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 24 && i < nv * 3; i++) h = (h ^ rd(verts + 4 * i)) * 16777619u;
    out[1] = h;
    out[2] = out[3] = 0;
}
static void bind(bk_slot* B, uint32_t mesh, int fresh);
static void maybe_rebind(uint32_t mesh, uint32_t sd) {
    int detached = 0;
    for (int s = 0; s < BK_SLOTS; s++) detached |= G.slot[s].used && !G.slot[s].bound;
    if (!detached) return;
    for (int i = 0; i < 32; i++)
        if (G.checked[i] == sd) return;
    G.checked[G.checked_at++ % 32] = sd;
    uint32_t sig[4];
    signature(sd, sig);
    for (int s = 0; s < BK_SLOTS; s++) {
        bk_slot* B = &G.slot[s];
        if (B->used && !B->bound && B->sig[0] == sig[0] && B->sig[1] == sig[1] && !(rd(mesh + CM_XFORM) & 0xffu)) {
            bind(B, mesh, 0);
            if (log_level())
                fprintf(stderr, "hulk: break: update %u: building %d's room is back: bound again\n", G.updates, s);
            return;
        }
    }
}
static void note_seen(uint32_t mesh, uint32_t sd) {
    for (int i = 0; i < 32; i++)
        if (G.seen[i].sd == sd) {
            G.seen[i].mesh = mesh;
            return;
        }
    G.seen[G.seen_at % 32].mesh = mesh, G.seen[G.seen_at % 32].sd = sd;
    G.seen_at++;
}

void ffgo_002fa1f0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_box(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t desc = ARG(0), mesh = ARG(1);
    ffgo_002fa1f0(ecx, edx, st, rb);
    if (!G.on || !ok(mesh)) return;
    uint32_t sd = rd(mesh + CM_SD);
    if (!ok(sd)) return;
    note_seen(mesh, sd);
    int s = slot_of_sd(sd);
    if (s < 0) {
        maybe_rebind(mesh, sd);           /* (from the next query on: this one's caller may hold the old arrays) */
        return;
    }
    bk_slot* B = &G.slot[s];
    uint32_t base = rd(QBUF_PTR), begin = rd(ecx + 8), end = rd(ecx + 0xc);
    if (!ok(base) || !ok(begin) || end < begin || begin < base) return;
    float box[6];
    for (int k = 0; k < 6; k++) box[k] = rf(desc + 4u * (uint32_t)k);
    uint32_t n = (end - begin) / 2, cap = QMAX - (begin - base) / 2;
    uint32_t m = filter_append(B, (uint16_t*)PTR(begin), n, cap, box, 0, 0);
    *(uint32_t*)PTR(ecx + 0xc) = begin + 2 * m;
    uint32_t cp = rd(QCNT_PTR);
    if (ok(cp)) *(uint16_t*)PTR(cp) = (uint16_t)((begin - base) / 2 + m);
    s_box_q++;
}

void ffgo_00307240(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_seg(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t q = ARG(0);
    ffgo_00307240(ecx, edx, st, rb);
    if (!G.on || !ok(q)) return;
    uint32_t iter = rd(q + 0x30), mesh = iter ? rd(iter) : 0, sd = ok(mesh) ? rd(mesh + CM_SD) : 0;
    if (!ok(sd)) return;
    int s = slot_of_sd(sd);
    if (s < 0) return;
    bk_slot* B = &G.slot[s];
    uint32_t base = rd(QBUF_PTR), cp = rd(QCNT_PTR);
    if (!ok(base) || !ok(cp)) return;
    /* the segment back in the mesh's space (FUN_002f3e40 quantised it: (p - lo) * inv) */
    float p0[3], p1[3], box[6];
    for (int k = 0; k < 3; k++) {
        float inv = rf(sd + SD_INV + 4u * (uint32_t)k), lo = rf(sd + SD_LO + 4u * (uint32_t)k);
        float a = rf(q + 4u * (uint32_t)k), b = rf(q + 12u + 4u * (uint32_t)k);
        if (fabsf(inv) > 1e-12f) p0[k] = a / inv + lo, p1[k] = b / inv + lo;
        else p0[k] = B->lo[k], p1[k] = B->hi[k];
        box[k] = fminf(p0[k], p1[k]) - 0.5f, box[3 + k] = fmaxf(p0[k], p1[k]) + 0.5f;
    }
    uint32_t n = *(uint16_t*)PTR(cp);
    uint32_t m = filter_append(B, (uint16_t*)PTR(base), n, QMAX, box, p0, p1);
    *(uint16_t*)PTR(cp) = (uint16_t)m;
    s_seg_q++;
}

/* the SharedData's destructor (its scalar deleting destructor): the game's own arrays back first */
void ffgo_002f3be0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_sd_free(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    for (int s = 0; s < BK_SLOTS; s++) {
        bk_slot* B = &G.slot[s];
        if (B->used && B->bound && B->sd == ecx) {
            *(uint32_t*)PTR(ecx + SD_VERTS) = B->orig_verts;
            *(uint32_t*)PTR(ecx + SD_FACES) = B->orig_faces;
            B->bound = 0;
            B->sd = B->mesh = 0;
            if (log_level()) fprintf(stderr, "hulk: break: update %u: building %d's room unloaded\n", G.updates, s);
        }
    }
    for (int i = 0; i < 32; i++) {
        if (G.checked[i] == ecx) G.checked[i] = 0;
        if (G.seen[i].sd == ecx) G.seen[i].sd = G.seen[i].mesh = 0;
    }
    ffgo_002f3be0(ecx, edx, st, rb);
}

/* --------------------------------------------------------------------------------------------- activation */
/* point B's mesh at the copy (fresh: copy the room's arrays first; a rebind copies them again too: the same room) */
static void bind(bk_slot* B, uint32_t mesh, int fresh) {
    (void)fresh;
    uint32_t sd = rd(mesh + CM_SD), verts = rd(sd + SD_VERTS), faces = rd(sd + SD_FACES);
    B->mesh = mesh, B->sd = sd, B->key = rd(mesh + CM_KEY);
    B->orig_verts = verts, B->orig_faces = faces;
    memcpy(B->faces + 4, PTR(faces), 24u * (uint32_t)B->nf);
    uint32_t cnt = (uint32_t)B->nf;
    memcpy(B->faces, &cnt, 4);
    memcpy(B->verts, PTR(verts), 12u * (uint32_t)B->nv);
    /* (the decals' flood fill must not walk onto the building's own faces: their edges are cut) */
    for (int i = 0; i < B->nf; i++) {
        uint8_t* f = B->faces + 4 + 24 * i;
        for (int k = 0; k < 3; k++) {
            uint16_t nb;
            memcpy(&nb, f + 4 * k, 2);
            if (bk_bit(B->bface, i) || (nb < MAX_ORIGF && (int)nb < B->nf && bk_bit(B->bface, nb))) {
                uint16_t none = 0xffff;
                memcpy(f + 4 * k, &none, 2);
            }
        }
    }
    *(uint32_t*)PTR(sd + SD_VERTS) = gaddr(B->verts);
    *(uint32_t*)PTR(sd + SD_FACES) = gaddr(B->faces + 4);
    B->bound = 1;
    rebuild(B);
}

/* split a convex polygon (n points, 3 floats each) by the plane x[axis] = at: the part below into lo, above into hi */
static void split(const float* in, int n, int axis, float at, float* lo, int* nlo, float* hi, int* nhi) {
    *nlo = *nhi = 0;
    for (int i = 0; i < n; i++) {
        const float* a = in + 3 * i;
        const float* b = in + 3 * ((i + 1) % n);
        float da = a[axis] - at, db = b[axis] - at;
        if (da <= 0) memcpy(lo + 3 * (*nlo)++, a, 12);
        if (da >= 0) memcpy(hi + 3 * (*nhi)++, a, 12);
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            float t = da / (da - db), p[3];
            for (int k = 0; k < 3; k++) p[k] = a[k] + (b[k] - a[k]) * t;
            p[axis] = at;
            memcpy(lo + 3 * (*nlo)++, p, 12);
            memcpy(hi + 3 * (*nhi)++, p, 12);
        }
    }
}
/* a building face cut by the grid into pieces (each within one cell) */
static void cut_face(bk_slot* B, int face, const float* tri, const float* nrm) {
    enum { MAXP = 1024, MAXN = 12 };
    static float pa[MAXP][MAXN * 3], pb[MAXP][MAXN * 3];
    static int na[MAXP], nb[MAXP];
    float (*cur)[MAXN * 3] = pa, (*nxt)[MAXN * 3] = pb;
    int *cn = na, *nn = nb, np = 1;
    memcpy(cur[0], tri, 36), cn[0] = 3;
    const bk_grid* g = &B->g;
    for (int axis = 0; axis < 3; axis++) {
        int out = 0;
        for (int i = 0; i < np; i++) {
            float rest[MAXN * 3];
            int rn = cn[i];
            memcpy(rest, cur[i], 12u * (uint32_t)rn);
            for (int k = 1; k < g->n[axis] && rn >= 3; k++) {
                float at = g->o[axis] + g->c[axis] * (float)k;
                float lo[MAXN * 3], hi[MAXN * 3];
                int nl, nh;
                split(rest, rn, axis, at, lo, &nl, hi, &nh);
                if (nl > MAXN || nh > MAXN) break;
                if (nl >= 3 && out < MAXP) memcpy(nxt[out], lo, 12u * (uint32_t)nl), nn[out++] = nl;
                memcpy(rest, hi, 12u * (uint32_t)nh), rn = nh;
            }
            if (rn >= 3 && out < MAXP) memcpy(nxt[out], rest, 12u * (uint32_t)rn), nn[out++] = rn;
        }
        float (*t)[MAXN * 3] = cur;
        cur = nxt, nxt = t;
        int* tn = cn;
        cn = nn, nn = tn;
        np = out;
    }
    for (int i = 0; i < np; i++) {
        if (cn[i] < 3 || B->npieces >= MAX_PIECES || B->nv + B->nsv + cn[i] > MAXV) continue;
        float c[3] = {0, 0, 0};
        for (int j = 0; j < cn[i]; j++)
            for (int k = 0; k < 3; k++) c[k] += cur[i][3 * j + k] / (float)cn[i];
        bk_piece* P = &B->piece[B->npieces++];
        P->v0 = (uint16_t)B->nsv;
        P->nv = (uint8_t)cn[i];
        P->face = (uint16_t)face;
        int s[4];
        bk_samples(g, c, nrm, s);
        for (int k = 0; k < 4; k++) P->cell[k] = (int16_t)s[k];
        P->ground = (uint8_t)bk_ground_piece(g, c, nrm);
        P->home = (int16_t)bk_cell_of(g, c);
        memcpy(&B->verts[3 * (B->nv + B->nsv)], cur[i], 12u * (uint32_t)cn[i]);
        B->nsv += cn[i];
    }
}

static int activate(uint32_t mesh, uint32_t seed) {
    uint32_t sd = rd(mesh + CM_SD);
    if (!ok(sd) || (rd(mesh + CM_XFORM) & 0xff)) return -1;
    int nf = rd16(sd + SD_NF), nv = rd16(sd + SD_NV);
    uint32_t verts = rd(sd + SD_VERTS), faces = rd(sd + SD_FACES), key = rd(mesh + CM_KEY) & 0xffffu;
    if (nf <= 0 || nf > MAX_ORIGF || nv <= 0 || nv > MAXV / 2 || (int)seed >= nf || !ok(verts) || !ok(faces))
        return -1;
    int s = -1;
    for (int i = 0; i < BK_SLOTS && s < 0; i++)
        if (!G.slot[i].used) s = i;
    for (int i = 0; i < BK_SLOTS && s < 0; i++)
        if (!G.slot[i].bound) s = i;              /* (forget a building whose room is gone) */
    if (s < 0) return -1;
    bk_slot* B = &G.slot[s];
    static uint32_t inset[MAX_ORIGF / 32];
    static uint16_t queue[MAX_ORIGF];
    float sc[3], sn[3], y0, y1;
    face_info(verts, face_at(faces, seed), sc, sn, &y0, &y1);
    /* pass 1: walls joined to the hit (and the seed), for the walls' foot; pass 2: anything above the foot */
    float base = 1e30f, top = -1e30f;
    int count = 0;
    for (int pass = 0; pass < 2; pass++) {
        memset(inset, 0, sizeof inset);
        int qh = 0, qt = 0;
        queue[qt++] = (uint16_t)seed, bk_set(inset, (int)seed);
        count = 0;
        while (qh < qt) {
            uint32_t f = face_at(faces, queue[qh++]);
            count++;
            for (int k = 0; k < 3; k++) {
                uint32_t pw = rd(f + 4u * (uint32_t)k);
                uint32_t nb = pw & 0xffffu;
                if (nb == 0xffffu || (pw >> 16) != key || (int)nb >= nf || bk_bit(inset, (int)nb)) continue;
                float c[3], n[3], a, b;
                face_info(verts, face_at(faces, nb), c, n, &a, &b);
                float dx = c[0] - sc[0], dz = c[2] - sc[2];
                if (dx * dx + dz * dz > 45.0f * 45.0f) continue;
                int wall = fabsf(n[1]) < 0.6f;
                int take = pass == 0 ? wall : (wall ? c[1] > base - 0.5f : c[1] > base + 1.5f);
                if (!take || qt >= MAX_BFACES) continue;
                bk_set(inset, (int)nb);
                queue[qt++] = (uint16_t)nb;
            }
        }
        if (pass == 0) {
            for (int i = 0; i < qt; i++) {
                float c[3], n[3], a, b;
                face_info(verts, face_at(faces, queue[i]), c, n, &a, &b);
                if (fabsf(n[1]) < 0.6f) base = fminf(base, a);
            }
            if (base > 1e29f) base = y0;
        }
    }
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < nf; i++) {
        if (!bk_bit(inset, i)) continue;
        uint32_t f = face_at(faces, (uint32_t)i);
        for (int k = 0; k < 3; k++) {
            const float* p = vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k));
            for (int a = 0; a < 3; a++) lo[a] = fminf(lo[a], p[a]), hi[a] = fmaxf(hi[a], p[a]);
        }
    }
    top = hi[1];
    lo[1] = base;
    float ext[3] = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    if (count < 6 || ext[1] < 6.0f || ext[0] < 4.0f || ext[2] < 4.0f || ext[0] > 95 || ext[2] > 95) {
        if (log_level())
            fprintf(stderr, "hulk: break: update %u: not a building (%d faces, %.1f x %.1f x %.1f)\n", G.updates,
                    count, (double)ext[0], (double)ext[1], (double)ext[2]);
        return -1;
    }
    memset(B, 0, offsetof(bk_slot, faces));
    B->used = 1;
    B->nf = nf, B->nv = nv;
    memcpy(B->bface, inset, sizeof B->bface);
    memcpy(B->lo, lo, 12), memcpy(B->hi, hi, 12);
    bk_grid* g = &B->g;
    static const int maxn[3] = {BK_NX, BK_NY, BK_NZ};
    for (int k = 0; k < 3; k++) {
        int n = (int)ceilf(ext[k] / 3.0f);
        g->n[k] = n < 1 ? 1 : n > maxn[k] ? maxn[k] : n;
        g->c[k] = ext[k] / (float)g->n[k];
        g->o[k] = lo[k];
    }
    /* the solid cells: per column, four vertical rays; a cell's centre is inside when the faces above it are odd */
    int solid = 0;
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            static float hits[4][64];
            int nh[4] = {0, 0, 0, 0};
            for (int i = 0; i < nf; i++) {
                if (!bk_bit(inset, i)) continue;
                uint32_t f = face_at(faces, (uint32_t)i);
                const float* p[3];
                for (int k = 0; k < 3; k++) p[k] = vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k));
                float n[3];
                if (!face_normal(p[0], p[1], p[2], n) || fabsf(n[1]) < 0.02f) continue;
                for (int r = 0; r < 4; r++) {
                    float rx = g->o[0] + g->c[0] * ((float)x + (r & 1 ? 0.75f : 0.25f));
                    float rz = g->o[2] + g->c[2] * ((float)z + (r & 2 ? 0.75f : 0.25f));
                    /* (inside the triangle in x/z: the signs of the three edge functions agree) */
                    float s0 = (p[1][0] - p[0][0]) * (rz - p[0][2]) - (p[1][2] - p[0][2]) * (rx - p[0][0]);
                    float s1 = (p[2][0] - p[1][0]) * (rz - p[1][2]) - (p[2][2] - p[1][2]) * (rx - p[1][0]);
                    float s2 = (p[0][0] - p[2][0]) * (rz - p[2][2]) - (p[0][2] - p[2][2]) * (rx - p[2][0]);
                    if (!((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0))) continue;
                    float y = p[0][1] - (n[0] * (rx - p[0][0]) + n[2] * (rz - p[0][2])) / n[1];
                    if (nh[r] < 64) hits[r][nh[r]++] = y;
                }
            }
            for (int y = 0; y < g->n[1]; y++) {
                float cy = g->o[1] + g->c[1] * ((float)y + 0.5f);
                int inside = 0;
                for (int r = 0; r < 4; r++) {
                    int above = 0;
                    for (int i = 0; i < nh[r]; i++) above += hits[r][i] > cy;
                    inside += above & 1;
                }
                if (inside >= 2) {
                    int c = bk_cell_at(g, x, y, z);
                    bk_set(B->solid, c);
                    B->hp[c] = CELL_HP;
                    solid++;
                }
            }
        }
    if (solid < 4) {
        B->used = 0;
        if (log_level()) fprintf(stderr, "hulk: break: update %u: no inside found (%d faces)\n", G.updates, count);
        return -1;
    }
    signature(sd, B->sig);
    /* the faces cut into pieces (the room's vertices are copied first by bind; pieces go after them) */
    B->nsv = 0;
    for (int i = 0; i < nf; i++) {
        if (!bk_bit(inset, i)) continue;
        uint32_t f = face_at(faces, (uint32_t)i);
        float tri[9], n[3];
        for (int k = 0; k < 3; k++) memcpy(tri + 3 * k, vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k)), 12);
        if (!face_normal(tri, tri + 3, tri + 6, n)) continue;
        cut_face(B, i, tri, n);
    }
    B->version = 1;
    bind(B, mesh, 1);
    if (log_level())
        fprintf(stderr, "hulk: break: update %u: building %d: %d faces, %.1f..%.1f x %.1f..%.1f x %.1f..%.1f, %dx%dx%d "
                "cells (%d solid), %d pieces\n", G.updates, s, count, (double)lo[0], (double)hi[0], (double)base,
                (double)top, (double)lo[2], (double)hi[2], g->n[0], g->n[1], g->n[2], solid, B->npieces);
    return s;
}

/* -------------------------------------------------------------------------------------------------- damage */
static int ncells(const bk_slot* B) { return B->g.n[0] * B->g.n[1] * B->g.n[2]; }
static void remove_cell(bk_slot* B, int c) {
    if (c < 0 || !bk_bit(B->solid, c) || bk_bit(B->removed, c)) return;
    bk_set(B->removed, c);
    B->hp[c] = 0;
    B->version++;
}
/* cells no longer joined to the ground through standing cells fall */
static void support(bk_slot* B) {
    const bk_grid* g = &B->g;
    static uint32_t reach[BK_MASKW];
    static uint16_t q[BK_CELLS];
    memset(reach, 0, sizeof reach);
    int qh = 0, qt = 0, n = ncells(B);
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            int c = bk_cell_at(g, x, 0, z);
            if (bk_bit(B->solid, c) && !bk_bit(B->removed, c)) bk_set(reach, c), q[qt++] = (uint16_t)c;
        }
    while (qh < qt) {
        int c = q[qh++], x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        static const int d6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (int d = 0; d < 6; d++) {
            int e = bk_cell_at(g, x + d6[d][0], y + d6[d][1], z + d6[d][2]);
            if (e < 0 || bk_bit(reach, e) || !bk_bit(B->solid, e) || bk_bit(B->removed, e)) continue;
            bk_set(reach, e), q[qt++] = (uint16_t)e;
        }
    }
    int fell = 0;
    for (int c = 0; c < n; c++)
        if (bk_bit(B->solid, c) && !bk_bit(B->removed, c) && !bk_bit(reach, c)) remove_cell(B, c), fell++;
    if (fell && log_level())
        fprintf(stderr, "hulk: break: update %u: building %d: %d unsupported cells fall\n", G.updates,
                (int)(B - G.slot), fell);
}
static void check_collapse(bk_slot* B) {
    if (B->state != BK_STANDING) return;
    const bk_grid* g = &B->g;
    int base = 0, base_gone = 0, all = 0, gone = 0;
    for (int c = 0; c < ncells(B); c++) {
        if (!bk_bit(B->solid, c)) continue;
        int x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        int r = bk_bit(B->removed, c);
        all++, gone += r;
        if (y < 2) base++, base_gone += r;
    }
    if ((base && base_gone * 100 >= base * 35) || gone * 2 >= all) {
        B->state = BK_COLLAPSING;
        B->collapse_t = 0;
        B->version++;
        if (log_level())
            fprintf(stderr, "hulk: break: update %u: building %d collapses (%d of %d ground cells, %d of %d gone)\n",
                    G.updates, (int)(B - G.slot), base_gone, base, gone, all);
    }
}
static void collapse_step(bk_slot* B, float dt) {
    if (B->state != BK_COLLAPSING) return;
    const bk_grid* g = &B->g;
    float before = B->collapse_t;
    B->collapse_t += dt > 0 && dt < 0.25f ? dt : 1.0f / 30.0f;
    /* the layers from the top, over 3 s; every 0.2 s the pile grows (a new build) */
    float per = 3.0f / (float)g->n[1];
    int keep = g->n[1] - 1 - (int)floorf(B->collapse_t / per);
    for (int c = 0; c < ncells(B); c++) {
        int x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        if (y > keep) remove_cell(B, c);
    }
    if (floorf(before / 0.2f) != floorf(B->collapse_t / 0.2f)) B->version++;
    if (B->collapse_t >= 3.0f) {
        for (int c = 0; c < ncells(B); c++) remove_cell(B, c);
        B->state = BK_RUBBLE;
        B->version++;
        if (log_level())
            fprintf(stderr, "hulk: break: update %u (present %u): building %d is rubble\n", G.updates, SIM->frame,
                    (int)(B - G.slot));
    }
}
/* the damage of a world hit by type (DAT_004c8070: Fire, Bullet, Crush, Crack, Treadmark, Footprint, Rain, Debris,
 * PropImpact) */
static float type_damage(uint32_t t) {
    static const float k[9] = {0.1f, 0.05f, 1.6f, 1.0f, 0, 0, 0, 0.3f, 1.5f};
    return t < 9 ? k[t] : 0;
}
static void process_hits(void) {
    static float best[BK_SLOTS][BK_CELLS];
    static uint32_t touched[BK_SLOTS][BK_MASKW];
    memset(touched, 0, sizeof touched);
    for (int i = 0; i < G.npending; i++) {
        uint32_t mesh = G.pending[i].mesh, face = G.pending[i].face;
        float d = type_damage(G.pending[i].type) * fminf(fmaxf(G.pending[i].scale, 0.25f), 4.0f);
        if (d <= 0 || !ok(mesh)) continue;
        uint32_t sd = rd(mesh + CM_SD);
        int s = ok(sd) ? slot_of_sd(sd) : -1;
        if (s < 0) {
            int busy = 0;
            for (int k = 0; k < BK_SLOTS; k++) busy |= G.slot[k].used && G.slot[k].bound && G.slot[k].mesh == mesh;
            if (busy || fabsf(G.pending[i].n[1]) > 0.6f || G.pending[i].type == 1) continue;
            if ((s = activate(mesh, face)) < 0) continue;
        }
        bk_slot* B = &G.slot[s];
        if (B->state != BK_STANDING) continue;
        /* the first solid standing cell behind the hit */
        int target = -1;
        const float* p = G.pending[i].p;
        const float* n = G.pending[i].n;
        float cs = B->g.c[0] * fabsf(n[0]) + B->g.c[1] * fabsf(n[1]) + B->g.c[2] * fabsf(n[2]);
        static const float k_at[4] = {0.3f, 0.8f, 1.3f, -0.3f};
        for (int k = 0; k < 4 && target < 0; k++) {
            float q[3] = {p[0] - n[0] * cs * k_at[k], p[1] - n[1] * cs * k_at[k], p[2] - n[2] * cs * k_at[k]};
            int c = bk_cell_of(&B->g, q);
            if (c >= 0 && bk_bit(B->solid, c) && !bk_bit(B->removed, c)) target = c;
        }
        if (target < 0) continue;
        int x, y, z;
        bk_cell_xyz(&B->g, target, &x, &y, &z);
        for (int dz = -1; dz <= 1; dz++)
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int c = bk_cell_at(&B->g, x + dx, y + dy, z + dz);
                    if (c < 0 || !bk_bit(B->solid, c) || bk_bit(B->removed, c)) continue;
                    int far = abs(dx) + abs(dy) + abs(dz);
                    float v = far == 0 ? d : far == 1 ? 0.3f * d : 0;
                    if (v <= 0) continue;
                    if (!bk_bit(touched[s], c)) bk_set(touched[s], c), best[s][c] = 0;
                    best[s][c] = fmaxf(best[s][c], v);
                }
    }
    G.npending = 0;
    for (int s = 0; s < BK_SLOTS; s++) {
        bk_slot* B = &G.slot[s];
        if (!B->used || B->state != BK_STANDING) continue;
        int removed = 0;
        for (int c = 0; c < ncells(B); c++) {
            if (!bk_bit(touched[s], c)) continue;
            B->hp[c] -= best[s][c];
            if (B->hp[c] <= 0) remove_cell(B, c), removed++;
        }
        if (removed) {
            support(B);
            check_collapse(B);
            if (log_level())
                fprintf(stderr, "hulk: break: update %u: building %d: %d cells broken\n", G.updates, s, removed);
        }
    }
}

/* the world-hit dispatcher's hit (debris.c's hook, after the original): queued for the update's end */
void hulk_wasm_break_world_hit(uint32_t face, uint32_t obj, const float* p, const float* n, uint32_t type,
                               float scale) {
    if (!G.on || !ok(obj) || !ok(face) || G.npending >= MAX_PENDING) return;
    uint32_t sd = rd(obj + CM_SD), faces = ok(sd) ? rd(sd + SD_FACES) : 0;
    if (!faces || face < faces || (face - faces) % 24u) return;
    uint32_t idx = (face - faces) / 24u;
    int s = slot_of_sd(sd);
    int nf = s >= 0 ? G.slot[s].nf + G.slot[s].nrep : rd16(sd + SD_NF);
    if ((int)idx >= nf) return;
    G.pending[G.npending].mesh = obj, G.pending[G.npending].face = idx, G.pending[G.npending].type = type;
    memcpy(G.pending[G.npending].p, p, 12), memcpy(G.pending[G.npending].n, n, 12);
    G.pending[G.npending].scale = scale;
    G.npending++;
}

/* ----------------------------------------------------------------------------------------------- the knobs */
static int hulk_pos(float out[3]) {
    uint32_t w = rd(WORLD_PTR), am = w ? rd(w + 0x20) : 0, actor = am ? rd(am + 0x124) : 0;
    uint32_t node = actor ? rd(actor + 0x10) : 0;
    if (!node) return 0;
    uint32_t t = rd(node + 0x18), at = t ? t + 0x40 : node + 4;
    for (int i = 0; i < 3; i++) out[i] = rf(at + 4u * (uint32_t)i);
    return fabsf(out[0]) < 1e6f && fabsf(out[1]) < 1e6f && fabsf(out[2]) < 1e6f;
}
static void test_knob(void) {
    static int f = -2, gcol = -1, at_point;
    static float at[3];
    if (f == -2) {
        const char* e = getenv("HULK_BREAK_TEST");
        f = -1;
        if (e) at_point = sscanf(e, "%d:%d:%f:%f:%f", &f, &gcol, &at[0], &at[1], &at[2]) == 5;
    }
    if (f >= 0 && !G.test_seeded && G.updates >= (uint32_t)f) {
        float h[3];
        if (!hulk_pos(h)) return;
        if (at_point) memcpy(h, at, 12), h[1] -= 2.0f;      /* (a point given: the wall nearest it) */
        G.test_seeded = 1;
        /* the wall face nearest the main actor among the meshes the queries saw */
        uint32_t best_mesh = 0, best_face = 0;
        int nseen = 0;
        float bd = 60.0f * 60.0f, bp[3] = {0, 0, 0}, bn[3] = {0, 0, 0};
        for (int i = 0; i < 32; i++) {
            uint32_t mesh = G.seen[i].mesh, sd = G.seen[i].sd;
            if (!ok(mesh) || !ok(sd) || rd(mesh + CM_SD) != sd) continue;
            nseen++;
            uint32_t verts = rd(sd + SD_VERTS), faces = rd(sd + SD_FACES);
            int nf = rd16(sd + SD_NF);
            for (int j = 0; j < nf && j < MAX_ORIGF; j++) {
                float c[3], n[3], a, b;
                uint32_t f = face_at(faces, (uint32_t)j);
                face_info(verts, f, c, n, &a, &b);
                if (fabsf(n[1]) > 0.5f || b - a < 2.0f) continue;
                /* (the point of the face's bounds nearest the main actor's chest, put on the face's plane) */
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, q[3], at[3];
                for (int k = 0; k < 3; k++) {
                    const float* p = vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k));
                    for (int a2 = 0; a2 < 3; a2++) lo[a2] = fminf(lo[a2], p[a2]), hi[a2] = fmaxf(hi[a2], p[a2]);
                }
                float chest[3] = {h[0], h[1] + 2.0f, h[2]};
                for (int k = 0; k < 3; k++) q[k] = fminf(fmaxf(chest[k], lo[k]), hi[k]);
                float off = (q[0] - c[0]) * n[0] + (q[1] - c[1]) * n[1] + (q[2] - c[2]) * n[2];
                for (int k = 0; k < 3; k++) at[k] = q[k] - n[k] * off;
                float dx = at[0] - chest[0], dy = at[1] - chest[1], dz = at[2] - chest[2];
                float d = dx * dx + dy * dy + dz * dz;
                if (d < bd) bd = d, best_mesh = mesh, best_face = (uint32_t)j, memcpy(bp, at, 12), memcpy(bn, n, 12);
            }
        }
        if (log_level() && (best_mesh || G.updates % 300 == 0))
            fprintf(stderr, "hulk: break: test: update %u (present %u): the nearest wall %s (%.1f units; the main actor at "
                    "%.1f %.1f %.1f, %d meshes seen)\n", G.updates, SIM->frame, best_mesh ? "found" : "not found", (double)sqrtf(bd),
                    (double)h[0], (double)h[1], (double)h[2], nseen);
        if (!best_mesh) {
            G.test_seeded = 0;                    /* (again next update) */
            return;
        }
        /* (its normal towards the main actor) */
        float to[3] = {h[0] - bp[0], 0, h[2] - bp[2]};
        if (dot3(to, bn) < 0) bn[0] = -bn[0], bn[1] = -bn[1], bn[2] = -bn[2];
        for (int k = 0; k < 4 && G.npending < MAX_PENDING; k++) {
            G.pending[G.npending].mesh = best_mesh, G.pending[G.npending].face = best_face;
            G.pending[G.npending].type = 3;
            memcpy(G.pending[G.npending].p, bp, 12), memcpy(G.pending[G.npending].n, bn, 12);
            G.pending[G.npending].scale = 4.0f;
            G.npending++;
            process_hits();                       /* (one update's hits count once per cell: four turns) */
        }
    }
    if (gcol >= 0 && !G.test_collapsed && G.updates >= (uint32_t)gcol) {
        G.test_collapsed = 1;
        for (int s = 0; s < BK_SLOTS; s++)
            if (G.slot[s].used && G.slot[s].state == BK_STANDING) {
                G.slot[s].state = BK_COLLAPSING, G.slot[s].collapse_t = 0, G.slot[s].version++;
                if (log_level())
                    fprintf(stderr, "hulk: break: test: update %u (present %u): building %d collapses\n", G.updates,
                            SIM->frame, s);
            }
    }
}

/* -------------------------------------------------------------------------------------------- per update */
void hulk_wasm_break_update(int frame, float dt) {
    (void)frame;
    if (!G.on) return;
    G.updates++;
    test_knob();
    process_hits();
    for (int s = 0; s < BK_SLOTS; s++) {
        bk_slot* B = &G.slot[s];
        if (!B->used) continue;
        collapse_step(B, dt);
        if (B->bound && B->built != B->version) rebuild(B);
    }
    if (log_level() && G.updates % 300 == 0) {
        /* (the buildings' state: peers and rollbacks compare it) */
        uint32_t h = 2166136261u;
        for (int s = 0; s < BK_SLOTS; s++) {
            const bk_slot* B = &G.slot[s];
            if (!B->used) continue;
            const uint32_t* w = (const uint32_t*)B->removed;
            for (int i = 0; i < BK_MASKW; i++) h = (h ^ w[i]) * 16777619u;
            for (int i = 0; i < BK_NX * BK_NZ; i++) h = (h ^ B->rub[i]) * 16777619u;
            h = (h ^ (uint32_t)B->state ^ (uint32_t)B->nrep << 8) * 16777619u;
        }
        fprintf(stderr, "hulk: break: update %u (present %u): state %08x\n", G.updates, SIM->frame, h);
    }
    if (log_level() > 1 && G.updates % 300 == 0)
        fprintf(stderr, "hulk: break: update %u (present %u): %u box and %u segment queries, %u faces dropped, %u added\n",
                G.updates, SIM->frame, s_box_q, s_seg_q, s_dropped, s_added);
}

/* the setting (port_settings.c dev_break): off puts every room's own arrays back and forgets the buildings */
void hulk_wasm_break_apply(int value) {
    if (!value && G.on)
        for (int s = 0; s < BK_SLOTS; s++) {
            bk_slot* B = &G.slot[s];
            if (B->used && B->bound && ok(B->sd)) {
                *(uint32_t*)PTR(B->sd + SD_VERTS) = B->orig_verts;
                *(uint32_t*)PTR(B->sd + SD_FACES) = B->orig_faces;
            }
            B->used = B->bound = 0;
        }
    if (!value) {
        G.npending = 0;
        memset(G.seen, 0, sizeof G.seen);
        memset(G.checked, 0, sizeof G.checked);
    }
    G.on = value != 0;
}

/* ---------------------------------------------------------------------------------------- to the runner */
static uint32_t s_block[2 + BK_SLOTS * BK_REC_WORDS];
static uint32_t s_sent_hash, s_presents;
void hulk_wasm_break_flush(void) {
    uint32_t* w = s_block;
    uint32_t n = 2, nb = 0;
    for (int s = 0; s < BK_SLOTS; s++) {
        const bk_slot* B = &G.slot[s];
        if (!G.on || !B->used) continue;
        uint32_t* r = w + n;
        r[0] = (uint32_t)s | (uint32_t)B->state << 8 | (uint32_t)B->bound << 16;
        for (int k = 0; k < 3; k++) {
            memcpy(&r[2 + k], &B->g.o[k], 4);
            memcpy(&r[5 + k], &B->g.c[k], 4);
        }
        r[8] = (uint32_t)B->g.n[0] | (uint32_t)B->g.n[1] << 8 | (uint32_t)B->g.n[2] << 16;
        float prog = B->state == BK_RUBBLE ? 1.0f : B->state == BK_COLLAPSING ? B->collapse_t / 3.0f : 0.0f;
        memcpy(&r[9], &prog, 4);
        memcpy(&r[10], B->solid, 4 * BK_MASKW);
        memcpy(&r[10 + BK_MASKW], B->removed, 4 * BK_MASKW);
        memcpy(&r[10 + 2 * BK_MASKW], B->rub, BK_NX * BK_NZ);
        uint32_t h = 2166136261u;
        for (int i = 2; i < BK_REC_WORDS; i++) h = (h ^ r[i]) * 16777619u;
        r[1] = h ^ r[0];
        n += BK_REC_WORDS, nb++;
    }
    w[0] = n, w[1] = nb | (G.on ? 0x80000000u : 0u);       /* (on: the runner keeps the rooms' buffers) */
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
    if (h == s_sent_hash && ++s_presents % 120) return;
    if (!G.on && !nb && !s_sent_hash) return;
    s_sent_hash = G.on || nb ? h : 0;
    hulk_wasm_quality_apply(0x110, (int)gaddr(s_block));
}
