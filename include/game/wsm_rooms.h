// (wslots1) CWorldStreamManager's room slots past the original's 20, for the port builds (HULK_PORT_ABI;
// docs/multiplayer.md "Streaming"). The manager keeps 20 room pools inline (+0x48, HulkWorldMemoryPool) and the two
// district pools after them; a room load takes the first free room pool (0x00207580) and its data lives in the pool's
// own dl heap, 0x25800 bytes carved from the Room Heap (heap 7) by 0x00204e40. The Room Heap holds exactly 20 such
// blocks; the app scales it (gfx/stream.c ff_boot_image_loaded: remastered, or the developer's co-op Hulks), and the
// constructor 0x00208210 then sets hulk_wsm_rooms to the slots the scaled heap holds in the original's ratio
// (20 * size / 0x2fa800, 20..HULK_WSM_ROOMS_MAX: 64 at 320%, what gfx/stream.c gives it). Slots 20.. are hulk_wsm_pools (module game state, so
// snapshots, rollbacks and a guest's restore carry them with the count), their heaps take ids 46.. (engine/heap_ext.h).
// The functions that walk the room pools (0x00204540, 0x00204e40, 0x002059d0, 0x002061e0, 0x002071e0, 0x00207580,
// 0x002088a0) reach slot i through hulk_wsm_room. Faithful runs keep 20 (the table unscaled), so every walk is the
// original's.
// (wslots2) The district slots likewise: two inline pools after the rooms (+0x4f8, "texture data" heaps 19 and 20 of
// 0x32000 bytes carved from the Stream Heap 11 by 0x00205910) and their keys at +0x570 (the next word, +0x578, is
// another table: the keys cannot grow in place). The constructor sets hulk_wsm_districts from the Stream Heap's size
// (HULK_WSM_DISTRICTS_MAX once it has grown by half, else 2); districts 2.. are hulk_wsm_dpools and
// hulk_wsm_dkeys (game state), their heaps take ids HULK_WSM_DHEAP0.. (engine/heap_ext.h). The district walks
// (0x00203db0, 0x00204540, 0x00204720, 0x00204760, 0x00205860, 0x00205910, 0x002059d0, 0x002061e0, 0x00207150,
// 0x00207580) reach district i through hulk_wsm_dpool / hulk_wsm_dkey. Only 0x00207150 (free a district slot before a
// district load) has the count as behaviour, not a bound: it unloads unwanted rooms until fewer than two districts are
// held. It keeps that threshold unless gfx/stream.c (co-op streaming, game state) raises it by the districts only extra
// Hulks hold (hulk_wsm_dlimit), so a game without co-op Hulks far out frees districts exactly as the original.
#ifndef HULK_GAME_WSM_ROOMS_H
#define HULK_GAME_WSM_ROOMS_H
#if defined(HULK_PTR64) || defined(HULK_WASM)
#include "compat/ptr.h"
#endif
#if defined(HULK_PORT_ABI)
#include "decls/managers.h"
#include "engine/heap_ext.h"
#define HULK_WSM_ROOMS_MAX 64
#define HULK_WSM_DISTRICTS_MAX 6
#define HULK_WSM_DHEAP0 (46 + HULK_HEAP_EXT_ROOMS)   // (wslots2) the heap id of district slot 2
static_assert(HULK_HEAP_EXT_ROOMS == HULK_WSM_ROOMS_MAX - 20 && HULK_HEAP_EXT_DISTRICTS == HULK_WSM_DISTRICTS_MAX - 2,
              "engine/heap_ext.h holds a heap id for every room and district slot past the original's");
extern "C" int hulk_wsm_rooms;   // the room slots (0: not set, 20); CWorldStreamManager.cpp
extern "C" HulkWorldMemoryPool hulk_wsm_pools[HULK_WSM_ROOMS_MAX - 20];
inline int hulk_wsm_nrooms() { return hulk_wsm_rooms > 20 && hulk_wsm_rooms <= HULK_WSM_ROOMS_MAX ? hulk_wsm_rooms : 20; }
// room slot i of a view array whose element 0 is the manager's pool 0 seen from byte `off` of the pool (0: the
// vftable; the state byte's offset for the views that start there)
template <class T> inline T* hulk_wsm_room(T* inl, int i, unsigned int off) {
    return i < 20 ? &inl[i] : (T*)((char*)&hulk_wsm_pools[i - 20] + off);
}
// (wslots2) the district slots
extern "C" int hulk_wsm_districts;   // the district slots (0: not set, 2); CWorldStreamManager.cpp
extern "C" int hulk_wsm_dlimit;      // 0x00207150's threshold while co-op Hulks hold districts (gfx/stream.c; 0: 2)
extern "C" HulkWorldMemoryPool hulk_wsm_dpools[HULK_WSM_DISTRICTS_MAX - 2];
extern "C" hulk_intptr hulk_wsm_dkeys[HULK_WSM_DISTRICTS_MAX - 2];
inline int hulk_wsm_ndistricts() {
    return hulk_wsm_districts > 2 && hulk_wsm_districts <= HULK_WSM_DISTRICTS_MAX ? hulk_wsm_districts : 2;
}
inline int hulk_wsm_dthreshold() {
    return hulk_wsm_dlimit > 2 && hulk_wsm_dlimit <= hulk_wsm_ndistricts() ? hulk_wsm_dlimit : 2;
}
// district slot i of a view array whose element 0 is the manager's district pool 0 (+0x4f8) seen from byte `off`
template <class T> inline T* hulk_wsm_dpool(T* inl, int i, unsigned int off) {
    return i < 2 ? &inl[i] : (T*)((char*)&hulk_wsm_dpools[i - 2] + off);
}
// district key i of a view of the keys (+0x570)
template <class T> inline T* hulk_wsm_dkey(T* inl, int i) {
    return i < 2 ? &inl[i] : (T*)&hulk_wsm_dkeys[i - 2];
}
inline int hulk_wsm_dheap(int i) { return i < 2 ? 19 + i : HULK_WSM_DHEAP0 + (i - 2); }
#endif
#endif
