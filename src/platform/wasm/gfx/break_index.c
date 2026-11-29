/* The building index (wbreak2, D258 stage 2a; break_index.h, docs/destructible-buildings.md §9).
 *
 * The city's buildings are regions of the rooms' collision meshes with no objects of their own, and a building can span
 * two rooms (each room's mesh is cut at the room's edge; collision edges never name a face of another room). This file
 * finds them per location from the location's whole collision, read from the player's rooms.rcf:
 *
 * 1. The catalog (once): every room file of rooms.rcf, its collision mesh (WorldCollisionObject 0x7010025 > 0x7010001 >
 *    the mesh 0x701000a: vertices 0x7000003, faces 0x7000006; loader FUN_003078a0), its face/vertex counts and the hash
 *    of its first vertices (the signature a loaded room's SharedData is matched by).
 * 2. A height map of the location (1-unit columns, heights in sixteenths): the highest non-wall surface over each column.
 * 3. The ground: a grey opening of the height map (min then max over an 81-unit square; uncovered columns don't pull it
 *    down), so anything narrower than 81 units standing above its surroundings is lifted off it.
 * 4. Building columns stand more than 4 units above the ground. They are joined into regions where neighbouring columns
 *    differ by less than a unit (a roof), then regions merge: one whose boundary touches another for at least half of its
 *    perimeter (a parapet ring, a roof inside it, a penthouse on a setback), a sliver (< 12 columns), or two whose shared
 *    boundary is a small step on average (< 1.25 units: one sloped roof). Row buildings, which share one side, stay apart.
 * 5. A region is a building when it is 16+ columns, 5+ units high, at most 128 x 128 units (the cell grid's reach), and
 *    walled: half its edge to the street drops at least 70% of its height in one column and most of its roof is flat (or
 *    nine tenths of its edge is a wall: domes). Hills, cliffs, embankments and bridges fail it; pits are never above the
 *    ground.
 * 6. Per building: its footprint, ground (lowest) and roof (highest), a cell grid over it (break_geom.h, ~3-unit cells,
 *    at most 16 x 24 x 16) whose solid cells are the columns under the roof, and the rooms holding its faces. Each
 *    collision face of each room is the building's by break_geom.h bk_owns (the point behind it in the footprint, above
 *    the street): the runner decides render triangles by the same test.
 *
 * Everything is computed in the module (wasm's IEEE arithmetic, integer heights, ordered sorts) from the disc's bytes,
 * so every machine and build gets the same index: buildings are numbered in the order the scan meets them, and the hash
 * of the whole index (grids, footprints, solid cells, rooms, face owners) is what co-op peers compare. It is host memory
 * (malloc: never snapshotted; a restore or a join finds the same index), computed at the first need; the height map's
 * scratch (8 bytes a column: 72 MB for the outskirts) is freed at once. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "break_index.h"

#ifdef BKI_TEST          /* (the native test harness: build/wbreak2) */
int32_t hio_open(const char* path, int32_t mode);
int32_t hio_read(int32_t fd, void* buf, uint32_t n, uint32_t off);
void hio_close(int32_t fd);
int ff_host_path(const char* game, char* out, size_t cap);
#else
#include "../host/hulk_host.h"
#include "../host/hulk_io.h"
#endif

static int bki_log(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_BREAK_LOG") ? atoi(getenv("HULK_BREAK_LOG")) : 0;
    return l;
}
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* ------------------------------------------------------------------------------------------------ the catalog */
#define MAX_ROOMS 1024
#define MAX_LOCS 32
static int s_fd = -2;
static int s_nrooms, s_nlocs;
static bki_room s_rooms[MAX_ROOMS];
static char s_locs[MAX_LOCS][40];

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static int pread_all(void* buf, uint32_t n, uint32_t off) { return hio_read(s_fd, buf, n, off) == (int32_t)n; }

/* the cement library's name hash (FUN_002673d0; tools/rcf.py rhash) */
static uint32_t rhash(const char* s) {
    uint32_t h = 0;
    for (; *s; s++) {
        int c = (signed char)*s;
        if (c < 0x61) c += 0x20;
        h = h * 31u + (uint32_t)c;
    }
    return h;
}

/* a p3d chunk's children: [pos, end) of the file at base */
typedef struct { uint32_t id, dsize, tsize, at; } chunk_t;
static int chunk_at(uint32_t at, chunk_t* c) {
    uint8_t h[12];
    if (!pread_all(h, 12, at)) return 0;
    c->id = rd32(h), c->dsize = rd32(h + 4), c->tsize = rd32(h + 8), c->at = at;
    return c->dsize >= 12 && c->tsize >= c->dsize;
}
static int find_child(uint32_t from, uint32_t end, uint32_t id, chunk_t* out) {
    chunk_t c;
    for (uint32_t at = from; at + 12 <= end && chunk_at(at, &c) && at + c.tsize <= end; at += c.tsize)
        if (c.id == id) { *out = c; return 1; }
    return 0;
}

