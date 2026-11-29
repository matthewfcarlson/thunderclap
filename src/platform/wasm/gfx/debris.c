/* Extra Debris, the module's side (wdebris1, D255 item 5; port_settings.c `debris`, Video Options > Extra Debris;
 * run/app/debris.cpp draws it; docs/destruction.md "Extra debris"; HULK_WASM_GFX=1 builds only).
 *
 * The runner throws chunks of the broken material and lit dust where the Hulk smashes things. It cannot see those
 * events in the draw stream, so two entry hooks read them here, after the original runs, and hand each one to the
 * runner at the next present as a few words through the gfx_quality import (what 0x105..0x10d, caught in app.cpp; not
 * an rm::Quality row), as lens.c hands over the camera's shake:
 *
 *   FUN_001f6cd0  the world-hit dispatcher (thiscall: face, object, &point, &normal, &direction, damage type, scale,
 *                 scale, &name, 0): every punch, stomp, shockwave step, thrown prop or bullet that hits the room's
 *                 collision mesh, before the location's Lua `Damage_<type>_<material>` adds its decal and particles.
 *                 The face's flag word (+0x16, bits 5..9) is the material, the type indexes DAT_004c8070 (Fire, Bullet,
 *                 Crush, Crack, Treadmark, Footprint, Rain, Debris, PropImpact); both are read as the game's own
 *                 strings (DAT_004c8098 / DAT_004c8070). Footprints, tread marks and rain are not smashes: skipped. (The faces play3 hits
 *                 all carry material 0, Concretewall: the runner takes the colour from the surface it draws.)
 *   FUN_0027d4f0  a state prop's transition by key (thiscall: key): 1 a hit (CSPListener fires it when a hit leaves the
 *                 prop alive; melee, weapons, shockwaves), 13 out of hit points (CSPListener 0x001d7d50), 7/8/9 a
 *                 collision with a prop or the world (AICollisionSolverAgent). The prop's state index (+0x40) before
 *                 and after says whether it broke. Only CSPHulkPropInstance (vftable 0x00422f3c) with a physics
 *                 instance (+0xa0: its transform's translation, as FUN_001d6b40 reads it) counts; its material comes
 *                 from its StatePropData's name (+0x98, the Entity's 64-bit name at +8: FUN_002672f0's hash) in the
 *                 table below.
 *
 * Every caller of both is in another TU (an entry hook misses its own TU's direct calls; FUN_0027d4f0's own recursion
 * into child props is one of those, and the parent's change is the one that counts).
 *
 * Picture only: nothing here writes game memory or calls a game function; the queue below is host state (not in
 * hulk_game_state, never snapshotted). Rollback: a resimulated frame's hooks run again, so its events are queued again
 * with their frame (SIM->frame) and identity (the face or prop and the key); the queue goes to the runner only at a
 * presented frame (gfx.c's present, never while resimulating), and the runner drops an event it has already seen (the
 * same frame window, identity or place), so debris from a frame played twice is thrown once. With the setting off the
 * hooks only call the original.
 *
 * Words (what 0x105 + i): 0 the header (bits 0..3 the kind: 1 world hit, 2 prop hit, 3 prop broken by damage, 4 prop
 * broken by a collision; 4..7 the material (DEB_* below); 8 the surface is a floor; 12..15 the damage type (world hits);
 * 16..23 the strength, 0..255), 1 the frame, 2 the identity, 3..5 the place (world), 6 the surface normal and 7 the
 * hit's direction (each 3 x 10-bit signed fractions), 8 the ground's height under it (float bits; the write of word 8
 * commits the event). What 0x111 (wpol2): 1 while the game's time moves, 0 while it stands (the pause menu).
 * HULK_DEBRIS_LOG=1 logs each event queued, 2 also the props whose name the table lacks, 3 each world hit's
 * face words. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

void hulk_wasm_quality_apply(int what, int value);     /* gfx.c */

#define WORLD_PTR 0x004dd700u          /* +0x20 the actor manager (+0x124 the main actor) */
#define DMG_TYPES 0x004c8070u          /* char*[9]: Fire, Bullet, Crush, ... */
#define MATERIALS 0x004c8098u          /* char*[19]: Concretewall, ... */
#define HULK_PROP_VFT 0x00422f3cu      /* CSPHulkPropInstance */

