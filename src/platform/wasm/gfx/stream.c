/* Co-op memory and streaming (wstream1; docs/multiplayer.md §19; HULK_WASM_GFX=1 builds only).
 *
 * The game heaps. core::MemoryDlAllocator heaps carved at start-up (0x0008d480 -> 0x0008d3a0 for ids 3..18) out of the
 * default heap (malloc: on this port the game arena), each sized by the XBE's table 0x00400520 ({name, size, 0} by heap
 * id; 0x0008d3a0 takes size + the third word). Nothing derives them from the console's memory: GlobalMemoryStatus
 * (0x00209f01, 64 MB here as on a retail console) is only stored (HeapSet::size). A heap that cannot serve a request
 * calls the out-of-memory callback 0x0008d320, which spins forever. With the remastered edition on (or the developer's
 * dev_coop_local > 1) the app scales the table's sizes before any game code runs (ff_boot_image_loaded, from boot.c);
 * replays, scripted tests and every faithful run keep the original sizes, so their records stay the original's. An
 * online guest restores the host's memory with the host's heaps, so every peer of a session runs the host's sizes.
 * Knob: HULK_HEAP_SCALE=P (percent, 100..400) overrides the scale wherever the scale applies; HULK_HEAP_LOG=N prints
 * every heap's use every N updates (live bytes, the most live and the highest break seen at updates since frame
 * HULK_HEAP_LOG_FROM, size).
 *
 * Streaming around every Hulk. CWorldStreamManager (the World's +0x28; pump 0x002089f0, UpdateSimulation) keeps a
 * room state per room id (+0x5a4, 0x400 bytes: 0 out, 1 resident and wanted, 2 wanted and not yet resident, 3 resident
 * and not wanted) and follows one anchor, the main actor: when his room (+0x59c) changes, the transition table's entry
 * (from, to) (+0x58c, 0x56 bytes each: from, to, loads, unloads, two lists of up to 20 room ids) is applied by
 * 0x00207a00 (2 -> wanted, 3 -> unwanted) and stored as the request (+0x590); the pump loads the nearest wanted room
 * while a request is set (one at a time, asynchronously: the handle +0xaec), and unloads the farthest unwanted rooms
 * once none is wanted. Each location's entries (0, R) list R's whole set. Rooms live in 20 fixed slots of the manager
 * (+0x48, 0x3c each; buffers of 0x25800 bytes from the Room Heap, sized for exactly 20) and their textures in two district
 * slots (+0x570): a load with no free slot writes through a null slot, so the game's own sets never pass 20 rooms and
 * two districts, old and new set together while a transition runs.
 *
 * In co-op (coop.c's Hulks) every live extra Hulk's room and set are made wanted too, in priority order (his own
 * room first, then his set nearest first), while the resident and wanted rooms stay within the 20 slots and two
 * districts; rooms only an extra Hulk wants are ours (a bitmap in game state) and go back to unwanted when no Hulk
 * wants them. After each of the main actor's transitions (an entry hook on 0x00207a00) and before each pump (0x002089f0)
 * the union is applied again; when the main actor's new set leaves no room, our rooms go first (pending ones dropped,
 * resident ones unloaded at once by the game's own 0x00207080), and the game's unwanted ones before ours. An extra
 * Hulk whose own room is not resident for STRAY updates is put back beside the main actor (coop.c, "stream").
 * (wstream3) The caps hold whenever an apply returns (the room loading now is never a victim, a state-2 room is dropped
 * even while another loads), since the pump starts the next load in the same update as a completion and 0x00207580 never
 * looks for a free slot; an asynchronous room load that would still find none waits (entry hook on 0x00207580); while a
 * load is in flight no unload frees a district (the load's parent inventory). After a
 * transition the set is the entry's to-room's (the anchor +0x59c moves after it), and the entry's loads stop being ours:
 * a room an extra Hulk asked for first and the main actor's transition then loaded stayed ours, and the caps unloaded it
 * for good (no later transition of his loads it again while he stays in the sets that hold it). (wslots1) With the
 * Room Heap scaled the manager has 40 room slots (the tree's game/wsm_rooms.h: slots 20.. and their heaps, ids 46..,
 * outside the manager object), so CAP is the manager's count: a main actor's set (up to 19 rooms) and an extra
 * Hulk's whole set fit together, and the two district slots bind first. (wslots2) 64 room slots (the Room Heap at
 * 320% whenever the heaps are scaled) and 6 district slots (the Stream Heap doubled; game/wsm_rooms.h: districts 2..
 * and their keys outside the manager object): CAP and DCAP are the manager's counts, the caps keep
 * the districts to the manager's count (DCAP), and the threshold at which the game's 0x00207150 frees a district before
 * a district load is raised from two by the districts only our rooms hold (hulk_wsm_dlimit): the main actor's own
 * districts are freed exactly as before, and a game with no co-op Hulk far out plays as the original. All of
 * it reads game state only (the session's Hulks, their positions, the manager's tables): every peer does the same at
 * the same update. Knobs: HULK_COOP_STREAM=0 (no extra rooms: measurements), HULK_STREAM_LOG=1 (promotions, drops, put-backs; each location's sets and rooms on its first
 * pump), 2 (+ the occupancy every 300 updates). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "port_settings.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

/* ------------------------------------------------------------------------------------------------ the heaps */
#define HEAP_TABLE 0x00400520u          /* {const char* name, int size, int extra} by heap id, 19 rows */
#define HEAP_SLOTS 0x00527c60u          /* MemoryHeapSlot[46]: {allocator, child, next, parent} */
#define DL_VFTABLE 0x0042b36cu          /* core::MemoryDlAllocator */
#define DL_START 0x0c
#define DL_SIZE 0x14
#define DL_BRK 0x18
#define DL_TOTAL 0x494