/* a room file's collision mesh: the 0x701000a chunk (first of its WorldCollisionObject) */
static int room_mesh(uint32_t off, uint32_t size, chunk_t* mesh) {
    uint8_t h[12];
    if (!pread_all(h, 12, off) || memcmp(h, "P3D\xff", 4)) return 0;
    uint32_t end = off + (rd32(h + 8) < size ? rd32(h + 8) : size);
    chunk_t w, o;
    if (!find_child(off + rd32(h + 4), end, 0x7010025u, &w)) return 0;
    if (!find_child(w.at + w.dsize, w.at + w.tsize, 0x7010001u, &o)) return 0;
    return find_child(o.at + o.dsize, o.at + o.tsize, 0x701000au, mesh);
}

int bki_catalog(void) {
    if (s_fd != -2) return s_nrooms;
    char path[1024];
    s_fd = ff_host_path("D:\\rooms.rcf", path, sizeof path) ? hio_open(path, 0) : -1;
    if (s_fd < 0) {
        fprintf(stderr, "hulk: break: no rooms.rcf: no building index\n");
        return 0;
    }
    double t0 = now_ms();
    uint8_t hdr[0x3c];
    if (!pread_all(hdr, sizeof hdr, 0) || memcmp(hdr, "ATG CORE CEMENT LIBRARY", 23)) return 0;
    /* (at 0x20: version, directory offset and size, name table offset and size, reserved, count) */
    uint32_t dir_off = rd32(hdr + 0x24), names_off = rd32(hdr + 0x2c), names_size = rd32(hdr + 0x30);
    uint32_t count = rd32(hdr + 0x38);
    if (!count || count > 65536 || names_size > (64u << 20)) return 0;
    uint8_t* dir = malloc(12u * count);
    uint8_t* nt = malloc(names_size);
    if (!dir || !nt || !pread_all(dir, 12u * count, dir_off) || !pread_all(nt, names_size, names_off)) {
        free(dir), free(nt);
        return 0;
    }
    uint32_t p = 8;
    for (uint32_t i = 0; i < count && p + 16 <= names_size; i++) {
        uint32_t n = rd32(nt + p + 12);
        p += 16;
        if (p + n > names_size || !n) break;
        char name[256];
        uint32_t len = n - 1 < 255 ? n - 1 : 255;
        memcpy(name, nt + p, len), name[len] = 0;
        p += n + 3;
        static const char pre[] = "art\\locations\\";
        size_t L = strlen(name);
        if (strncmp(name, pre, sizeof pre - 1) || L < 5 || strcmp(name + L - 4, ".p3d")) continue;
        const char* loc = name + sizeof pre - 1;
        const char* sl = strchr(loc, '\\');
        if (!sl || sl - loc >= 39) continue;
        uint32_t h = rhash(name), off = 0, size = 0;
        int found = 0;
        for (uint32_t k = 0; k < count && !found; k++)
            if (rd32(dir + 12 * k) == h) off = rd32(dir + 12 * k + 4), size = rd32(dir + 12 * k + 8), found = 1;
        chunk_t mesh, vc;
        if (!found || !room_mesh(off, size, &mesh)) continue;
        if (!find_child(mesh.at + mesh.dsize, mesh.at + mesh.tsize, 0x7000003u, &vc)) continue;
        chunk_t fc;
        if (!find_child(mesh.at + mesh.dsize, mesh.at + mesh.tsize, 0x7000006u, &fc)) continue;
        uint8_t vb[4 + 96];
        uint32_t nf = 0;
        if (!pread_all(vb, 4, vc.at + 12) || !pread_all(&nf, 4, fc.at + 12)) continue;
        uint32_t nv = rd32(vb), words = nv * 3 < 24 ? nv * 3 : 24;
        if (!pread_all(vb + 4, 4 * words, vc.at + 12 + 4)) continue;
        uint32_t sig = 2166136261u;
        for (uint32_t k = 0; k < words; k++) sig = (sig ^ rd32(vb + 4 + 4 * k)) * 16777619u;
        if (s_nrooms >= MAX_ROOMS) break;
        int li = -1;
        for (int k = 0; k < s_nlocs; k++)
            if (!strncmp(s_locs[k], loc, (size_t)(sl - loc)) && !s_locs[k][sl - loc]) li = k;
        if (li < 0) {
            if (s_nlocs >= MAX_LOCS) continue;
            li = s_nlocs++;
            memcpy(s_locs[li], loc, (size_t)(sl - loc)), s_locs[li][sl - loc] = 0;
        }
        bki_room* R = &s_rooms[s_nrooms++];
        R->loc = (int16_t)li, R->nf = (uint16_t)nf, R->nv = (uint16_t)nv, R->sig1 = sig;
        R->off = mesh.at, R->size = mesh.tsize;
        uint8_t mh[36];
        if (pread_all(mh, 36, mesh.at + 12)) memcpy(R->lo, mh + 12, 12), memcpy(R->hi, mh + 24, 12);
        const char* base = strrchr(name, '\\') + 1;
        size_t bl = strlen(base) - 4;
        if (bl > sizeof R->name - 1) bl = sizeof R->name - 1;
        memcpy(R->name, base, bl), R->name[bl] = 0;
    }
    free(dir), free(nt);
    /* rooms are grouped by location in the archive's order; number them within it */
    for (int i = 0; i < s_nrooms; i++) {
        int k = 0;
        for (int j = 0; j < i; j++) k += s_rooms[j].loc == s_rooms[i].loc;
        s_rooms[i].local = (uint16_t)k;
    }
    if (bki_log())
        fprintf(stderr, "hulk: break: catalog: %d room meshes of %d locations in %.0f ms\n", s_nrooms, s_nlocs,
                now_ms() - t0);
    fflush(stderr);
    return s_nrooms;
}
const bki_room* bki_room_at(int i) { return i >= 0 && i < s_nrooms ? &s_rooms[i] : 0; }
const char* bki_loc_name(int loc) { return loc >= 0 && loc < s_nlocs ? s_locs[loc] : "?"; }
/* the building's room whose bounds hold (px, pz) (x/z, the first in the building's list), else its first room: where
 * the collision of a cell of a building over two rooms goes (one room's mesh only) */
