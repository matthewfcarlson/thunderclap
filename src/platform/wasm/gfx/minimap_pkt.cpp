// The minimap's icon draws (wmap1; gfx/minimap.c): gfx.c passes every draw packet submitted while the map is drawn
// through here with the tint of the icon being drawn (0: none). Picture only: the packet is the runner's copy.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pddi/draw_sink.h"

using namespace hulk::pddi;

extern "C" int hulk_wasm_map_log(void);

extern "C" void hulk_wasm_map_packet(void* vp, uint32_t tint, int submit)
{
    DrawPacket* p = (DrawPacket*)vp;
    if (submit && hulk_wasm_map_log() >= 2) {
        fprintf(stderr,
                "hulk: map: packet tint %06x: vp %u prog '%s' key '%s' count %u view %u lighting %u blend %u/%u/%u wm %u "
                "material %08x %08x %08x %08x tex %u/%u/%u/%u frag0 %.2f %.2f %.2f %.2f frag1 %.2f %.2f %.2f %.2f frag2 "
                "%.2f %.2f %.2f %.2f\n",
                tint, p->vertexProgram, p->programName ? p->programName : "", p->combinerKey ? p->combinerKey : "",
                p->count, p->viewMode, p->lighting, p->state.blend, p->state.srcBlend, p->state.dstBlend,
                p->state.writeMask, p->material[0], p->material[1], p->material[2], p->material[3], p->stage[0].texture,
                p->stage[1].texture, p->stage[2].texture, p->stage[3].texture, (double)p->frag[0][0], (double)p->frag[0][1],
                (double)p->frag[0][2], (double)p->frag[0][3], (double)p->frag[1][0], (double)p->frag[1][1],
                (double)p->frag[1][2], (double)p->frag[1][3], (double)p->frag[2][0], (double)p->frag[2][1],
                (double)p->frag[2][2], (double)p->frag[2][3]);
    }
    // a tinted icon: the game's unlit quad (colour = diffuse x texture: a green ring round a black glyph, white rim)
    // gets a second stage in the generic combiner, which reads its stages from frag (bgfx_draw.cpp: frag[6 + 2i] = colour
    // op, its two arguments, alpha op; frag[7 + 2i] = alpha argument 1 and 2, result): subtract (D3D op 10) with the
    // texture factor (argument 3, frag[3]) and the current colour (1). The glyph and fill come out as the tint, the
    // ring as its saturated form, the rim black; the alpha passes on. forceGeneric says to use that combiner.
    if (!tint || !p->combinerKey || strcmp(p->combinerKey, "c4.0.2a4.0.2r1") != 0 || p->frag[8][0] > 1.5f)
        return;
    p->forceGeneric = 1;
    p->frag[3][0] = (float)(tint >> 16 & 255) / 255.0f;
    p->frag[3][1] = (float)(tint >> 8 & 255) / 255.0f;
    p->frag[3][2] = (float)(tint & 255) / 255.0f;
    p->frag[3][3] = 1.0f;
    const float k[4] = {10.0f, 3.0f, 1.0f, 2.0f}, l[4] = {1.0f, 0.0f, 1.0f, 0.0f};
    memcpy(p->frag[8], k, sizeof k);
    memcpy(p->frag[9], l, sizeof l);
}
