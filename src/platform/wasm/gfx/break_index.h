/* The building index (wbreak2, D258 stage 2a; gfx/break_index.c, docs/destructible-buildings.md §9): every room mesh of
 * rooms.rcf (the catalog) and, per location, its buildings found from the rooms' collision (a footprint, a cell grid, the
 * solid cells, the rooms they reach) and the building owning each collision face. Computed in the module from the
 * player's disc at the first need (wasm IEEE arithmetic over the disc's bytes: the same on every machine and build), kept
 * in host memory (derived from the disc, never snapshotted); its hash is what co-op peers compare. */
#ifndef HULK_BREAK_INDEX_H
#define HULK_BREAK_INDEX_H
#include <stdint.h>
#include "break_geom.h"

#define BKI_NONE 0xffffu

typedef struct {
    int16_t loc;            /* the location (catalog order) */
    uint16_t nf, nv;        /* the mesh's face and vertex counts */
    uint16_t local;         /* its number within the location */
    uint32_t sig1;          /* FNV-1a of its first 24 vertex words (breakable.c signature()) */
    uint32_t off, size;     /* the 0x701000a chunk in rooms.rcf */
    float lo[3], hi[3];     /* the mesh's bounds (its chunk's header) */
    char name[24];          /* the room file's name (e.g. dt_night_r512) */
} bki_room;

typedef struct {
    bk_grid g;
    bk_foot f;              /* (bits point into the index's pool) */
    uint32_t solid_off;     /* the solid cells' bits in the pool */
    uint32_t room_off;      /* its rooms (catalog numbers, a word each) in the pool */
    uint16_t nrooms, nfaces;
    uint32_t hash;
} bki_building;

typedef struct {
    int loc;                /* -1: none */
    int nb;
    bki_building* b;
    uint32_t* pool;
    int room0, nrooms;      /* catalog rooms room0 .. room0 + nrooms - 1 */
    uint16_t** owner;       /* per room of the location: the building owning each face (BKI_NONE: none) */
    uint32_t hash;          /* everything above (peers compare it) */
    double ms;              /* (host: how long it took) */
} bki_index;

int bki_catalog(void);                              /* the number of room meshes (builds the catalog once) */
const bki_room* bki_room_at(int i);
int bki_home_room(const bki_index* x, const bki_building* b, float px, float pz);   /* the room a point of it goes to */
/* the catalog room with this signature (in location loc when loc >= 0: downtown's day, dusk and night rooms share their
 * collision, so the location comes from the game), or -1 */
int bki_find_room(uint32_t nf, uint32_t nv, uint32_t sig1, int loc);
int bki_loc_find(const char* name);                 /* a location by its folder name, or -1 */
const char* bki_loc_name(int loc);
const bki_index* bki_get(int loc);                  /* the location's index (computed when it isn't the current one) */
static inline const uint32_t* bki_solid(const bki_index* x, const bki_building* b) { return x->pool + b->solid_off; }

#endif
