// (wslots1) Heap ids past the registry's 46 slots, for the port builds (HULK_PORT_ABI). The registry DAT_00527c60
// (decls/data/records.h MemoryHeapSlot[46], the root 0x00527f40 right after it; 45 is the root's marker in 0x002670b0)
// has room for the room-data heaps of the manager's 20 room slots only (ids 21..40). The remastered room slots past 20
// (game/wsm_rooms.h) take ids 46..46+HULK_HEAP_EXT-1 from this extension: 0x00266e00 / 0x00266eb0 / 0x00266f00 /
// 0x00266f20 / 0x00266f40 / 0x002670b0 / 0x00267110 reach a slot through HULK_HEAP_SLOT, 0x00267280 initialises the
// extension as the registry. Ids 0..45 stay the registry's own: faithful runs never use another. The 32-bit builds see
// nothing of it.
#ifndef HULK_ENGINE_HEAP_EXT_H
#define HULK_ENGINE_HEAP_EXT_H
#if defined(HULK_PTR64) || defined(HULK_WASM)
#include "compat/ptr.h"
#endif
#if defined(HULK_PORT_ABI)
#include "decls/data/records.h"
#define HULK_HEAP_EXT 20
extern "C" MemoryHeapSlot hulk_heap_ext[HULK_HEAP_EXT];   // ids 46.. (MemoryAllocatorMalloc.cpp; module game state)
#define HULK_HEAP_SLOT(id) ((unsigned int)(id) < 46u ? &DAT_00527c60[id] : &hulk_heap_ext[(unsigned int)(id) - 46u])
#endif
#endif
