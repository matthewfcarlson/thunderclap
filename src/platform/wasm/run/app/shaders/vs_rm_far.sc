$input a_position, a_color0, a_texcoord0, a_texcoord1, a_weight
$output v_pxbase, v_pxspec, v_fog, v_texcoord0, v_texcoord1, v_texcoord2, v_texcoord3, v_pxnormal, v_pxpos, v_rmLayer

// The far field's rooms (wperf3, run/app/farfield.cpp, docs/far-field.md): the fixed-function vertex path of
// vs_px_ff.sh (the rooms' template draw's constants: transforms, fog depth, the HUD edge shift, texgen) on the far
// field's own vertices (position, the baked colour, two uv sets) plus each vertex's texture array layers (a_weight.xy:
// stage 0's, stage 1's). The attributes a room vertex does not carry read as the sink's vertices did: zero.
#define PX_FAR 1
#define a_normal vec3(0.0, 0.0, 0.0)
#define a_color1 vec4(0.0, 0.0, 0.0, 0.0)
#define a_texcoord2 vec2(0.0, 0.0)
#define a_texcoord3 vec2(0.0, 0.0)
#include "vs_px_ff.sh"
