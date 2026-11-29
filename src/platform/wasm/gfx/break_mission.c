/* Breakable Buildings: mission protection (wbreak4, D258 stage 3a; breakable.c uses it; docs/destructible-buildings.md
 * §11; HULK_WASM_GFX=1 builds only).
 *
 * What a mission depends on is what its data handler places: every mission's `art/missions/<id>/<id>.dh` (the file
 * the game's own level load hands the data-handler manager, FUN_00088940 -> World +0x48 FUN_001faf70) lists its
 * locators (spawn points, cameras, objective and checkpoint spots), state props (objectives to break or defend),
 * patrol paths, trigger volumes and effects, each with its place. At a mission's start (the game-flow manager's
 * chapter and mission, *0x004dd6ec +0x38 +0x80 / +0x84, change) the module reads that file from the player's art.rcf
 * (as break_index.c reads rooms.rcf: a function of the disc, the same on every machine) and puts each item on the
 * building index:
 *
 *   protected    (policy "protect", the default) a building with an item on, in or against it above the street (a
 *                locator, prop or effect over its footprint within 2 units, a patrol path's point within 1 unit, a
 *                trigger volume of at most 40 units meeting it) takes no damage while the mission runs: the game's own
 *                hit effects (decals, debris) still happen. A protected building damaged before the mission started is
 *                restored at its start (its damage entry dropped, its rooms rebuilt): the building index, not the
 *                damage, is the mission's world.
 *   no collapse  (every policy, free roam too) a building whose footprint within 3 units holds the Hulk's spawn, a
 *                checkpoint or a mission's start marker (the item's name says so: spawn_hulk, checkpoint, mission_start,
 *                respawn; the location's file too) never collapses onto it: it can still take holes.
 *
 * A mission runs (play3's timeline, docs/destructible-buildings.md §11) from the load of its data (a level load or a
 * retry: the scenario manager's state 2, then 0) until its state reaches 1, 3 (success) or 5 (a hand-over); a mission
 * whose progress said "complete" when its data loaded is a finished one's world. After a story mission's success the
 * city is free roam with that mission's data still loaded (state 0, progress "complete"), and nothing is protected there
 * but the no-collapse set. While a mission (not free roam) runs, a building doesn't start to collapse while a
 * character of the actor manager other than a Hulk stands in or on it (it waits, checked every update): a collapse never
 * traps a mission's character.
 *
 * State: the mission's key, its sets and their hash live in hulk_game_state (computed from game state and the disc), so
 * rollbacks and co-op peers agree; the parsed files stay in host memory (a function of the disc). Policy: the row's value
 * 1 protects, 2 lets missions break theirs (HULK_BREAK_MISSIONS=0|1 overrides, tests).
 *
 * Knobs: HULK_BREAK_LOG=1 the mission timeline (every chapter/mission/state change, with the row on or off) and each
 * set; 2 each protected building's reason; HULK_BREAK_SHOW=2 sends the protected (red) and no-collapse (orange)
 * buildings to the runner. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "break_geom.h"
#include "break_index.h"
#include "break_mission.h"
#ifdef BKM_TEST             /* (the native test harness: build/wbreak4/harness) */
#include "bkm_test_stubs.h"
#else
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "../host/hulk_io.h"
#define GAME_STATE __attribute__((section("hulk_game_state")))
#endif

#define GAME_PTR 0x004dd6ecu          /* +0x38 the game-flow manager: +0x80 chapter, +0x84 mission */
#define WORLD_PTR 0x004dd700u         /* +0x20 the actor manager, +0x2c the scenario manager (+0x0c its state), +0x44
                                       * the actors' registry */
#define FN_ACTOR_OF 0x00059c10u       /* the registry's actor of an id */
uint32_t hulk_wasm_coop_player(int k);  /* coop.c */

static struct {
    int32_t key;                      /* 1 + (chapter << 8 | mission) of the set (0: none yet) */
    int32_t loc, policy, running;
    uint32_t prot[BKM_W], nocol[BKM_W];
    uint32_t nprot, nnocol, restored;
    uint32_t hash;
} M GAME_STATE;

