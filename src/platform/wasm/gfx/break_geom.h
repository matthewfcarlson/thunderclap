/* Breakable Buildings (wbreak1, D258 stage 1; docs/destructible-buildings.md): the cell grid shared by the module's
 * collision (gfx/breakable.c) and the runner's picture (run/app/breakable.cpp). Both sides cut a building's surfaces by
 * the same grid and drop a piece by the same rule, so the faces the Hulk can touch are the ones he sees.
 *
 * A building is a box of cells (origin o, cell sizes c, counts n) over its collision faces' bounds; a cell is solid
 * when most of it is inside the building, removed once its damage or the building's collapse took it. A surface piece
 * (a collision face or a render triangle cut to one cell) is dropped when any of four points along its normal (0.3 and
 * 0.8 of a cell, both sides: the rule needs no inside test) lands in a removed solid cell; ground pieces at the grid's
 * bottom (facing up or down) never are. When the building is rubble every piece goes.
 *
 * Header-only C (static inline), compiled into the module (wasm, IEEE floats: the same on every peer) and the runner. */
#ifndef HULK_BREAK_GEOM_H
#define HULK_BREAK_GEOM_H
#include <stdint.h>

#define BK_NX 16
#define BK_NY 24
#define BK_NZ 16
#define BK_CELLS (BK_NX * BK_NY * BK_NZ)
#define BK_MASKW ((BK_CELLS + 31) / 32)

/* the building's state */
enum { BK_STANDING = 0, BK_COLLAPSING = 1, BK_RUBBLE = 2 };

typedef struct {
    float o[3];         /* the grid's lowest corner (o[1] is the building's base, the street) */
    float c[3];         /* a cell's size along x, y, z */
    int32_t n[3];       /* cells along x, y, z */
} bk_grid;

static inline int bk_cell_of(const bk_grid* g, const float* p) {
    int i[3];
    for (int k = 0; k < 3; k++) {
        float f = (p[k] - g->o[k]) / g->c[k];
        if (!(f >= 0.0f) || f >= (float)g->n[k]) return -1;
        i[k] = (int)f;
        if (i[k] >= g->n[k]) i[k] = g->n[k] - 1;
    }
    return (i[2] * g->n[1] + i[1]) * g->n[0] + i[0];
}
static inline void bk_cell_xyz(const bk_grid* g, int cell, int* x, int* y, int* z) {
    *x = cell % g->n[0];
    *y = (cell / g->n[0]) % g->n[1];
    *z = cell / (g->n[0] * g->n[1]);
}
static inline int bk_cell_at(const bk_grid* g, int x, int y, int z) {
    if (x < 0 || y < 0 || z < 0 || x >= g->n[0] || y >= g->n[1] || z >= g->n[2]) return -1;
    return (z * g->n[1] + y) * g->n[0] + x;
}
static inline int bk_bit(const uint32_t* m, int i) { return i >= 0 && (m[i >> 5] >> (i & 31) & 1u); }
static inline void bk_set(uint32_t* m, int i) { m[i >> 5] |= 1u << (i & 31); }

/* the four sample cells of a piece (centroid ctr, unit normal nrm): -1 where outside the grid */
static inline void bk_samples(const bk_grid* g, const float* ctr, const float* nrm, int out[4]) {
    static const float k_at[4] = {0.3f, -0.3f, 0.8f, -0.8f};
    /* (a step of `at` cells along the normal: the cell's size along it) */
    float cs = g->c[0] * (nrm[0] < 0 ? -nrm[0] : nrm[0]) + g->c[1] * (nrm[1] < 0 ? -nrm[1] : nrm[1]) +
               g->c[2] * (nrm[2] < 0 ? -nrm[2] : nrm[2]);
    for (int s = 0; s < 4; s++) {
        float p[3];
        for (int k = 0; k < 3; k++) p[k] = ctr[k] + nrm[k] * cs * k_at[s];
        out[s] = bk_cell_of(g, p);
    }
}
/* a ground piece of the building's footprint (the street under it): never dropped */
static inline int bk_ground_piece(const bk_grid* g, const float* ctr, const float* nrm) {
    float ny = nrm[1] < 0 ? -nrm[1] : nrm[1];
    return ny > 0.7f && ctr[1] < g->o[1] + 0.15f * g->c[1];
}
/* the rule (see the header): solid and removed are the building's masks */
static inline int bk_piece_dropped(int state, const int samples[4], int ground, const uint32_t* solid,
                                   const uint32_t* removed) {
    if (ground) return 0;
    if (state == BK_RUBBLE) return 1;
    for (int s = 0; s < 4; s++)
        if (samples[s] >= 0 && bk_bit(solid, samples[s]) && bk_bit(removed, samples[s])) return 1;
    return 0;
}

