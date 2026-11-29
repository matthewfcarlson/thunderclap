// Light shafts (wrays1/wrays2, docs/light-shafts.md; run/app/rays.cpp): what the shadow pass and the soft particles
// take from the shafts.
#pragma once
#include <stdint.h>

namespace rm {

// wrays2: the shafts are on this frame and want the shadow pass's coarse far map (the world's casters beyond the
// shadows' reach, to `*end` units of view depth)
bool raysWantFar(float* end);
// wrays2: the key light the smoke scatters (rgb: its colour x the shafts' strength, the moon's share at night) and the
// phase's g; false when the shafts are off (smoke keeps wfx1's lighting)
bool raysSmoke(float rgbg[4]);

} // namespace rm
