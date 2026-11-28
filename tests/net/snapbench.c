/* wjoin3 (docs/multiplayer.md 18.2): what a co-op join package is made of, and what codecs make of it.
 *   snapbench PKG SNAP|- MAP [FRESH.snap ...]       (DELTA_ONLY=1: only the fresh-level-delta lines)
 * Build (zstd's pinned sources, tests/net/snapbench_zstd.c; with -DSNAPBENCH_LZ4 and lz4 1.10.0's lz4.c / lz4hc.c the
 * lz4 rows too):
 *   Z=$(build/venv/bin/python tools/disc_pack.py fetch-zstd | tail -1)
 *   cc -O2 -I$Z -I$Z/common -c tests/net/snapbench_zstd.c -o zs.o
 *   cc -O2 -I$Z tests/net/snapbench.c zs.o -lz -lpthread -o snapbench
 * PKG: the runner's raw package (HULK_SNAPSTAT's join-N.pkg), SNAP the snapshot in it ("-": found in PKG), MAP the
 * module's map (netplay.c snapstat: {tag, lo, hi} u32 records), FRESH: other snapshots of the same peer (snap-F.snap)
 * for the fresh-level-delta estimate. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#ifdef SNAPBENCH_LZ4
#include "lz4.h"
#include "lz4hc.h"
#endif

typedef uint32_t u32;
typedef uint8_t u8;
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static u8* slurp(const char* p, size_t* n) {
    FILE* f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    u8* b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { perror(p); exit(1); }
    fclose(f);
    return b;
}

/* ------------------------------------------------------------------ the snapshot */
typedef struct { u32 lo, n, off; } rng;
typedef struct { u8* b; size_t n; u32 h[18]; rng r[5]; } snap;
static void snap_parse(snap* s) {
    memcpy(s->h, s->b, sizeof s->h);
    if (s->h[0] != 0x504e5348u) { fprintf(stderr, "not a snapshot\n"); exit(1); }
    u32 off = sizeof s->h;
    for (int i = 0; i < 5; i++) s->r[i].lo = s->h[4 + 2 * i], s->r[i].n = s->h[5 + 2 * i], s->r[i].off = off, off += s->r[i].n;
}
static const u8* snap_at(const snap* s, u32 a) {      /* the byte at address a, or null */
    for (int i = 0; i < 5; i++)
        if (a >= s->r[i].lo && a - s->r[i].lo < s->r[i].n) return s->b + s->r[i].off + (a - s->r[i].lo);
    return 0;
}

enum { K_PKG, K_HDR, K_IMAGE, K_MSTACK, K_DEADSTK, K_SIM, K_PDDI, K_MODULE, K_HEAPUSED, K_HEAPFREE, K_HEAPNONE,
       K_FSTACK, K_AUDIO, K_ARENA, NK };
static const char* kname[NK] = {"package (saves, settings)", "snapshot header+blobs", "image .data/.bss",
                                "main stack (live)", "dead stack", "sim block", "pddi state", "hulk_game_state",
                                "dl heaps: in use", "dl heaps: free chunks", "dl heaps: above break",
                                "fiber stacks+Asyncify (live)", "audio voices", "arena: other"};

static void mark(u8* cls, const snap* s, u32 snapoff, u32 lo, u32 hi, int k) {
    for (int i = 0; i < 5; i++) {
        u32 a = lo > s->r[i].lo ? lo : s->r[i].lo, e = s->r[i].lo + s->r[i].n;
        if (hi < e) e = hi;
        if (a < e) memset(cls + snapoff + s->r[i].off + (a - s->r[i].lo), k, e - a);
    }
}

/* ------------------------------------------------------------------ codecs */
typedef struct { const char* name; size_t out; double enc, dec; } res;
static res results[64];
static int nres;
static u8 *ebuf, *dbuf;
static size_t ecap;
static int reps_for(double ms) { return ms > 3000 ? 1 : ms > 600 ? 2 : 3; }

