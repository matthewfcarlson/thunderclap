// Rumble's mixer (wrumble1, run/app/rumble.cpp): what input.cpp plays on each pad
#pragma once
#include <stdint.h>

#define HULK_RUMBLE_PADS 4

typedef struct HulkRumbleOut {
    uint16_t lo, hi;            // the low-frequency (left, large) and high-frequency (right, small) motors
    uint16_t tl, tr;            // the impulse triggers (where the pad has them)
    uint8_t resist_r;           // the right trigger's resistance (DualSense adaptive triggers), 0 none
} HulkRumbleOut;

#ifdef __cplusplus
extern "C" {
#endif
void hulk_app_rumble_word(uint32_t i, uint32_t word);              // app.cpp's gfx_quality 0x120 + i
int hulk_rumble_mix(unsigned port, uint64_t now_ms, HulkRumbleOut* out);   // 1: something to play
#ifdef __cplusplus
}
#endif
