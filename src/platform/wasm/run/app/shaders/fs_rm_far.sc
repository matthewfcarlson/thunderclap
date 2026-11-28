$input v_pxbase, v_pxspec, v_fog, v_texcoord0, v_texcoord1, v_texcoord2, v_texcoord3, v_pxnormal, v_pxpos, v_rmLayer

// The far field's rooms (wperf3, run/app/farfield.cpp, docs/far-field.md): the faithful generic texture-stage combiner
// (shaders/vp/fs_vp_stage.sh: the stages from u_pddiFrag[6..13], so any template draw's combiner combines as its own
// program does) with stages 0 and 1 sampling texture arrays: every texture of a (format, size) class is a layer of one
// array, the layer per vertex (v_rmLayer), so one draw covers the rooms of many textures. Stages 2 and 3 stay the
// template's 2D textures. The vertex colours are the rooms' baked light (unlit, as the faithful program has them).
#include <bgfx_shader.sh>
#define FS_STAGE_SAMPLERS 1
SAMPLER2DARRAY(s_pddiTex0, 0);
SAMPLER2DARRAY(s_pddiTex1, 1);
SAMPLER2D(s_pddiTex2, 2);
SAMPLER2D(s_pddiTex3, 3);
// (the arrays have the textures' own levels: one, for every location's room textures). A layer below 0: the group
// has no texture at that stage, which samples white (as the sink's empty stage does)
#define FAR_TEX(_s, _uv, _l) mix(texture2DArray(_s, vec3(_uv, max(_l, 0.0))), vec4_splat(1.0), step(_l, -0.5))
#define FAR_TEX_0(_s, _uv) FAR_TEX(_s, _uv, v_rmLayer.x)
#define FAR_TEX_1(_s, _uv) FAR_TEX(_s, _uv, v_rmLayer.y)
#define FAR_TEX_2(_s, _uv) texture2DBias(_s, _uv, u_pddiFrag[11].w)
#define FAR_TEX_3(_s, _uv) texture2DBias(_s, _uv, u_pddiFrag[13].w)
#define STAGE_TEX(_s, _uv, _i) FAR_TEX_##_i(_s, _uv)
#define v_color0 v_pxbase
#define v_color1 v_pxspec
#include "fs_vp_stage.sh"
