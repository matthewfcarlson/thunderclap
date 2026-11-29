$input v_pxbase, v_pxspec, v_fog, v_texcoord0, v_texcoord1, v_texcoord2, v_texcoord3, v_pxnormal, v_pxpos

// The rain's cover map (wpol2, run/app/raincover.cpp): a room's depth seen from above (vs_rm_cast_ff); only the depth
// is written, with no alpha test (a railing's holes are cover too). Its inputs are vs_rm_cast_ff's outputs: bgfx refuses a
// program whose fragment inputs differ from its vertex outputs.
#include <bgfx_shader.sh>

void main()
{
    gl_FragColor = vec4_splat(0.0);
}