static int g_heap_pct = 100;            /* host state: the scale the image was given at boot (100: the original's) */

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static int16_t rs(uint32_t a) { return *(int16_t*)PTR(a); }
static float rf(uint32_t a) { return *(float*)PTR(a); }
static uint32_t A(const void* p) { return (uint32_t)(uintptr_t)p; }
#define HEAP_EXT 48                     /* (wslots1) ids 46..93: the tree's hulk_heap_ext (engine/heap_ext.h; 44 rooms,
                                         * then (wslots2) 4 districts) */
extern uint8_t hulk_heap_ext[];
static uint32_t heap_slot(uint32_t id) { return id < 46 ? HEAP_SLOTS + 16 * id : A(hulk_heap_ext) + 16 * (id - 46); }

int hulk_wasm_heap_scale(void) { return g_heap_pct; }
/* (wcoopsoak) whether the heaps were scaled for co-op, as game state: a guest that booted faithful (Remastered Off)
 * still has the original's table in its own image, while the host's memory it restores holds the scaled heaps; skins.c
 * decided from the image's table, so the guest's spawn of the host's skin picks parted from the host's at the first
 * spawn (rng, actors, poses tags at the join's first check). The flag is restored with the host's game state */
static int32_t g_roomy GAME_STATE;
int hulk_wasm_heaps_roomy(void) { return g_roomy != 0; }

/* (wmatrix1) what this game was started with and cannot change while it runs, for the co-op join's config digest (the
 * app's cfg_refusal, netplay.cpp): the Remastered Edition switch at boot, the heaps' scale and the string table's entries.
 * Host state, never in a snapshot or a recording */
static int g_boot_rem;
uint32_t hulk_wasm_str_cap(void);       /* fe_options.c */
void hulk_wasm_boot_config(char* buf, int cap) {
    snprintf(buf, (size_t)cap, "r=%d,h=%d,s=%u", g_boot_rem, g_heap_pct, hulk_wasm_str_cap());
}

/* the heap scale for a session that may play co-op: the remastered edition or the developer's co-op Hulks */
#define HEAP_PCT_COOP 200
/* (wslots2) the Room Heap's at least: 64 room slots of 0x25800 bytes in the original's ratio (the tree's
 * game/wsm_rooms.h counts them from its size), room for three Hulks' sets 600+ units apart (9,760 KiB; 6,100 at 200%) */
#define HEAP_PCT_ROOMS 320
#define ROOM_HEAP 7
void ff_boot_image_loaded(void) {
    int pct = 100;
    g_boot_rem = hulk_remastered() != 0;
    if (hulk_remastered() || hulk_setting("dev_coop_local") > 1) pct = HEAP_PCT_COOP;
    const char* e = getenv("HULK_HEAP_SCALE");
    if (pct != 100 && e && *e) {
        int v = atoi(e);
        if (v >= 100 && v <= 400) pct = v;
    }
    g_heap_pct = pct;
    g_roomy = pct > 100 && (uint64_t)*(uint32_t*)PTR(HEAP_TABLE + 12 * 0x11 + 4) * (uint32_t)pct / 100 >= 0x400000u;
    if (pct == 100) return;
    for (uint32_t id = 3; id < 19; id++) {
        uint32_t* size = (uint32_t*)PTR(HEAP_TABLE + 12 * id + 4);
        if (!*size || id == 9) continue;                            /* (9: the debug heap) */
        uint32_t p = id == ROOM_HEAP && pct < HEAP_PCT_ROOMS ? HEAP_PCT_ROOMS : (uint32_t)pct;
        uint64_t s = (uint64_t)*size * p / 100;
        *size = (uint32_t)((s + 0x7ff) & ~0x7ffull);
    }
    fprintf(stderr, "hulk: game heaps at %d%%, the Room Heap at %d%% (co-op or remastered)\n", pct,
            pct < HEAP_PCT_ROOMS ? HEAP_PCT_ROOMS : pct);
}

/* HULK_HEAP_LOG=N: every N updates each dl heap's live bytes, its peak, the break's high water and its size */
static void heap_log(void) {
    static int every = -1;
    static uint32_t hi_total[46 + HEAP_EXT], hi_brk[46 + HEAP_EXT];
    static int from = -1;
    if (every < 0) every = getenv("HULK_HEAP_LOG") ? atoi(getenv("HULK_HEAP_LOG")) : 0;
    if (every <= 0) return;
    if (from < 0) from = getenv("HULK_HEAP_LOG_FROM") ? atoi(getenv("HULK_HEAP_LOG_FROM")) : 0;   /* maxima from frame F */
    for (uint32_t id = 0; id < 46 + HEAP_EXT && (int)SIM->frame >= from; id++) {
        uint32_t a = rd(heap_slot(id));
        if (!a || rd(a) != DL_VFTABLE) continue;
        uint32_t t = rd(a + DL_TOTAL), b = rd(a + DL_BRK) - rd(a + DL_START);
        if (t > hi_total[id]) hi_total[id] = t;
        if (b > hi_brk[id]) hi_brk[id] = b;
    }
    if (SIM->frame % (uint32_t)every) return;
    char line[4096];
    int n = snprintf(line, sizeof line, "hulk: heaps f=%u (id: live/max live/max break/size KiB)", SIM->frame);
    for (uint32_t id = 0; id < 46 + HEAP_EXT && n < (int)sizeof line - 64; id++) {
        uint32_t a = rd(heap_slot(id));
        if (!a || rd(a) != DL_VFTABLE) continue;
        n += snprintf(line + n, sizeof line - (size_t)n, " %u:%u/%u/%u/%u", id, rd(a + DL_TOTAL) >> 10,
                      hi_total[id] >> 10, hi_brk[id] >> 10, rd(a + DL_SIZE) >> 10);
    }
    fprintf(stderr, "%s\n", line);
}