enum { DEB_CONCRETE, DEB_BRICK, DEB_GLASS, DEB_METAL, DEB_ICE, DEB_WOOD, DEB_DIRT, DEB_TILE, DEB_GRASS, DEB_ENERGY,
       DEB_CAR, DEB_ROCK, DEB_PLANT };
enum { K_WORLD = 1, K_PROP_HIT, K_PROP_BREAK, K_PROP_IMPACT };

static int g_on;
static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_DEBRIS_LOG") ? atoi(getenv("HULK_DEBRIS_LOG")) : 0;
    return l;
}

static int ok(uint32_t a) { return a >= XBE_BASE && a < ARENA_HI - 64u; }
static uint32_t rd(uint32_t a) { return ok(a) ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return ok(a) ? *(float*)PTR(a) : 0.0f; }
static int finite3(const float* v) {
    for (int i = 0; i < 3; i++)
        if (!(fabsf(v[i]) < 1e6f)) return 0;
    return 1;
}
/* a game string (at most n - 1 characters) into out */
static void rstr(uint32_t a, char* out, int n) {
    int i = 0;
    if (ok(a))
        for (; i < n - 1; i++) {
            char c = *(const char*)PTR(a + (uint32_t)i);
            if (!c) break;
            out[i] = c;
        }
    out[i] = 0;
}

/* ------------------------------------------------------------------------------------------------ the queue */
typedef struct { uint32_t w[9]; } event;
#define QN 96
static event g_q[QN];
static int g_qn;
static uint32_t g_dropped;

static uint32_t pack_dir(const float* v) {
    uint32_t r = 0;
    for (int i = 0; i < 3; i++) {
        float x = v[i] < -1 ? -1 : v[i] > 1 ? 1 : v[i];
        r |= ((uint32_t)(int32_t)lrintf(x * 511.0f) & 0x3ffu) << (10 * i);
    }
    return r;
}
static uint32_t fbits(float f) {
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}

/* the main actor's position (lens.c's reading of his scene node); 0: none */
static int hulk_pos(float out[3]) {
    uint32_t w = rd(WORLD_PTR), am = w ? rd(w + 0x20) : 0, actor = am ? rd(am + 0x124) : 0;
    uint32_t node = actor ? rd(actor + 0x10) : 0;
    if (!node) return 0;
    uint32_t t = rd(node + 0x18), at = t ? t + 0x40 : node + 4;
    for (int i = 0; i < 3; i++) out[i] = rf(at + 4u * (uint32_t)i);
    return finite3(out);
}

/* the ground under a point the runner's chunks land on: the point itself on a floor; else the main actor's feet when
 * he is near and below it (a wall he punches, a prop he breaks), else a little below the point */
static float ground_under(const float* p, int floor) {
    if (floor) return p[1];
    float h[3];
    if (hulk_pos(h)) {
        float dx = p[0] - h[0], dz = p[2] - h[2];
        if (dx * dx + dz * dz < 40.0f * 40.0f && h[1] <= p[1] + 0.5f && p[1] - h[1] < 25.0f) return h[1];
    }
    return p[1] - 1.0f;
}

static void push(uint32_t head, uint32_t id, const float* pos, const float* n, const float* dir, float ground) {
    if (g_qn >= QN) {
        g_dropped++;
        return;
    }
    event* e = &g_q[g_qn++];
    e->w[0] = head;
    e->w[1] = SIM->frame;
    e->w[2] = id;
    for (int i = 0; i < 3; i++) e->w[3 + i] = fbits(pos[i]);
    e->w[6] = pack_dir(n);
    e->w[7] = pack_dir(dir);
    e->w[8] = fbits(ground);
}

/* wpol2: whether the game's time moved since the last present (an UpdateSimulation with dt > 0: tutorial_skip.c's
 * hook calls hulk_wasm_debris_update): none in the pause menu, the front end or a load, so the runner's debris stands
 * still there (what 0x111, 1 moving, sent at a change). Host state like the queue: a rollback's resimulated updates
 * set it again before the frontier's present, the only one that sends. */
static int g_moved;
void hulk_wasm_debris_update(float dt) {
    if (dt > 0.0f) g_moved = 1;
}