int bki_home_room(const bki_index* x, const bki_building* b, float px, float pz) {
    if (!b->nrooms) return -1;
    for (int i = 0; i < b->nrooms; i++) {
        const bki_room* R = &s_rooms[x->pool[b->room_off + i]];
        if (px >= R->lo[0] && px < R->hi[0] && pz >= R->lo[2] && pz < R->hi[2]) return (int)x->pool[b->room_off + i];
    }
    return (int)x->pool[b->room_off];
}
int bki_find_room(uint32_t nf, uint32_t nv, uint32_t sig1, int loc) {
    if (bki_catalog() <= 0) return -1;
    for (int i = 0; i < s_nrooms; i++)
        if (s_rooms[i].nf == nf && s_rooms[i].nv == nv && s_rooms[i].sig1 == sig1 && (loc < 0 || s_rooms[i].loc == loc))
            return i;
    return -1;
}
int bki_loc_find(const char* name) {
    if (bki_catalog() <= 0) return -1;
    for (int i = 0; i < s_nlocs; i++)
        if (!strcmp(s_locs[i], name)) return i;
    return -1;
}

/* a room's mesh: vertices (float3) and faces (three vertex indices), malloc'd */
static int read_mesh(const bki_room* R, float** vout, uint16_t** fout) {
    *vout = 0, *fout = 0;
    chunk_t vc, fc;
    uint32_t end = R->off + R->size;
    chunk_t m;
    if (!chunk_at(R->off, &m)) return 0;
    if (!find_child(R->off + m.dsize, end, 0x7000003u, &vc) || !find_child(R->off + m.dsize, end, 0x7000006u, &fc))
        return 0;
    float* v = malloc(12u * R->nv + 4);
    uint8_t* fr = malloc(8u * R->nf + 4);
    uint16_t* f = malloc(6u * R->nf + 4);
    if (!v || !fr || !f || !pread_all(v, 12u * R->nv, vc.at + 12 + 4) ||
        !pread_all(fr, 8u * R->nf, fc.at + 12 + 4)) {
        free(v), free(fr), free(f);
        return 0;
    }
    for (uint32_t i = 0; i < R->nf; i++)
        for (int k = 0; k < 3; k++) {
            uint16_t x;
            memcpy(&x, fr + 8 * i + 2 * k, 2);
            f[3 * i + k] = x < R->nv ? x : 0;
        }
    free(fr);
    *vout = v, *fout = f;
    return 1;
}

/* ------------------------------------------------------------------------------------------- the height map */
#define HNONE (-32768)
#define HMAX 32767
static int16_t qh(float y) {
    float q = floorf(y * 16.0f + 0.5f);
    return (int16_t)(q < -32000.0f ? -32000.0f : q > 32000.0f ? 32000.0f : q);
}
/* min (op 0) / max (op 1) over a window of radius r along a line of n values (stride s), in place (van Herk) */
static void window_line(int16_t* a, int n, int s, int r, int op, int16_t* pad, int16_t* g, int16_t* h) {
    int k = 2 * r + 1, m = n + 2 * r;
    int16_t id = op ? (int16_t)HNONE : (int16_t)HMAX;
    for (int i = 0; i < m; i++) pad[i] = (i < r || i >= r + n) ? id : a[(i - r) * s];
    for (int i = 0; i < m; i++) {
        int16_t v = pad[i];
        g[i] = (i % k == 0) ? v : (op ? (g[i - 1] > v ? g[i - 1] : v) : (g[i - 1] < v ? g[i - 1] : v));
    }
    for (int i = m - 1; i >= 0; i--) {
        int16_t v = pad[i];
        h[i] = (i == m - 1 || (i + 1) % k == 0) ? v : (op ? (h[i + 1] > v ? h[i + 1] : v) : (h[i + 1] < v ? h[i + 1] : v));
    }
    for (int i = 0; i < n; i++) {
        int16_t x = h[i], y = g[i + 2 * r];
        a[i * s] = op ? (x > y ? x : y) : (x < y ? x : y);
    }
}
static void window2d(int16_t* a, int W, int H, int r, int op) {
    int L = (W > H ? W : H) + 2 * r + 2;
    int16_t* pad = malloc(2u * (uint32_t)L * 3u);
    int16_t *g = pad + L, *h = pad + 2 * L;
    for (int z = 0; z < H; z++) window_line(a + (size_t)z * W, W, 1, r, op, pad, g, h);
    for (int x = 0; x < W; x++) window_line(a + x, H, W, r, op, pad, g, h);
    free(pad);
}