/* ------------------------------------------------------------------------------------------------ streaming */
#define MAXP 3
#define NROOMS 0x400
/* (wslots1) the manager's room slots: 20, or up to 64 when the Room Heap was scaled (the tree's game/wsm_rooms.h: the
 * count and slots 20.. are module game state, set by the constructor 0x00208210) */
#define ROOMS_MAX 64                    /* the tree's HULK_WSM_ROOMS_MAX */
#define DISTRICTS_MAX 6                 /* (wslots2) the tree's HULK_WSM_DISTRICTS_MAX */
extern int32_t hulk_wsm_rooms;
extern uint8_t hulk_wsm_pools[];
extern int32_t hulk_wsm_districts, hulk_wsm_dlimit;   /* (wslots2) the district slots; 0x00207150's threshold */
extern int32_t hulk_wsm_dkeys[];
#define CAP room_slots()
#define DCAP district_slots()
static int room_slots(void) { return hulk_wsm_rooms > 20 && hulk_wsm_rooms <= ROOMS_MAX ? hulk_wsm_rooms : 20; }
static int district_slots(void) {
    return hulk_wsm_districts > 2 && hulk_wsm_districts <= DISTRICTS_MAX ? hulk_wsm_districts : 2;
}
int hulk_wasm_stream_room_slots(void) { return room_slots(); }
int hulk_wasm_stream_district_slots(void) { return district_slots(); }
#define MAIN_UNRES 15                   /* (wfall1) the detector's updates */
#define STRAY 45                        /* updates an extra Hulk's room may be away before he is put back */
#define REG_PTR 0x004e231cu             /* 0x001c3d90's object: +4 the rooms (+0x28 last index, +0x2c the array) */
#define M_SLOTS 0x48                    /* 22 x 0x3c: 20 rooms, 2 districts; +4 used */
#define M_DISTRICTS 0x570               /* int[2]: the resident districts' keys (wslots2: then hulk_wsm_dkeys) */
#define M_TRANS 0x58c                   /* short* entries */
#define M_REQUEST 0x590                 /* the entry being loaded (0: none) */
#define M_NTRANS 0x594
#define M_ROOM 0x59c                    /* the anchor's room */
#define M_STATE 0x5a4                   /* char[0x400] */
#define M_BUSY 0x9a8
#define M_INFLIGHT 0xaec                /* the asynchronous load's handle */
#define M_LOCKED 0xaf5
#define E_SIZE 0x56
#define R_POS 0x20
#define R_ID 0x54
#define R_DISTRICT 0x56
#define FN_ROOM_AT 0x001c8060u          /* rooms: (vec3*, name key*) -> the room holding the point */
#define FN_ROOM_NEAR 0x001c81a0u        /* rooms: (vec3*) -> the room whose centre is nearest */
#define FN_UNLOAD 0x00207080u           /* CWorldStreamManager: unload room id now */
#define FN_NODE_POS 0x00059a50u

static struct {
    uint8_t ours[NROOMS];               /* 1: wanted only because an extra Hulk wants it */
    int32_t away[MAXP];                 /* updates player k's room has not been resident */
    int32_t put_back[MAXP];             /* 1: coop.c puts player k back */
    uint32_t mgr;                       /* the manager the bitmap belongs to */
    uint32_t trans;                     /* its table (a new location: the bitmap starts over) */
    int32_t main_unres;                 /* (wfall1) updates the main actor's room has not been resident (log only) */
} g_sm GAME_STATE;

int hulk_wasm_coop_players(void);
uint32_t hulk_wasm_coop_player(int k);
void hulk_coop_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));   /* netplay.c */

static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_STREAM_LOG") ? atoi(getenv("HULK_STREAM_LOG")) : 0;
    return l;
}

/* the rooms of the location: up to NROOMS records by id */
typedef struct {
    uint32_t rec[NROOMS];
    int16_t ids[NROOMS];
    int n;
} rooms_t;
static void rooms_read(rooms_t* r) {
    memset(r->rec, 0, sizeof r->rec);
    r->n = 0;
    uint32_t reg = rd(REG_PTR), items = reg ? rd(reg + 4) : 0;
    if (!items) return;
    int32_t last = (int32_t)rd(items + 0x28);
    uint32_t arr = rd(items + 0x2c);
    for (int32_t i = 0; arr && i <= last; i++) {
        uint32_t rec = rd(arr + 4u * (uint32_t)i);
        if (!rec) continue;
        int id = rs(rec + R_ID);
        if (id <= 0 || id >= NROOMS || r->rec[id]) continue;
        r->rec[id] = rec;
        r->ids[r->n++] = (int16_t)id;
    }
}

/* room R's set: entry (0, R)'s loads (R itself first) */
static int room_set(uint32_t m, int room, int16_t out[24]) {
    uint32_t e = rd(m + M_TRANS);
    int32_t n = (int32_t)rd(m + M_NTRANS), k = 0;
    out[k++] = (int16_t)room;
    for (int32_t i = 0; e && i < n; i++) {
        uint32_t p = e + (uint32_t)i * E_SIZE;
        if (rs(p) != 0 || rs(p + 2) != room) continue;
        int c = *(int8_t*)PTR(p + 4);
        for (int j = 0; j < c && j < 20; j++) {
            int id = rs(p + 6 + 2 * (uint32_t)j);
            if (id > 0 && id < NROOMS && id != room) out[k++] = (int16_t)id;
        }
        break;
    }
    return k;
}
static uint32_t entry_0(uint32_t m, int room) {
    uint32_t e = rd(m + M_TRANS);
    int32_t n = (int32_t)rd(m + M_NTRANS);
    for (int32_t i = 0; e && i < n; i++)
        if (rs(e + (uint32_t)i * E_SIZE) == 0 && rs(e + (uint32_t)i * E_SIZE + 2) == room) return e + (uint32_t)i * E_SIZE;
    return 0;
}