typedef size_t (*encf)(const u8*, size_t, u8*, size_t, int);
typedef int (*decf)(const u8*, size_t, u8*, size_t);
static size_t zl_enc(const u8* s, size_t n, u8* d, size_t c, int l) {
    uLongf o = c;
    return compress2(d, &o, s, n, l) == Z_OK ? o : 0;
}
static int zl_dec(const u8* s, size_t n, u8* d, size_t c) {
    uLongf o = c;
    return uncompress(d, &o, s, n) == Z_OK && o == c;
}
static int zs_long, zs_workers;
static size_t zs_enc(const u8* s, size_t n, u8* d, size_t c, int l) {
    ZSTD_CCtx* x = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(x, ZSTD_c_compressionLevel, l);
    if (zs_long) ZSTD_CCtx_setParameter(x, ZSTD_c_enableLongDistanceMatching, 1), ZSTD_CCtx_setParameter(x, ZSTD_c_windowLog, zs_long);
    if (zs_workers) ZSTD_CCtx_setParameter(x, ZSTD_c_nbWorkers, zs_workers);
    size_t o = ZSTD_compress2(x, d, c, s, n);
    ZSTD_freeCCtx(x);
    return ZSTD_isError(o) ? 0 : o;
}
static int zs_dec(const u8* s, size_t n, u8* d, size_t c) {
    ZSTD_DCtx* x = ZSTD_createDCtx();
    ZSTD_DCtx_setParameter(x, ZSTD_d_windowLogMax, 31);
    size_t o = ZSTD_decompressDCtx(x, d, c, s, n);
    ZSTD_freeDCtx(x);
    return !ZSTD_isError(o) && o == c;
}
#ifdef SNAPBENCH_LZ4
static size_t l4_enc(const u8* s, size_t n, u8* d, size_t c, int l) {
    return (size_t)(l ? LZ4_compress_HC((const char*)s, (char*)d, (int)n, (int)c, l)
                      : LZ4_compress_default((const char*)s, (char*)d, (int)n, (int)c));
}
static int l4_dec(const u8* s, size_t n, u8* d, size_t c) {
    return LZ4_decompress_safe((const char*)s, (char*)d, (int)n, (int)c) == (int)c;
}
#endif
static res run(const char* name, encf e, decf dd, int lvl, const u8* src, size_t n, int keep) {
    if (ecap < n + n / 8 + (1 << 20)) ecap = n + n / 8 + (1 << 20), ebuf = realloc(ebuf, ecap), dbuf = realloc(dbuf, ecap);
    double best = 1e18, bestd = 1e18;
    size_t o = 0;
    for (int r = 0, nr = 1; r < nr; r++) {
        double t0 = now_ms();
        o = e(src, n, ebuf, ecap, lvl);
        double t = now_ms() - t0;
        if (!o) { fprintf(stderr, "%s: encode failed\n", name); exit(1); }
        if (t < best) best = t;
        if (r == 0) nr = reps_for(t);
    }
    for (int r = 0; r < 3; r++) {
        memset(dbuf, 0xa5, n);
        double t0 = now_ms();
        if (!dd(ebuf, o, dbuf, n)) { fprintf(stderr, "%s: decode failed\n", name); exit(1); }
        double t = now_ms() - t0;
        if (t < bestd) bestd = t;
    }
    if (memcmp(dbuf, src, n)) { fprintf(stderr, "%s: round trip differs\n", name); exit(1); }
    res x = {name, o, best, bestd};
    if (keep) results[nres++] = x;
    return x;
}

/* zero-page skipping: a bitmap of the 4 KB blocks of SRC that hold a nonzero byte, then those blocks */
static u8* zskip(const u8* s, size_t n, size_t* on, double* ms) {
    double t0 = now_ms();
    size_t nb = (n + 4095) / 4096, bm = (nb + 7) / 8;
    u8* o = calloc(1, 8 + bm + n);
    memcpy(o, &n, 8);
    size_t w = 8 + bm;
    for (size_t i = 0; i < nb; i++) {
        size_t a = i * 4096, l = n - a < 4096 ? n - a : 4096;
        const uint64_t* q = (const uint64_t*)(s + a);
        int nz = 0;
        if (l == 4096) {
            for (int j = 0; j < 512 && !nz; j++) nz = q[j] != 0;
        } else {
            for (size_t j = 0; j < l && !nz; j++) nz = s[a + j] != 0;
        }
        if (nz) o[8 + i / 8] |= (u8)(1u << (i & 7)), memcpy(o + w, s + a, l), w += l;
    }
    *on = w;
    *ms = now_ms() - t0;
    return o;
}