typedef struct { int32_t a, b; uint32_t cnt, ss; } pair_t;
static int pair_cmp(const void* x, const void* y) {
    const pair_t *p = x, *q = y;
    if (p->a != q->a) return p->a < q->a ? -1 : 1;
    if (p->b != q->b) return p->b < q->b ? -1 : 1;
    return 0;
}
typedef struct { float fa; int32_t a, b; } cand_t;
static int cand_cmp(const void* x, const void* y) {
    const cand_t *p = x, *q = y;
    if (p->fa != q->fa) return p->fa > q->fa ? -1 : 1;
    if (p->a != q->a) return p->a < q->a ? -1 : 1;
    return p->b < q->b ? -1 : p->b > q->b;
}
static int32_t uf_find(int32_t* par, int32_t x) {
    while (par[x] != x) par[x] = par[par[x]], x = par[x];
    return x;
}
/* sort then sum equal (a, b) entries in place: the new count */
static size_t pairs_merge(pair_t* p, size_t n) {
    if (!n) return 0;
    qsort(p, n, sizeof *p, pair_cmp);
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (m && p[m - 1].a == p[i].a && p[m - 1].b == p[i].b) p[m - 1].cnt += p[i].cnt, p[m - 1].ss += p[i].ss;
        else p[m++] = p[i];
    }
    return m;
}

static uint32_t fnv(uint32_t h, const void* p, size_t n) {
    const uint8_t* b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}

/* ------------------------------------------------------------------------------------------------- the index */
#define NIX 4                    /* (locations kept: downtown's day, dusk and night, and one more) */
static bki_index s_ix[NIX];
static int s_ix_init, s_ix_age[NIX], s_ix_clock;

static void index_free(bki_index* x) {
    if (x->owner)
        for (int i = 0; i < x->nrooms; i++) free(x->owner[i]);
    free(x->owner), free(x->b), free(x->pool);
    memset(x, 0, sizeof *x);
    x->loc = -1;
}

static int build(int loc, bki_index* X) {
    double t0 = now_ms();
    X->loc = loc;
    X->room0 = -1;
    for (int i = 0; i < s_nrooms; i++)
        if (s_rooms[i].loc == loc) {
            if (X->room0 < 0) X->room0 = i;
            X->nrooms = i - X->room0 + 1;
        }
    if (X->room0 < 0) return 0;
    int nr = X->nrooms;
    float** V = calloc((size_t)nr, sizeof *V);
    uint16_t** F = calloc((size_t)nr, sizeof *F);
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int r = 0; r < nr; r++) {
        const bki_room* R = &s_rooms[X->room0 + r];
        if (R->loc != loc || !read_mesh(R, &V[r], &F[r])) continue;
        for (uint32_t i = 0; i < R->nv; i++)
            for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], V[r][3 * i + k]), hi[k] = fmaxf(hi[k], V[r][3 * i + k]);
    }
    if (!(hi[0] >= lo[0])) {
        free(V), free(F);
        return 0;
    }
    int hx0 = (int)floorf(lo[0]) - 1, hz0 = (int)floorf(lo[2]) - 1;
    int W = (int)ceilf(hi[0]) - hx0 + 2, H = (int)ceilf(hi[2]) - hz0 + 2;
    size_t N = (size_t)W * (size_t)H;
    int16_t* top = malloc(2 * N);
    int16_t* gr = malloc(2 * N);
    int32_t* lab = malloc(4 * N);
    if (!top || !gr || !lab) {
        fprintf(stderr, "hulk: break: index: no memory for %d x %d columns\n", W, H);
        free(top), free(gr), free(lab), free(V), free(F);
        return 0;
    }
    for (size_t i = 0; i < N; i++) top[i] = HNONE;
    /* the highest non-wall surface over each column's centre */
    for (int r = 0; r < nr; r++) {
        if (!V[r]) continue;
        const bki_room* R = &s_rooms[X->room0 + r];
        for (uint32_t i = 0; i < R->nf; i++) {
            const float* p0 = &V[r][3 * F[r][3 * i]];
            const float* p1 = &V[r][3 * F[r][3 * i + 1]];
            const float* p2 = &V[r][3 * F[r][3 * i + 2]];
            float e1[3], e2[3], n[3];
            for (int k = 0; k < 3; k++) e1[k] = p0[k] - p1[k], e2[k] = p0[k] - p2[k];
            n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
            float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (!(l > 1e-9f)) continue;
            for (int k = 0; k < 3; k++) n[k] /= l;
            if (fabsf(n[1]) <= 0.2f) continue;
            int x0 = (int)floorf(fminf(p0[0], fminf(p1[0], p2[0]))) - hx0, x1 = (int)ceilf(fmaxf(p0[0], fmaxf(p1[0], p2[0]))) - hx0;
            int z0 = (int)floorf(fminf(p0[2], fminf(p1[2], p2[2]))) - hz0, z1 = (int)ceilf(fmaxf(p0[2], fmaxf(p1[2], p2[2]))) - hz0;
            if (x0 < 0) x0 = 0;
            if (z0 < 0) z0 = 0;
            if (x1 > W - 1) x1 = W - 1;
            if (z1 > H - 1) z1 = H - 1;
            for (int z = z0; z <= z1; z++)
                for (int x = x0; x <= x1; x++) {
                    float X0 = (float)(hx0 + x) + 0.5f, Z0 = (float)(hz0 + z) + 0.5f;
                    float s0 = (p1[0] - p0[0]) * (Z0 - p0[2]) - (p1[2] - p0[2]) * (X0 - p0[0]);
                    float s1 = (p2[0] - p1[0]) * (Z0 - p1[2]) - (p2[2] - p1[2]) * (X0 - p1[0]);
                    float s2 = (p0[0] - p2[0]) * (Z0 - p2[2]) - (p0[2] - p2[2]) * (X0 - p2[0]);
                    if (!((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0))) continue;
                    float y = p0[1] - (n[0] * (X0 - p0[0]) + n[2] * (Z0 - p0[2])) / n[1];
                    int16_t q = qh(y);
                    size_t at = (size_t)z * W + x;
                    if (q > top[at]) top[at] = q;
                }
        }
    }
    /* the ground: the opening (uncovered columns count as high for the min) */
    for (size_t i = 0; i < N; i++) gr[i] = top[i] == HNONE ? (int16_t)HMAX : top[i];
    window2d(gr, W, H, 40, 0);
    window2d(gr, W, H, 40, 1);
    for (size_t i = 0; i < N; i++)
        if (top[i] != HNONE && gr[i] > top[i]) gr[i] = top[i];