static int actor_pos(uint32_t ch, float out[3]) {
    uint32_t node = ch ? rd(ch + 0x10) : 0;
    uint32_t p[3] = {0, 0, 0};
    if (!node || !(ff_call_this(FN_NODE_POS, node, 1, A(p)) & 0xff)) return 0;
    memcpy(out, p, sizeof p);
    return 1;
}
static int room_at(const float pos[3]) {
    uint32_t reg = rd(REG_PTR), items = reg ? rd(reg + 4) : 0;
    if (!items) return 0;
    float p[3] = {pos[0], pos[1], pos[2]};
    uint32_t rec = ff_call_this(FN_ROOM_AT, items, 2, A(p), 0u);
    if (!rec) rec = ff_call_this(FN_ROOM_NEAR, items, 1, A(p));
    int id = rec ? rs(rec + R_ID) : 0;
    return id > 0 && id < NROOMS ? id : 0;
}

static void dump_location(uint32_t m, const rooms_t* r) {
    fprintf(stderr, "wsm: location %s/%s: %d rooms, %d transitions\n", (const char*)PTR(m + 4),
            (const char*)PTR(m + 0x24), r->n, (int)rd(m + M_NTRANS));
    for (int i = 0; i < r->n; i++) {
        int id = r->ids[i];
        uint32_t rec = r->rec[id];
        int16_t set[24];
        int k = room_set(m, id, set);
        char line[512];
        int n = snprintf(line, sizeof line, "wsm: room %d d%d (%.1f %.1f %.1f) set %d:", id, rs(rec + R_DISTRICT),
                         (double)rf(rec + R_POS), (double)rf(rec + R_POS + 4), (double)rf(rec + R_POS + 8), k);
        for (int j = 1; j < k && n < (int)sizeof line - 8; j++) n += snprintf(line + n, sizeof line - (size_t)n, " %d", set[j]);
        fprintf(stderr, "%s\n", line);
    }
}

typedef struct {
    int16_t id;
    int8_t tier;
    float d2;
} cand_t;

/* the districts of the rooms that hold or will hold a slot (states 1, 2, 3) */
static int districts(const uint8_t* st, const rooms_t* r, int32_t out[8]) {
    int n = 0;
    for (int i = 0; i < r->n; i++) {
        int id = r->ids[i];
        if (st[id] < 1 || st[id] > 3) continue;
        int32_t d = rs(r->rec[id] + R_DISTRICT), j;
        for (j = 0; j < n && out[j] != d; j++) {}
        if (j == n && n < 8) out[n++] = d;
    }
    return n;
}
static int occupancy(const uint8_t* st, const rooms_t* r) {
    int o = 0;
    for (int i = 0; i < r->n; i++) o += st[r->ids[i]] >= 1 && st[r->ids[i]] <= 3;
    return o;
}
static int has(const int32_t* v, int n, int32_t x) {
    for (int i = 0; i < n; i++)
        if (v[i] == x) return 1;
    return 0;
}

/* (wstream3) the room slot holding room id (active and named <location>_rNNN, as 0x00207580 names it and the load
 * completion 0x00207410 and the unload 0x00207080 look it up by 0x00204540), or -1 */
#define SLOT_SIZE 0x3c
#define M_NAME 0x24                     /* char[0x20]: the location's room prefix */
static uint32_t room_slot(uint32_t m, uint32_t i) {   /* (wslots1) room slot i's pool */
    return i < 20 ? m + M_SLOTS + SLOT_SIZE * i : A(hulk_wsm_pools) + SLOT_SIZE * (i - 20);
}
static int32_t district_key(uint32_t m, int i) {   /* (wslots2) district key i (0: free) */
    return i < 2 ? (int32_t)rd(m + M_DISTRICTS + 4 * (uint32_t)i) : hulk_wsm_dkeys[i - 2];
}
static int district_held(uint32_t m, int32_t d) {
    for (int i = 0; i < DCAP; i++)
        if (district_key(m, i) == d) return 1;
    return 0;
}
static int slot_of(uint32_t m, int id) {
    char name[64];
    snprintf(name, sizeof name, "%.31s_r%03d", (const char*)PTR(m + M_NAME), id);
    for (uint32_t i = 0; i < (uint32_t)CAP; i++) {
        uint32_t s = room_slot(m, i);
        if (*(uint8_t*)PTR(s + 4) && !strncmp((const char*)PTR(s + 5), name, 0x33)) return (int)i;
    }
    return -1;
}
/* the room the asynchronous load is filling: still wanted (state 2) and already holding its slot (0 when none) */
static int inflight_room(uint32_t m, const uint8_t* st, const rooms_t* r) {
    if (!rd(m + M_INFLIGHT)) return 0;
    for (int i = 0; i < r->n; i++)
        if (st[r->ids[i]] == 2 && slot_of(m, r->ids[i]) >= 0) return r->ids[i];
    return 0;
}

/* whether room id is the last room of its district holding or wanting a slot: its unload (0x00207080) frees the
 * district too (0x00205860). (wstream3) A load in flight keeps its district's inventory as its parent (0x00207580's ref)
 * even once the transition cancelled it (busy, room state 0), and its completion disposes the stream through it: a
 * district freed under it crashed there (a pure call on the district's destroyed inventory, 0x00263e90 -> 0x00266900) */
static int district_last(const uint8_t* st, const rooms_t* r, int id) {
    int32_t d = rs(r->rec[id] + R_DISTRICT);
    for (int i = 0; i < r->n; i++) {
        int o = r->ids[i];
        if (o != id && st[o] >= 1 && st[o] <= 3 && rs(r->rec[o] + R_DISTRICT) == d) return 0;
    }
    return 1;
}

