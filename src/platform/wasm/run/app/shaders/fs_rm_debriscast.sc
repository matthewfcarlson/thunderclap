$input v_pxpos

// Extra Debris chunks into the sun's shadow atlas (wpol2, vs_rm_debriscast.sc): only the depth is written.
#include <bgfx_shader.sh>

void main()
{
    gl_FragColor = vec4_splat(0.0);
}
