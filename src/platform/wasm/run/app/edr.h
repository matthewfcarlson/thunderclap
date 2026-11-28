// HDR output (wedr1, D255; edr.cpp, docs/hdr-shadows.md "HDR output"): what the tone map (hdr.cpp) and the present
// composite (hud.cpp) need from the EDR pass.
#pragma once
#include <stdint.h>

namespace rm {

// the back buffer is extended range this frame (the HDR Output row on or auto, HDR on, a Metal back buffer of half
// floats with EDR): the frame is composed at the present with the tone map's gain (hud.cpp)
bool edrActive();
// the highlights' peak in the picture's gamma-encoded units (the sRGB curve of the headroom: 1 is SDR white)
float edrPeak();
// HULK_EDR_TEST=1: the gain is the peak everywhere (the HUD test: what stays at SDR white is the frame's tail)
bool edrTest();
// the tone map's gain this frame (an R16F target of the scene's size; hdr.cpp), kNoHandle (0xffff) when it did not run
void edrSetGain(uint16_t texture);
uint16_t edrGain();

} // namespace rm