/* one room loses its slot now (the game's own unload; it fires the room's unload events) */
static void unload_now(uint32_t m, int id, const char* why) {
    if (log_level()) fprintf(stderr, "wsm: frame %u: unload room %d now (%s)\n", SIM->frame, id, why);
    ff_call_this(FN_UNLOAD, m, 1, (uint32_t)id);
    g_sm.ours[id] = 0;
}

static void stream_apply(uint32_t m, int after_delta, int to_room) {
    uint8_t* st = (uint8_t*)PTR(m + M_STATE);
    if (m != g_sm.mgr || rd(m + M_TRANS) != g_sm.trans) {   /* another manager or location: nothing is ours */
        memset(g_sm.ours, 0, sizeof g_sm.ours);
        g_sm.mgr = m;
        g_sm.trans = rd(m + M_TRANS);
        if (log_level() && g_sm.trans) {
            static rooms_t r;
            rooms_read(&r);
            dump_location(m, &r);
        }
    }
    static int off = -1;                /* HULK_COOP_STREAM=0: the extras' rooms not streamed (measurements only) */
    if (off < 0) off = getenv("HULK_COOP_STREAM") && *getenv("HULK_COOP_STREAM") == '0';
    int n = off ? 1 : hulk_wasm_coop_players();
    int any_ours = 0;
    for (int i = 1; i < NROOMS && !any_ours; i++) any_ours = g_sm.ours[i];
    if (n < 2 && !any_ours) {
        if (hulk_wsm_dlimit) hulk_wsm_dlimit = 0;               /* (wslots2) the original's threshold */
        return;
    }
    if ((int32_t)rd(m + M_BUSY) > 0 || *(uint8_t*)PTR(m + M_LOCKED) || !rd(m + M_TRANS) || rd(m + M_NTRANS) == 0) return;
    /* (wstream3) after a transition the anchor is still the room he left (0x00208920 stores the new one after the
     * transition 0x00208040 -> 0x00207a00): the main actor's set is the entry's to-room's */
    int rm = to_room > 0 ? to_room : (int)rd(m + M_ROOM);
    if (rm <= 0 || rm >= NROOMS) return;

    static rooms_t r;                   /* (scratch: filled from game state at every call) */
    rooms_read(&r);
    if (!r.n) return;
    int16_t setm[24];
    int nm = room_set(m, rm, setm);
    uint8_t main_wants[NROOMS];
    memset(main_wants, 0, sizeof main_wants);
    for (int i = 0; i < nm; i++) main_wants[setm[i]] = 1;
    int32_t dm[8], ndm = 0;
    for (int i = 0; i < nm; i++)
        if (r.rec[setm[i]]) {
            int32_t d = rs(r.rec[setm[i]] + R_DISTRICT);
            if (!has(dm, ndm, d) && ndm < 8) dm[ndm++] = d;
        }

    /* the extra Hulks' wishes, in order: each one's own room, then the rooms of his set nearest him first */
    cand_t c[MAXP * 24];
    int nc = 0, rk[MAXP] = {0};
    for (int k = 1; k < n && k < MAXP; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float p[3];
        if (!ch || !actor_pos(ch, p)) continue;
        int room = room_at(p);
        if (!room) continue;
        rk[k] = room;
        int16_t set[24];
        int ns = room_set(m, room, set);
        for (int j = 0; j < ns; j++) {
            uint32_t rec = r.rec[set[j]];
            if (!rec) continue;
            float dx = rf(rec + R_POS) - p[0], dz = rf(rec + R_POS + 8) - p[2];
            c[nc].id = set[j], c[nc].tier = (int8_t)(j == 0 ? 0 : 1), c[nc].d2 = j == 0 ? 0.0f : dx * dx + dz * dz;
            nc++;
        }
    }
    for (int i = 1; i < nc; i++) {                              /* (insertion sort: tier, then distance, then id) */
        cand_t t = c[i];
        int j = i - 1;
        while (j >= 0 && (c[j].tier > t.tier || (c[j].tier == t.tier && (c[j].d2 > t.d2 ||
                                                                          (c[j].d2 == t.d2 && c[j].id > t.id))))) {
            c[j + 1] = c[j];
            j--;
        }
        c[j + 1] = t;
    }

    int fl = inflight_room(m, st, &r);  /* (wstream3) the room loading now */
    /* take what fits: 20 slots, two districts (whatever the extras want, the main actor's set comes first) */
    uint8_t want[NROOMS];
    memset(want, 0, sizeof want);
    int occ = occupancy(st, &r);
    int32_t dist[8];
    int nd = districts(st, &r, dist);
    int promoted = 0;
    for (int i = 0; i < nc; i++) {
        int id = c[i].id;
        if (want[id]) continue;
        uint8_t s = st[id];
        if (s == 1 || s == 2) {
            want[id] = 1;
            continue;
        }
        if (s == 3) {                                           /* resident: wanted again, no slot needed */
            st[id] = 1;
            g_sm.ours[id] = 1;
            want[id] = 1;
            continue;
        }
        if (s != 0) continue;
        int32_t d = rs(r.rec[id] + R_DISTRICT);
        if (occ + 1 > CAP || (!has(dist, nd, d) && nd >= DCAP)) continue;
        if (!has(dist, nd, d)) dist[nd++] = d;
        st[id] = 2;
        g_sm.ours[id] = 1;
        want[id] = 1;
        occ++;
        promoted++;
        if (log_level()) fprintf(stderr, "wsm: frame %u: room %d wanted for a co-op Hulk (tier %d)\n", SIM->frame, id, c[i].tier);
    }
    /* ours no Hulk wants any more: unwanted (the game unloads them), or the main actor's now */
    for (int id = 1; id < NROOMS; id++) {
        if (!g_sm.ours[id] || want[id]) continue;
        if (main_wants[id]) {
            g_sm.ours[id] = 0;
            continue;
        }
        if (st[id] == 1) st[id] = 3;
        else if (st[id] == 2 && id != fl) st[id] = 0;
        if (st[id] == 0) g_sm.ours[id] = 0;
    }
    /* the caps: the game's unwanted rooms go first, then ours, the least wanted first. (wstream3) The game's pump starts
     * the next wanted room's load as soon as one completes, in the same update and without looking for a free slot
     * (0x00207850 -> 0x00207580), so the caps must hold whenever an apply returns: a cap left over (wstream1 gave up
     * while a load was in flight) let a load start with all 20 slots held, which wrote the room's name through the null
     * slot and crashed its completion 0x00207410 (0x00204540 finds no slot: 0x00204f00 or `slot->FUN_00266220` through
     * low memory). The room being loaded is never a victim (it holds its slot; an unload would free it under the load),
     * nor, while a load is in flight, the last room of a district (district_last), and a resident room is unloaded
     * only through its slot */
    uint8_t skip[NROOMS];
    memset(skip, 0, sizeof skip);
    if (fl) skip[fl] = 1;
    occ = occupancy(st, &r);
    nd = districts(st, &r, dist);
    while (occ > CAP || nd > DCAP) {
        int victim = -1;
        for (int i = 0; i < r.n && victim < 0; i++) {           /* the game's unwanted, in another district first */
            int id = r.ids[i];
            if (st[id] == 3 && !g_sm.ours[id] && !skip[id] && !has(dm, ndm, rs(r.rec[id] + R_DISTRICT))) victim = id;
        }
        for (int i = 0; i < r.n && victim < 0 && occ > CAP; i++)
            if (st[r.ids[i]] == 3 && !g_sm.ours[r.ids[i]] && !skip[r.ids[i]]) victim = r.ids[i];
        for (int i = nc - 1; i >= 0 && victim < 0; i--) {       /* ours, the least wanted first */
            int id = c[i].id;
            if (!g_sm.ours[id] || st[id] == 0 || skip[id]) continue;
            if (nd > DCAP && occ <= CAP && has(dm, ndm, rs(r.rec[id] + R_DISTRICT))) continue;
            victim = id;
        }
        for (int id = 1; id < NROOMS && victim < 0; id++)       /* (ours no candidate names: none, normally) */
            if (g_sm.ours[id] && st[id] && !skip[id]) victim = id;
        if (victim < 0) break;                                  /* the main actor's own sets: the game's business */
        if (st[victim] == 2) {                                  /* not loading: it holds no slot yet */
            st[victim] = 0;
            g_sm.ours[victim] = 0;
            if (log_level()) fprintf(stderr, "wsm: frame %u: room %d dropped (no slot)\n", SIM->frame, victim);
        } else if (rd(m + M_INFLIGHT) && district_last(st, &r, victim)) {
            skip[victim] = 1;                                   /* (its district stays while a load is in flight) */
        } else if (slot_of(m, victim) < 0) {                    /* (no slot to free: 0x00207080 would crash) */
            skip[victim] = 1;
            hulk_coop_logf("hulk: stream: WARNING frame %u: room %d (state %d) holds no slot\n", SIM->frame, victim,
                           st[victim]);
        } else
            unload_now(m, victim, after_delta ? "the main actor's set needs the slot" : "no slot");
        occ = occupancy(st, &r);
        nd = districts(st, &r, dist);
    }
    if (occ > CAP && log_level())
        fprintf(stderr, "wsm: frame %u: %d rooms hold or want a slot (room %d loading)\n", SIM->frame, occ, fl);
    /* (wslots2) 0x00207150's threshold: two (the main actor's districts, as the original) plus the districts that only
     * our rooms hold or want, within the manager's district slots */
    {
        int32_t dg[8], ndg = 0, dx[8], ndx = 0;
        for (int i = 0; i < ndm; i++) dg[ndg++] = dm[i];
        for (int i = 0; i < r.n; i++) {
            int id = r.ids[i];
            if (st[id] < 1 || st[id] > 3 || g_sm.ours[id]) continue;
            int32_t d = rs(r.rec[id] + R_DISTRICT);
            if (!has(dg, ndg, d) && ndg < 8) dg[ndg++] = d;
        }
        for (int i = 0; i < r.n; i++) {
            int id = r.ids[i];
            if (st[id] < 1 || st[id] > 3 || !g_sm.ours[id]) continue;
            int32_t d = rs(r.rec[id] + R_DISTRICT);
            if (!has(dg, ndg, d) && !has(dx, ndx, d) && ndx < 8) dx[ndx++] = d;
        }
        int lim = 2 + ndx;
        if (lim > DCAP) lim = DCAP;
        lim = lim > 2 ? lim : 0;
        if (hulk_wsm_dlimit != lim) hulk_wsm_dlimit = lim;
    }
    /* a wanted room loads only while a request is set (0x00207850): the main actor's own entry, which says no fade */
    if (promoted && !rd(m + M_REQUEST)) {
        uint32_t e = entry_0(m, rm);
        if (e) *(uint32_t*)PTR(m + M_REQUEST) = e;
    }
    /* (wfall1) the detector: the room the main actor stands in is not resident (no floor under him) for MAIN_UNRES
     * updates while co-op Hulks stream. Log only ("hulk: floor:" lines, outside the peers' event comparison), always
     * printed so that a field log or co-op report names it (docs/multiplayer.md 26.1). */
    {
        uint32_t ch0 = hulk_wasm_coop_player(0);
        float p0[3];
        int r0 = ch0 && !after_delta && actor_pos(ch0, p0) ? room_at(p0) : 0;
        int bad = r0 && st[r0] != 1 && st[r0] != 3;
        g_sm.main_unres = bad ? g_sm.main_unres + 1 : 0;
        if (bad && (g_sm.main_unres == MAIN_UNRES || g_sm.main_unres % 300 == 0))
            hulk_coop_logf("hulk: floor: WARNING frame %u: the main actor's room %d is not resident (state %d, anchor room %d "
                           "state %d) for %d updates at (%.1f, %.1f, %.1f)\n", SIM->frame, r0, st[r0], rm, st[rm],
                           g_sm.main_unres, (double)p0[0], (double)p0[1], (double)p0[2]);
    }
    /* an extra Hulk whose room is not resident for a while is put back (coop.c) */
    for (int k = 1; k < MAXP; k++) {
        if (k >= n || !rk[k]) {
            g_sm.away[k] = 0;
            continue;
        }
        int res = st[rk[k]] == 1 || st[rk[k]] == 3;
        g_sm.away[k] = res ? 0 : g_sm.away[k] + (after_delta ? 0 : 1);
        if (g_sm.away[k] > STRAY) {
            g_sm.put_back[k] = 1;
            g_sm.away[k] = 0;
            if (log_level()) fprintf(stderr, "wsm: frame %u: player %d's room %d not resident\n", SIM->frame, k, rk[k]);
        }
    }
    if (log_level() >= 2 && !after_delta && SIM->frame % 300 == 0) {
        int s1 = 0, s2 = 0, s3 = 0, so = 0, slots = 0;
        for (int i = 0; i < r.n; i++) {
            int id = r.ids[i];
            s1 += st[id] == 1, s2 += st[id] == 2, s3 += st[id] == 3, so += g_sm.ours[id] != 0;
        }
        for (int i = 0; i < CAP; i++) slots += *(uint8_t*)PTR(room_slot(m, (uint32_t)i) + 4) != 0;
        char dk[64];
        int dn = 0, dh = 0;
        dk[0] = 0;
        for (int i = 0; i < DCAP && dn < (int)sizeof dk - 12; i++) {
            dn += snprintf(dk + dn, sizeof dk - (size_t)dn, " %d", (int)district_key(m, i));
            dh += district_key(m, i) != 0;
        }
        fprintf(stderr, "wsm: frame %u: main room %d (set %d), extras %d %d; resident %d wanted %d unwanted %d ours %d; "
                "slots %d/%d; districts %d/%d:%s; dlimit %d\n", SIM->frame, rm, nm, rk[1], rk[2], s1, s2, s3, so, slots,
                CAP, dh, DCAP, dk, (int)hulk_wsm_dlimit);
    }
}

