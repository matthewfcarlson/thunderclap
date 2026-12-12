/* Breakable Buildings, the module's side (wbreak1 stage 1, wbreak2 stage 2a/2b; port_settings.c `dev_break`, developer
 * mode > Gameplay Options > Breakable Buildings; run/app/breakable.cpp draws it; docs/destructible-buildings.md;
 * HULK_WASM_GFX=1 builds only).
 *
 * The city's buildings are room geometry: one render mesh and one collision mesh (CollisionMesh, its SharedData at
 * +0x44) per room, with no building objects (docs/destruction.md 1.1). The building index (break_index.c) names every
 * building of a location from the player's disc: its footprint, cell grid (break_geom.h), solid cells, rooms and the
 * collision faces it owns, the same on every machine. This file keeps the damage and the collision in step:
 *
 * - The damage table (game state): one entry per damaged building, keyed by (location, building), created by its first
 *   hit: the damage each cell took, the cells removed, the collapse and the rubble's heights. Rooms come and go; the
 *   entry stays for the session and no longer (wbreak5: the user chose session-only damage, 11-29): entering the
 *   front end (a quit to the main menu, before any New Game, Continue or Load Game) forgets every entry, and nothing
 *   here is ever written to a save.
 * - Room slots (game state), one per loaded room mesh holding a damaged building (20, as the streaming manager's room
 *   slots): the room's face and vertex arrays copied into hulk_game_state with room for faces of ours after the room's
 *   own, SharedData's pointers (+0x08 vertices, +0x18 faces) pointed at the copy (put back before the SharedData's
 *   destructor, SharedData::vfunc_2 0x002f3be0, so the game frees its own arrays). Every face a damaged building owns
 *   stays in the copy but every query drops it; the pieces of it still standing (cut by the building's grid), the walls
 *   of broken cells towards the cells still standing (the inside) and the rubble's heightfield are appended as faces
 *   nf.. of the same mesh, binned in a grid over the room. A building over two rooms breaks in both: each room cuts its
 *   own faces by the building's one grid, and each cell's inside walls and rubble go to one room (bki_home_room).
 * - The two queries every collision test of a mesh goes through are hooked after the original: the box query
 *   Range::FUN_002fa1f0 (characters, props, cars, the ground height FUN_00202560 through vfunc_17) and the segment
 *   query FUN_00307240's top-level call (rays: the camera, climbing, line of sight, world hits). Their results are the
 *   shared buffer DAT_00555440 (0x400 face indices, the count at *DAT_0055543c).
 * - A room that loads again (a new SharedData) is recognised by its signature (face and vertex counts and its first
 *   vertices: the catalog's) at its first query and bound to a free slot with every damaged building it holds.
 * - Damage: each world hit's damage (by type, times its scale) goes to the first solid cell behind the hit point of the
 *   building owning the hit face, a little to its neighbours (the most per cell an update: a cone of rays of one punch
 *   counts once); a cell past its hit points is removed; cells no longer joined to the ground through cells still
 *   standing fall too. Once the ground floors are 35% gone, or the building half gone, it collapses: layer by layer from
 *   the top over ~3 s, into a rubble mound over its footprint (solid: the mound is faces like any other).
 * - State: the table, the slots, the copies and the query bookkeeping are in hulk_game_state, computed from game state,
 *   the index (a function of the disc) and the game's dt only, so rollbacks, HULK_ROLLTEST and co-op peers agree. The
 *   index's hash is in the state lines peers compare.
 * - The runner gets each damaged building of the location being played (grid, footprint, masks, rubble) at each present
 *   (gfx_quality 0x110: a block of words in module memory, break_geom.h); it cuts the room's render triangles by the
 *   same ownership test and rule and draws the inside, the falling chunks, dust and the rubble.
 *
 * - wbreak3 (2d, 2f): smart props standing on, in or hung from a broken part take the game's own break path
 *   (props_step); explosions (rumble.c's hook on the explosion pool) damage the buildings within their reach; the
 *   tuning (bk_tune, HULK_BREAK_TUNE) sets the damage by hit type, the neighbours' shares, explosions and the collapse.
 *   The runner's other passes follow the masks too (run/app/break_view.h: the far field, decals, night lights).
 *
 * - wbreak4 (3a): a running mission's own buildings (what its data handler file places on, in or against them) take no
 *   damage, and those damaged before it started are restored at its start; buildings beside a spawn, checkpoint or
 *   mission marker never collapse; during a mission a collapse waits while a character other than a Hulk is in or on
 *   the building (break_mission.c). The row's value 2 (dev_break's "Missions Too") lets missions break theirs.
 *
 * Session only (wbreak5, docs/destructible-buildings.md 12): stage 2e (saving the table beside the save) is closed off;
 * the front end's entry (FUN_000865d0, entry hook ffh_hulk_app_break_frontend) clears the table. The rows: the
 * player's `breakable` (On = 1, missions protected) and the developer's `dev_break` (port_settings.c apply_break).
 *
 * Knobs: HULK_BREAK_LOG=1 (index, entries, removals, collapses, rebuilds, binds; the state hash every 300 updates), 2
 * (also query statistics and the main actor's place); HULK_BREAK_TEST=F[:G[:X:Y:Z]] (tests): from present F the building
 * wall nearest the main actor (or the point X, Y, Z) takes a hole, at present G every damaged
 * building collapses; HULK_BREAK_HITS=F:X:Y:Z[:C],... (tests): from present F the building wall nearest (X, Y, Z) takes a
 * hole, or the building whose footprint holds the point (C=1: and its building collapses); HULK_BREAK_NATURAL=0 (tests): the game's own world hits break nothing (only the
 * knobs do, so a replay keeps its path); HULK_BREAK_FROM=F (tests): the row takes hold from present F; HULK_BREAK_SHOW=1 (picture only): the runner colours every indexed building of
 * the rooms in use by its number; HULK_BREAK_MANY=F:D0:D1:N[:C],... (tests): at present F the N buildings nearest the
 * main actor D0..D1 units away take a hole (C=1: collapse); HULK_BREAK_TUNE=key=value,... (tuning runs: bk_tune's
 * keys); HULK_BREAK_WALL=F,... (tests): at each present F the wall nearest the main actor takes a hole;
 * HULK_BREAK_PROPS=0 (tests): props on broken parts are left alone; HULK_BREAK_LOG=3 also logs every world hit (type,
 * scale, owner) and explosion. */
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "break_geom.h"
#include "break_index.h"
#include "break_mission.h"
#include "crater_geom.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))
void hulk_wasm_quality_apply(int what, int value);     /* gfx.c */
/* craters.c (wcrater1): the Ground Craters row and its craters; the room copies here carry them too */
int hulk_wasm_craters_on(void);
int hulk_wasm_craters_get(const cr_crater** out);
void hulk_wasm_craters_session_end(void);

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

#define BK_TABLE 256             /* damaged buildings a session */
#define BK_ROOMS 20              /* room slots (the streaming manager's 20 room slots) */
#define BK_ROOM_DMG 32           /* damaged buildings a room */
#define MAX_ORIGF 4096           /* (the largest room mesh: 2,126 faces) */
#define MAX_REP 12000
#define MAXF (MAX_ORIGF + MAX_REP)
#define MAXV 24000
#define MAX_PENDING 64
#define HP_FULL 192              /* a cell's hit points (3), in sixty-fourths */
#define BKF_DUE 1u               /* (bk_dmg flags) a collapse is due: started once break_mission.c's rules allow it */
#define BKF_RUBBLE_NOW 2u        /* (with BKF_DUE: a test knob's rubble at once) */
#define BIN_X 32
#define BIN_Y 16
#define BIN_Z 32
#define NBIN (BIN_X * BIN_Y * BIN_Z)

/* The tuning (wbreak3, D258 2f; docs/destructible-buildings.md 10.3): the damage a world hit does by type (times its
 * scale, clamped), the share its neighbours take, explosions, the collapse. HULK_BREAK_TUNE=key=value,... (tests and
 * tuning runs only: every peer must run the same values) overrides any of them. */
typedef struct {
    float dmg[9];                /* by DAT_004c8070's type: Fire, Bullet, Crush, Crack, Treadmark, Footprint, Rain, Debris,
                                    PropImpact (in a cell's hit points: 3 remove it) */
    float smin, smax;            /* the hit's scale is clamped to these */
    float face, edge;            /* the share of the six face and twelve edge neighbours */
    float exp_d, exp_dk;         /* an explosion of size k: exp_d + k exp_dk hit points at its centre ... */
    float exp_r, exp_rk;         /* ... falling off (1 - (d/r)^2) to nothing at exp_r + k exp_rk units */
    float base, all;             /* collapse when this share of the two ground layers, or of all, is gone */
    float fall, fall_k;          /* the collapse's time: fall + fall_k x its height (seconds, top to bottom) */
    float prop_grace;            /* (2d) seconds a broken support's prop has to fall before it is taken to its end */
} bk_tune;
static const bk_tune* tune(void) {
    static bk_tune t;
    static int done;
    if (done) return &t;
    done = 1;
    /* (2f, docs/destructible-buildings.md 10.3: play3's hits are punches (Crack) at scale 0.5..1.4, landings and stomps
     * (Crush) 1..2, thrown props (PropImpact) 0.5..2, explosions of size 0..3) */
    static const bk_tune k_def = {{0.15f, 0.05f, 2.0f, 1.6f, 0, 0, 0, 0.3f, 2.2f}, 0.25f, 4.0f, 0.35f, 0.12f,
                                  3.5f, 0.7f, 4.0f, 1.5f, 0.35f, 0.5f, 2.0f, 0.03f, 1.5f};
    t = k_def;
    const char* e = getenv("HULK_BREAK_TUNE");
    static const struct { const char* k; float* v; } keys[] = {
        {"fire", &t.dmg[0]}, {"bullet", &t.dmg[1]}, {"crush", &t.dmg[2]}, {"crack", &t.dmg[3]}, {"debris", &t.dmg[7]},
        {"prop", &t.dmg[8]}, {"smin", &t.smin}, {"smax", &t.smax}, {"face", &t.face}, {"edge", &t.edge},
        {"expd", &t.exp_d}, {"expdk", &t.exp_dk}, {"expr", &t.exp_r}, {"exprk", &t.exp_rk}, {"base", &t.base},
        {"all", &t.all}, {"fall", &t.fall}, {"fallk", &t.fall_k}, {"grace", &t.prop_grace}};
    while (e && *e) {
        char k[16];
        float v;
        int n = 0;
        if (sscanf(e, "%15[a-z]=%f%n", k, &v, &n) == 2) {
            for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++)
                if (!strcmp(keys[i].k, k)) *keys[i].v = v;
        }
        const char* c = strchr(e, ',');
        if (!c) break;
        e = c + 1;
    }
    if (t.fall < 0.5f) t.fall = 0.5f;
    return &t;
}
static float fall_time(const bk_grid* g) {
    float t = tune()->fall + tune()->fall_k * g->c[1] * (float)g->n[1];
    return t < 0.5f ? 0.5f : t > 12.0f ? 12.0f : t;
}

typedef struct {                 /* a damaged building */
    uint16_t used, loc, bid, flags;  /* flags (wbreak4): BKF_DUE a collapse is due (waiting for its rules) */
    uint32_t bhash;              /* the index building's hash (a check) */
    int32_t state;
    float collapse_t;
    uint32_t version, rub_version, seq;
    uint32_t removed[BK_MASKW];
    uint8_t taken[BK_CELLS];     /* the damage each cell took, in sixty-fourths (HP_FULL removes it) */
    uint8_t rub[BK_NX * BK_NZ];
    uint32_t changed_at;         /* (wbreak3) the update its cells last changed */
} bk_dmg;

typedef struct {                 /* a loaded room mesh with damaged buildings */
    int32_t used, bound;
    uint32_t sd, mesh, key;
    uint32_t orig_verts, orig_faces;
    int32_t nf, nv, room, loc;   /* its counts; its catalog room and location */
    int32_t ndmg;
    uint16_t dmg[BK_ROOM_DMG];   /* table entries reaching it */
    uint32_t built;              /* the entries' versions it was built for */
    uint32_t drop[MAX_ORIGF / 32];
    float rlo[3], rhi[3];        /* (wcrater1) the room's bounds (its vertices) */
    uint32_t cdig;               /* (wcrater1) the craters it was built for (crater_digest) */
    int32_t ncut;                /* (wcrater1) its faces cut by craters */
    int32_t nrep, ndv;
    float blo[3], bsz[3], pad[3];/* the bins' grid; the largest half extent of our faces */
    uint16_t bin[NBIN + 1];
    uint16_t binf[MAX_REP];
    uint8_t rown[MAX_REP];       /* (the entry, as an index into dmg[], of each of our faces) */
    uint16_t rsrc[MAX_REP];      /* (wcrater1) the room's own face each of ours was cut from (0xffff: none) */
    uint8_t faces[4 + MAXF * 24];/* the room's faces (after a count word), then ours */
    float verts[MAXV * 3];
} bk_room;

typedef struct { uint32_t mesh, face, type; float p[3], n[3], scale; } bk_hit;
typedef struct { float p[3]; uint32_t type; } bk_blast;      /* (wbreak3) an explosion, for the update's end */
typedef struct { uint32_t prop, at; int32_t stage; uint32_t seen; } bk_prop;   /* (wbreak3 2d) a prop losing its support */
#define MAX_BLASTS 16
#define MAX_PROPS 64