static void line(const char* what, res x, size_t raw, double pre) {
    printf("| %-44s | %8.2f | %5.1f%% | %8.0f | %7.0f |\n", what, x.out / 1048576.0, 100.0 * x.out / raw, x.enc + pre,
           x.dec + pre * 0.5);
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: snapbench PKG SNAP MAP [FRESH.snap ...]\n"); return 2; }
    size_t pn, mn;
    u8* pkg = slurp(argv[1], &pn);
    snap S;
    if (!strcmp(argv[2], "-")) {        /* (the snapshot in the package: its tail, after its length) */
        size_t at = 0;
        while (at + 8 <= pn && !(memcmp(pkg + at, "HSNP", 4) == 0 && pkg[at + 4] == 1 && at >= 4 &&
                                 pkg[at - 4] + (pkg[at - 3] << 8) + (pkg[at - 2] << 16) + ((size_t)pkg[at - 1] << 24) == pn - at))
            at++;
        if (at + 8 > pn) { fprintf(stderr, "no snapshot in the package\n"); return 1; }
        S.n = pn - at, S.b = malloc(S.n), memcpy(S.b, pkg + at, S.n);
    } else S.b = slurp(argv[2], &S.n);
    snap_parse(&S);
    u32* map = (u32*)slurp(argv[3], &mn);
    size_t nm = mn / 12;
    /* where the snapshot sits in the package (its tail) */
    if (pn < S.n || memcmp(pkg + pn - S.n, S.b, S.n)) { fprintf(stderr, "the snapshot is not the package's tail\n"); return 1; }
    u32 so = (u32)(pn - S.n);
    printf("package %zu bytes (%.2f MB): saves+settings %u, snapshot %zu (frame %u)\n", pn, pn / 1048576.0, so, S.n, S.h[2]);
    for (int i = 0; i < 5; i++) printf("  range %d: 0x%08x + 0x%08x (%.2f MB)\n", i, S.r[i].lo, S.r[i].n, S.r[i].n / 1048576.0);

    /* the class of every package byte */
    u8* cls = malloc(pn);
    memset(cls, K_PKG, so);
    memset(cls + so, K_HDR, S.n);
    int base[5] = {K_IMAGE, K_MSTACK, K_ARENA, K_PDDI, K_MODULE};
    for (int i = 0; i < 5; i++) memset(cls + so + S.r[i].off, base[i], S.r[i].n);
    u32 simn = S.h[16];
    memset(cls + so + S.r[1].off + S.r[1].n - simn, K_SIM, simn);
    int order[] = {1, 3, 2, 6, 4, 5}, kk[] = {0, K_HEAPUSED, K_HEAPFREE, K_HEAPNONE, K_FSTACK, K_DEADSTK, K_AUDIO};
    for (int o = 0; o < 6; o++)
        for (size_t i = 0; i < nm; i++)
            if ((int)map[3 * i] == order[o]) {
                int k = kk[order[o]];
                if (k == K_FSTACK) {   /* (live stacks inside the main stack stay the main stack's) */
                    if (map[3 * i + 1] >= 0x00E00000u && map[3 * i + 2] <= 0x00F00000u) continue;
                }
                mark(cls, &S, so, map[3 * i + 1], map[3 * i + 2], k);
            }

    if (getenv("DELTA_ONLY")) goto delta;
    /* by class: bytes, zero bytes, zero 4 KB pages (of the package's blocks), zstd -3 alone */
    printf("\n| region | MB | zero bytes | all-zero 4 KB pages | zstd -3 alone (MB) | zlib -1 alone (MB) |\n|---|---|---|---|---|---|\n");
    u8* tmp = malloc(pn);
    size_t tot[NK] = {0};
    for (int k = 0; k < NK; k++) {
        size_t n = 0, z = 0, zp = 0, pages = 0;
        for (size_t i = 0; i < pn; i++)
            if (cls[i] == k) tmp[n++] = pkg[i], z += pkg[i] == 0;
        for (size_t a = 0; a < pn; a += 4096) {
            if (cls[a] != k) continue;
            size_t l = pn - a < 4096 ? pn - a : 4096, j = 0;
            pages++;
            while (j < l && !pkg[a + j]) j++;
            zp += j == l;
        }
        tot[k] = n;
        if (!n) continue;
        res a = run("c", zs_enc, zs_dec, 3, tmp, n, 0), b = run("c", zl_enc, zl_dec, 1, tmp, n, 0);
        printf("| %s | %.2f | %.1f%% | %zu of %zu | %.2f | %.2f |\n", kname[k], n / 1048576.0, 100.0 * z / n, zp, pages,
               a.out / 1048576.0, b.out / 1048576.0);
    }

    printf("\n| encoding of the whole package | MB on the wire | of raw | encode ms | decode ms |\n|---|---|---|---|---|\n");
    line("zlib -1 (today)", run("zlib1", zl_enc, zl_dec, 1, pkg, pn, 1), pn, 0);
    line("zlib -6", run("zlib6", zl_enc, zl_dec, 6, pkg, pn, 1), pn, 0);
    int lv[] = {1, 3, 6, 9, 12, 19};
    for (int i = 0; i < 6; i++) {
        char* nm2 = malloc(32);
        snprintf(nm2, 32, "zstd -%d", lv[i]);
        line(nm2, run(nm2, zs_enc, zs_dec, lv[i], pkg, pn, 1), pn, 0);
    }
    zs_long = 27;
    line("zstd -3 --long=27", run("zl3", zs_enc, zs_dec, 3, pkg, pn, 1), pn, 0);
    line("zstd -9 --long=27", run("zl9", zs_enc, zs_dec, 9, pkg, pn, 1), pn, 0);
    line("zstd -19 --long=27", run("zl19", zs_enc, zs_dec, 19, pkg, pn, 1), pn, 0);
    zs_long = 0;
    zs_workers = 4;
    line("zstd -3, 4 threads", run("zmt3", zs_enc, zs_dec, 3, pkg, pn, 1), pn, 0);
    line("zstd -9, 4 threads", run("zmt9", zs_enc, zs_dec, 9, pkg, pn, 1), pn, 0);
    zs_workers = 0;
#ifdef SNAPBENCH_LZ4
    line("lz4", run("lz4", l4_enc, l4_dec, 0, pkg, pn, 1), pn, 0);
    line("lz4hc -9", run("lz4hc", l4_enc, l4_dec, 9, pkg, pn, 1), pn, 0);
#endif

    /* zero-page skipping, then a codec */
    size_t zn;
    double zms;
    u8* zs = zskip(pkg, pn, &zn, &zms);
    printf("| (zero 4 KB blocks skipped: %.2f MB left, %.0f ms) | | | | |\n", zn / 1048576.0, zms);
    line("skip zero pages + zlib -1", run("szl1", zl_enc, zl_dec, 1, zs, zn, 1), pn, zms);
    line("skip zero pages + zstd -1", run("sz1", zs_enc, zs_dec, 1, zs, zn, 1), pn, zms);
    line("skip zero pages + zstd -3", run("sz3", zs_enc, zs_dec, 3, zs, zn, 1), pn, zms);
    line("skip zero pages + zstd -6", run("sz6", zs_enc, zs_dec, 6, zs, zn, 1), pn, zms);
    line("skip zero pages + zstd -9", run("sz9", zs_enc, zs_dec, 9, zs, zn, 1), pn, zms);
    zs_long = 27;
    line("skip zero pages + zstd -3 --long=27", run("szl3", zs_enc, zs_dec, 3, zs, zn, 1), pn, zms);
    line("skip zero pages + zstd -9 --long=27", run("szl9", zs_enc, zs_dec, 9, zs, zn, 1), pn, zms);
    zs_long = 0;
#ifdef SNAPBENCH_LZ4
    line("skip zero pages + lz4", run("sl4", l4_enc, l4_dec, 0, zs, zn, 1), pn, zms);
#endif
    free(zs);

    /* dead stack zeroed (the host scrubs it), dead heap zeroed (an estimate: free dl chunks' bodies) */
    for (int v = 0; v < 2; v++) {
        u8* q = malloc(pn);
        memcpy(q, pkg, pn);
        size_t z = 0;
        for (size_t i = 0; i < pn; i++)
            if (cls[i] == K_DEADSTK || (v && (cls[i] == K_HEAPFREE || cls[i] == K_HEAPNONE))) z += q[i] != 0, q[i] = 0;
        printf("| (%s zeroed: %.2f MB of nonzero bytes) | | | | |\n", v ? "dead stack and free dl chunks" : "dead stack",
               z / 1048576.0);
        u8* s2 = zskip(q, pn, &zn, &zms);
        line(v ? "  + free dl: skip zero pages + zstd -3" : "  dead stack: zlib -1", v ? run("x", zs_enc, zs_dec, 3, s2, zn, 0)
             : run("x", zl_enc, zl_dec, 1, q, pn, 0), pn, v ? zms : 0);
        line(v ? "  + free dl: skip zero pages + zstd -9 --long" : "  dead stack: skip zero pages + zstd -3",
             v ? (zs_long = 27, run("x", zs_enc, zs_dec, 9, s2, zn, 0)) : run("x", zs_enc, zs_dec, 3, s2, zn, 0), pn, zms);
        zs_long = 27;
        if (!v) line("  dead stack: skip zero pages + zstd -9 --long", run("x", zs_enc, zs_dec, 9, s2, zn, 0), pn, zms);
        zs_long = 0;
        free(s2), free(q);
    }

delta:
    /* the fresh-level delta estimate: pages of the join snapshot that differ from another snapshot of the peer */
    for (int a = 4; a < argc; a++) {
        snap F;
        F.b = slurp(argv[a], &F.n);
        snap_parse(&F);
        size_t pages = 0, diff = 0, nzj = 0;
        u8* x = malloc(S.n + 4096);
        size_t xn = 0;
        for (int i = 0; i < 5; i++)
            for (u32 o = 0; o < S.r[i].n; o += 4096) {
                u32 l = S.r[i].n - o < 4096 ? S.r[i].n - o : 4096, ad = S.r[i].lo + o;
                const u8* p = S.b + S.r[i].off + o;
                pages++;
                int d = 0;
                const u8* f0 = snap_at(&F, ad);
                const u8* f1 = snap_at(&F, ad + l - 1);
                if (!f0 || !f1 || f1 - f0 != (ptrdiff_t)(l - 1)) {
                    for (u32 j = 0; j < l; j++) d |= p[j] != 0;
                    if (d) memcpy(x + xn, p, l), xn += l;
                } else {
                    d = memcmp(p, f0, l) != 0;
                    if (d) for (u32 j = 0; j < l; j++) x[xn++] = p[j] ^ f0[j];
                }
                diff += d;
                if (d) nzj++;
            }
        res r = run("d", zs_enc, zs_dec, 3, x, xn, 0);
        zs_long = 27;
        res r9 = run("d", zs_enc, zs_dec, 9, x, xn, 0);
        zs_long = 0;
        printf("\nfresh delta vs %s (frame %u -> %u): %zu of %zu pages differ (%.2f MB); XOR pages + bitmap: zstd -3 %.2f MB, "
               "zstd -9 --long %.2f MB\n", argv[a], F.h[2], S.h[2], diff, pages, diff * 4096 / 1048576.0,
               (r.out + pages / 8) / 1048576.0, (r9.out + pages / 8) / 1048576.0);
        free(x), free(F.b);
    }
    (void)tot;
    return 0;
}