#define BLD(i) (top[i] != HNONE && (int)top[i] - (int)gr[i] > 64)
    /* regions: building columns joined where neighbours differ by less than a unit */
    for (size_t i = 0; i < N; i++) lab[i] = -1;
    int32_t* q = malloc(4 * N);
    int32_t nl = 0;
    static const int dx4[4] = {1, -1, 0, 0}, dz4[4] = {0, 0, 1, -1};
    for (size_t s = 0; s < N; s++) {
        if (lab[s] >= 0 || !BLD(s)) continue;
        size_t qh_ = 0, qt = 0;
        q[qt++] = (int32_t)s, lab[s] = nl;
        while (qh_ < qt) {
            int32_t c = q[qh_++];
            int x = c % W, z = c / W;
            for (int d = 0; d < 4; d++) {
                int xx = x + dx4[d], zz = z + dz4[d];
                if (xx < 0 || zz < 0 || xx >= W || zz >= H) continue;
                size_t e = (size_t)zz * W + xx;
                if (lab[e] >= 0 || !BLD(e) || abs((int)top[e] - (int)top[c]) >= 16) continue;
                lab[e] = nl, q[qt++] = (int32_t)e;
            }
        }
        nl++;
    }
    free(q);
    /* edges: per region its perimeter, its edge to the street (pn) and the walls on it; pairs between regions */
    uint32_t* per = calloc((size_t)nl + 1, 4);
    uint32_t* pn = calloc((size_t)nl + 1, 4);
    uint32_t* wall = calloc((size_t)nl + 1, 4);
    uint32_t* size = calloc((size_t)nl + 1, 4);
    uint32_t* flat = calloc((size_t)nl + 1, 4);
    size_t npairs = 0, cap = 1 << 16;
    pair_t* pairs = malloc(cap * sizeof *pairs);
    for (size_t c = 0; c < N; c++) {
        int32_t a = lab[c];
        if (a < 0) continue;
        size[a]++;
        int x = (int)(c % W), z = (int)(c / W), gmax = 0;
        for (int d = 0; d < 4; d++) {
            int xx = x + dx4[d], zz = z + dz4[d];
            int inb = xx >= 0 && zz >= 0 && xx < W && zz < H;
            size_t e = inb ? (size_t)zz * W + xx : 0;
            int32_t b = inb ? lab[e] : -1;
            int tb = inb && top[e] != HNONE ? top[e] : -32000;
            int step = abs((int)top[c] - tb);
            if (b == a) {
                if (step > gmax) gmax = step;
                continue;
            }
            per[a]++;
            if (b < 0) {
                pn[a]++;
                int h = (int)top[c] - (int)gr[c], drop = (int)top[c] - tb;
                if (drop > 48 && 10 * drop > 7 * h) wall[a]++;
            } else {
                if (npairs == cap) cap *= 2, pairs = realloc(pairs, cap * sizeof *pairs);
                pairs[npairs].a = a, pairs[npairs].b = b, pairs[npairs].cnt = 1;
                pairs[npairs].ss = (uint32_t)(step < 160 ? step : 160);
                npairs++;
            }
        }
        if (gmax <= 5) flat[a]++;
    }
    npairs = pairs_merge(pairs, npairs);
    /* merging */
    int32_t* par = malloc(4 * ((size_t)nl + 1));
    for (int32_t i = 0; i < nl; i++) par[i] = i;
    uint32_t* P = calloc((size_t)nl + 1, 4);
    uint32_t* S = calloc((size_t)nl + 1, 4);
    pair_t* rp = malloc((npairs + 1) * sizeof *rp);
    cand_t* cd = malloc((npairs + 1) * sizeof *cd);
    int iters = 0;
    for (int changed = 1; changed && iters < 20; iters++) {
        changed = 0;
        memset(P, 0, 4 * ((size_t)nl + 1)), memset(S, 0, 4 * ((size_t)nl + 1));
        for (int32_t i = 0; i < nl; i++) {
            int32_t r = uf_find(par, i);
            P[r] += pn[i], S[r] += size[i];
        }
        size_t m = 0;
        for (size_t i = 0; i < npairs; i++) {
            int32_t a = uf_find(par, pairs[i].a), b = uf_find(par, pairs[i].b);
            if (a == b) continue;
            P[a] += pairs[i].cnt;
            rp[m] = pairs[i], rp[m].a = a, rp[m].b = b, m++;
        }
        m = pairs_merge(rp, m);
        size_t nc = 0;
        for (size_t i = 0; i < m; i++) {
            float fa = P[rp[i].a] ? (float)rp[i].cnt / (float)P[rp[i].a] : 0.0f;
            if (fa >= 0.5f || S[rp[i].a] < 12 || (rp[i].cnt >= 3 && (float)rp[i].ss < 20.0f * (float)rp[i].cnt))
                cd[nc].fa = fa, cd[nc].a = rp[i].a, cd[nc].b = rp[i].b, nc++;
        }
        qsort(cd, nc, sizeof *cd, cand_cmp);
        for (size_t i = 0; i < nc; i++) {
            int32_t a = cd[i].a, b = uf_find(par, cd[i].b);
            if (uf_find(par, a) == a && a != b) par[a] = b, changed = 1;
        }
    }
    free(rp), free(cd);
    /* the regions' totals */
    for (int32_t i = 0; i < nl; i++) P[i] = S[i] = 0;
    uint32_t *Wl = calloc((size_t)nl + 1, 4), *Pn = calloc((size_t)nl + 1, 4), *Fl = calloc((size_t)nl + 1, 4);
    int32_t* hmax = malloc(4 * ((size_t)nl + 1));
    int32_t* bb = malloc(16 * ((size_t)nl + 1));        /* x0 z0 x1 z1 */
    for (int32_t i = 0; i < nl; i++) hmax[i] = -1, bb[4 * i] = bb[4 * i + 1] = 1 << 30, bb[4 * i + 2] = bb[4 * i + 3] = -1;
    for (int32_t i = 0; i < nl; i++) {
        int32_t r = uf_find(par, i);
        Wl[r] += wall[i], Pn[r] += pn[i], Fl[r] += flat[i], S[r] += size[i];
    }
    for (size_t c = 0; c < N; c++)
        if (lab[c] >= 0) lab[c] = uf_find(par, lab[c]);
    uint32_t* Pe = calloc((size_t)nl + 1, 4);            /* the final perimeters */
    for (size_t c = 0; c < N; c++) {
        if (lab[c] < 0) continue;
        int32_t r = lab[c];
        for (int d = 0; d < 4; d++) {
            int xx = (int)(c % W) + dx4[d], zz = (int)(c / W) + dz4[d];
            Pe[r] += xx < 0 || zz < 0 || xx >= W || zz >= H || lab[(size_t)zz * W + xx] != r;
        }
        int h = (int)top[c] - (int)gr[c], x = (int)(c % W), z = (int)(c / W);
        if (h > hmax[r]) hmax[r] = h;
        if (x < bb[4 * r]) bb[4 * r] = x;
        if (z < bb[4 * r + 1]) bb[4 * r + 1] = z;
        if (x > bb[4 * r + 2]) bb[4 * r + 2] = x;
        if (z > bb[4 * r + 3]) bb[4 * r + 3] = z;
    }
    /* the buildings, in scan order */
    int32_t* bid = malloc(4 * ((size_t)nl + 1));
    for (int32_t i = 0; i < nl; i++) bid[i] = -2;
    int nb = 0;
    for (size_t c = 0; c < N; c++) {
        int32_t r = lab[c];
        if (r < 0 || bid[r] != -2) continue;
        int bw = bb[4 * r + 2] - bb[4 * r] + 1, bh = bb[4 * r + 3] - bb[4 * r + 1] + 1;
        int keep = S[r] >= 16 && hmax[r] >= 80 && bw >= 4 && bh >= 4 && bw <= 128 && bh <= 128 &&
                   ((2 * Wl[r] >= Pn[r] && 10 * Fl[r] >= 6 * S[r]) || 100 * Wl[r] >= 85 * Pn[r]) &&
                   (uint64_t)Pe[r] * Pe[r] <= 50ull * S[r] && 4 * S[r] >= (uint32_t)(bw * bh);
        bid[r] = keep && nb < 0xfff0 ? nb++ : -1;
    }
    /* per building: footprint, ground, roof, grid, solid cells */
    X->nb = nb;
    X->b = calloc((size_t)nb + 1, sizeof *X->b);
    size_t pool_n = 0, pool_cap = 1 << 16;
    X->pool = malloc(4 * pool_cap);
    int32_t* gmin = malloc(4 * ((size_t)nb + 1));
    int32_t* rmax = malloc(4 * ((size_t)nb + 1));
    int32_t* broot = malloc(4 * ((size_t)nb + 1));
    uint32_t* foff = malloc(4 * ((size_t)nb + 1));       /* (footprints' pool offsets: the pool moves as it grows) */
    for (int i = 0; i < nb; i++) gmin[i] = 1 << 30, rmax[i] = -(1 << 30);
    for (int32_t r = 0; r < nl; r++)
        if (bid[r] >= 0) broot[bid[r]] = r;
    for (size_t c = 0; c < N; c++) {
        if (lab[c] < 0 || bid[lab[c]] < 0) continue;
        int k = bid[lab[c]];
        if (gr[c] < gmin[k]) gmin[k] = gr[c];
        if (top[c] > rmax[k]) rmax[k] = top[c];
    }
