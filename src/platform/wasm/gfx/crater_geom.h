/* Ground Craters (wcrater1, docs/destruction.md "Craters"): the shape shared by the module's collision (gfx/craters.c,
 * gfx/breakable.c's room copies) and the runner's picture (run/app/craters.cpp). Both sides cut every surface that
 * reaches a crater's square by the same world-aligned grid and move each piece's corners by the same offset, so the
 * bowl the Hulk stands in is the bowl he sees.
 *
 * A crater is a square of half side r (its outer radius) about the landing point (x, y, z): inside the radius the
 * ground sinks into a bowl (depth d at the centre, a paraboloid out to CR_BOWL r) and rises in a low rim (height h,
 * peaking about the bowl's edge), nothing at r and beyond. A corner's offset is the sum over the craters reaching it,
 * each weighted by the corner's height against the crater's ground (full within CR_BAND_IN, none past CR_BAND_OUT), so
 * walls and kerbs crossing a crater follow the bowl at their feet and keep their tops. Pieces outside every square keep
 * their corners: the square's edge is at the radius, where the offset is 0, so the cut leaves no seam.
 *
 * Header-only C (static inline), compiled into the module (wasm, IEEE floats: the same on every peer) and the runner. */
#ifndef HULK_CRATER_GEOM_H
#define HULK_CRATER_GEOM_H
#include <math.h>
#include <stdint.h>

#define CR_MAX 32               /* craters a session keeps (a ring: the oldest goes first) */
#define CR_BOWL 0.72f           /* the bowl's radius, a share of r */
#define CR_BAND_IN 0.6f         /* a corner this close to the crater's ground (y) moves fully ... */
#define CR_BAND_OUT 2.0f        /* ... and this far from it not at all */
#define CR_CELL 1.0f            /* the grid's cell (about; n cells a side) */
#define CR_NMIN 4
#define CR_NMAX 12

typedef struct {
    float x, y, z;              /* the landing point (the ground under the Hulk) */
    float r, d, h;              /* outer radius (the square's half side), depth, rim height */
} cr_crater;

static inline int cr_cells(const cr_crater* c) {
    int n = (int)ceilf(2.0f * c->r / CR_CELL);
    return n < CR_NMIN ? CR_NMIN : n > CR_NMAX ? CR_NMAX : n;
}
/* grid line k (0..n) along x (axis 0) or z (axis 2) */
static inline float cr_line(const cr_crater* c, int axis, int k) {
    float o = (axis == 0 ? c->x : c->z) - c->r;
    return o + 2.0f * c->r * (float)k / (float)cr_cells(c);
}
/* the square and the height band meet the box (lo, hi: x y z) */
static inline int cr_touches(const cr_crater* c, const float* lo, const float* hi) {
    return lo[0] < c->x + c->r && hi[0] > c->x - c->r && lo[2] < c->z + c->r && hi[2] > c->z - c->r &&
           lo[1] < c->y + CR_BAND_OUT && hi[1] > c->y - CR_BAND_OUT;
}
static inline int cr_inside(const cr_crater* c, const float* p) {
    return p[0] > c->x - c->r && p[0] < c->x + c->r && p[2] > c->z - c->r && p[2] < c->z + c->r &&
           p[1] < c->y + CR_BAND_OUT && p[1] > c->y - CR_BAND_OUT;
}
/* the offset (up) at horizontal distance dist from the centre, before the height weight */
static inline float cr_profile(const cr_crater* c, float dist) {
    if (!(c->r > 0.0f)) return 0.0f;
    float u = dist / c->r;
    if (u >= 1.0f) return 0.0f;
    float off = 0.0f;
    float b = u / CR_BOWL;
    if (b < 1.0f) off -= c->d * (1.0f - b * b);
    float t0 = CR_BOWL - 0.25f;                      /* the rim: 16 t^2 (1 - t)^2 over [t0, 1], peak at its middle */
    if (u > t0) {
        float t = (u - t0) / (1.0f - t0);
        off += c->h * 16.0f * t * t * (1.0f - t) * (1.0f - t);
    }
    return off;
}
static inline float cr_weight(const cr_crater* c, float y) {
    float a = fabsf(y - c->y);
    if (a <= CR_BAND_IN) return 1.0f;
    if (a >= CR_BAND_OUT) return 0.0f;
    return 1.0f - (a - CR_BAND_IN) / (CR_BAND_OUT - CR_BAND_IN);
}
/* a corner's offset from every crater of the list (n), clamped to the deepest crater's depth and a quarter more */
static inline float cr_offset(const cr_crater* cs, int n, const float* p) {
    float off = 0.0f, deep = 0.0f;
    for (int i = 0; i < n; i++) {
        const cr_crater* c = &cs[i];
        float dx = p[0] - c->x, dz = p[2] - c->z;
        if (fabsf(dx) >= c->r || fabsf(dz) >= c->r) continue;
        float w = cr_weight(c, p[1]);
        if (w <= 0.0f) continue;
        off += w * cr_profile(c, sqrtf(dx * dx + dz * dz));
        if (c->d > deep) deep = c->d;
    }
    float lim = -1.25f * deep;
    return off < lim ? lim : off;
}
/* how far a corner is into the craters' bowls, 0..1 (the picture's darkening) */
static inline float cr_depth_share(const cr_crater* cs, int n, const float* p) {
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        const cr_crater* c = &cs[i];
        float dx = p[0] - c->x, dz = p[2] - c->z;
        if (fabsf(dx) >= c->r || fabsf(dz) >= c->r) continue;
        float u = sqrtf(dx * dx + dz * dz) / c->r;
        float v = u < 1.0f ? (1.0f - u) * cr_weight(c, p[1]) : 0.0f;
        if (v > s) s = v;
    }
    return s;
}

/* the block the module hands the runner at each present (gfx_quality 0x113, its address): w[0] words, w[1] the craters
 * (bit 31: the row is on), w[2] a version (moves with every change), then per crater CR_REC words: id, then the six
 * floats of cr_crater */
#define CR_REC 7
#define CR_BLOCK_WORDS (3 + CR_MAX * CR_REC)

#endif
