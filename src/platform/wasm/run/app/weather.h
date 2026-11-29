// Weather (wrain1, D255 item 8, docs/weather.md; run/app/weather.cpp): rain, wet streets and puddles, picture only.
// The game has no weather: the runner's model decides when it rains, and its passes draw it. Nothing here reads or
// writes the module's memory (the location comes from gfx/weather.c through gfx_quality what 0x10e).
#pragma once
#include <stdint.h>

namespace rm {

// the presented frame's weather (all 0 with the Weather row Off, under a dry sky (the desert), or outside a location)
struct Weather {
    float rain;          // 0 .. 1: the rain falling now
    float wet;           // 0 .. 1: how wet the streets and walls are (builds while it rains, dries over minutes)
    float puddles;       // 0 .. 1: how far the puddles have spread (follows the wetness, slower)
    float overcast;      // 0 .. 1: the cloud cover (leads the rain)
    float flash;         // 0 .. 1: a lightning flash's light this frame
    double time;         // the display clock (interp_display_time, seconds): the rain's and ripples' animation
};
const Weather& weather();
// the sun's share under the clouds (1 clear .. 0.35 overcast): the sun shadows' and the light shafts' strength
float weatherSun();
// the reflection pass builds its G-buffer this frame for the wet ground (with Reflections Off too)
bool weatherWantsGbuffer();

} // namespace rm
