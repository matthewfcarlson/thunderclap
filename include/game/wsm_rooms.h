// (wslots1) CWorldStreamManager's room slots past the original's 20, for the port builds (HULK_PORT_ABI;
// docs/multiplayer.md "Streaming"). The manager keeps 20 room pools inline (+0x48, HulkWorldMemoryPool) and the two
// district pools after them; a room load takes the first free room pool (0x00207580) and its data lives in the pool's
// own dl heap, 0x25800 bytes carved from the Room Heap (heap 7) by 0x00204e40. The Room Heap holds exactly 20 such
// blocks; the app scales it (gfx/stream.c ff_boot_image_loaded: remastered, or the developer's co-op Hulks), and the
// constructor 0x00208210 then sets hulk_wsm_rooms to the slots the scaled heap holds in the original's ratio
// (20 * size / 0x2fa800, 20..HULK_WSM_ROOMS_MAX: 40 at 200%). Slots 20.. are hulk_wsm_pools (module game state, so
// snapshots, rollbacks and a guest's restore carry them with the count), their heaps take ids 46.. (engine/heap_ext.h).
// The functions that walk the room pools (0x00204540, 0x00204e40, 0x002059d0, 0x002061e0, 0x002071e0, 0x00207580,
// 0x002088a0) reach slot i through hulk_wsm_room. Faithful runs keep 20 (the table unscaled), so every walk is the
// original's.
#ifndef HULK_GAME_WSM_ROOMS_H
#define HULK_GAME_WSM_ROOMS_H
#if defined(HULK_PTR64) || defined(HULK_WASM)
#include "compat/ptr.h"
#endif
#if defined(HULK_PORT_ABI)
#include "decls/managers.h"
#define HULK_WSM_ROOMS_MAX 40
extern "C" int hulk_wsm_rooms;   // the room slots (0: not set, 20); CWorldStreamManager.cpp
extern "C" HulkWorldMemoryPool hulk_wsm_pools[HULK_WSM_ROOMS_MAX - 20];
inline int hulk_wsm_nrooms() { return hulk_wsm_rooms > 20 && hulk_wsm_rooms <= HULK_WSM_ROOMS_MAX ? hulk_wsm_rooms : 20; }
// room slot i of a view array whose element 0 is the manager's pool 0 seen from byte `off` of the pool (0: the
// vftable; the state byte's offset for the views that start there)
template <class T> inline T* hulk_wsm_room(T* inl, int i, unsigned int off) {
    return i < 20 ? &inl[i] : (T*)((char*)&hulk_wsm_pools[i - 20] + off);
}
#endif
#endif