/* the queue to the runner (gfx.c's present, not while resimulating) */
void hulk_wasm_debris_flush(void) {
    static uint32_t sent = ~0u;
    uint32_t moving = g_on ? (uint32_t)g_moved : 1u;
    if (moving != sent) hulk_wasm_quality_apply(0x111, (int)(sent = moving));
    g_moved = 0;
    for (int k = 0; k < g_qn; k++)
        for (uint32_t i = 0; i < 9; i++) hulk_wasm_quality_apply((int)(0x105u + i), (int)g_q[k].w[i]);
    g_qn = 0;
    if (g_dropped && log_level()) fprintf(stderr, "hulk: debris: %u events dropped (queue full)\n", g_dropped);
    g_dropped = 0;
}

void hulk_wasm_debris_apply(int value) {
    g_on = value != 0;
    if (!g_on) g_qn = 0;
    hulk_wasm_quality_apply(35, value);           /* (run/app/rm_pass.h kDebris) */
}

/* ---------------------------------------------------------------------------------------------- world hits */
/* a material name (the game's: "Concretewall", "Dirtfloor", ...) as DEB_*, and whether it is a floor */
static int material_of(const char* s, int* floor) {
    *floor = strstr(s, "floor") || strstr(s, "Floor");
    static const struct { const char* k; int m; } t[] = {
        {"oncrete", DEB_CONCRETE}, {"rick", DEB_BRICK}, {"lass", DEB_GLASS}, {"etal", DEB_METAL}, {"Ice", DEB_ICE},
        {"ood", DEB_WOOD},         {"irt", DEB_DIRT},   {"ile", DEB_TILE},  {"rass", DEB_GRASS}, {"nergy", DEB_ENERGY},
        {"ybrid", DEB_METAL},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (strstr(s, t[i].k)) return t[i].m;
    return DEB_CONCRETE;
}

void ffgo_001f6cd0(uint32_t, uint32_t, void*, void*);
void hulk_wasm_rumble_world_hit(uint32_t face, uint32_t pp, uint32_t type, float scale);     /* rumble.c */
/* breakable.c (wbreak1): the hit's damage to a breakable building, queued for the update's end */
void hulk_wasm_break_world_hit(uint32_t face, uint32_t obj, const float* p, const float* n, uint32_t type,
                               float scale);
void ffh_hulk_app_world_hit(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t face = ARG(0), pp = ARG(2), np = ARG(3), dp = ARG(4), type = ARG(5), obj = ARG(1);
    float scale = ARGF(6);
    ffgo_001f6cd0(ecx, edx, st, rb);
    hulk_wasm_rumble_world_hit(face, pp, type, scale);    /* rumble.c (wrumble1): stomps, smashes, footfalls */
    if (ok(pp) && ok(np) && type <= 8) {
        float bp[3], bn[3];
        for (int i = 0; i < 3; i++) bp[i] = rf(pp + 4u * (uint32_t)i), bn[i] = rf(np + 4u * (uint32_t)i);
        if (finite3(bp) && finite3(bn)) hulk_wasm_break_world_hit(face, obj, bp, bn, type, scale);
    }
    if (!g_on || !ok(face) || !ok(pp) || type > 8) return;
    uint32_t mat = (*(uint16_t*)PTR(face + 0x16) >> 5) & 0x1fu;
    if (mat >= 0x12) return;                      /* (0x12: no reaction; past it: none) */
    char tn[24], mn[32];
    rstr(rd(DMG_TYPES + 4u * type), tn, sizeof tn);
    rstr(rd(MATERIALS + 4u * mat), mn, sizeof mn);
    if (!strcmp(tn, "Footprint") || !strcmp(tn, "Treadmark") || !strcmp(tn, "Rain")) return;
    float p[3], n[3] = {0, 1, 0}, d[3] = {0, -1, 0};
    for (int i = 0; i < 3; i++) p[i] = rf(pp + 4u * (uint32_t)i);
    if (ok(np))
        for (int i = 0; i < 3; i++) n[i] = rf(np + 4u * (uint32_t)i);
    if (ok(dp))
        for (int i = 0; i < 3; i++) d[i] = rf(dp + 4u * (uint32_t)i);
    if (!finite3(p) || !finite3(n) || !finite3(d)) return;
    float nl = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (nl > 1e-4f) n[0] /= nl, n[1] /= nl, n[2] /= nl;
    if (dl > 1e-4f) d[0] /= dl, d[1] /= dl, d[2] /= dl;
    int floor;
    int m = material_of(mn, &floor);
    if (n[1] > 0.7f) floor = 1;
    else if (n[1] < 0.5f) floor = 0;
    float s = scale > 0 && scale < 100 ? scale : 1.0f;
    uint32_t str = (uint32_t)fminf(s * 100.0f, 255.0f);
    uint32_t head = K_WORLD | (uint32_t)m << 4 | (uint32_t)floor << 8 | type << 12 | str << 16;
    push(head, face ^ type * 0x9e3779b1u, p, n, d, ground_under(p, floor));
    if (log_level() > 2) {
        const uint16_t* fw = (const uint16_t*)PTR(face);
        fprintf(stderr, "hulk: debris: face 0x%08x obj 0x%08x:", face, ARG(1));
        for (int i = 0; i < 12; i++) fprintf(stderr, " %04x", fw[i]);
        fprintf(stderr, "\n");
    }
    if (log_level())
        fprintf(stderr, "hulk: debris: frame %u: world hit %s on %s at %.1f %.1f %.1f n %.2f %.2f %.2f scale %.2f\n",
                SIM->frame, tn, mn, (double)p[0], (double)p[1], (double)p[2], (double)n[0], (double)n[1],
                (double)n[2], (double)s);
}

/* --------------------------------------------------------------------------------------------------- props */
/* StatePropData names (the props of the player's disc that break into something other than concrete) by material:
 * each is hashed as FUN_002672f0 hashes an Entity's name, whole and by its parts around '_' */
static const struct { int m; const char* names; } k_props[] = {
    {DEB_CAR, "carPT car1 carA carWreck taxi policecar ambulance suv1 van cubeVan pickUp1 bus1 busGreyHound samson "
              "militaryJeep cargoTruckLite cargo_truck craneTruck rig rigTrailerLrg tankerOil forklift div_transport "
              "bradley tank01 tank02 mlrs mlrsRubble M1RubbleChassis M1RubbleTurret blackhawk commanche01 commanche02 "
              "harrier01 harrier02"},
    {DEB_METAL, "streetLight streetLightDouble streetLampPost stopLightDouble electricalPole electricalTower "
                "electricalPoleSPAWN dumpster1 airCon oilBarrel propaneTank propaneSPAWN newsStand gasGenerator "
                "elecGenerator elecGeneratorStationary elecSubStation chainFence electricFence floodLight spotLight "
                "containerLrg cargo cargoPile cargoCrateBlackhawk commMast commsTower metalGirder1 garageDoor "
                "manhole signMilitary01 stationSign gasSign gasSignBowl burgerSign waterTower waterTower3 oilPump "
                "smokeStack goalpost hydraulicLift dewar fuelRodContainer mercyContainer abomContainer "
                "vaultBlastDoor vaultHatch checkPointGate"},
    {DEB_GLASS, "busshelter phoneBooth triskGlass tollBooth billboardA billboardV bioResearchSign1 eTowerClub "
                "coveredWalkway"},
    {DEB_WOOD, "woodenClub1 bannersCabin grandStand churchDoor churchBackDoor churchFence churchGate cargoCratePiece01"},
    {DEB_PLANT, "treeCrabtree treeCrabtreeSpawn treeEvergreen treeEvergreenSpawn treeOutskirt treeOutskirtSpawn palmtree "
                "palmtreeSpawn"},
    {DEB_ROCK, "boulderC boulderDH boulderL boulderT hoodooA hoodooB hoodooEpicB hoodooEpicC DHColumnRock "
               "DHColumnRockSpawn canyonBridge"},
};
#define PN 512
static struct { uint64_t h; int m; } g_pn[PN];
static int g_pnn = -1;
static uint64_t name_hash(const char* s, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = v * 0x1003fULL ^ (uint64_t)(int64_t)(signed char)s[i];
    return v;
}
static void pn_add(const char* s, size_t n, int m) {
    if (g_pnn < PN) g_pn[g_pnn].h = name_hash(s, n), g_pn[g_pnn++].m = m;
}
static void pn_init(void) {
    g_pnn = 0;
    for (unsigned k = 0; k < sizeof k_props / sizeof k_props[0]; k++) {
        const char* s = k_props[k].names;
        while (*s) {
            while (*s == ' ') s++;
            const char* e = s;
            while (*e && *e != ' ') e++;
            if (e > s) {
                char full[96];
                size_t n = (size_t)(e - s) < 40 ? (size_t)(e - s) : 40;
                pn_add(s, n, k_props[k].m);                       /* "carPT" */
                memcpy(full, s, n), full[n] = '_', memcpy(full + n + 1, s, n);
                pn_add(full, 2 * n + 1, k_props[k].m);            /* "carPT_carPT" (the chunk's name) */
            }
            s = e;
        }
    }
}
static int prop_material(uint32_t node, uint64_t* h) {
    if (g_pnn < 0) pn_init();
    uint32_t data = rd(node + 0x98);
    *h = data ? (uint64_t)rd(data + 8) | (uint64_t)rd(data + 12) << 32 : 0;
    for (int i = 0; i < g_pnn; i++)
        if (g_pn[i].h == *h) return g_pn[i].m;
    return -1;
}

void ffgo_0027d4f0(uint32_t, uint32_t, void*, void*);
int hulk_wasm_rumble_wants_props(void);                                                     /* rumble.c */
void hulk_wasm_rumble_prop(uint32_t prop, uint32_t key, int broke, const float* p);
void ffh_hulk_app_prop_event(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t key = ARG(0);
    int rumble = hulk_wasm_rumble_wants_props();      /* rumble.c (wrumble1): a prop broken near a Hulk */
    int on = (g_on || rumble) && ok(ecx) && rd(ecx) == HULK_PROP_VFT && (key == 1 || key == 13 || (key >= 7 && key <= 9));
    int32_t before = on ? (int32_t)rd(ecx + 0x40) : 0;
    ffgo_0027d4f0(ecx, edx, st, rb);
    if (!on) return;
    int32_t after = (int32_t)rd(ecx + 0x40);
    int changed = after != before && before != -1;
    if (key != 1 && !changed) return;             /* (a collision that broke nothing) */
    uint32_t pi = rd(ecx + 0xa0), m0 = pi ? rd(pi + 0x10) : 0;
    if (!m0) return;
    float p[3];
    for (int i = 0; i < 3; i++) p[i] = rf(m0 + 0x40u + 4u * (uint32_t)i);
    if (!finite3(p)) return;
    if (rumble) hulk_wasm_rumble_prop(ecx, key, changed, p);
    if (!g_on) return;
    uint64_t h;
    int m = prop_material(ecx, &h);
    if (m < 0) {
        if (log_level() > 1)
            fprintf(stderr, "hulk: debris: frame %u: prop 0x%08x name 0x%016llx not in the table\n", SIM->frame, ecx,
                    (unsigned long long)h);
        m = DEB_CONCRETE;
    }
    /* away from the main actor (he is what hit it, nearly always), and up */
    float d[3] = {0, 0, 0}, n[3] = {0, 1, 0}, hp[3];
    if (hulk_pos(hp)) {
        d[0] = p[0] - hp[0], d[2] = p[2] - hp[2];
        float l = sqrtf(d[0] * d[0] + d[2] * d[2]);
        if (l > 1e-3f) d[0] /= l, d[2] /= l;
        else d[0] = d[2] = 0;
    }
    int kind = !changed ? K_PROP_HIT : key == 13 || key == 1 ? K_PROP_BREAK : K_PROP_IMPACT;
    uint32_t str = kind == K_PROP_HIT ? 60u : 200u;
    uint32_t head = (uint32_t)kind | (uint32_t)m << 4 | str << 16;
    /* (the prop's ground: its own place, a transform at its pivot, mostly its base) */
    push(head, ecx ^ key * 0x85ebca6bu ^ (uint32_t)after * 0xc2b2ae35u, p, n, d, ground_under(p, 0));
    if (log_level())
        fprintf(stderr, "hulk: debris: frame %u: prop 0x%08x (0x%016llx, material %d) key %u state %d -> %d at %.1f "
                "%.1f %.1f\n", SIM->frame, ecx, (unsigned long long)h, m, key, before, after, (double)p[0],
                (double)p[1], (double)p[2]);
}