#ifdef BKM_TEST
static uint32_t rd(uint32_t a) { (void)a; return 0; }
static float rf(uint32_t a) { (void)a; return 0; }
#else
static uint32_t rd(uint32_t a) { return a >= 0x10000u && a < (1536u << 20) - 64u ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return a >= 0x10000u && a < (1536u << 20) - 64u ? *(float*)PTR(a) : 0.0f; }
#endif
static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_BREAK_LOG") ? atoi(getenv("HULK_BREAK_LOG")) : 0;
    return l;
}
static void blog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void blog(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

/* ------------------------------------------------------------------------------------- the game's mission */
int bkm_game_key(void) {
    uint32_t game = rd(GAME_PTR), fm = game ? rd(game + 0x38) : 0;
    if (!fm) return -1;
    uint32_t c = rd(fm + 0x80), m = rd(fm + 0x84);
    if (c > 10 || m > 99) return -1;
    return (int)(c << 8 | m);
}
int bkm_scenario_state(void) {
    uint32_t w = rd(WORLD_PTR), sm = w ? rd(w + 0x2c) : 0;
    return sm ? (int)rd(sm + 0x0c) : -1;
}
/* the game-flow manager's progress of the mission (gfm_GetMissionProgressSimple, FUN_0008a060: "complete", ...), read
 * from its table (+0x158: 100 entries of 0x18 bytes, the name's hash FUN_002672f0 and the text at +8) without calling
 * the game: a call from the update's hook writes the game's dead stack, which code reading uninitialised locals sees */
static const char* progress(int key) {
    uint32_t game = rd(GAME_PTR), fm = game ? rd(game + 0x38) : 0;
    if (!fm || key < 0) return "";
    char id[8];
    snprintf(id, sizeof id, "c%02dm%02d", key >> 8 & 0xff, key & 0xff);
    uint64_t h = 0;
    for (const char* c = id; *c; c++) h = h * 0x1003fULL ^ (uint64_t)(int64_t)(signed char)*c;
    for (uint32_t i = 0; i < 100; i++) {
        uint32_t e = fm + 0x158u + 0x18u * i, lo = rd(e), hi = rd(e + 4);
        if (!lo && !hi) break;
        if (lo == (uint32_t)h && hi == (uint32_t)(h >> 32)) return (const char*)PTR(e + 8);
    }
    return "";
}
/* the mission whose data handler file the game loaded last (FUN_001faf70's path: a level load, FUN_00088940, or a
 * mission swap in place, FUN_001cd410): 1 + key, game state */
static struct {
    int32_t dh_key;
    uint32_t loads;
    int32_t done_at_load;             /* its progress said "complete" when it loaded: a finished mission's world */
    int32_t ended;                    /* its state reached 1, 3 or 5 since it loaded (success, a hand-over) */
} D GAME_STATE;
void ffgo_001faf70(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_dh(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t a = ARG(0);
    char path[96] = {0};
    for (int i = 0; a && i < 95; i++) {
        char c = *(const char*)PTR(a + (uint32_t)i);
        if (!c) break;
        path[i] = c;
    }
    ffgo_001faf70(ecx, edx, st, rb);
    unsigned c, m;
    if (sscanf(path, "art/missions/c%2um%2u/", &c, &m) == 2) {
        D.dh_key = (int32_t)(1 + (c << 8 | m)), D.loads++;
        D.done_at_load = !strcmp(progress(D.dh_key - 1), "complete");
        D.ended = 0;
    }
    if (log_level()) blog("hulk: break: mission: present %u: the game loads %s\n", SIM->frame, path);
}
int bkm_loaded_key(void) { return D.dh_key - 1; }
static void key_name(int key, char out[8]) { snprintf(out, 8, "c%02dm%02d", key >> 8 & 0xff, key & 0xff); }

/* the mission timeline (logs only: host statics, with the row on or off) */
void bkm_timeline(void) {
    static int last_key = -2, last_state = -2;
    bkm_track();
    if (!log_level()) return;
    int k = bkm_game_key(), s = bkm_scenario_state();
    if (k == last_key && s == last_state) return;
    char n[8] = "-";
    if (k >= 0) key_name(k, n);
    blog("hulk: break: mission: present %u: %s state %d progress \"%s\" (data %d)%s\n", SIM->frame, n, s, progress(k),
         D.dh_key - 1, bkm_running() ? " (running)" : " (free roam)");
    last_key = k, last_state = s;
}

/* --------------------------------------------------------------------------- the data handler files (host) */
typedef struct { char name[48]; uint8_t kind, spawn; float p[3], h[3]; } dh_item;   /* h: a volume's half extents */
enum { DH_LOCATOR = 1, DH_PROP, DH_PATH, DH_VOLUME, DH_FX };
typedef struct { char path[96]; int n; dh_item* it; } dh_file;
#define MAX_FILES 16
static dh_file s_files[MAX_FILES];
static int s_nfiles;

static int s_fd = -2;
static uint8_t* s_dir;
static uint32_t s_count;
static char* s_names;                 /* "\0"-joined (art.rcf's name table) */
static uint32_t s_names_size;
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint32_t rhash(const char* s) {        /* FUN_002673d0 (tools/rcf.py) */
    uint32_t h = 0;
    for (; *s; s++) {
        int c = (signed char)*s;
        if (c < 0x61) c += 0x20;
        h = h * 31u + (uint32_t)c;
    }
    return h;
}
static int art_open(void) {
    if (s_fd != -2) return s_fd >= 0;
    char path[1024];
    s_fd = ff_host_path("D:\\art.rcf", path, sizeof path) ? hio_open(path, 0) : -1;
    if (s_fd < 0) {
        blog("hulk: break: no art.rcf: no mission protection\n");
        return 0;
    }
    uint8_t hdr[0x3c];
    if (hio_read(s_fd, hdr, sizeof hdr, 0) != (int32_t)sizeof hdr || memcmp(hdr, "ATG CORE CEMENT LIBRARY", 23)) {
        s_fd = -1;
        return 0;
    }
    s_count = rd32(hdr + 0x38);
    uint32_t dir_off = rd32(hdr + 0x24), names_off = rd32(hdr + 0x2c);
    s_names_size = rd32(hdr + 0x30);
    if (!s_count || s_count > 65536 || s_names_size > (16u << 20)) { s_fd = -1; return 0; }
    s_dir = malloc(12u * s_count);
    uint8_t* nt = malloc(s_names_size);
    s_names = malloc(s_names_size);
    if (!s_dir || !nt || !s_names || hio_read(s_fd, s_dir, 12u * s_count, dir_off) != (int32_t)(12u * s_count) ||
        hio_read(s_fd, nt, s_names_size, names_off) != (int32_t)s_names_size) {
        s_fd = -1;
        return 0;
    }
    /* (the names, joined by NULs, for the location's file: art\locations\<loc>\<stem>.dh) */
    uint32_t p = 8, o = 0;
    for (uint32_t i = 0; i < s_count && p + 16 <= s_names_size; i++) {
        uint32_t n = rd32(nt + p + 12);
        p += 16;
        if (!n || p + n > s_names_size) break;
        memcpy(s_names + o, nt + p, n - 1), o += n - 1, s_names[o++] = 0;
        p += n + 3;
    }
    s_names_size = o;
    free(nt);
    return 1;
}
/* a file of art.rcf, read whole (malloc; NUL-terminated), or 0 */
static char* art_read(const char* name, uint32_t* size) {
    if (!art_open()) return 0;
    uint32_t h = rhash(name);
    for (uint32_t i = 0; i < s_count; i++) {
        if (rd32(s_dir + 12u * i) != h) continue;
        uint32_t off = rd32(s_dir + 12u * i + 4), n = rd32(s_dir + 12u * i + 8);
        if (n > (8u << 20)) return 0;
        char* b = malloc(n + 1);
        if (!b || hio_read(s_fd, b, n, off) != (int32_t)n) { free(b); return 0; }
        b[n] = 0;
        *size = n;
        return b;
    }
    return 0;
}
static int spawn_name(const char* n) {
    char l[48];
    size_t i = 0;
    for (; n[i] && i < sizeof l - 1; i++) l[i] = (char)(n[i] >= 'A' && n[i] <= 'Z' ? n[i] + 32 : n[i]);
    l[i] = 0;
    return strstr(l, "spawn_hulk") || strstr(l, "hulk_spawn") || strstr(l, "checkpoint") || strstr(l, "mission_start") ||
           strstr(l, "respawn");
}
static int floats(const char* s, float* v, int n) {
    int k = 0;
    while (k < n) {
        char* e;
        float f = strtof(s, &e);
        if (e == s) break;
        v[k++] = f, s = e;
    }
    return k;
}
/* the item read so far goes in (a volume's half extents: its box rotated about y, as an axis box) */
static void flush(dh_file* F, dh_item* cur, int* have, const float* rot, const float* scl, int* cap) {
    if (*have && cur->kind == DH_VOLUME) {
        float a = rot[1] * 3.14159265f / 180.0f, ca = fabsf(cosf(a)), sa = fabsf(sinf(a));
        cur->h[0] = 0.5f * (ca * fabsf(scl[0]) + sa * fabsf(scl[2])), cur->h[1] = 0.5f * fabsf(scl[1]);
        cur->h[2] = 0.5f * (sa * fabsf(scl[0]) + ca * fabsf(scl[2]));
    }
    if (*have && cur->kind != DH_PATH && F->n < 65536) {
        cur->p[2] = -cur->p[2];                      /* (the files' z runs the other way: the game's is -z) */
        if (F->n >= *cap) *cap *= 2, F->it = realloc(F->it, sizeof(dh_item) * (size_t)*cap);
        F->it[F->n++] = *cur;
    }
    *have = 0;
}
/* the items of a .dh file (text: `object TYPE NAME`, then `attr NAME values` lines) */
static const dh_file* dh_get(const char* path) {
    for (int i = 0; i < s_nfiles; i++)
        if (!strcmp(s_files[i].path, path)) return &s_files[i];
    if (s_nfiles >= MAX_FILES) {                           /* (the oldest goes) */
        free(s_files[0].it);
        memmove(&s_files[0], &s_files[1], sizeof s_files[0] * (MAX_FILES - 1));
        s_nfiles--;
    }
    dh_file* F = &s_files[s_nfiles++];
    memset(F, 0, sizeof *F);
    snprintf(F->path, sizeof F->path, "%s", path);
    uint32_t size = 0;
    char* t = art_read(path, &size);
    if (!t) {
        if (log_level()) blog("hulk: break: mission: no %s\n", path);
        return F;
    }
    int cap = 256;
    F->it = malloc(sizeof(dh_item) * (size_t)cap);
    dh_item cur;
    int have = 0;
    float off[3] = {0, 0, 0}, rot[3] = {0, 0, 0}, scl[3] = {1, 1, 1};
    char* line = t;
    for (;;) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char* s = line;
        while (*s == ' ' || *s == '\t') s++;
        char type[32], name[64];
        int obj = !strncmp(s, "object ", 7) && sscanf(s + 7, "%31s %63s", type, name) == 2;
        if (obj) flush(F, &cur, &have, rot, scl, &cap);
        if (obj) {
            memset(&cur, 0, sizeof cur);
            snprintf(cur.name, sizeof cur.name, "%s", name);
            cur.kind = !strcmp(type, "Locator") ? DH_LOCATOR : !strcmp(type, "StateProp") ? DH_PROP :
                       !strcmp(type, "PatrolPath") ? DH_PATH : !strcmp(type, "Volume") ? DH_VOLUME :
                       !strcmp(type, "SpecialFX") ? DH_FX : 0;
            cur.spawn = (uint8_t)spawn_name(name);
            have = cur.kind != 0;
            memset(off, 0, sizeof off), memset(rot, 0, sizeof rot);
            scl[0] = scl[1] = scl[2] = 1;
        } else if (have && !strncmp(s, "attr ", 5)) {
            char an[32];
            int used = 0;
            if (sscanf(s + 5, "%31s%n", an, &used) == 1) {
                const char* v = s + 5 + used;
                if (!strcmp(an, "translate")) floats(v, cur.kind == DH_PATH ? off : cur.p, 3);
                else if (!strcmp(an, "rotate")) floats(v, rot, 3);
                else if (!strcmp(an, "scale")) floats(v, scl, 3);
                else if (!strcmp(an, "controlPoints") && cur.kind == DH_PATH) {
                    /* (a patrol path: each control point is an item of its own) */
                    char* e;
                    long np = strtol(v, &e, 10);
                    v = e;
                    for (long i = 0; i < np && i < 4096; i++) {
                        float q[3];
                        if (floats(v, q, 3) != 3) break;
                        for (int k = 0; k < 3; k++) {          /* (skip the three numbers just read) */
                            strtof(v, &e);
                            v = e;
                        }
                        if (F->n >= cap) cap *= 2, F->it = realloc(F->it, sizeof(dh_item) * (size_t)cap);
                        dh_item* P = &F->it[F->n++];
                        *P = cur;
                        for (int k = 0; k < 3; k++) P->p[k] = q[k] + off[k];
                        P->p[2] = -P->p[2];
                    }
                }
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    flush(F, &cur, &have, rot, scl, &cap);
    free(t);
    if (log_level()) blog("hulk: break: mission: %s: %d items\n", path, F->n);
    return F;
}
/* the location's file: art\locations\<loc>\<stem>.dh (the one .dh of its folder) */
static const dh_file* dh_location(const char* loc) {
    if (!art_open()) return 0;
    char pre[80];
    snprintf(pre, sizeof pre, "art\\locations\\%s\\", loc);
    size_t L = strlen(pre);
    for (uint32_t o = 0; o < s_names_size;) {
        const char* n = s_names + o;
        size_t nl = strlen(n);
        if (nl > L + 3 && !strncasecmp(n, pre, L) && !strchr(n + L, '\\') && !strcasecmp(n + nl - 3, ".dh"))
            return dh_get(n);
        o += (uint32_t)nl + 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------ the sets */
/* the footprint within m units of (x, z) (nine samples: footprints are 4+ units wide) */
static int foot_near(const bk_foot* f, float x, float z, float m) {
    for (int dz = -1; dz <= 1; dz++)
        for (int dx = -1; dx <= 1; dx++)
            if (bk_foot_has(f, x + m * (float)dx, z + m * (float)dz)) return 1;
    return 0;
}
static void set_bit(uint32_t* m, int b) { if (b >= 0 && b < BKM_BITS) m[b >> 5] |= 1u << (b & 31); }
static int get_bit(const uint32_t* m, int b) { return b >= 0 && b < BKM_BITS && (m[b >> 5] >> (b & 31) & 1u); }

/* does item it protect building b (the policy's rule), or keep it from collapsing (*nocol) */
static int item_meets(const dh_item* it, const bki_building* b, int* nocol) {
    const bk_foot* f = &b->f;
    const bk_grid* g = &b->g;
    float lo[3] = {g->o[0], f->ground, g->o[2]};
    float hi[3] = {g->o[0] + g->c[0] * (float)g->n[0], f->roof, g->o[2] + g->c[2] * (float)g->n[2]};
    const float* p = it->p;
    if (it->spawn && p[1] > lo[1] - 3.0f && p[1] < hi[1] + 6.0f && p[0] > lo[0] - 4.0f && p[0] < hi[0] + 4.0f &&
        p[2] > lo[2] - 4.0f && p[2] < hi[2] + 4.0f && foot_near(f, p[0], p[2], 3.0f))
        *nocol = 1;
    if (it->kind == DH_VOLUME) {
        if (it->h[0] > 20.0f || it->h[2] > 20.0f) return 0;        /* (an area: a sub-mission's whole stage) */
        float a[3], z[3];
        for (int k = 0; k < 3; k++) a[k] = p[k] - it->h[k] - (k == 1 ? 0.0f : 1.0f), z[k] = p[k] + it->h[k] + (k == 1 ? 0.0f : 1.0f);
        if (a[1] > hi[1] + 2.0f || z[1] < lo[1] + 1.5f) return 0;   /* (above the roof, or the street's own) */
        int x0 = (int)floorf(fmaxf(a[0], (float)f->x0)), x1 = (int)floorf(fminf(z[0], (float)(f->x0 + f->w - 1)));
        int z0 = (int)floorf(fmaxf(a[2], (float)f->z0)), z1 = (int)floorf(fminf(z[2], (float)(f->z0 + f->h - 1)));
        for (int zz = z0; zz <= z1; zz++)
            for (int xx = x0; xx <= x1; xx++)
                if (bk_foot_has(f, (float)xx + 0.5f, (float)zz + 0.5f)) return 1;
        return 0;
    }
    float m = it->kind == DH_PATH ? 1.0f : 2.0f;
    if (p[0] < lo[0] - m || p[0] > hi[0] + m || p[2] < lo[2] - m || p[2] > hi[2] + m) return 0;
    if (p[1] < lo[1] - 2.0f || p[1] > hi[1] + 6.0f) return 0;
    /* (at the street: only inside the footprint itself; above it: on, in or against the building) */
    if (p[1] < lo[1] + 1.5f) return bk_foot_has(f, p[0], p[2]);
    return foot_near(f, p[0], p[2], m);
}

static uint32_t fnv(uint32_t h, const void* p, size_t n) {
    const uint8_t* b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
static const char* kind_name(int k) {
    static const char* n[] = {"?", "locator", "prop", "path", "volume", "effect"};
    return k >= 0 && k <= 5 ? n[k] : "?";
}

/* the loaded mission runs: the game flow's mission is it, its state 0 or 2 and its progress not "complete" */
int bkm_running(void) {
    int k = bkm_game_key(), s = bkm_scenario_state();
    return k >= 0 && k == D.dh_key - 1 && (s == 0 || s == 2) && !D.done_at_load && !D.ended;
}
/* (every update, the row on or off) a mission's end */
void bkm_track(void) {
    int s = bkm_scenario_state();
    if (D.dh_key && (s == 1 || s == 3 || s == 5)) D.ended = 1;
}
static int compute(int key, int loc, int policy, int run, int (*restore)(int loc, int bid));
int bkm_update(int loc, int policy, int (*restore)(int loc, int bid)) {
    int key = D.dh_key - 1, run = bkm_running();
    if (key < 0 || loc < 0) return 0;
    if (key + 1 == M.key && loc == M.loc && policy == M.policy && run == M.running) return 0;
    return compute(key, loc, policy, run, restore);
}
#ifdef BKM_TEST
int bkm_test(int key, int loc, int policy) { return compute(key, loc, policy, 1, 0) ? (int)M.nprot : -1; }
uint32_t bkm_test_nocol(void) { return M.nnocol; }
#endif
static int compute(int key, int loc, int policy, int run, int (*restore)(int loc, int bid)) {
    const bki_index* x = bki_get(loc);
    if (!x) return 0;
    char id[8];
    key_name(key, id);
    memset(&M, 0, sizeof M);
    M.key = key + 1, M.loc = loc, M.policy = policy, M.running = run;
    char path[96];
    snprintf(path, sizeof path, "art\\missions\\%s\\%s.dh", id, id);
    const dh_file* files[2] = {dh_get(path), dh_location(bki_loc_name(loc))};
    int by_kind[6] = {0};
    for (int fi = 0; fi < 2; fi++) {
        const dh_file* F = files[fi];
        for (int i = 0; F && i < F->n; i++) {
            const dh_item* it = &F->it[i];
            for (int bid = 0; bid < x->nb && bid < BKM_BITS; bid++) {
                int nc = 0, pr = item_meets(it, &x->b[bid], &nc);
                /* (the location's own items only keep buildings from collapsing onto spawns and mission markers;
                 * the mission's protect under the policy, never in free roam) */
                if (pr && fi == 0 && policy == 1 && M.running && !get_bit(M.prot, bid)) {
                    set_bit(M.prot, bid), M.nprot++, by_kind[it->kind]++;
                    if (log_level() >= 2)
                        blog("hulk: break: mission %s: building %d protected by %s %s at %.1f %.1f %.1f\n", id, bid,
                             kind_name(it->kind), it->name, (double)it->p[0], (double)it->p[1], (double)it->p[2]);
                }
                if (nc && !get_bit(M.nocol, bid)) {
                    set_bit(M.nocol, bid), M.nnocol++;
                    if (log_level() >= 2)
                        blog("hulk: break: mission %s: building %d never collapses (%s %s at %.1f %.1f %.1f)\n", id, bid,
                             kind_name(it->kind), it->name, (double)it->p[0], (double)it->p[1], (double)it->p[2]);
                }
            }
        }
    }
    /* (the protected buildings damaged before: restored) */
    for (int bid = 0; bid < x->nb && bid < BKM_BITS; bid++)
        if (get_bit(M.prot, bid) && restore && restore(loc, bid)) M.restored++;
    uint32_t h = fnv(2166136261u, &M.key, 4 * 4);
    h = fnv(h, M.prot, sizeof M.prot), h = fnv(h, M.nocol, sizeof M.nocol);
    M.hash = h;
    if (log_level())
        blog("hulk: break: mission %s%s (state %d, flow %03x, progress \"%s\") in %s, present %u: %u buildings protected "
             "(locators %d, props %d, paths %d, volumes %d, effects %d), %u never collapse, %u restored; policy %s; set "
             "%08x\n",
             id, M.running ? " (running)" : " (free roam)", bkm_scenario_state(), (unsigned)bkm_game_key(),
             progress(bkm_game_key()), bki_loc_name(loc), SIM->frame, M.nprot, by_kind[1],
             by_kind[2], by_kind[3], by_kind[4], by_kind[5], M.nnocol, M.restored,
             policy == 1 ? "protect" : "missions break too", M.hash);
    return 1;
}

int bkm_protected(int loc, int bid) { return M.key && M.loc == loc && get_bit(M.prot, bid); }
int bkm_nocollapse(int loc, int bid) { return M.key && M.loc == loc && get_bit(M.nocol, bid); }
int bkm_in_mission(void) { return M.key && M.running; }
uint32_t bkm_hash(void) { return M.hash; }
void bkm_reset(void) { memset(&M, 0, sizeof M); }

/* a character of the actor manager other than a Hulk in or on the box (lo, hi): the first one's place, or 0 */
int bkm_character_in(const bk_foot* f, float margin, float out[3]) {
    uint32_t w = rd(WORLD_PTR), am = w ? rd(w + 0x20) : 0, reg = w ? rd(w + 0x44) : 0;
    if (!am || !reg) return 0;
    uint32_t main = rd(am + 0x124);
    int32_t n = (int32_t)rd(am + 0x0c);
    if (n <= 0 || n > 52) return 0;
    for (int32_t i = 0; i < n; i++) {
        uint32_t id = rd(am + 0x10 + 4u * (uint32_t)i);
        uint32_t ch = ff_call_this(FN_ACTOR_OF, reg, 1, id);
        if (!rd(ch) || ch == main || ch == hulk_wasm_coop_player(1) || ch == hulk_wasm_coop_player(2)) continue;
        uint32_t node = rd(ch + 0x10), t = node ? rd(node + 0x18) : 0, at = t ? t + 0x40 : node + 4;
        if (!node) continue;
        float p[3] = {rf(at), rf(at + 4), rf(at + 8)};
        if (!(fabsf(p[0]) < 1e6f && fabsf(p[1]) < 1e6f && fabsf(p[2]) < 1e6f)) continue;
        if (p[1] < f->ground - 1.0f || p[1] > f->roof + 3.0f) continue;
        if (foot_near(f, p[0], p[2], margin)) {
            memcpy(out, p, 12);
            return 1;
        }
    }
    return 0;
}