static struct {
    int32_t on;
    uint32_t updates, seq;
    int32_t test_seeded, test_collapsed, hits_done, many_done, walls_done;
    int32_t npending;
    bk_hit pending[MAX_PENDING];
    int32_t nblasts;
    bk_blast blasts[MAX_BLASTS];
    bk_prop props[MAX_PROPS];
    uint32_t props_broken, props_ended;
    struct { uint32_t mesh, sd; } seen[32];
    uint32_t seen_at;
    uint32_t checked[32];        /* SharedData already compared with the table */
    uint32_t checked_at;
    bk_dmg dmg[BK_TABLE];
    bk_room room[BK_ROOMS];
} G GAME_STATE;

/* host-only: statistics, the export block */
static uint32_t s_box_q, s_seg_q, s_dropped, s_added;
static int s_cr_hit;                     /* (log only: the query just filtered met a crater piece) */
static uint32_t s_cr_logged;

/* HULK_BREAK_FROM=F (tests): the row takes hold only from present F (a replay keeps the recording's path to a place,
 * then buildings break there) */
static int from_frame(void) {
    static int f = -1;
    if (f < 0) f = getenv("HULK_BREAK_FROM") ? atoi(getenv("HULK_BREAK_FROM")) : 0;
    return f;
}
static int active(void) { return G.on && (int)SIM->frame >= from_frame(); }
/* (wcrater1) the room copies are in use: Breakable Buildings, or Ground Craters (craters.c), or both */
static int rooms_active(void) { return active() || hulk_wasm_craters_on(); }
/* (wbreak4) the missions' policy: 1 protect (the row's On), 2 missions break theirs too (the row's value 2;
 * HULK_BREAK_MISSIONS=0|1 overrides, tests) */
static int policy(void) {
    static int v = -2;
    if (v == -2) v = getenv("HULK_BREAK_MISSIONS") ? atoi(getenv("HULK_BREAK_MISSIONS")) : -1;
    return v == 0 ? 2 : v == 1 ? 1 : G.on == 2 ? 2 : 1;
}
static int show_mode(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_BREAK_SHOW") ? atoi(getenv("HULK_BREAK_SHOW")) : 0;
    return v;
}
/* a log line, flushed (a run that stops at its frame target loses the module's buffered stderr) */
static void blog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void blog(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}
static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_BREAK_LOG") ? atoi(getenv("HULK_BREAK_LOG")) : 0;
    return l;
}
/* (wcrater1) HULK_CRATER_LOG: the room copies' rebuilds and binds for craters */
static int hulk_crater_log(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_CRATER_LOG") ? atoi(getenv("HULK_CRATER_LOG")) : 0;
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

/* ------------------------------------------------------------------------------------------ the index's view */
/* the location the game plays: CWorldStreamManager's name (CGame = the World's +0x54, its +0x28; char[32] at +4, the
 * location's folder name, as weather.c reads it), as a catalog location, or -1 */
static int game_loc(void) {
    uint32_t w = rd(WORLD_PTR), g = w ? rd(w + 0x54) : 0, m = g ? rd(g + 0x28) : 0;
    if (!ok(m)) return -1;
    char name[33];
    int n = 0;
    for (; n < 32; n++) {
        char c = *(const char*)PTR(m + 4 + (uint32_t)n);
        if (!c) break;
        name[n] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    name[n] = 0;
    return n ? bki_loc_find(name) : -1;
}
/* a room mesh's catalog room (its signature: counts and first vertices, as the catalog hashes them; in the game's
 * location, since downtown's day, dusk and night rooms share their collision), or -1 */
static int room_ident(uint32_t mesh, uint32_t sd) {
    if (!ok(sd) || (rd(mesh + CM_XFORM) & 0xffu)) return -1;
    uint32_t nf = rd16(sd + SD_NF), nv = rd16(sd + SD_NV), verts = rd(sd + SD_VERTS);
    if (!nf || !nv || !ok(verts)) return -1;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 24 && i < nv * 3; i++) h = (h ^ rd(verts + 4 * i)) * 16777619u;
    int loc = game_loc(), r = loc >= 0 ? bki_find_room(nf, nv, h, loc) : -1;
    return r >= 0 ? r : bki_find_room(nf, nv, h, -1);
}
static const bki_building* building(const bk_dmg* D, const bki_index** xo) {
    const bki_index* x = bki_get(D->loc);
    if (xo) *xo = x;
    return x && D->bid < x->nb ? &x->b[D->bid] : 0;
}
static int reaches(const bki_index* x, const bki_building* b, int room) {
    for (int i = 0; i < b->nrooms; i++)
        if ((int)x->pool[b->room_off + i] == room) return 1;
    return 0;
}
static int ncells_of(const bk_grid* g) { return g->n[0] * g->n[1] * g->n[2]; }

static int slot_of_sd(uint32_t sd) {
    for (int s = 0; s < BK_ROOMS; s++)
        if (G.room[s].used && G.room[s].bound && G.room[s].sd == sd) return s;
    return -1;
}

/* --------------------------------------------------------------------------------------- the replacement */
static void add_face(bk_room* R, uint32_t a, uint32_t b, uint32_t c, uint16_t flags, int own) {
    if (R->nrep >= MAX_REP || R->nf + R->nrep >= MAXF) return;
    uint8_t* f = R->faces + 4 + 24 * (R->nf + R->nrep);
    for (int k = 0; k < 3; k++) {
        uint32_t w = 0xffffu;                            /* (no neighbour) */
        memcpy(f + 4 * k, &w, 4);
        f[0xc + k] = 0xff;
    }
    f[0xf] = 0;
    uint16_t v[3] = {(uint16_t)a, (uint16_t)b, (uint16_t)c};
    memcpy(f + 0x10, v, 6);
    memcpy(f + 0x16, &flags, 2);
    R->rown[R->nrep] = (uint8_t)own;
    R->rsrc[R->nrep] = 0xffffu;
    R->nrep++;
}
static int add_vert(bk_room* R, const float* p) {
    if (R->ndv >= MAXV) return -1;
    memcpy(&R->verts[3 * R->ndv], p, 12);
    return R->ndv++;
}
/* a quad a, b, c, d (in order round it) with its normal along want */
static void add_quad(bk_room* R, const float q[4][3], const float* want, int own) {
    int v[4];
    for (int k = 0; k < 4; k++)
        if ((v[k] = add_vert(R, q[k])) < 0) return;
    float n[3];
    face_normal(q[0], q[1], q[2], n);
    if (dot3(n, want) >= 0) {
        add_face(R, (uint32_t)v[0], (uint32_t)v[1], (uint32_t)v[2], 0, own);
        add_face(R, (uint32_t)v[0], (uint32_t)v[2], (uint32_t)v[3], 0, own);
    } else {
        add_face(R, (uint32_t)v[0], (uint32_t)v[2], (uint32_t)v[1], 0, own);
        add_face(R, (uint32_t)v[0], (uint32_t)v[3], (uint32_t)v[2], 0, own);
    }
}

static void rubble_heights(bk_dmg* D, const bk_grid* g, const uint32_t* solid) {
    float height = g->c[1] * (float)g->n[1];
    float hr = fminf(fmaxf(0.2f * height, 1.5f), 6.0f);
    float minext = fminf(g->c[0] * (float)g->n[0], g->c[2] * (float)g->n[2]);
    float prog = D->state == BK_RUBBLE ? 1.0f : D->state == BK_COLLAPSING ? fminf(D->collapse_t / fall_time(g), 1.0f) : 0.0f;
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            int any = 0, gone = 0, bottom_gone = 0;
            for (int y = 0; y < g->n[1]; y++) {
                int c = bk_cell_at(g, x, y, z);
                if (!bk_bit(solid, c)) continue;
                any = 1;
                if (bk_bit(D->removed, c)) {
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
                    uint32_t hsh = (uint32_t)(x * 73856093) ^ (uint32_t)(z * 19349663) ^ D->bhash;
                    hsh ^= hsh >> 13, hsh *= 0x5bd1e995u, hsh ^= hsh >> 15;
                    float noise = 0.8f + 0.4f * (float)(hsh & 1023) / 1023.0f;
                    float m = hr * fminf(1.0f, (edge + 0.5f) / (0.35f * minext)) * noise;
                    h = fmaxf(h, m * prog);
                }
            }
            int q = (int)(h * 20.0f + 0.5f);
            D->rub[z * g->n[0] + x] = (uint8_t)(q > 255 ? 255 : q);
        }
    D->rub_version = D->version;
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
/* a building face cut by its grid into pieces (each within one cell); the pieces standing become faces of ours */
static void cut_face(bk_room* R, int face, const float* tri, const float* nrm, const bk_grid* g, const bk_dmg* D,
                     const uint32_t* solid, int own) {
    enum { MAXP = 1024, MAXN = 12 };
    static float pa[MAXP][MAXN * 3], pb[MAXP][MAXN * 3];
    static int na[MAXP], nb[MAXP];
    float (*cur)[MAXN * 3] = pa, (*nxt)[MAXN * 3] = pb;
    int *cn = na, *nn = nb, np = 1;
    memcpy(cur[0], tri, 36), cn[0] = 3;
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
    uint16_t flags;
    memcpy(&flags, R->faces + 4 + 24 * face + 0x16, 2);
    for (int i = 0; i < np; i++) {
        if (cn[i] < 3) continue;
        float c[3] = {0, 0, 0};
        for (int j = 0; j < cn[i]; j++)
            for (int k = 0; k < 3; k++) c[k] += cur[i][3 * j + k] / (float)cn[i];
        int s[4];
        bk_samples(g, c, nrm, s);
        if (bk_piece_dropped(D->state, s, bk_ground_piece(g, c, nrm), solid, D->removed)) continue;
        if (R->ndv + cn[i] > MAXV) return;
        uint32_t base = (uint32_t)R->ndv;
        for (int j = 0; j < cn[i]; j++) add_vert(R, cur[i] + 3 * j);
        for (int k = 1; k + 1 < cn[i]; k++) add_face(R, base, base + (uint32_t)k, base + (uint32_t)k + 1, flags, own);
    }
}

/* ------------------------------------------------------------------------------------- craters (wcrater1) */
/* the craters reaching the room's bounds (crater_geom.h), oldest first; the count */
static int room_craters(const bk_room* R, cr_crater* out) {
    const cr_crater* all;
    int n = hulk_wasm_craters_get(&all), m = 0;
    for (int i = 0; i < n && m < CR_MAX; i++)
        if (cr_touches(&all[i], R->rlo, R->rhi)) out[m++] = all[i];
    return m;
}
static uint32_t crater_digest(const bk_room* R) {
    cr_crater cs[CR_MAX];
    int n = room_craters(R, cs);
    if (!n) return 0;
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) {
        uint32_t w[6];
        memcpy(w, &cs[i], sizeof w);
        for (int k = 0; k < 6; k++) h = (h ^ w[k]) * 16777619u;
    }
    return h ? h : 1u;
}
/* a room face reaching a crater cut by the craters' grids (each piece within one cell of each) and moved by their
 * offsets (crater_geom.h): the pieces become faces of ours, cut from face `face` (its flags: material, climbing) */