/* (diagnostics) the room at a point and its stream state (-1: no manager) */
int hulk_wasm_stream_room_state(const float pos[3], int* room) {
    uint32_t m = g_sm.mgr;
    *room = room_at(pos);
    return m && *room ? *(uint8_t*)PTR(m + M_STATE + (uint32_t)*room) : -1;
}

/* coop.c: put player k back now? (once) */
int hulk_wasm_stream_put_back(int k) {
    if (k <= 0 || k >= MAXP || !g_sm.put_back[k]) return 0;
    g_sm.put_back[k] = 0;
    return 1;
}

/* (wuaf1) the props' placement table (CSPManager, the World's +0x0c): 0x800 items of 0x28 at +0x608 (+0x16 the room,
 * 0: free), the free-item cursor +0x1e608 and the count +0x1e614. The original's 20 rooms never fill it; co-op streaming
 * with 40+ rooms can, and then a room's props are dropped (0x001dd330 / 0x001e5f10 refuse the add). Before
 * CSPManager.cpp's 0x001e5bc0 fix a release left the cursor on a used item and the next add gave one item two nodes
 * (a prop outliving its room's pool: an indirect call through a freed object, 116489). Log-only: a full table once per
 * episode, a used cursor below the capacity (the bug's state) every time, and the peak with HULK_STREAM_LOG.
 * (wprop2) The table grows past 0x800 where the heaps are scaled (game/spm_table.h: entries 0x800.. are the tree's
 * hulk_spm_items / hulk_spm_nodes, game state; the capacity hulk_spm_cap grows by 0x800 when an add finds it full, up to
 * 8192 when more than 20 room slots stream): "full" now means at the ceiling, where the adds are refused (hulk_spm_refused counts them). With
 * HULK_STREAM_LOG the peak and each growth are logged too */
