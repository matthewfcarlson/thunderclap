// Sun shadows (wr3a, docs/hdr-shadows.md): what the lighting pass's receivers need from the shadow pass.
#pragma once
#include <stdint.h>

#include "pddi/draw_sink.h"

namespace rm {

// shadows are on and drawn this frame
bool shadowsOn();
// the u_rmShadow[12] constants for a draw of the game's current pass (null: it receives no shadows); `takesWorld`: the
// draw also takes the world's shadows (it is not part of the baked world). *atlas: the depth atlas (kNoHandle: none)
const float* shadowConstants(bool takesWorld, uint16_t* atlas);
// wlook1: the draw is part of the baked world (a room: it casts into the world's row and takes only the
// characters' and objects' shadows, never its own row's)
bool shadowWorldDraw(const hulk::pddi::DrawPacket& p);
// wrays2: the light shafts' coarse far map (the world's casters from the cascades' reach to the shafts' far end):
// float[4][4], rows u, v, depth (camera space), then x its start, y its end (view distance), z its depth bias; null when
// it is not drawn this frame. *map: its depth texture
const float* shadowFarConstants(uint16_t* map);
// a 1x1 depth texture for programs that declare the shadow sampler but receive nothing
uint16_t shadowDummy();
// wpol2: a runner caster of its own (debris.cpp's chunks) into the characters' and objects' row at this present: the
// cascades' views (views[0..n-1]) and their u_rmCast rows (*rows: 4 vec4s a cascade, camera space -> the sun's clip
// space, as vs_px_ff.sh's PX_CAST). A moving caster goes in at every present (winterp2's in-between presents keep only
// the objects that did not move). n = 0: nothing casts now (Shadows off, the world pass's view not known yet)
int shadowCasters(uint16_t views[2], const float** rows);

} // namespace rm