#define POOL_NEED(n) do { while (pool_n + (n) > pool_cap) pool_cap *= 2; X->pool = realloc(X->pool, 4 * pool_cap); } while (0)
    static const int maxn[3] = {BK_NX, BK_NY, BK_NZ};
    for (int k = 0; k < nb; k++) {
        bki_building* B = &X->b[k];
        int32_t r = broot[k];
        int bx = bb[4 * r], bz = bb[4 * r + 1], bw = bb[4 * r + 2] - bx + 1, bh = bb[4 * r + 3] - bz + 1;
        B->f.x0 = hx0 + bx, B->f.z0 = hz0 + bz, B->f.w = bw, B->f.h = bh;
        B->f.ground = (float)gmin[k] / 16.0f, B->f.roof = (float)rmax[k] / 16.0f;
        uint32_t fw = ((uint32_t)(bw * bh) + 31) / 32;
        POOL_NEED(fw);
        uint32_t fo = (uint32_t)pool_n;
        memset(X->pool + fo, 0, 4 * fw);
        for (int z = 0; z < bh; z++)
            for (int x = 0; x < bw; x++)
                if (lab[(size_t)(bz + z) * W + bx + x] == r) bk_set(X->pool + fo, z * bw + x);
        pool_n += fw;
        foff[k] = fo;
        float ext[3] = {(float)bw, B->f.roof - B->f.ground, (float)bh};
        if (ext[1] < 1.0f) ext[1] = 1.0f;
        float org[3] = {(float)B->f.x0, B->f.ground, (float)B->f.z0};
        for (int a = 0; a < 3; a++) {
            int n = (int)ceilf(ext[a] / 3.0f);
            B->g.n[a] = n < 1 ? 1 : n > maxn[a] ? maxn[a] : n;
            B->g.c[a] = ext[a] / (float)B->g.n[a];
            B->g.o[a] = org[a];
        }
        int ncell = B->g.n[0] * B->g.n[1] * B->g.n[2], sw = (ncell + 31) / 32;
        POOL_NEED((size_t)sw);
        B->solid_off = (uint32_t)pool_n;
        uint32_t* sol = X->pool + pool_n;
        memset(sol, 0, 4u * (uint32_t)sw);
        pool_n += (size_t)sw;
        static uint16_t ncol[BK_NX * BK_NZ], nin[BK_CELLS];
        memset(ncol, 0, sizeof ncol), memset(nin, 0, sizeof nin);
        for (int z = 0; z < bh; z++)
            for (int x = 0; x < bw; x++) {
                int gx = (int)(((float)x + 0.5f) / B->g.c[0]), gz = (int)(((float)z + 0.5f) / B->g.c[2]);
                if (gx >= B->g.n[0]) gx = B->g.n[0] - 1;
                if (gz >= B->g.n[2]) gz = B->g.n[2] - 1;
                ncol[gz * B->g.n[0] + gx]++;
                size_t c = (size_t)(bz + z) * W + bx + x;
                if (lab[c] != r) continue;
                float t = (float)top[c] / 16.0f;
                for (int gy = 0; gy < B->g.n[1]; gy++)
                    if (t > B->f.ground + B->g.c[1] * ((float)gy + 0.5f)) nin[(gz * B->g.n[1] + gy) * B->g.n[0] + gx]++;
            }
        for (int gz = 0; gz < B->g.n[2]; gz++)
            for (int gy = 0; gy < B->g.n[1]; gy++)
                for (int gx = 0; gx < B->g.n[0]; gx++) {
                    int n = ncol[gz * B->g.n[0] + gx], c = bk_cell_at(&B->g, gx, gy, gz);
                    if (n && 2 * nin[c] >= n) bk_set(sol, c);
                }
    }
    for (int k = 0; k < nb; k++) X->b[k].f.bits = X->pool + foff[k];
    /* the faces' owners and the buildings' rooms */
    X->owner = calloc((size_t)nr, sizeof *X->owner);
    uint8_t* inroom = calloc((size_t)nb * (size_t)nr + 1, 1);
    for (int r = 0; r < nr; r++) {
        const bki_room* R = &s_rooms[X->room0 + r];
        X->owner[r] = malloc(2u * R->nf + 2);
        for (uint32_t i = 0; i < R->nf; i++) X->owner[r][i] = BKI_NONE;
        if (!V[r]) continue;
        for (uint32_t i = 0; i < R->nf; i++) {
            const float* p[3] = {&V[r][3 * F[r][3 * i]], &V[r][3 * F[r][3 * i + 1]], &V[r][3 * F[r][3 * i + 2]]};
            float e1[3], e2[3], n[3], ctr[3];
            for (int k = 0; k < 3; k++) e1[k] = p[0][k] - p[1][k], e2[k] = p[0][k] - p[2][k];
            n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
            float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (!(l > 1e-9f)) continue;
            for (int k = 0; k < 3; k++) n[k] /= l, ctr[k] = (p[0][k] + p[1][k] + p[2][k]) / 3.0f;
            float bx = ctr[0] - 0.5f * n[0], bz = ctr[2] - 0.5f * n[2];
            int ix = (int)floorf(bx) - hx0, iz = (int)floorf(bz) - hz0;
            if (ix < 0 || iz < 0 || ix >= W || iz >= H) continue;
            int32_t rr = lab[(size_t)iz * W + ix];
            if (rr < 0 || bid[rr] < 0) continue;
            int k = bid[rr];
            if (!bk_owns(&X->b[k].f, ctr, n)) continue;
            X->owner[r][i] = (uint16_t)k;
            X->b[k].nfaces++;
            inroom[(size_t)k * nr + r] = 1;
        }
    }
    for (int k = 0; k < nb; k++) {
        bki_building* B = &X->b[k];
        int n = 0;
        for (int r = 0; r < nr; r++) n += inroom[(size_t)k * nr + r];
        POOL_NEED((size_t)n + 1);
        B->room_off = (uint32_t)pool_n;
        B->nrooms = (uint16_t)n;
        for (int r = 0; r < nr; r++)
            if (inroom[(size_t)k * nr + r]) X->pool[pool_n++] = (uint32_t)(X->room0 + r);
    }
    for (int k = 0; k < nb; k++) X->b[k].f.bits = X->pool + foff[k];
    /* the hash */
    uint32_t h = 2166136261u;
    h = fnv(h, &nb, 4);
    for (int k = 0; k < nb; k++) {
        bki_building* B = &X->b[k];
        uint32_t bh = 2166136261u;
        bh = fnv(bh, &B->g, sizeof B->g);
        int32_t fwords[4] = {B->f.x0, B->f.z0, B->f.w, B->f.h};
        bh = fnv(bh, fwords, sizeof fwords);
        bh = fnv(bh, &B->f.ground, 4), bh = fnv(bh, &B->f.roof, 4);
        bh = fnv(bh, B->f.bits, 4u * (((uint32_t)(B->f.w * B->f.h) + 31) / 32));
        bh = fnv(bh, X->pool + B->solid_off, 4u * (uint32_t)((B->g.n[0] * B->g.n[1] * B->g.n[2] + 31) / 32));
        bh = fnv(bh, X->pool + B->room_off, 4u * B->nrooms);
        B->hash = bh;
        h = fnv(h, &bh, 4);
    }
    for (int r = 0; r < nr; r++) h = fnv(h, X->owner[r], 2u * s_rooms[X->room0 + r].nf);
    X->hash = h;
    int owned = 0, spans = 0;
    for (int k = 0; k < nb; k++) owned += X->b[k].nfaces, spans += X->b[k].nrooms > 1;
    free(inroom), free(Pe), free(foff), free(gmin), free(rmax), free(broot), free(bid), free(Wl), free(Pn), free(Fl), free(hmax), free(bb);
    free(P), free(S), free(par), free(pairs), free(per), free(pn), free(wall), free(size), free(flat);
    free(top), free(gr), free(lab);
    for (int r = 0; r < nr; r++) free(V[r]), free(F[r]);
    free(V), free(F);
    X->ms = now_ms() - t0;
    if (bki_log())
        fprintf(stderr, "hulk: break: index %s: %d rooms, %d x %d columns, %d regions (%d merge passes), %d buildings "
                "(%d over two or more rooms), %d faces owned, %u pool words, hash %08x, %.0f ms\n", s_locs[loc], nr, W, H,
                nl, iters, nb, spans, owned, (unsigned)pool_n, X->hash, X->ms);
    fflush(stderr);
    return 1;
}

const bki_index* bki_get(int loc) {
    if (bki_catalog() <= 0 || loc < 0 || loc >= s_nlocs) return 0;
    if (!s_ix_init)
        for (int i = 0; i < NIX; i++) s_ix[i].loc = -1;
    s_ix_init = 1;
    for (int i = 0; i < NIX; i++)
        if (s_ix[i].loc == loc) return s_ix_age[i] = ++s_ix_clock, &s_ix[i];
    int i = 0;                                   /* (the least recently used goes) */
    for (int k = 1; k < NIX; k++)
        if (s_ix_age[k] < s_ix_age[i]) i = k;
    index_free(&s_ix[i]);
    if (!build(loc, &s_ix[i])) {
        index_free(&s_ix[i]);
        return 0;
    }
    s_ix_age[i] = ++s_ix_clock;
    return &s_ix[i];
}
