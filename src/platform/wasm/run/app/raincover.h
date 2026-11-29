// The rain's cover (wpol2, docs/weather.md "Cover"; run/app/raincover.cpp): where the sky is open above a point.
#pragma once
#include <stdint.h>

namespace rm {

// for a program that declares shaders/rm_cover.sh (u_rmCover[2], s_rmCover at stage 7): binds the cover map and its
// uniform before the program's submit. Without a map this frame (no weather, nothing drawn yet) the uniform says off
// (rmRainOpen = 1 everywhere) and the sampler gets the shadows' dummy depth texture.
void rainCoverBind();

} // namespace rm