static void crater_cut(bk_room* R, int face, const float* tri, const cr_crater* cs, int ncs) {
    enum { MAXP = 1024, MAXN = 12 };
    static float pa[MAXP][MAXN * 3], pb[MAXP][MAXN * 3];
    static int na[MAXP], nb[MAXP];
    float (*cur)[MAXN * 3] = pa, (*nxt)[MAXN * 3] = pb;
    int *cn = na, *nn = nb, np = 1;
    memcpy(cur[0], tri, 36), cn[0] = 3;
    float flo[3], fhi[3];
    for (int k = 0; k < 3; k++)
        flo[k] = fminf(tri[k], fminf(tri[3 + k], tri[6 + k])), fhi[k] = fmaxf(tri[k], fmaxf(tri[3 + k], tri[6 + k]));
    for (int c = 0; c < ncs; c++) {
        if (!cr_touches(&cs[c], flo, fhi)) continue;
        int ncell = cr_cells(&cs[c]);
        for (int axis = 0; axis < 3; axis += 2) {
            int out = 0;
            for (int i = 0; i < np; i++) {
                float rest[MAXN * 3];
                int rn = cn[i];
                memcpy(rest, cur[i], 12u * (uint32_t)rn);
                for (int k = 0; k <= ncell && rn >= 3; k++) {
                    float lo[MAXN * 3], hi[MAXN * 3];
                    int nl, nh;
                    split(rest, rn, axis, cr_line(&cs[c], axis, k), lo, &nl, hi, &nh);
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
    }
    uint16_t flags;
    memcpy(&flags, R->faces + 4 + 24 * face + 0x16, 2);
    for (int i = 0; i < np; i++) {
        if (cn[i] < 3) continue;
        if (R->ndv + cn[i] > MAXV || R->nrep + cn[i] > MAX_REP) return;
        uint32_t base = (uint32_t)R->ndv;
        for (int j = 0; j < cn[i]; j++) {
            float* v = cur[i] + 3 * j;
            v[1] += cr_offset(cs, ncs, v);
            add_vert(R, v);
        }
        for (int k = 1; k + 1 < cn[i]; k++) {
            add_face(R, base, base + (uint32_t)k, base + (uint32_t)k + 1, flags, 0xff);
            R->rsrc[R->nrep - 1] = (uint16_t)face;
        }
    }
}

/* the room's copy made again: the room's own faces (those of its damaged buildings dropped from queries), then ours */
static double now_ms(void) {           /* (host time: logs only) */
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static double s_rebuild_ms;
static uint32_t s_rebuilds;
static uint32_t built_sum(const bk_room* R);
static void rebuild(bk_room* R) {
    /* (wcrater1: a room bound for craters alone has no catalog room, R->loc -1) */
    const bki_index* x = R->loc >= 0 ? bki_get(R->loc) : 0;
    double t0 = log_level() || hulk_crater_log() ? now_ms() : 0;
    int local = x ? R->room - x->room0 : -1;
    const uint16_t* own = x && local >= 0 && local < x->nrooms ? x->owner[local] : 0;
    memcpy(R->faces + 4, PTR(R->orig_faces), 24u * (uint32_t)R->nf);
    uint32_t cnt = (uint32_t)R->nf;
    memcpy(R->faces, &cnt, 4);
    memset(R->drop, 0, sizeof R->drop);
    R->nrep = 0;
    R->ndv = R->nv;
    /* the faces of the damaged buildings */
    for (int i = 0; own && i < R->nf; i++) {
        if (own[i] == BKI_NONE) continue;
        for (int j = 0; j < R->ndmg; j++)
            if (G.dmg[R->dmg[j]].bid == own[i]) bk_set(R->drop, i);
    }
    /* (wcrater1) the faces reaching a crater (not already a damaged building's): dropped, cut and moved below */
    static uint32_t cdrop[MAX_ORIGF / 32];
    cr_crater cs[CR_MAX];
    int ncs = room_craters(R, cs);
    memset(cdrop, 0, sizeof cdrop);
    R->ncut = 0;
    for (int i = 0; ncs && i < R->nf && i < MAX_ORIGF; i++) {
        if (bk_bit(R->drop, i)) continue;
        const uint8_t* f = R->faces + 4 + 24 * i;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (int k = 0; k < 3; k++) {
            uint16_t vi;
            memcpy(&vi, f + 0x10 + 2 * k, 2);
            if ((int)vi >= R->nv) continue;
            for (int a = 0; a < 3; a++) lo[a] = fminf(lo[a], R->verts[3 * vi + a]), hi[a] = fmaxf(hi[a], R->verts[3 * vi + a]);
        }
        for (int c = 0; c < ncs; c++)
            if (cr_touches(&cs[c], lo, hi)) {
                bk_set(cdrop, i), bk_set(R->drop, i), R->ncut++;
                break;
            }
    }
    /* (the decals' flood fill must not walk onto the dropped faces: their edges are cut) */
    for (int i = 0; i < R->nf; i++) {
        uint8_t* f = R->faces + 4 + 24 * i;
        for (int k = 0; k < 3; k++) {
            uint16_t nb;
            memcpy(&nb, f + 4 * k, 2);
            if (bk_bit(R->drop, i) || (nb < MAX_ORIGF && (int)nb < R->nf && bk_bit(R->drop, nb))) {
                uint16_t none = 0xffff;
                memcpy(f + 4 * k, &none, 2);
            }
        }
    }
    for (int j = 0; x && j < R->ndmg; j++) {
        bk_dmg* D = &G.dmg[R->dmg[j]];
        const bki_building* b = D->bid < x->nb ? &x->b[D->bid] : 0;
        if (!b) continue;
        const bk_grid* g = &b->g;
        const uint32_t* solid = bki_solid(x, b);
        if (D->rub_version != D->version) rubble_heights(D, g, solid);
        /* the pieces of its faces still standing */
        for (int i = 0; own && i < R->nf; i++) {
            if (own[i] != D->bid) continue;
            uint32_t f = face_at(R->orig_faces, (uint32_t)i);
            float tri[9], n[3];
            for (int k = 0; k < 3; k++) memcpy(tri + 3 * k, vtx(R->orig_verts, rd16(f + 0x10 + 2u * (uint32_t)k)), 12);
            if (!face_normal(tri, tri + 3, tri + 6, n)) continue;
            cut_face(R, i, tri, n, g, D, solid, j);
        }
        /* the inside: a broken cell's walls towards the cells still standing (their open side faces the broken cell);
         * the cells of this room only (a building over two rooms: each cell's walls in one) */
        int nc = ncells_of(g);
        if (D->state != BK_RUBBLE)
            for (int c = 0; c < nc; c++) {
                if (!bk_bit(solid, c) || !bk_bit(D->removed, c)) continue;
                int cx, cy, cz;
                bk_cell_xyz(g, c, &cx, &cy, &cz);
                if (bki_home_room(x, b, g->o[0] + g->c[0] * ((float)cx + 0.5f), g->o[2] + g->c[2] * ((float)cz + 0.5f)) !=
                    R->room)
                    continue;
                static const int d6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                for (int d = 0; d < 6; d++) {
                    int e = bk_cell_at(g, cx + d6[d][0], cy + d6[d][1], cz + d6[d][2]);
                    if (e < 0 || !bk_bit(solid, e) || bk_bit(D->removed, e)) continue;
                    int ax = d6[d][0] ? 0 : d6[d][1] ? 1 : 2, u = (ax + 1) % 3, v = (ax + 2) % 3;
                    int i3[3] = {cx, cy, cz};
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
                    add_quad(R, q, want, j);
                }
            }
        /* the rubble: a heightfield over the footprint's columns (those of this room) */
        for (int z = 0; z < g->n[2]; z++)
            for (int xx = 0; xx < g->n[0]; xx++) {
                float h[4] = {bk_rubble_corner(g, D->rub, xx, z), bk_rubble_corner(g, D->rub, xx + 1, z),
                              bk_rubble_corner(g, D->rub, xx + 1, z + 1), bk_rubble_corner(g, D->rub, xx, z + 1)};
                if (fmaxf(fmaxf(h[0], h[1]), fmaxf(h[2], h[3])) < 0.05f) continue;
                if (bki_home_room(x, b, g->o[0] + g->c[0] * ((float)xx + 0.5f), g->o[2] + g->c[2] * ((float)z + 0.5f)) !=
                    R->room)
                    continue;
                static const int cx4[4] = {0, 1, 1, 0}, cz4[4] = {0, 0, 1, 1};
                float q[4][3];
                for (int k = 0; k < 4; k++) {
                    q[k][0] = g->o[0] + g->c[0] * (float)(xx + cx4[k]);
                    q[k][1] = g->o[1] + h[k];
                    q[k][2] = g->o[2] + g->c[2] * (float)(z + cz4[k]);
                }
                float up[3] = {0, 1, 0};
                add_quad(R, q, up, j);
            }
    }
    /* (wcrater1) the craters' pieces of the faces they reach */
    for (int i = 0; ncs && i < R->nf && i < MAX_ORIGF; i++) {
        if (!bk_bit(cdrop, i)) continue;
        uint32_t f = face_at(R->orig_faces, (uint32_t)i);
        float tri[9];
        for (int k = 0; k < 3; k++) memcpy(tri + 3 * k, vtx(R->orig_verts, rd16(f + 0x10 + 2u * (uint32_t)k)), 12);
        crater_cut(R, i, tri, cs, ncs);
    }
    /* the faces by bin (a grid over the room's bounds; each face in its centroid's bin, the query widened by the
     * largest half extent) */
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int k = 0; k < 3; k++) R->pad[k] = 0;
    for (int r = 0; r < R->nrep; r++) {
        const uint8_t* f = R->faces + 4 + 24 * (R->nf + r);
        for (int k = 0; k < 3; k++) {
            uint16_t vi;
            memcpy(&vi, f + 0x10 + 2 * k, 2);
            for (int a = 0; a < 3; a++) lo[a] = fminf(lo[a], R->verts[3 * vi + a]), hi[a] = fmaxf(hi[a], R->verts[3 * vi + a]);
        }
    }
    static const int nbin[3] = {BIN_X, BIN_Y, BIN_Z};
    for (int k = 0; k < 3; k++) {
        R->blo[k] = R->nrep ? lo[k] : 0;
        R->bsz[k] = R->nrep ? fmaxf((hi[k] - lo[k]) / (float)nbin[k], 0.25f) : 1;
    }
    static uint16_t binof[MAX_REP];
    memset(R->bin, 0, sizeof R->bin);
    for (int r = 0; r < R->nrep; r++) {
        const uint8_t* f = R->faces + 4 + 24 * (R->nf + r);
        float c[3] = {0, 0, 0}, mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
        for (int k = 0; k < 3; k++) {
            uint16_t vi;
            memcpy(&vi, f + 0x10 + 2 * k, 2);
            for (int a = 0; a < 3; a++) {
                float v = R->verts[3 * vi + a];
                c[a] += v / 3.0f, mn[a] = fminf(mn[a], v), mx[a] = fmaxf(mx[a], v);
            }
        }
        int ib[3];
        for (int a = 0; a < 3; a++) {
            R->pad[a] = fmaxf(R->pad[a], fmaxf(c[a] - mn[a], mx[a] - c[a]));
            int i = (int)((c[a] - R->blo[a]) / R->bsz[a]);
            ib[a] = i < 0 ? 0 : i >= nbin[a] ? nbin[a] - 1 : i;
        }
        binof[r] = (uint16_t)((ib[2] * BIN_Y + ib[1]) * BIN_X + ib[0]);
        R->bin[binof[r] + 1]++;
    }
    for (int i = 0; i < NBIN; i++) R->bin[i + 1] = (uint16_t)(R->bin[i + 1] + R->bin[i]);
    static uint16_t fill[NBIN];
    memcpy(fill, R->bin, sizeof fill);
    for (int r = 0; r < R->nrep; r++) R->binf[fill[binof[r]]++] = (uint16_t)r;
    R->built = built_sum(R);
    R->cdig = crater_digest(R);
    /* the mesh takes a new version stamp, as its constructor gives one (0x002f3530: the counter DAT_00555448 plus
     * 0x3d70000), so the objects' query caches (VisCache::FUN_002fa290, keyed by the mesh's +0xd0) ask again instead of
     * reusing face lists from before this build */
    if (R->bound && ok(R->mesh)) {
        uint32_t id = rd(MESH_COUNTER) + 0x3d70000u;
        *(uint32_t*)PTR(MESH_COUNTER) = id;
        *(uint32_t*)PTR(R->mesh + CM_VERSION) = id;
    }
    if (log_level() || (ncs && hulk_crater_log())) {
        double ms = now_ms() - t0;
        s_rebuild_ms += ms, s_rebuilds++;
        blog("hulk: break: update %u (present %u): room %s (slot %d) rebuilt: %d damaged buildings, %d craters (%d faces "
                "cut), %d faces of ours (%d vertices) in %.2f ms\n", G.updates, SIM->frame,
                bki_room_at(R->room) ? bki_room_at(R->room)->name : "?", (int)(R - G.room), R->ndmg, ncs, R->ncut,
                R->nrep, R->ndv - R->nv, ms);
    }
}
static uint32_t built_sum(const bk_room* R) {
    uint32_t sum = (uint32_t)R->ndmg;
    for (int j = 0; j < R->ndmg; j++) sum = sum * 31u + G.dmg[R->dmg[j]].version;
    return sum ^ crater_digest(R) * 0x9e3779b1u;       /* (wcrater1: 0 without craters, so the sum stays wbreak1's) */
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
/* drop the damaged buildings' own faces from buf[0..n), then append ours meeting the box (and the segment, when
 * given); the new count */
static uint32_t filter_append(bk_room* R, uint16_t* buf, uint32_t n, uint32_t cap, const float* box, const float* p0,
                              const float* p1) {
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t f = buf[i];
        if ((int)f < R->nf && f < MAX_ORIGF && bk_bit(R->drop, f)) {
            s_dropped++;
            continue;
        }
        buf[m++] = f;
    }
    if (!R->nrep) return m;
    static const int nbin[3] = {BIN_X, BIN_Y, BIN_Z};
    int lo[3], hi[3];
    for (int k = 0; k < 3; k++) {
        float a = floorf((box[k] - R->pad[k] - R->blo[k]) / R->bsz[k]);
        float b = floorf((box[3 + k] + R->pad[k] - R->blo[k]) / R->bsz[k]);
        if (b < 0 || a > (float)(nbin[k] - 1)) return m;
        lo[k] = a < 0 ? 0 : (int)a;
        hi[k] = b > (float)(nbin[k] - 1) ? nbin[k] - 1 : (int)b;
    }
    for (int z = lo[2]; z <= hi[2]; z++)
        for (int y = lo[1]; y <= hi[1]; y++)
            for (int x = lo[0]; x <= hi[0]; x++) {
                int c = (z * BIN_Y + y) * BIN_X + x;
                for (uint32_t j = R->bin[c]; j < R->bin[c + 1]; j++) {
                    uint16_t r = R->binf[j];
                    const uint8_t* f = R->faces + 4 + 24 * (R->nf + r);
                    float fb[6] = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
                    for (int k = 0; k < 3; k++) {
                        uint16_t vi;
                        memcpy(&vi, f + 0x10 + 2 * k, 2);
                        for (int a = 0; a < 3; a++) {
                            float v = R->verts[3 * vi + a];
                            fb[a] = fminf(fb[a], v - 0.01f), fb[3 + a] = fmaxf(fb[3 + a], v + 0.01f);
                        }
                    }
                    if (!boxes_meet(box, fb)) continue;
                    if (p0 && !seg_meets_box(p0, p1, fb)) continue;
                    if (m >= cap) return m;
                    buf[m++] = (uint16_t)(R->nf + r);
                    s_added++;
                    if (R->rsrc[r] != 0xffff) s_cr_hit = 1;
                }
            }
    return m;
}

/* ------------------------------------------------------------------------------------------------- binding */
/* point a free slot's room at a copy: the room's arrays, every damaged building it holds */
static int bind(uint32_t mesh, uint32_t sd, int room) {
    const bki_room* CR = room >= 0 ? bki_room_at(room) : 0;
    if (!CR && room >= 0) return -1;                 /* (wcrater1: room -1, a room bound for craters alone) */
    int s = -1;
    for (int i = 0; i < BK_ROOMS && s < 0; i++)
        if (!G.room[i].used) s = i;
    if (s < 0) {
        if (log_level() || hulk_crater_log())
            blog("hulk: break: update %u: no room slot for %s\n", G.updates, CR ? CR->name : "a room with craters");
        return -1;
    }
    uint32_t nf = rd16(sd + SD_NF), nv = rd16(sd + SD_NV), verts = rd(sd + SD_VERTS), faces = rd(sd + SD_FACES);
    if (nf > MAX_ORIGF || nv > MAXV / 2 || !ok(verts) || !ok(faces)) return -1;
    bk_room* R = &G.room[s];
    memset(R, 0, offsetof(bk_room, bin));
    R->used = R->bound = 1;
    R->mesh = mesh, R->sd = sd, R->key = rd(mesh + CM_KEY);
    R->orig_verts = verts, R->orig_faces = faces;
    R->nf = (int32_t)nf, R->nv = (int32_t)nv, R->room = room, R->loc = CR ? CR->loc : -1;
    const bki_index* x = CR ? bki_get(CR->loc) : 0;
    for (int e = 0; e < BK_TABLE && x; e++) {
        const bk_dmg* D = &G.dmg[e];
        if (!D->used || D->loc != CR->loc || D->bid >= x->nb || !reaches(x, &x->b[D->bid], room)) continue;
        if (R->ndmg < BK_ROOM_DMG) R->dmg[R->ndmg++] = (uint16_t)e;
    }
    memcpy(R->verts, PTR(verts), 12u * nv);
    for (int k = 0; k < 3; k++) R->rlo[k] = 1e30f, R->rhi[k] = -1e30f;
    for (uint32_t i = 0; i < nv; i++)
        for (int k = 0; k < 3; k++)
            R->rlo[k] = fminf(R->rlo[k], R->verts[3 * i + k]), R->rhi[k] = fmaxf(R->rhi[k], R->verts[3 * i + k]);
    *(uint32_t*)PTR(sd + SD_VERTS) = gaddr(R->verts);
    *(uint32_t*)PTR(sd + SD_FACES) = gaddr(R->faces + 4);
    rebuild(R);
    if (log_level() || hulk_crater_log())
        blog("hulk: break: update %u (present %u): room %s bound to slot %d (%d damaged buildings, %d faces cut by "
                "craters)\n", G.updates, SIM->frame, CR ? CR->name : "-", s, R->ndmg, R->ncut);
    return s;
}
static void unbind(bk_room* R) {
    if (R->used && R->bound && ok(R->sd)) {
        *(uint32_t*)PTR(R->sd + SD_VERTS) = R->orig_verts;
        *(uint32_t*)PTR(R->sd + SD_FACES) = R->orig_faces;
        /* (wbreak4: a room put back while its mesh lives, a restore: the query caches must not keep faces of ours) */
        if (ok(R->mesh) && rd(R->mesh + CM_SD) == R->sd) {
            uint32_t id = rd(MESH_COUNTER) + 0x3d70000u;
            *(uint32_t*)PTR(MESH_COUNTER) = id;
            *(uint32_t*)PTR(R->mesh + CM_VERSION) = id;
        }
    }
    R->used = R->bound = 0;
    R->sd = R->mesh = 0;
}
/* a room mesh the queries meet for the first time since the table changed: bound when it holds a damaged building */
static void maybe_bind(uint32_t mesh, uint32_t sd) {
    for (int i = 0; i < 32; i++)
        if (G.checked[i] == sd) return;
    G.checked[G.checked_at++ % 32] = sd;
    int any = 0;
    for (int e = 0; e < BK_TABLE && !any && active(); e++) any = G.dmg[e].used;
    /* (wcrater1) a room mesh (no transform) whose bounds a crater reaches: bound by the mesh alone, no catalog needed */
    const cr_crater* cs;
    int ncs = hulk_wasm_craters_get(&cs);
    if (ncs && !(rd(mesh + CM_XFORM) & 0xffu)) {
        uint32_t nv = rd16(sd + SD_NV), verts = rd(sd + SD_VERTS);
        if (nv && ok(verts) && ok(verts + 12u * nv)) {
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (uint32_t i = 0; i < nv; i++) {
                const float* v = vtx(verts, i);
                for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], v[k]), hi[k] = fmaxf(hi[k], v[k]);
            }
            int hit = 0;
            for (int c = 0; c < ncs && !hit; c++) hit = cr_touches(&cs[c], lo, hi);
            if (hit) {
                int room = any ? room_ident(mesh, sd) : -1;
                bind(mesh, sd, room >= 0 && bki_room_at(room) ? room : -1);
                return;
            }
        }
    }
    if (!any) return;
    int room = room_ident(mesh, sd);
    const bki_room* CR = bki_room_at(room);
    if (!CR) return;
    const bki_index* x = bki_get(CR->loc);
    for (int e = 0; e < BK_TABLE && x; e++) {
        const bk_dmg* D = &G.dmg[e];
        if (D->used && D->loc == CR->loc && D->bid < x->nb && reaches(x, &x->b[D->bid], room)) {
            bind(mesh, sd, room);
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
    if (G.on && show_mode() && !active() && ok(mesh) && ok(rd(mesh + CM_SD))) note_seen(mesh, rd(mesh + CM_SD));
    if (!rooms_active() || !ok(mesh)) return;
    uint32_t sd = rd(mesh + CM_SD);
    if (!ok(sd)) return;
    note_seen(mesh, sd);
    int s = slot_of_sd(sd);
    if (s < 0) {
        maybe_bind(mesh, sd);             /* (from the next query on: this one's caller may hold the old arrays) */
        return;
    }
    bk_room* R = &G.room[s];
    uint32_t base = rd(QBUF_PTR), begin = rd(ecx + 8), end = rd(ecx + 0xc);
    if (!ok(base) || !ok(begin) || end < begin || begin < base) return;
    float box[6];
    for (int k = 0; k < 6; k++) box[k] = rf(desc + 4u * (uint32_t)k);
    uint32_t n = (end - begin) / 2, cap = QMAX - (begin - base) / 2;
    s_cr_hit = 0;
    uint32_t m = filter_append(R, (uint16_t*)PTR(begin), n, cap, box, 0, 0);
    if (s_cr_hit && hulk_crater_log() > 1 && s_cr_logged < 3000) {
        /* (wcrater1 walk test: who asks the crater's ground, told apart by the box's size and place) */
        uint32_t w0 = rd(WORLD_PTR), am0 = w0 ? rd(w0 + 0x20) : 0, me = am0 ? rd(am0 + 0x124) : 0;
        uint32_t nd = me ? rd(me + 0x10) : 0, t = nd ? rd(nd + 0x18) : 0, at = t ? t + 0x40 : nd + 4;
        float mx = nd ? rf(at) : 0, mz = nd ? rf(at + 8) : 0;
        float cx = 0.5f * (box[0] + box[3]) - mx, cz = 0.5f * (box[2] + box[5]) - mz;
        if (cx * cx + cz * cz > 16.0f) s_cr_logged++;
        if (cx * cx + cz * cz > 16.0f) blog("hulk: crater: box query meets crater faces (present %u): box %.2f %.2f %.2f .. %.2f %.2f %.2f (size %.2f x "
             "%.2f x %.2f), %.1f from the main actor\n", SIM->frame, (double)box[0], (double)box[1], (double)box[2],
             (double)box[3], (double)box[4], (double)box[5], (double)(box[3] - box[0]), (double)(box[4] - box[1]),
             (double)(box[5] - box[2]), (double)sqrtf(cx * cx + cz * cz));
    }
    *(uint32_t*)PTR(ecx + 0xc) = begin + 2 * m;
    uint32_t cp = rd(QCNT_PTR);
    if (ok(cp)) *(uint16_t*)PTR(cp) = (uint16_t)((begin - base) / 2 + m);
    s_box_q++;
}

void ffgo_00307240(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_seg(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t q = ARG(0);
    ffgo_00307240(ecx, edx, st, rb);
    if (!rooms_active() || !ok(q)) return;
    uint32_t iter = rd(q + 0x30), mesh = iter ? rd(iter) : 0, sd = ok(mesh) ? rd(mesh + CM_SD) : 0;
    if (!ok(sd)) return;
    int s = slot_of_sd(sd);
    if (s < 0) return;
    bk_room* R = &G.room[s];
    uint32_t base = rd(QBUF_PTR), cp = rd(QCNT_PTR);
    if (!ok(base) || !ok(cp)) return;
    /* the segment back in the mesh's space (FUN_002f3e40 quantised it: (p - lo) * inv) */
    float p0[3], p1[3], box[6];
    for (int k = 0; k < 3; k++) {
        float inv = rf(sd + SD_INV + 4u * (uint32_t)k), lo = rf(sd + SD_LO + 4u * (uint32_t)k);
        float a = rf(q + 4u * (uint32_t)k), b = rf(q + 12u + 4u * (uint32_t)k);
        if (fabsf(inv) > 1e-12f) p0[k] = a / inv + lo, p1[k] = b / inv + lo;
        else p0[k] = -1e6f, p1[k] = 1e6f;
        box[k] = fminf(p0[k], p1[k]) - 0.5f, box[3 + k] = fmaxf(p0[k], p1[k]) + 0.5f;
    }
    uint32_t n = *(uint16_t*)PTR(cp);
    uint32_t m = filter_append(R, (uint16_t*)PTR(base), n, QMAX, box, p0, p1);
    *(uint16_t*)PTR(cp) = (uint16_t)m;
    s_seg_q++;
}

/* the SharedData's destructor (its scalar deleting destructor): the game's own arrays back first; the damage stays */
void ffgo_002f3be0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_sd_free(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    for (int s = 0; s < BK_ROOMS; s++) {
        bk_room* R = &G.room[s];
        if (R->used && R->bound && R->sd == ecx) {
            if (log_level())
                blog("hulk: break: update %u: room %s (slot %d) unloaded\n", G.updates,
                        bki_room_at(R->room) ? bki_room_at(R->room)->name : "?", s);
            unbind(R);
        }
    }
    for (int i = 0; i < 32; i++) {
        if (G.checked[i] == ecx) G.checked[i] = 0;
        if (G.seen[i].sd == ecx) G.seen[i].sd = G.seen[i].mesh = 0;
    }
    ffgo_002f3be0(ecx, edx, st, rb);
}

/* -------------------------------------------------------------------------------------------------- damage */
static void remove_cell(bk_dmg* D, const uint32_t* solid, int c) {
    if (c < 0 || !bk_bit(solid, c) || bk_bit(D->removed, c)) return;
    bk_set(D->removed, c);
    D->version++;
    D->changed_at = G.updates;
}
/* cells no longer joined to the ground through standing cells fall */
static void support(bk_dmg* D, const bk_grid* g, const uint32_t* solid) {
    static uint32_t reach[BK_MASKW];
    static uint16_t q[BK_CELLS];
    memset(reach, 0, sizeof reach);
    int qh = 0, qt = 0, n = ncells_of(g);
    for (int z = 0; z < g->n[2]; z++)
        for (int x = 0; x < g->n[0]; x++) {
            int c = bk_cell_at(g, x, 0, z);
            if (bk_bit(solid, c) && !bk_bit(D->removed, c)) bk_set(reach, c), q[qt++] = (uint16_t)c;
        }
    while (qh < qt) {
        int c = q[qh++], x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        static const int d6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (int d = 0; d < 6; d++) {
            int e = bk_cell_at(g, x + d6[d][0], y + d6[d][1], z + d6[d][2]);
            if (e < 0 || bk_bit(reach, e) || !bk_bit(solid, e) || bk_bit(D->removed, e)) continue;
            bk_set(reach, e), q[qt++] = (uint16_t)e;
        }
    }
    int fell = 0;
    for (int c = 0; c < n; c++)
        if (bk_bit(solid, c) && !bk_bit(D->removed, c) && !bk_bit(reach, c)) remove_cell(D, solid, c), fell++;
    if (fell && log_level())
        blog("hulk: break: update %u: building %d.%d: %d unsupported cells fall\n", G.updates, D->loc, D->bid,
                fell);
}
/* (wbreak4) a due collapse starts unless break_mission.c's rules hold it: never one beside a spawn, checkpoint or
 * mission marker (it stays due: holes only), and during a mission not while a character other than a Hulk is in or on
 * the building (it waits); 1 when it started */
static int try_collapse(bk_dmg* D, const bk_grid* g) {
    if (D->state != BK_STANDING || !(D->flags & BKF_DUE)) return 0;
    const bki_index* x;
    const bki_building* b = building(D, &x);
    if (!b) return 0;
    if (bkm_nocollapse(D->loc, D->bid)) {
        if (log_level() && !(D->flags & 4u))
            blog("hulk: break: update %u: building %d.%d never collapses (a spawn, checkpoint or mission marker)\n",
                 G.updates, D->loc, D->bid);
        D->flags |= 4u;
        return 0;
    }
    float at[3];
    if (bkm_in_mission() && bkm_character_in(&b->f, 1.5f, at)) {
        if (log_level() && !(D->flags & 8u))
            blog("hulk: break: update %u: building %d.%d's collapse waits: a character at %.1f %.1f %.1f\n", G.updates,
                 D->loc, D->bid, (double)at[0], (double)at[1], (double)at[2]);
        D->flags |= 8u;
        return 0;
    }
    D->state = BK_COLLAPSING;
    D->collapse_t = (D->flags & BKF_RUBBLE_NOW) ? fall_time(g) : 0;
    D->flags = 0;
    D->version++;
    return 1;
}
static void check_collapse(bk_dmg* D, const bk_grid* g, const uint32_t* solid) {
    if (D->state != BK_STANDING) return;
    if (D->flags & BKF_DUE) {
        try_collapse(D, g);
        return;
    }
    int base = 0, base_gone = 0, all = 0, gone = 0;
    for (int c = 0; c < ncells_of(g); c++) {
        if (!bk_bit(solid, c)) continue;
        int x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        int r = bk_bit(D->removed, c);
        all++, gone += r;
        if (y < 2) base++, base_gone += r;
    }
    if ((base && (float)base_gone >= tune()->base * (float)base) || (all && (float)gone >= tune()->all * (float)all)) {
        D->flags |= BKF_DUE;
        if (!try_collapse(D, g)) return;
        if (log_level())
            blog("hulk: break: update %u: building %d.%d collapses (%d of %d ground cells, %d of %d gone)\n",
                    G.updates, D->loc, D->bid, base_gone, base, gone, all);
    }
}
static void collapse_step(bk_dmg* D, const bk_grid* g, const uint32_t* solid, float dt) {
    if (D->state != BK_COLLAPSING) return;
    float before = D->collapse_t;
    D->collapse_t += dt > 0 && dt < 0.25f ? dt : 1.0f / 30.0f;
    /* the layers from the top, over fall_time (2 s + 0.03 s a unit of height); every 0.2 s the pile grows (a new build) */
    float per = fall_time(g) / (float)g->n[1];
    int keep = g->n[1] - 1 - (int)floorf(D->collapse_t / per);
    for (int c = 0; c < ncells_of(g); c++) {
        int x, y, z;
        bk_cell_xyz(g, c, &x, &y, &z);
        if (y > keep) remove_cell(D, solid, c);
    }
    if (floorf(before / 0.2f) != floorf(D->collapse_t / 0.2f)) D->version++;
    if (D->collapse_t >= fall_time(g)) {
        for (int c = 0; c < ncells_of(g); c++) remove_cell(D, solid, c);
        D->state = BK_RUBBLE;
        D->version++;
        if (log_level())
            blog("hulk: break: update %u (present %u): building %d.%d is rubble\n", G.updates, SIM->frame,
                    D->loc, D->bid);
    }
}
/* the damage of a world hit by type (DAT_004c8070: Fire, Bullet, Crush, Crack, Treadmark, Footprint, Rain, Debris,
 * PropImpact) */
static float type_damage(uint32_t t) { return t < 9 ? tune()->dmg[t] : 0; }
/* the table entry of (location, building): found, or made (made: -1 when the table is full) */
static int entry_of(int loc, int bid, uint32_t bhash, int make) {
    int fr = -1;
    for (int e = 0; e < BK_TABLE; e++) {
        if (G.dmg[e].used && G.dmg[e].loc == loc && G.dmg[e].bid == bid) return e;
        if (!G.dmg[e].used && fr < 0) fr = e;
    }
    if (!make || fr < 0) return -1;
    if (bkm_protected(loc, bid)) {        /* (wbreak4: the running mission needs it) */
        static uint32_t s_said_hash, s_said;
        if (s_said_hash != bkm_hash()) s_said_hash = bkm_hash(), s_said = 0;
        if (log_level() && s_said++ < 40)
            blog("hulk: break: update %u (present %u): building %s.%d is protected: the mission needs it\n", G.updates,
                 SIM->frame, bki_loc_name(loc), bid);
        return -1;
    }
    bk_dmg* D = &G.dmg[fr];
    memset(D, 0, sizeof *D);
    D->used = 1, D->loc = (uint16_t)loc, D->bid = (uint16_t)bid, D->bhash = bhash, D->seq = ++G.seq;
    D->version = 1;
    /* every loaded room holding it takes it: bound rooms now, the others at their next query */
    const bki_index* x = bki_get(loc);
    for (int s = 0; s < BK_ROOMS && x; s++) {
        bk_room* R = &G.room[s];
        if (R->used && R->loc == loc && reaches(x, &x->b[bid], R->room) && R->ndmg < BK_ROOM_DMG)
            R->dmg[R->ndmg++] = (uint16_t)fr;
    }
    memset(G.checked, 0, sizeof G.checked);
    if (log_level())
        blog("hulk: break: update %u: building %s.%d damaged (entry %d; %dx%dx%d cells, %d rooms, %d faces)\n",
                G.updates, bki_loc_name(loc), bid, fr, x ? x->b[bid].g.n[0] : 0, x ? x->b[bid].g.n[1] : 0,
                x ? x->b[bid].g.n[2] : 0, x ? x->b[bid].nrooms : 0, x ? x->b[bid].nfaces : 0);
    return fr;
}
/* the building a hit face belongs to: its entry (made on the first hit), or -1 */
static int hit_entry(uint32_t mesh, uint32_t face, uint32_t type) {
    uint32_t sd = rd(mesh + CM_SD);
    if (!ok(sd)) return -1;
    int s = slot_of_sd(sd);
    if (s >= 0 && (int)face >= G.room[s].nf) {
        int r = (int)face - G.room[s].nf;
        if (r >= G.room[s].nrep) return -1;
        if (G.room[s].rown[r] == 0xff) {             /* (wcrater1) a crater's piece: the room face it was cut from */
            if (G.room[s].rsrc[r] == 0xffffu) return -1;
            face = G.room[s].rsrc[r];
        } else {
            return G.room[s].dmg[G.room[s].rown[r]];
        }
    }
    int room = s >= 0 ? G.room[s].room : room_ident(mesh, sd);
    const bki_room* CR = bki_room_at(room);
    if (!CR) return -1;
    const bki_index* x = bki_get(CR->loc);
    int local = x ? room - x->room0 : -1;
    if (!x || local < 0 || local >= x->nrooms || face >= CR->nf) return -1;
    uint16_t bid = x->owner[local][face];
    if (bid == BKI_NONE) return -1;
    int e = entry_of(CR->loc, bid, x->b[bid].hash, type != 1);       /* (bullets never start a building's damage) */
    if (e >= 0 && s < 0) {
        /* the hit room now, so the hole shows at once */
        int b = bind(mesh, sd, room);
        if (b >= 0) G.checked[G.checked_at++ % 32] = sd;
    }
    return e;
}
/* a cell's damage this update (the largest of the hits aimed at it: a cone of rays of one punch counts once) */
enum { MAXT = 4096 };
static struct { uint16_t e, c; float v; } s_t[MAXT];
static int s_nt;
static void aim(int e, int c, float v) {
    int j = 0;
    while (j < s_nt && !(s_t[j].e == e && s_t[j].c == c)) j++;
    if (j == s_nt) {
        if (s_nt >= MAXT) return;
        s_t[s_nt].e = (uint16_t)e, s_t[s_nt].c = (uint16_t)c, s_t[s_nt].v = 0, s_nt++;
    }
    s_t[j].v = fmaxf(s_t[j].v, v);
}
/* an explosion: every building of the location the game plays within its reach takes damage in each solid cell by the
 * cell's distance (made an entry when any cell takes a quarter of a hit point) */
static void blast(const bk_blast* X) {
    const bk_tune* T = tune();
    float k = (float)(X->type < 6 ? X->type : 5);
    float d0 = T->exp_d + k * T->exp_dk, r = T->exp_r + k * T->exp_rk;
    if (!(d0 > 0) || !(r > 0)) return;
    int loc = game_loc();
    const bki_index* x = loc >= 0 ? bki_get(loc) : 0;
    for (int i = 0; x && i < x->nb; i++) {
        const bki_building* b = &x->b[i];
        const bk_grid* g = &b->g;
        if (bkm_protected(loc, i)) continue;            /* (wbreak4) */
        float lo[3], hi[3];
        for (int a = 0; a < 3; a++) lo[a] = g->o[a], hi[a] = g->o[a] + g->c[a] * (float)g->n[a];
        int meets = 1;
        for (int a = 0; a < 3; a++) meets &= X->p[a] >= lo[a] - r && X->p[a] <= hi[a] + r;
        if (!meets) continue;
        const uint32_t* solid = bki_solid(x, b);
        int e = -1;
        int c0[3], c1[3];
        for (int a = 0; a < 3; a++) {
            c0[a] = (int)floorf((X->p[a] - r - g->o[a]) / g->c[a]), c1[a] = (int)floorf((X->p[a] + r - g->o[a]) / g->c[a]);
            if (c0[a] < 0) c0[a] = 0;
            if (c1[a] >= g->n[a]) c1[a] = g->n[a] - 1;
        }
        for (int cz = c0[2]; cz <= c1[2]; cz++)
            for (int cy = c0[1]; cy <= c1[1]; cy++)
                for (int cx = c0[0]; cx <= c1[0]; cx++) {
                    int c = bk_cell_at(g, cx, cy, cz);
                    if (c < 0 || !bk_bit(solid, c)) continue;
                    int ii[3] = {cx, cy, cz};
                    float dd = 0;
                    for (int a = 0; a < 3; a++) {
                        float l = g->o[a] + g->c[a] * (float)ii[a], h = l + g->c[a];
                        float q = fminf(fmaxf(X->p[a], l), h) - X->p[a];
                        dd += q * q;
                    }
                    float f = 1.0f - dd / (r * r);
                    if (f <= 0) continue;
                    float v = d0 * f;
                    if (v < 0.25f) continue;
                    if (e < 0) e = entry_of(loc, i, b->hash, 1);
                    if (e < 0) return;
                    if (G.dmg[e].state != BK_STANDING || bk_bit(G.dmg[e].removed, c)) continue;
                    aim(e, c, v);
                }
        if (e >= 0 && log_level())
            blog("hulk: break: update %u: an explosion (size %u) at %.1f %.1f %.1f reaches building %s.%d\n", G.updates,
                 X->type, (double)X->p[0], (double)X->p[1], (double)X->p[2], bki_loc_name(loc), i);
    }
}
static void process_hits(void) {
    const bk_tune* T = tune();
    s_nt = 0;
    for (int i = 0; i < G.nblasts; i++) blast(&G.blasts[i]);
    G.nblasts = 0;
    for (int i = 0; i < G.npending; i++) {
        const bk_hit* H = &G.pending[i];
        float d = type_damage(H->type) * fminf(fmaxf(H->scale, T->smin), T->smax);
        if (d <= 0) continue;
        int e = !H->mesh ? (int)H->face : ok(H->mesh) ? hit_entry(H->mesh, H->face, H->type) : -1;   /* (mesh 0: a knob's) */
        if (e < 0 || e >= BK_TABLE || !G.dmg[e].used) continue;
        bk_dmg* D = &G.dmg[e];
        const bki_index* x;
        const bki_building* b = building(D, &x);
        if (!b || D->state != BK_STANDING || bkm_protected(D->loc, D->bid)) continue;
        const uint32_t* solid = bki_solid(x, b);
        /* the first solid standing cell behind the hit */
        int target = -1;
        const float* p = H->p;
        const float* n = H->n;
        float cs = b->g.c[0] * fabsf(n[0]) + b->g.c[1] * fabsf(n[1]) + b->g.c[2] * fabsf(n[2]);
        static const float k_at[4] = {0.3f, 0.8f, 1.3f, -0.3f};
        for (int k = 0; k < 4 && target < 0; k++) {
            float q[3] = {p[0] - n[0] * cs * k_at[k], p[1] - n[1] * cs * k_at[k], p[2] - n[2] * cs * k_at[k]};
            int c = bk_cell_of(&b->g, q);
            if (c >= 0 && bk_bit(solid, c) && !bk_bit(D->removed, c)) target = c;
        }
        if (target < 0) continue;
        int cx, cy, cz;
        bk_cell_xyz(&b->g, target, &cx, &cy, &cz);
        for (int dz = -1; dz <= 1; dz++)
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int c = bk_cell_at(&b->g, cx + dx, cy + dy, cz + dz);
                    int far = abs(dx) + abs(dy) + abs(dz);
                    if (c < 0 || far > 2 || !bk_bit(solid, c) || bk_bit(D->removed, c)) continue;
                    float v = far == 0 ? d : far == 1 ? T->face * d : T->edge * d;
                    if (v > 0) aim(e, c, v);
                }
    }
    G.npending = 0;
    static uint8_t hit[BK_TABLE];
    memset(hit, 0, sizeof hit);
    for (int j = 0; j < s_nt; j++) {
        bk_dmg* D = &G.dmg[s_t[j].e];
        const bki_index* x;
        const bki_building* b = building(D, &x);
        if (!b) continue;
        int q = (int)(s_t[j].v * 64.0f + 0.5f), was = D->taken[s_t[j].c];
        int now = was + q > 255 ? 255 : was + q;
        D->taken[s_t[j].c] = (uint8_t)now;
        if (now >= HP_FULL && !bk_bit(D->removed, s_t[j].c)) remove_cell(D, bki_solid(x, b), s_t[j].c), hit[s_t[j].e] = 1;
    }
    for (int e = 0; e < BK_TABLE; e++) {
        if (!hit[e]) continue;
        bk_dmg* D = &G.dmg[e];
        const bki_index* x;
        const bki_building* b = building(D, &x);
        if (!b) continue;
        support(D, &b->g, bki_solid(x, b));
        check_collapse(D, &b->g, bki_solid(x, b));
        if (log_level()) blog("hulk: break: update %u: building %d.%d: cells broken\n", G.updates, D->loc, D->bid);
    }
}

/* the world-hit dispatcher's hit (debris.c's hook, after the original): queued for the update's end */
void hulk_wasm_break_world_hit(uint32_t face, uint32_t obj, const float* p, const float* n, uint32_t type,
                               float scale) {
    static int natural = -1;
    if (natural < 0) natural = !getenv("HULK_BREAK_NATURAL") || atoi(getenv("HULK_BREAK_NATURAL")) != 0;
    if (log_level() >= 3 && active() && ok(obj) && ok(face)) {    /* (2f: what the game's hits are) */
        int owner = -1;
        uint32_t sd0 = rd(obj + CM_SD), f0 = ok(sd0) ? rd(sd0 + SD_FACES) : 0;
        int room = ok(sd0) ? room_ident(obj, sd0) : -1;
        const bki_room* CR = bki_room_at(room);
        const bki_index* x = CR ? bki_get(CR->loc) : 0;
        if (x && f0 && face >= f0 && (face - f0) % 24u == 0 && (face - f0) / 24u < CR->nf && room - x->room0 >= 0 &&
            room - x->room0 < x->nrooms) {
            uint16_t b = x->owner[room - x->room0][(face - f0) / 24u];
            owner = b == BKI_NONE ? -1 : (int)b;
        }
        blog("hulk: break: hit: present %u update %u type %u scale %.3f at %.1f %.1f %.1f n %.2f %.2f %.2f building %d\n",
             SIM->frame, G.updates, type, (double)scale, (double)p[0], (double)p[1], (double)p[2], (double)n[0],
             (double)n[1], (double)n[2], owner);
    }
    if (!natural || !active() || !ok(obj) || !ok(face) || G.npending >= MAX_PENDING) return;
    uint32_t sd = rd(obj + CM_SD), faces = ok(sd) ? rd(sd + SD_FACES) : 0;
    if (!faces || face < faces || (face - faces) % 24u) return;
    uint32_t idx = (face - faces) / 24u;
    int s = slot_of_sd(sd);
    int nf = s >= 0 ? G.room[s].nf + G.room[s].nrep : rd16(sd + SD_NF);
    if ((int)idx >= nf) return;
    bk_hit* H = &G.pending[G.npending++];
    H->mesh = obj, H->face = idx, H->type = type;
    memcpy(H->p, p, 12), memcpy(H->n, n, 12);
    H->scale = scale;
}

/* the explosion pool's start (rumble.c's hook on FUN_001b4620, after the original, when one started): queued for the
 * update's end (wbreak3, 2f) */
void hulk_wasm_break_explosion(const float* p, uint32_t type) {
    static int natural = -1;
    if (natural < 0) natural = !getenv("HULK_BREAK_NATURAL") || atoi(getenv("HULK_BREAK_NATURAL")) != 0;
    if (log_level() >= 3 && active())
        blog("hulk: break: explosion: present %u update %u size %u at %.1f %.1f %.1f\n", SIM->frame, G.updates, type,
             (double)p[0], (double)p[1], (double)p[2]);
    if (!natural || !active() || G.nblasts >= MAX_BLASTS) return;
    bk_blast* X = &G.blasts[G.nblasts++];
    memcpy(X->p, p, 12);
    X->type = type;
}

/* ------------------------------------------------------------------------------- props on a broken building (2d) */
/* The smart props (CSPHulkPropInstance, vftable 0x00422f3c) instantiated now: CSPManager (the World's +0x0c; its update
 * FUN_001e6f10 walks them) +0x1e620 a list of 128, +0x1e820 its count. A prop standing on, in or hanging from a broken
 * part of a damaged building (a water tower or an AC unit on a roof that went, a sign on a wall that went, anything over
 * rubble) takes the game's own break path: damage beyond its hit points (FUN_001d6ec0(amount, 0, forced), then the
 * CSPManager's next update fires its out-of-hit-points transition 13 through FUN_001d7d50: its debris, effects and
 * sounds, as when the Hulk breaks it); a prop with no hit points, or still unsupported after the tuning's grace, goes to
 * the end of its transition-13 chain (FUN_001d6770, PropDestroyTrack's walk: destroyed / gone). Indestructible props
 * (+0x194: mission props, killBuild's) and carried or flying ones are left alone. All of it is game state and game
 * functions, so every peer and every rollback does the same. */
#define SPM_OBJS 0x1e620u
#define SPM_COUNT 0x1e820u
#define HULK_PROP_VFT 0x00422f3cu
static int prop_pos(uint32_t prop, float* p) {
    uint32_t pi = rd(prop + 0xa0), m0 = pi ? rd(pi + 0x10) : 0;
    if (!ok(m0)) return 0;
    for (int i = 0; i < 3; i++) p[i] = rf(m0 + 0x40u + 4u * (uint32_t)i);
    return fabsf(p[0]) < 1e6f && fabsf(p[1]) < 1e6f && fabsf(p[2]) < 1e6f;
}
/* the damaged building whose broken part held the prop at p, or -1 */
static int unsupported(const float* p, int here) {
    for (int e = 0; e < BK_TABLE; e++) {
        const bk_dmg* D = &G.dmg[e];
        if (!D->used || D->loc != here) continue;
        const bki_index* x;
        const bki_building* b = building(D, &x);
        if (!b) continue;
        const bk_grid* g = &b->g;
        const bk_foot* f = &b->f;
        if (p[0] < g->o[0] - 1.5f || p[2] < g->o[2] - 1.5f || p[0] > g->o[0] + g->c[0] * (float)g->n[0] + 1.5f ||
            p[2] > g->o[2] + g->c[2] * (float)g->n[2] + 1.5f || p[1] < f->ground + 1.0f || p[1] > f->roof + 6.0f)
            continue;
        if (D->state == BK_RUBBLE) {
            if (bk_foot_has(f, p[0], p[2])) return e;
            continue;
        }
        const uint32_t* solid = bki_solid(x, b);
        float at[3] = {p[0], p[1] + 0.3f, p[2]}, below[3] = {p[0], p[1] - 0.8f, p[2]};
        int ca = bk_cell_of(g, at), cb = bk_cell_of(g, below);
        if ((bk_bit(solid, ca) && bk_bit(D->removed, ca)) || (bk_bit(solid, cb) && bk_bit(D->removed, cb))) return e;
        /* (hung on a wall, outside it: the cell behind it went; a prop standing on the building is the case above) */
        if (bk_bit(solid, cb) || p[1] < f->ground + 2.5f) continue;
        static const float k_off[4][2] = {{1.2f, 0}, {-1.2f, 0}, {0, 1.2f}, {0, -1.2f}};
        for (int k = 0; k < 4; k++) {
            float q[3] = {p[0] + k_off[k][0], p[1], p[2] + k_off[k][1]};
            int c = bk_cell_of(g, q);
            if (bk_bit(solid, c) && bk_bit(D->removed, c) && bk_foot_has(f, q[0], q[2])) return e;
        }
    }
    return -1;
}
static void props_step(void) {
    int here = game_loc(), any = 0;
    for (int e = 0; e < BK_TABLE && !any; e++) any = G.dmg[e].used && G.dmg[e].loc == here;
    if (!any) return;
    uint32_t w = rd(WORLD_PTR), spm = w ? rd(w + 0x0c) : 0;
    if (!ok(spm)) return;
    int32_t n = (int32_t)rd(spm + SPM_COUNT);
    if (n <= 0 || n > 128) return;
    uint32_t mark = G.updates | 1u;
    for (int32_t i = 0; i < n; i++) {
        uint32_t prop = rd(spm + SPM_OBJS + 4u * (uint32_t)i);
        if (!ok(prop) || rd(prop) != HULK_PROP_VFT) continue;
        if (*(const uint8_t*)PTR(prop + 0x194) || rd(prop + 0x148)) continue;       /* (indestructible; carried) */
        int32_t mode = (int32_t)rd(prop + 0xfc);
        if (mode == 2 || mode == 3) continue;                                     /* (thrown, flying) */
        float p[3];
        if (!prop_pos(prop, p)) continue;
        int k = -1, fr = -1;
        for (int j = 0; j < MAX_PROPS; j++) {
            if (G.props[j].prop == prop) k = j;
            if (!G.props[j].prop && fr < 0) fr = j;
        }
        if (k >= 0) G.props[k].seen = mark;
        if (k >= 0 && G.props[k].stage >= 2) continue;
        int e = unsupported(p, here);
        if (e < 0) continue;
        if (k < 0) {
            if (fr < 0) continue;
            k = fr;
            G.props[k].prop = prop, G.props[k].stage = 0, G.props[k].at = G.updates, G.props[k].seen = mark;
        }
        bk_prop* P = &G.props[k];
        const bk_dmg* D = &G.dmg[e];
        int has_hp = *(const uint8_t*)PTR(prop + 0x110) != 0 && (int32_t)rd(prop + 0x108) > 0;
        /* (a building that went long before the prop streamed in: no break to watch, it is simply gone) */
        int quiet = D->state == BK_RUBBLE && G.updates - D->changed_at > 300 && P->at == G.updates;
        float grace = tune()->prop_grace * 30.0f;
        if (P->stage == 0 && has_hp && !quiet) {
            ff_call_this(0x001d6ec0u, prop, 3, 1000000u, 0u, 1u);
            P->stage = 1, P->at = G.updates;
            G.props_broken++;
            if (log_level())
                blog("hulk: break: update %u: prop 0x%08x at %.1f %.1f %.1f lost its support (building %d.%d): "
                     "broken\n", G.updates, prop, (double)p[0], (double)p[1], (double)p[2], D->loc, D->bid);
        } else if (P->stage == 0 || (float)(G.updates - P->at) >= grace) {
            ff_call_this(0x001d6770u, prop, 0);
            P->stage = 2, P->at = G.updates;
            G.props_ended++;
            if (log_level())
                blog("hulk: break: update %u: prop 0x%08x at %.1f %.1f %.1f lost its support (building %d.%d): taken "
                     "to its end\n", G.updates, prop, (double)p[0], (double)p[1], (double)p[2], D->loc, D->bid);
        }
    }
    for (int j = 0; j < MAX_PROPS; j++)          /* (props no longer instantiated: their slot is free) */
        if (G.props[j].prop && G.props[j].seen != mark) memset(&G.props[j], 0, sizeof G.props[j]);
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
/* a hole in the building wall nearest the point (among the room meshes the queries saw), or in the building whose
 * footprint holds the point (foot_first: that first): 0 when none was found */
static int test_hit(const float* at, int collapse, int foot_first) {
    uint32_t best_mesh = 0, best_face = 0;
    float bd = 60.0f * 60.0f, bp[3] = {0, 0, 0}, bn[3] = {0, 0, 0};
    for (int i = 0; i < 32 && !foot_first; i++) {
        uint32_t mesh = G.seen[i].mesh, sd = G.seen[i].sd;
        if (!ok(mesh) || !ok(sd) || rd(mesh + CM_SD) != sd) continue;
        int room = room_ident(mesh, sd);
        const bki_room* CR = bki_room_at(room);
        const bki_index* x = CR ? bki_get(CR->loc) : 0;
        if (!x) continue;
        const uint16_t* own = x->owner[room - x->room0];
        uint32_t verts = rd(sd + SD_VERTS), faces = rd(sd + SD_FACES);
        int nf = CR->nf;
        for (int j = 0; j < nf; j++) {
            if (own[j] == BKI_NONE) continue;
            float c[3], n[3], a, b;
            uint32_t f = face_at(faces, (uint32_t)j);
            face_info(verts, f, c, n, &a, &b);
            if (fabsf(n[1]) > 0.5f || b - a < 2.0f) continue;
            /* (the point of the face's bounds nearest the point, put on the face's plane) */
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, q[3], on[3];
            for (int k = 0; k < 3; k++) {
                const float* p = vtx(verts, rd16(f + 0x10 + 2u * (uint32_t)k));
                for (int a2 = 0; a2 < 3; a2++) lo[a2] = fminf(lo[a2], p[a2]), hi[a2] = fmaxf(hi[a2], p[a2]);
            }
            for (int k = 0; k < 3; k++) q[k] = fminf(fmaxf(at[k], lo[k]), hi[k]);
            float off = (q[0] - c[0]) * n[0] + (q[1] - c[1]) * n[1] + (q[2] - c[2]) * n[2];
            for (int k = 0; k < 3; k++) on[k] = q[k] - n[k] * off;
            float dx = on[0] - at[0], dy = on[1] - at[1], dz = on[2] - at[2];
            float d = dx * dx + dy * dy + dz * dz;
            if (d < bd) bd = d, best_mesh = mesh, best_face = (uint32_t)j, memcpy(bp, on, 12), memcpy(bn, n, 12);
        }
    }
    if (log_level() && !foot_first)
        blog("hulk: break: test: update %u (present %u): the building wall nearest %.1f %.1f %.1f %s (%.1f "
                "units)\n", G.updates, SIM->frame, (double)at[0], (double)at[1], (double)at[2],
                best_mesh ? "found" : "not found", (double)sqrtf(bd));
    if (!best_mesh) {
        /* (no wall of a room in use near it: the building whose footprint holds the point takes the hole directly; its
         * rooms take it when the queries meet them) */
        int loc = game_loc();
        const bki_index* x = loc >= 0 ? bki_get(loc) : 0;
        int k = -1;
        for (int i = 0; x && i < x->nb && k < 0; i++)
            if (bk_foot_has(&x->b[i].f, at[0], at[2])) k = i;
        int e = k >= 0 ? entry_of(loc, k, x->b[k].hash, 1) : -1;
        if (e < 0) return 0;
        if (log_level())
            blog("hulk: break: test: update %u: the point is in building %s.%d\n", G.updates, bki_loc_name(loc), k);
        for (int i = 0; i < 4 && G.npending < MAX_PENDING; i++) {
            bk_hit* H = &G.pending[G.npending++];
            memset(H, 0, sizeof *H);
            H->face = (uint32_t)e, H->type = 3, H->scale = 4.0f;
            memcpy(H->p, at, 12);
            process_hits();
        }
        if (collapse && G.dmg[e].state == BK_STANDING) G.dmg[e].flags |= BKF_DUE, try_collapse(&G.dmg[e], &x->b[k].g);
        return 1;
    }
    /* (the wall's own normal: outward) */
    for (int k = 0; k < 4 && G.npending < MAX_PENDING; k++) {
        bk_hit* H = &G.pending[G.npending++];
        H->mesh = best_mesh, H->face = best_face, H->type = 3;
        memcpy(H->p, bp, 12), memcpy(H->n, bn, 12);
        H->scale = 4.0f;
        process_hits();                       /* (one update's hits count once per cell: four turns) */
    }
    if (collapse) {
        int e = hit_entry(best_mesh, best_face, 3);
        const bki_building* cb = e >= 0 ? building(&G.dmg[e], 0) : 0;
        if (cb && G.dmg[e].state == BK_STANDING && (G.dmg[e].flags |= BKF_DUE, try_collapse(&G.dmg[e], &cb->g))) {
            if (log_level())
                blog("hulk: break: test: update %u: building %d.%d collapses\n", G.updates, G.dmg[e].loc,
                        G.dmg[e].bid);
        }
    }
    return 1;
}
static void test_knob(void) {
    static int f = -2, gcol = -1, at_point;
    static float at[3];
    if (f == -2) {
        const char* e = getenv("HULK_BREAK_TEST");
        f = -1;
        if (e) at_point = sscanf(e, "%d:%d:%f:%f:%f", &f, &gcol, &at[0], &at[1], &at[2]) == 5;
    }
    if (f >= 0 && !G.test_seeded && SIM->frame >= (uint32_t)f) {
        float h[3];
        if (!hulk_pos(h)) return;
        float p[3] = {h[0], h[1] + 2.0f, h[2]};
        if (at_point) memcpy(p, at, 12);
        if (test_hit(p, 0, 0)) G.test_seeded = 1;
    }
    if (gcol >= 0 && !G.test_collapsed && SIM->frame >= (uint32_t)gcol) {
        G.test_collapsed = 1;
        for (int e = 0; e < BK_TABLE; e++)
            if (G.dmg[e].used && G.dmg[e].state == BK_STANDING && building(&G.dmg[e], 0) &&
                (G.dmg[e].flags |= BKF_DUE, try_collapse(&G.dmg[e], &building(&G.dmg[e], 0)->g))) {
                if (log_level())
                    blog("hulk: break: test: update %u (present %u): building %d.%d collapses\n", G.updates,
                            SIM->frame, G.dmg[e].loc, G.dmg[e].bid);
            }
    }
    /* HULK_BREAK_MANY=F:D0:D1:N[:C[:A]],... (wbreak3, tests): at present F the N indexed buildings of the location
     * nearest the main actor whose box centre is D0..D1 units from him (horizontally) take a hole at their middle (C=1:
     * collapse, C=2: rubble at once), within A degrees of his scene node's z row (A < 0: of the opposite way, which is the
     * way he faces and the camera looks in play3; 0: all round);
     * each spec fires once, in order (G.many_done: game state) */
    static char many[256] = {1};
    if (many[0] == 1) {
        const char* e = getenv("HULK_BREAK_MANY");
        snprintf(many, sizeof many, "%s", e ? e : "");
    }
    const char* ms = many;
    for (int si = 0; *ms; si++) {
        int mf = 0, mn = 0, mc = 0;
        float md0 = 0, md1 = 0, ma = 0;
        int got = sscanf(ms, "%d:%f:%f:%d:%d:%f", &mf, &md0, &md1, &mn, &mc, &ma);
        float h[3];
        int loc = game_loc();
        const bki_index* x = loc >= 0 ? bki_get(loc) : 0;
        if (got >= 4 && si == G.many_done && SIM->frame >= (uint32_t)mf && x && hulk_pos(h)) {
            G.many_done++;
            /* (the scene node's transform, its z row before the translation at +0x40: it points behind him) */
            float fx = 0, fz = 0, ca = -2.0f;
            uint32_t w0 = rd(WORLD_PTR), am = w0 ? rd(w0 + 0x20) : 0, actor = am ? rd(am + 0x124) : 0;
            uint32_t node = actor ? rd(actor + 0x10) : 0, t = node ? rd(node + 0x18) : 0;
            if (t && ma != 0) {
                fx = rf(t + 0x30), fz = rf(t + 0x38);
                float l = sqrtf(fx * fx + fz * fz);
                if (l > 1e-6f) fx /= l, fz /= l;
                if (ma < 0) fx = -fx, fz = -fz, ma = -ma;
                ca = cosf(ma * 3.14159265f / 180.0f);
                if (log_level())
                    blog("hulk: break: test: the sector's axis %.2f %.2f\n", (double)fx, (double)fz);
            }
            static struct { float d; int i; } near[4096];
            int nn = 0;
            for (int i = 0; i < x->nb && nn < 4096; i++) {
                const bk_grid* g = &x->b[i].g;
                float cx = g->o[0] + 0.5f * g->c[0] * (float)g->n[0], cz = g->o[2] + 0.5f * g->c[2] * (float)g->n[2];
                float d = sqrtf((cx - h[0]) * (cx - h[0]) + (cz - h[2]) * (cz - h[2]));
                if (ca > -2.0f && d > 1e-3f && ((cx - h[0]) * fx + (cz - h[2]) * fz) / d < ca) continue;
                if (d >= md0 && d <= md1) near[nn].d = d, near[nn].i = i, nn++;
            }
            for (int a2 = 1; a2 < nn; a2++)          /* (nearest first; ties by number: an ordered insertion sort) */
                for (int b2 = a2; b2 > 0 && (near[b2].d < near[b2 - 1].d ||
                                             (near[b2].d == near[b2 - 1].d && near[b2].i < near[b2 - 1].i)); b2--) {
                    float td = near[b2].d;
                    int ti = near[b2].i;
                    near[b2] = near[b2 - 1], near[b2 - 1].d = td, near[b2 - 1].i = ti;
                }
            int done = 0;
            for (int k = 0; k < nn && done < mn; k++) {
                int i = near[k].i;
                const bk_grid* g = &x->b[i].g;
                int e = entry_of(loc, i, x->b[i].hash, 1);
                if (e < 0) break;
                done++;
                if (mc) {
                    if (G.dmg[e].state == BK_STANDING) {
                        G.dmg[e].flags |= BKF_DUE | (mc == 2 ? BKF_RUBBLE_NOW : 0u);
                        try_collapse(&G.dmg[e], g);
                    }
                    continue;
                }
                /* (a hole: the solid cells of the middle columns' lower half) */
                const uint32_t* solid = bki_solid(x, &x->b[i]);
                int mx = g->n[0] / 2, mz = g->n[2] / 2;
                for (int y = 1; y < g->n[1] / 2 + 1; y++)
                    for (int dz = -1; dz <= 0; dz++)
                        for (int dx = -1; dx <= 0; dx++) remove_cell(&G.dmg[e], solid, bk_cell_at(g, mx + dx, y, mz + dz));
                support(&G.dmg[e], g, solid);
            }
            if (log_level())
                blog("hulk: break: test: update %u (present %u): %d buildings %s %.0f..%.0f units from %.0f %.0f\n",
                     G.updates, SIM->frame, done, mc ? "collapse" : "take a hole", (double)md0, (double)md1,
                     (double)h[0], (double)h[2]);
        }
        const char* c = strchr(ms, ',');
        if (!c) break;
        ms = c + 1;
    }
    /* HULK_BREAK_WALL=F,... (wbreak3, tests): at each present F the building wall nearest the main actor takes a hole
     * (as HULK_BREAK_TEST's first step; in order, G.walls_done) */
    static char walls[256] = {1};
    if (walls[0] == 1) {
        const char* e = getenv("HULK_BREAK_WALL");
        snprintf(walls, sizeof walls, "%s", e ? e : "");
    }
    const char* ws = walls;
    for (int i = 0; *ws; i++) {
        int fr = atoi(ws);
        float h[3];
        if (i == G.walls_done && SIM->frame >= (uint32_t)fr && hulk_pos(h)) {
            float p[3] = {h[0], h[1] + 2.0f, h[2]};
            if (test_hit(p, 0, 0) || SIM->frame > (uint32_t)fr + 60) G.walls_done++;
        }
        const char* c = strchr(ws, ',');
        if (!c) break;
        ws = c + 1;
    }
    /* HULK_BREAK_HITS=F:X:Y:Z[:C],...: each fires once, in order (G.hits_done: game state) */
    static char hits[512] = {1};
    if (hits[0] == 1) {
        const char* e = getenv("HULK_BREAK_HITS");
        snprintf(hits, sizeof hits, "%s", e ? e : "");
    }
    const char* s = hits;
    for (int i = 0; *s; i++) {
        int fr = 0, col = 0;
        float p[3];
        int n = sscanf(s, "%d:%f:%f:%f:%d", &fr, &p[0], &p[1], &p[2], &col);
        if (n >= 4 && i == G.hits_done && SIM->frame >= (uint32_t)fr) {
            /* (not found: tried again each update for 300 presents, while the place's rooms come into use) */
            if (test_hit(p, n == 5 && col, 1) || SIM->frame > (uint32_t)fr + 300) G.hits_done++;
        }
        const char* c = strchr(s, ',');
        if (!c) break;
        s = c + 1;
    }
}

/* (wbreak4) a protected building damaged before its mission started: its entry goes (its rooms rebuilt without it,
 * or put back), so the mission finds it whole; 1 when it had an entry */
static int restore_building(int loc, int bid) {
    int e = entry_of(loc, bid, 0, 0);
    if (e < 0) return 0;
    for (int s = 0; s < BK_ROOMS; s++) {
        bk_room* R = &G.room[s];
        if (!R->used) continue;
        int j = 0;
        while (j < R->ndmg && R->dmg[j] != e) j++;
        if (j == R->ndmg) continue;
        memmove(&R->dmg[j], &R->dmg[j + 1], sizeof R->dmg[0] * (size_t)(R->ndmg - j - 1));
        R->ndmg--;
        if (!R->ndmg) unbind(R);
        else if (R->bound) rebuild(R);
    }
    if (log_level())
        blog("hulk: break: update %u (present %u): building %s.%d restored for the mission (state %d)\n", G.updates,
             SIM->frame, bki_loc_name(loc), bid, G.dmg[e].state);
    memset(&G.dmg[e], 0, sizeof G.dmg[e]);
    memset(G.checked, 0, sizeof G.checked);
    return 1;
}

/* -------------------------------------------------------------------------------------------- per update */
static uint32_t state_hash(void) {
    uint32_t h = 2166136261u;
    for (int e = 0; e < BK_TABLE; e++) {
        const bk_dmg* D = &G.dmg[e];
        if (!D->used) continue;
        h = (h ^ ((uint32_t)D->loc << 16 | D->bid)) * 16777619u;
        for (int i = 0; i < BK_MASKW; i++) h = (h ^ D->removed[i]) * 16777619u;
        for (int i = 0; i < BK_NX * BK_NZ; i++) h = (h ^ D->rub[i]) * 16777619u;
        h = (h ^ (uint32_t)D->state) * 16777619u;
    }
    for (int s = 0; s < BK_ROOMS; s++)
        if (G.room[s].used) h = (h ^ (uint32_t)G.room[s].room ^ (uint32_t)G.room[s].nrep << 12) * 16777619u;
    h = (h ^ G.props_broken ^ G.props_ended << 16) * 16777619u;
    h = (h ^ bkm_hash()) * 16777619u;          /* (wbreak4: the mission's sets) */
    return h;
}
static void watch(void) {        /* (HULK_BREAK_LOG=2 before HULK_BREAK_FROM: where the replay is) */
    static uint32_t last;
    if (log_level() < 2 || SIM->frame / 300 == last) return;
    last = SIM->frame / 300;
    uint32_t w = rd(WORLD_PTR), g = w ? rd(w + 0x54) : 0, m = g ? rd(g + 0x28) : 0;
    char name[33] = {0};
    for (int i = 0; m && i < 32; i++) name[i] = *(const char*)PTR(m + 4 + (uint32_t)i);
    float h[3];
    if (hulk_pos(h))
        blog("hulk: break: watch: present %u: %s, the main actor at %.1f %.1f %.1f\n", SIM->frame, name,
                (double)h[0], (double)h[1], (double)h[2]);
}
void hulk_wasm_break_update(int frame, float dt) {
    (void)frame;
    bkm_timeline();                             /* (wbreak4: logs only, the row on or off) */
    if (G.on && !active()) watch();
    if (!active()) {
        /* (wcrater1) the room copies for Ground Craters alone: made again when their craters change, put back when none
         * is left in them */
        for (int s = 0; s < BK_ROOMS; s++) {
            bk_room* R = &G.room[s];
            if (!R->used || !R->bound) continue;
            if (hulk_wasm_craters_on() && R->built != built_sum(R)) rebuild(R);
            if (!hulk_wasm_craters_on() || (!R->ndmg && (!R->cdig || !R->ncut))) {
                if (hulk_crater_log())
                    blog("hulk: break: update %u (present %u): slot %d put back (no crater left in it)\n", G.updates,
                         SIM->frame, s);
                unbind(R);
            }
        }
        return;
    }
    G.updates++;
    bkm_update(game_loc(), policy(), restore_building);   /* (wbreak4: the running mission's sets) */
    test_knob();
    process_hits();
    int here = game_loc();
    for (int e = 0; e < BK_TABLE; e++) {
        bk_dmg* D = &G.dmg[e];
        if (!D->used || D->loc != here) continue;      /* (another location's buildings wait for it) */
        const bki_index* x;
        const bki_building* b = building(D, &x);
        if (!b) continue;
        if (D->state == BK_STANDING && (D->flags & BKF_DUE)) try_collapse(D, &b->g);     /* (wbreak4: a waiting one) */
        if (D->state == BK_COLLAPSING) collapse_step(D, &b->g, bki_solid(x, b), dt);
        if (D->rub_version != D->version) rubble_heights(D, &b->g, bki_solid(x, b));
    }
    for (int s = 0; s < BK_ROOMS; s++) {
        bk_room* R = &G.room[s];
        if (R->used && R->bound && R->built != built_sum(R)) rebuild(R);
    }
    static int props_on = -1;                   /* (HULK_BREAK_PROPS=0, tests: props are left alone) */
    if (props_on < 0) props_on = !getenv("HULK_BREAK_PROPS") || atoi(getenv("HULK_BREAK_PROPS")) != 0;
    if (props_on && G.updates % 3 == 0) props_step();       /* (2d) */
    if (log_level() && G.updates % 300 == 0) {
        /* (the buildings' state and the index's hash: peers and rollbacks compare them) */
        int nd = 0, nr = 0, loc = -1;
        for (int e = 0; e < BK_TABLE; e++) nd += G.dmg[e].used;
        for (int s = 0; s < BK_ROOMS; s++)
            if (G.room[s].used) nr++, loc = G.room[s].loc;
        if (loc < 0)
            for (int i = 0; i < 32 && loc < 0; i++)
                if (ok(G.seen[i].sd)) {
                    const bki_room* CR = bki_room_at(room_ident(G.seen[i].mesh, G.seen[i].sd));
                    if (CR) loc = CR->loc;
                }
        const bki_index* x = loc >= 0 ? bki_get(loc) : 0;
        blog("hulk: break: update %u (present %u): state %08x index %s %08x (%d buildings), %d damaged, %d "
                "rooms bound, %u props broken, %u taken to their end\n", G.updates, SIM->frame, state_hash(),
                x ? bki_loc_name(loc) : "-", x ? x->hash : 0, x ? x->nb : 0, nd, nr, G.props_broken, G.props_ended);
        float h[3];
        if (log_level() > 1 && hulk_pos(h))
            blog("hulk: break: update %u: the main actor at %.1f %.1f %.1f\n", G.updates, (double)h[0],
                    (double)h[1], (double)h[2]);
    }
    if (log_level() > 1 && G.updates % 300 == 0)
        blog("hulk: break: update %u (present %u): %u box and %u segment queries, %u faces dropped, %u added; %u rebuilds "
                "(%.2f ms each)\n", G.updates, SIM->frame, s_box_q, s_seg_q, s_dropped, s_added, s_rebuilds,
                s_rebuilds ? s_rebuild_ms / s_rebuilds : 0.0);
}

/* (wcrater1) craters.c changed its craters: every room mesh is asked again at its next query (bound rooms are made
 * again at the update's end, by built_sum) */
void hulk_wasm_break_rooms_changed(void) { memset(G.checked, 0, sizeof G.checked); }

/* the setting (port_settings.c apply_break: breakable / dev_break; 0 off, 1 on, 2 missions break theirs too): off puts
 * every room's own arrays back and forgets the buildings */
void hulk_wasm_break_apply(int value) {
    if (!value && G.on) {
        for (int s = 0; s < BK_ROOMS; s++) unbind(&G.room[s]);
        for (int e = 0; e < BK_TABLE; e++) G.dmg[e].used = 0;
    }
    if (!value) {
        bkm_reset();
        G.npending = 0;
        G.nblasts = 0;
        memset(G.props, 0, sizeof G.props);
        memset(G.seen, 0, sizeof G.seen);
        memset(G.checked, 0, sizeof G.checked);
    }
    G.on = value;                               /* (wbreak4: 1 protect missions' buildings, 2 missions break too) */
}

/* (wbreak5) the session ends: the game enters its front end (FUN_000865d0, GS_FRONTEND's entry: a quit from the pause
 * menu's Exit or a finished game, and the boot's first front end; a save is loaded and a new game started only from
 * there). Every damaged building is forgotten, so a game loaded or started next finds the city whole. The world is gone
 * by then (POSTGAME's FUN_00086980 unloaded its rooms, and SharedData::vfunc_2's hook put each bound room's arrays
 * back), so a slot still marked bound has no live mesh: it is dropped without writing to it. Game code calls it, so
 * rollbacks and co-op peers clear at the same update; with the row off there is nothing to clear. */
void ffgo_000865d0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_break_frontend(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    hulk_wasm_craters_session_end();            /* (wcrater1: the session's craters, likewise) */
    if (G.on || hulk_wasm_craters_on()) {
        int nd = 0, nr = 0;
        for (int e = 0; e < BK_TABLE; e++) nd += G.dmg[e].used;
        for (int s = 0; s < BK_ROOMS; s++) nr += G.room[s].used;
        if ((nd || nr) && log_level())
            blog("hulk: break: present %u: the front end: the session's %d damaged buildings forgotten (%d room slots "
                 "still in use)\n", SIM->frame, nd, nr);
        memset(G.room, 0, sizeof G.room);
        memset(G.dmg, 0, sizeof G.dmg);
        G.npending = 0;
        G.nblasts = 0;
        memset(G.props, 0, sizeof G.props);
        memset(G.seen, 0, sizeof G.seen);
        memset(G.checked, 0, sizeof G.checked);
    }
    ffgo_000865d0(ecx, edx, st, rb);
}

/* ---------------------------------------------------------------------------------------- to the runner */
#define BLOCK_WORDS (1u << 18)
static uint32_t s_block[BLOCK_WORDS];
static uint32_t s_sent_hash, s_presents;
/* one record (break_geom.h): the words written, or 0 when it doesn't fit */
static uint32_t put_record(uint32_t* r, uint32_t room, uint32_t key, const bki_index* x, const bki_building* b,
                           const bk_dmg* D) {
    uint32_t fw = ((uint32_t)(b->f.w * b->f.h) + 31) / 32, len = BK_REC_FIXED + fw;
    if (len > room) return 0;
    memset(r, 0, 4u * len);
    r[0] = len;
    r[1] = key;
    for (int k = 0; k < 3; k++) memcpy(&r[3 + k], &b->g.o[k], 4), memcpy(&r[6 + k], &b->g.c[k], 4);
    r[9] = (uint32_t)b->g.n[0] | (uint32_t)b->g.n[1] << 8 | (uint32_t)b->g.n[2] << 16;
    float prog = !D ? 0.0f : D->state == BK_RUBBLE ? 1.0f : D->state == BK_COLLAPSING ? D->collapse_t / fall_time(&b->g) : 0.0f;
    memcpy(&r[10], &prog, 4);
    r[11] = (uint32_t)b->f.x0, r[12] = (uint32_t)b->f.z0, r[13] = (uint32_t)b->f.w | (uint32_t)b->f.h << 16;
    memcpy(&r[14], &b->f.ground, 4), memcpy(&r[15], &b->f.roof, 4);
    int ncw = (ncells_of(&b->g) + 31) / 32;
    memcpy(&r[BK_REC_SOLID], bki_solid(x, b), 4u * (uint32_t)ncw);
    if (D) {
        memcpy(&r[BK_REC_SOLID + BK_MASKW], D->removed, 4 * BK_MASKW);
        memcpy(&r[BK_REC_SOLID + 2 * BK_MASKW], D->rub, BK_NX * BK_NZ);
    }
    memcpy(&r[BK_REC_FIXED], b->f.bits, 4u * fw);
    uint32_t h = 2166136261u;
    for (uint32_t i = 3; i < len; i++) h = (h ^ r[i]) * 16777619u;
    r[2] = h ^ key ^ b->hash;
    return len;
}
void hulk_wasm_break_flush(void) {
    uint32_t* w = s_block;
    uint32_t n = 2, nb = 0;
    if (G.on) {
        /* the damaged buildings of the location the game plays (their rooms drawn or not: the runner cuts what it draws;
         * the collision follows when a query meets a room) */
        int here = game_loc();
        for (int e = 0; e < BK_TABLE && nb < BK_MAX_RECORDS; e++) {
            const bk_dmg* D = &G.dmg[e];
            if (!D->used || D->loc != here) continue;
            int bound = 0;
            const bki_index* x;
            const bki_building* b = building(D, &x);
            if (!b) continue;
            for (int s = 0; s < BK_ROOMS && !bound; s++)
                bound = G.room[s].used && G.room[s].bound && G.room[s].loc == D->loc && reaches(x, b, G.room[s].room);
            uint32_t key = (uint32_t)e | (uint32_t)D->state << 16 | (uint32_t)bound << 24;
            uint32_t len = put_record(w + n, BLOCK_WORDS - n, key, x, b, D);
            if (!len) break;
            n += len, nb++;
        }
        if (show_mode() == 2 && here >= 0 && bki_get(here)) {
            /* (wbreak4) the running mission's protected (0x40000000) and no-collapse (0x20000000) buildings */
            const bki_index* x = bki_get(here);
            for (int k = 0; k < x->nb && k < BKM_BITS && nb < BK_MAX_RECORDS; k++) {
                uint32_t fl = (bkm_protected(here, k) ? 0x40000000u : 0u) | (bkm_nocollapse(here, k) ? 0x20000000u : 0u);
                if (!fl || entry_of(here, k, 0, 0) >= 0) continue;
                uint32_t len = put_record(w + n, BLOCK_WORDS - n, (uint32_t)k | BK_SHOW << 16 | 0x80000000u | fl, x,
                                          &x->b[k], 0);
                if (!len) break;
                n += len, nb++;
            }
        } else if (show_mode()) {
            /* every indexed building of the rooms the queries saw lately, by its number (picture only) */
            static uint8_t sent[0x10000 / 8];
            memset(sent, 0, sizeof sent);
            for (int i = 0; i < 32; i++) {
                if (!ok(G.seen[i].sd) || rd(G.seen[i].mesh + CM_SD) != G.seen[i].sd) continue;
                int room = room_ident(G.seen[i].mesh, G.seen[i].sd);
                const bki_room* CR = bki_room_at(room);
                const bki_index* x = CR ? bki_get(CR->loc) : 0;
                if (!x) continue;
                for (int k = 0; k < x->nb && nb < BK_MAX_RECORDS; k++) {
                    if (sent[k >> 3] >> (k & 7) & 1 || !reaches(x, &x->b[k], room)) continue;
                    sent[k >> 3] |= (uint8_t)(1u << (k & 7));
                    uint32_t fl = (bkm_protected(CR->loc, k) ? 0x40000000u : 0u) |
                                  (bkm_nocollapse(CR->loc, k) ? 0x20000000u : 0u);
                    uint32_t len = put_record(w + n, BLOCK_WORDS - n, (uint32_t)k | BK_SHOW << 16 | 0x80000000u | fl, x,
                                              &x->b[k], 0);
                    if (!len) break;
                    n += len, nb++;
                }
            }
        }
    }
    w[0] = n, w[1] = nb | (G.on ? 0x80000000u : 0u);       /* (on: the runner keeps the rooms' buffers) */
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
    if (h == s_sent_hash && ++s_presents % 120) return;
    if (!G.on && !nb && !s_sent_hash) return;
    s_sent_hash = G.on || nb ? h : 0;
    hulk_wasm_quality_apply(0x110, (int)gaddr(s_block));
}