/* A building's footprint (wbreak2, the building index, gfx/break_index.c): a bitmap of 1-unit columns in integer world
 * coordinates (x0, z0, w x h; bit (z - z0) * w + (x - x0)) and the ground and roof heights over it. A surface (a
 * collision face or a render triangle, by its centroid and unit normal) is the building's when the point half a unit
 * behind it lies in the footprint and the surface is above the street at the foot (up-facing surfaces 1.5 units above
 * it) and below the roof. The module (collision) and the runner (picture) decide by the same test. */
typedef struct {
    int32_t x0, z0, w, h;
    float ground, roof;
    const uint32_t* bits;
} bk_foot;
static inline int bk_foot_has(const bk_foot* f, float x, float z) {
    float fx = x - (float)f->x0, fz = z - (float)f->z0;
    if (!(fx >= 0.0f) || !(fz >= 0.0f) || fx >= (float)f->w || fz >= (float)f->h) return 0;
    int ix = (int)fx, iz = (int)fz;
    return bk_bit(f->bits, iz * f->w + ix);
}
static inline int bk_owns(const bk_foot* f, const float* ctr, const float* nrm) {
    float ny = nrm[1] < 0 ? -nrm[1] : nrm[1];
    if (ctr[1] < f->ground + (ny > 0.7f ? 1.5f : 0.25f) || ctr[1] > f->roof + 2.0f) return 0;
    return bk_foot_has(f, ctr[0] - 0.5f * nrm[0], ctr[2] - 0.5f * nrm[2]);
}

/* the rubble's height at grid corner (x, z) (0..n): the mean of the up to four columns around it (heights in
 * twentieths of a unit, one byte a column), so the pile tapers to the street at the footprint's edge */
static inline float bk_rubble_corner(const bk_grid* g, const uint8_t* rub, int x, int z) {
    float s = 0;
    for (int dz = -1; dz <= 0; dz++)
        for (int dx = -1; dx <= 0; dx++) {
            int cx = x + dx, cz = z + dz;
            if (cx >= 0 && cz >= 0 && cx < g->n[0] && cz < g->n[2]) s += (float)rub[cz * g->n[0] + cx];
        }
    return s * 0.25f * 0.05f;
}

/* The export block the module hands the runner at a present (gfx_quality 0x110, the block's module address; app.cpp
 * reads it): words
 *   0          the block's length in words
 *   1          the number of records (| 0x80000000 while the row is on)
 * then records of variable length:
 *   +0         the record's length in words
 *   +1         its key: the damage table entry (or, in HULK_BREAK_SHOW's records, the building's number) | the state << 16
 *              | 1 << 24 (one of its rooms is bound) | 0x80000000 (a show record: picture only, never broken)
 *   +2         the content hash (the runner rebuilds when it changes)
 *   +3..+5     o (float bits), +6..+8 c, +9 n[0] | n[1] << 8 | n[2] << 16, +10 the collapse's progress (0..1)
 *   +11..+15   the footprint: x0, z0, w | h << 16, ground and roof (float bits)
 *   +16..      BK_MASKW words solid, BK_MASKW words removed, BK_NX * BK_NZ / 4 words of rubble heights (bytes), then
 *              the footprint's bits ((w * h + 31) / 32 words) */
#define BK_SHOW 3               /* (a show record's state) */
#define BK_REC_SOLID 16
#define BK_REC_FIXED (BK_REC_SOLID + 2 * BK_MASKW + BK_NX * BK_NZ / 4)
#define BK_MAX_RECORDS 255

#endif
