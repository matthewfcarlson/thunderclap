// (wprop2) CSPManager's placement table past the original's 0x800, for the port builds (HULK_PORT_ABI;
// docs/multiplayer.md "Streaming", "The props' placement table"). The manager (the World's +0x0c, built by 0x001e7470)
// keeps 0x800 items of 0x28 bytes inline at +0x608 (+0x16 the room, 0: free; +0x22 its node) and 0x800 nodes of 0x14
// at +0x14608 (+0x10 the flags, +0x12 its item), the free-item cursor at +0x1e608 and the node count at +0x1e614. The
// original's 20 rooms never fill it; co-op streaming with 40 or 64 rooms does, and then rooms that load get no props.
// The inline layout stays as it is (the fields after the arrays keep their offsets for every reader, the host's too).
// Items and nodes 0x800.. are hulk_spm_items / hulk_spm_nodes (module game state, so snapshots, rollbacks and a
// guest's restore carry them), and every block that indexes the table or bounds a walk by 0x800 (CSPManager.cpp,
// CSPManager_2.cpp, CSPManager.GS.cpp, CSPManager.iso_001dca00.cpp, CSPManager.new_plain.cpp, om/Stream.cpp) reaches
// entry i through hulk_spm_ip / hulk_spm_np / hulk_spm_item / hulk_spm_node and bounds by hulk_spm_n().
// The table in use is hulk_spm_cap entries: 0x800 until an add finds it full (0x001dd330, CSPManager::vfunc_1
// 0x001e5f10), which then grows it by 0x800 up to hulk_spm_max (hulk_spm_grow) and points the free-item cursor at the
// first new item. hulk_spm_grow sets hulk_spm_max: HULK_SPM_MAX when the world streams more than the original's 20 rooms
// (hulk_wsm_rooms, game/wsm_rooms.h: remastered or the developer's co-op Hulks), else 0x800. (A ceiling chosen in the
// constructor 0x001e7470 from the Room Heap's size went back to 0x800 later in a run, 116673; not traced.) So a game that never
// holds more than 0x800 placements (every faithful run, single-player remastered: play3 peaks at 1,420) runs the
// original's table exactly; the reset 0x001dec10 and the constructor put it back to 0x800.
#ifndef HULK_GAME_SPM_TABLE_H
#define HULK_GAME_SPM_TABLE_H
#if defined(HULK_PTR64) || defined(HULK_WASM)
#include "compat/ptr.h"
#endif
#if defined(HULK_PORT_ABI)
#define HULK_SPM_MAX 8192
extern "C" int hulk_spm_cap;       // the items and nodes in use (0: not set, 0x800); CSPManager.cpp
extern "C" int hulk_spm_max;       // its ceiling (0: not set, 0x800), set by hulk_spm_grow
extern "C" int hulk_wsm_rooms;     // (wslots1) the room slots (0: not set, 20); CWorldStreamManager.cpp
extern "C" int hulk_spm_refused;   // adds refused with the table at its ceiling (diagnostics: gfx/stream.c logs it)
extern "C" unsigned char hulk_spm_items[(HULK_SPM_MAX - 0x800) * 0x28];
extern "C" unsigned char hulk_spm_nodes[(HULK_SPM_MAX - 0x800) * 0x14];
// an add that finds the table full: grow it (the cursor to the first new item; 1) or refuse (0)
extern "C" int hulk_spm_grow(int* cursor);
inline int hulk_spm_n() { return hulk_spm_cap > 0x800 && hulk_spm_cap <= HULK_SPM_MAX ? hulk_spm_cap : 0x800; }
// item / node i of the manager m (a negative index stays the original's address arithmetic)
inline char* hulk_spm_ip(const void* m, int i) {
    return i < 0x800 ? (char*)m + 0x608 + i * 0x28 : (char*)hulk_spm_items + (i - 0x800) * 0x28;
}
inline char* hulk_spm_np(const void* m, int i) {
    return i < 0x800 ? (char*)m + 0x14608 + i * 0x14 : (char*)hulk_spm_nodes + (i - 0x800) * 0x14;
}
// element i of a view array whose element 0 is item 0 (node 0) of the manager m seen from some byte of it
template <class T> inline T* hulk_spm_item(const void* m, T* a0, int i) {
    static_assert(sizeof(T) == 0x28, "a view of the items has their stride");
    if (i < 0x800) return a0 + i;
    hulk_intptr off = (char*)a0 - ((char*)m + 0x608);
    if (off < 0 || off >= 0x28) __builtin_trap();
    return (T*)(hulk_spm_ip(m, i) + off);
}
template <class T> inline T* hulk_spm_node(const void* m, T* a0, int i) {
    static_assert(sizeof(T) == 0x14, "a view of the nodes has their stride");
    if (i < 0x800) return a0 + i;
    hulk_intptr off = (char*)a0 - ((char*)m + 0x14608);
    if (off < 0 || off >= 0x14) __builtin_trap();
    return (T*)(hulk_spm_np(m, i) + off);
}
#define HULK_SPM_N hulk_spm_n()
#define HULK_SPM_I(a, i) (*hulk_spm_item(this, &(a)[0], (i)))
#define HULK_SPM_ND(a, i) (*hulk_spm_node(this, &(a)[0], (i)))
#define HULK_SPM_PORT(p, o) (p)   // the port builds' expression, else the original's text
#else
#define HULK_SPM_N 0x800
#define HULK_SPM_I(a, i) ((a)[i])
#define HULK_SPM_ND(a, i) ((a)[i])
#define HULK_SPM_PORT(p, o) (o)
#endif
#endif