#define SPM_WORLD 0x004dd700u            /* the World (+0x0c the CSPManager) */
#define SPM_ITEMS 0x608u
#define SPM_CURSOR 0x1e608u
#define SPM_COUNT 0x1e614u
extern int32_t hulk_spm_cap, hulk_spm_refused;   /* CSPManager.cpp (wprop2) */
extern uint8_t hulk_spm_items[];
static int32_t spm_n(int32_t v) { return v > 0x800 && v <= 8192 ? v : 0x800; }
static void placement_check(void) {
    static int full, peak, cap_seen;
    uint32_t w = rd(SPM_WORLD), spm = w ? rd(w + 0x0c) : 0;
    if (!spm) return;
    int32_t c = (int32_t)rd(spm + SPM_COUNT), cur = (int32_t)rd(spm + SPM_CURSOR);
    int32_t n = spm_n(hulk_spm_cap), top = room_slots() > 20 ? 8192 : 0x800;   /* hulk_spm_grow's ceiling */
    if (c > peak) {
        if (log_level() >= 1 && c / 128 != peak / 128) hulk_coop_logf("stream: placements peak %d of %d\n", c, top);
        peak = c;
    }
    if (n != cap_seen) {
        if (log_level() >= 1 && cap_seen) hulk_coop_logf("stream: placement table now %d of %d\n", n, top);
        cap_seen = n;
    }
    if (c >= top && !full) {
        full = 1;
        hulk_coop_logf("stream: WARNING placement table full (%d, %d adds refused so far): props of newly loaded rooms "
                       "are dropped\n", top, (int)hulk_spm_refused);
    } else if (c < top - 0x80)
        full = 0;
    if (c < n && cur >= 0 && cur < n &&
        (cur < 0x800 ? rs(spm + SPM_ITEMS + 0x28u * (uint32_t)cur + 0x16)
                     : *(int16_t*)(hulk_spm_items + 0x28u * (uint32_t)(cur - 0x800) + 0x16)) != 0)
        hulk_coop_logf("stream: WARNING placement cursor %d is in use (count %d): the next add would share an item\n",
                       cur, c);
}

