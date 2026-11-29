// Breakable Buildings (wbreak3, D258 stage 2c): the damaged buildings as breakable.cpp last got them from the module,
// for the runner's other passes that draw what a building holds (the far field's rooms, Lasting Decals' copies and the
// game's live decals, Night Lights' lamps and shop fronts, the shadows' kept far map). Picture only: everything here is
// the module's export block (gfx_quality 0x110) as breakable.cpp keeps it; nothing reads or writes module memory.
//
// A surface (a render triangle or a decal by its centroid and unit normal) is gone when a building owns it (break_geom.h
// bk_owns) and the rule drops it (bk_piece_dropped: a broken cell on either side, or the building is rubble), exactly
// as breakable.cpp cuts the room draws and the module cuts the collision. A point is gone when it lies in a broken
// solid cell (or within r of one horizontally), or over a rubble footprint above its street.
#ifndef HULK_RM_BREAK_VIEW_H
#define HULK_RM_BREAK_VIEW_H
#include <stdint.h>

#include "../../gfx/break_geom.h"

namespace rm {

struct BreakBuilding {
    int state;                  // BK_STANDING / BK_COLLAPSING / BK_RUBBLE
    bk_grid g;
    bk_foot foot;
    const uint32_t* solid;      // BK_MASKW words each
    const uint32_t* removed;
    float lo[3], hi[3];         // the grid's box
    uint32_t gridHash;          // the grid and footprint (not the masks)
};
enum { kBreakSlots = BK_MAX_RECORDS };

bool breakArmed();                              // the module sends blocks (the row is or was on this session)
const BreakBuilding* breakSlot(int i);          // a damaged building (0: none in this slot, or a show record)
bool breakAny();                                // any slot holds one
uint32_t breakSerial();                         // moves at every change of any building (masks, state, grid, set)
uint32_t breakSetSerial();                      // moves when a building comes, goes or its grid changes
bool breakSurfaceGone(const float* ctr, const float* nrm);
bool breakPointGone(const float* p, float r);

} // namespace rm

#endif
