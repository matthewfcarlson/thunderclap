// Merged source tree (docs/merge-once.md): one TU per recovered object; the functions are edited here.
// object 0x001db770..0x001e5f10 (kind game, layer game, confidence high), dominant class CSPManager
#include "tree_prelude.h"
#include "decls/address.h"
#define TREE_TU_BEGIN namespace fn_f6cc61e0 {
#define TREE_TU_END }
#define TREE_LOCAL_CCollisionTrack
#define TREE_LOCAL_CSPHulkProp
#define TREE_LOCAL_pure3d
namespace fn_f6cc61e0 {} using namespace fn_f6cc61e0;
#include "game/global.h"
#include "game/spm_table.h"   // (wprop2) the placement table past 0x800 (port builds)

// ---- declarations shared by the functions below
inline void *operator new(size_t, void *p) { return p; }
namespace fn_f6cc61e0 {
namespace content { namespace LoadInventory {
class DynamicCasterBase {   // (fix2) was polymorphic (virtual void cast(void *p) = 0;): a record holding the game's vftable word
public:
    void *vftable;
};
} }
extern "C" char DAT_003f6340[];   // (fix2) the game's caster vftables
namespace content { namespace LoadInventory {
template <class T> class DynamicCaster : public DynamicCasterBase {   // (fix2) was polymorphic (virtual void cast(void *p);): clang's own vftable natively,
  public:                          // the game's by address now, stored by each instantiation's constructor
    DynamicCaster();
};
} }
struct Key_1e3410 {
    unsigned int lo;
    unsigned int hi;
};
struct Container_1e3410 {
    int FUN_001d5710();
    int FUN_001d5c70(int index);
};
struct Prop_1e3410 {
    char pad0[0x40];
    int startIndex;
    char pad44[0xec - 0x44];
    Container_1e3410 *items;
    char padf0[0x108 - 0xf0];
    int baseCount;
};
struct Entry_1e3410 {
    Key_1e3410 key;
    Key_1e3410 resource;
    char pad10[8];
    Prop_1e3410 *prop;
    char pad1c[6];
    short slotIndex;
    short count;
    signed char first;
    char pad27;
};
struct Slot_1e3410 {
    unsigned char flags;
    char pad[0x13];
};
template <> inline content::LoadInventory::DynamicCaster<CSPHulkProp>::DynamicCaster() { vftable = DAT_003f6340; }
class Factory_1e3410 {
public:
    virtual void f0();
    virtual void f1();
    virtual void f2();
    virtual Container_1e3410 *f3(content::LoadInventory::DynamicCaster<CSPHulkProp> *caster, unsigned int lo, unsigned int hi);
};
struct Holder44_1e3410 {
    Factory_1e3410 *FUN_00203d70();
};
struct Holder28_1e3410 {
    Holder44_1e3410 *FUN_000862a0();
};
} // namespace fn_f6cc61e0
struct World {
    void* vftable; void* parts[20];   /* (sweep2) the World's words (HulkWorld): +0x54 is CGame */
    Holder28_1e3410 *holder;
};
namespace fn_f6cc61e0 {
struct Inventory_1e3410 {
    char pad0[0x608];
    Entry_1e3410 entries[0x800];

    int FUN_001e3410(Key_1e3410 *key);
};


// 0x001e3410 FUN_001e3410 (306 B): equivalent/0x001e3410.cpp
// sym: ?FUN_001e3410@Inventory_1e3410@fn_f6cc61e0@@QAEHPAUKey_1e3410@2@@Z @8ed8299faa2e @wbd3e403aa744 @v0fa2fc3f453e
// STATUS: equivalent (tools/equiv.py level 3: 77 inputs, branch coverage 29/30, incomplete)
// FUN_001e3410 @ 0x001e3410
int Inventory_1e3410::FUN_001e3410(Key_1e3410 *key)
{
    int i;
    for (i = 0; i < HULK_SPM_N; i++) {
        if (HULK_SPM_I(entries, i).key.lo == key->lo && HULK_SPM_I(entries, i).key.hi == key->hi)
            break;
    }
    if (i >= HULK_SPM_N)
        return 0;
    Entry_1e3410 *e = &HULK_SPM_I(entries, i);

    // per-slot flag array, 0x14 bytes per slot, starting at the top of this object
    Slot_1e3410 *slot = (Slot_1e3410 *)HULK_SPM_PORT(hulk_spm_np(this, e->slotIndex) + 0x10, ((char *)this + (e->slotIndex + 0x104e) * sizeof(Slot_1e3410)));
    if ((slot->flags & 1) && e->prop != 0) {
        Prop_1e3410 *prop = e->prop;
        int total = 0;
        if (prop->baseCount > 0)
            total = prop->baseCount;
        for (int n = prop->startIndex + 1; n < prop->items->FUN_001d5710(); n++) {
            int v = prop->items->FUN_001d5c70(n);
            if (v > 0)
                total += v;
        }
        return total;
    }

    int total = 0;
    if (e->count > 0)
        total = e->count;
    int n = e->first + 1;
    Factory_1e3410 *factory = DAT_004dd700->holder->FUN_000862a0()->FUN_00203d70();
    // the original builds the caster in the (dead) key argument slot
    content::LoadInventory::DynamicCaster<CSPHulkProp> *caster =
        new ((void *)&key) content::LoadInventory::DynamicCaster<CSPHulkProp>;
    Container_1e3410 *items = factory->f3(caster, e->resource.lo, e->resource.hi);
    if (items != 0) {
        for (; n < items->FUN_001d5710(); n++) {
            int v = items->FUN_001d5c70(n);
            if (v > 0)
                total += v;
        }
    }
    return total;
}

} // namespace fn_f6cc61e0