/* the pump 0x002089f0 (UpdateSimulation's world update): the union first */
void ffgo_002089f0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_stream_pump(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    heap_log();
    if (ecx) stream_apply(ecx, 0, 0);
    ffgo_002089f0(ecx, edx, st, rb);
    placement_check();
}

/* (wstream3) a room load (0x00207580, from the pump's 0x00207850): while co-op Hulks stream, an asynchronous load of a
 * room whose district is resident that would find no free room slot waits for the next update instead of writing
 * through the null slot (the next apply makes room; with the caps held it never waits). A district load passes when
 * the load can free a district slot itself first (0x00207150), as the caps normally leave it; (wslots2) else it waits
 * too (district_room). Faithful and single-player runs pass straight through */
static int coop_streaming(void) {
    static int off = -1;
    if (off < 0) off = getenv("HULK_COOP_STREAM") && *getenv("HULK_COOP_STREAM") == '0';
    if (!off && hulk_wasm_coop_players() >= 2) return 1;
    for (int i = 1; i < NROOMS; i++)
        if (g_sm.ours[i]) return 1;
    return 0;
}
/* (wslots2) whether 0x00207150 can make room for a district load: fewer districts held than its threshold or than the
 * slots (it stops there), or a held district whose rooms that hold or want a slot are all unwanted and not blocked (the
 * rooms 0x00204c10 finds for it to unload, after which the district goes too). Otherwise it spins: wslots1's build hung
 * there with extra Hulks far out (both district slots held by wanted rooms, nothing unwanted; 116488, 116516) */
#define R_BLOCKED 9                     /* (0x00204c10: a blocked room is never unloaded to make room) */
static int district_room(uint32_t m, const rooms_t* r) {
    const uint8_t* st = (const uint8_t*)PTR(m + M_STATE);
    int held = 0, lim = hulk_wsm_dlimit > 2 && hulk_wsm_dlimit <= DCAP ? hulk_wsm_dlimit : 2;
    for (int i = 0; i < DCAP; i++) held += district_key(m, i) > 0;
    if (held < lim || held < DCAP) return 1;
    for (int i = 0; i < DCAP; i++) {
        int32_t k = district_key(m, i), ok = 1;
        if (k <= 0) continue;
        for (int j = 0; j < r->n && ok; j++) {
            int id = r->ids[j];
            if (st[id] < 1 || st[id] > 3 || rs(r->rec[id] + R_DISTRICT) != k) continue;
            ok = st[id] == 3 && !*(uint8_t*)PTR(r->rec[id] + R_BLOCKED);
        }
        if (ok) return 1;
    }
    return 0;
}
void ffgo_00207580(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_stream_load(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int id = (int)ARG(0);
    int sync = (ARG(1) & 0xff) || *(uint8_t*)PTR(0x004e5a50u);   /* (a synchronous load unloads one room itself) */
    if (ecx && ecx == g_sm.mgr && !sync && coop_streaming() && id > 0 && id < NROOMS) {
        static rooms_t r;
        rooms_read(&r);
        int32_t d = r.rec[id] ? rs(r.rec[id] + R_DISTRICT) : 0;
        int district_resident = r.rec[id] && district_held(ecx, d);   /* (wslots2) every district slot */
        int free_room = 0;
        for (uint32_t i = 0; i < (uint32_t)CAP; i++) free_room += *(uint8_t*)PTR(room_slot(ecx, i) + 4) == 0;
        if (district_resident && !free_room) {
            static uint32_t last = ~0u;                         /* (log only: the first update of each wait) */
            if (SIM->frame != last && SIM->frame != last + 1)
                hulk_coop_logf("hulk: stream: WARNING frame %u: the load of room %d waits (no free room slot)\n",
                               SIM->frame, id);
            last = SIM->frame;
            RET(0);
            return;
        }
        if (r.rec[id] && !district_resident && !district_room(ecx, &r)) {   /* (wslots2) */
            static uint32_t last = ~0u;
            if (SIM->frame != last && SIM->frame != last + 1)
                hulk_coop_logf("hulk: stream: WARNING frame %u: the load of room %d waits (district %d: no district slot "
                               "can be freed)\n", SIM->frame, id, (int)d);
            last = SIM->frame;
            RET(0);
            return;
        }
    }
    ffgo_00207580(ecx, edx, st, rb);
}

/* a transition of the main actor's (0x00207a00, the entry's loads and unloads): the union again */
void ffgo_00207a00(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_stream_delta(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t req = ARG(0);
    ffgo_00207a00(ecx, edx, st, rb);
    /* (wstream3) the entry's loads are the game's own now: a room an extra Hulk asked for first stays ours otherwise, and
     * the caps could unload a room the main actor's set needs, which no later transition of his loads again until he
     * leaves the set (a street with no collision under him) */
    if (ecx && req && ecx == g_sm.mgr) {
        int c = *(int8_t*)PTR(req + 4);
        for (int j = 0; j < c && j < 20; j++) {
            int id = rs(req + 6 + 2 * (uint32_t)j);
            if (id > 0 && id < NROOMS) g_sm.ours[id] = 0;
        }
    }
    if (ecx) stream_apply(ecx, 1, req ? rs(req + 2) : 0);
}
