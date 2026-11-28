$input v_texcoord0

// HDR output (wedr1, hud.cpp): the finished frame under the HUD (the scene, or the upscaler's output) times the tone
// map's gain (fs_rm_edrgain.sc), into the present-size target the HUD is then drawn into at SDR values. The result
// stays in the picture's gamma-encoded units (extended past 1); fs_rm_edrout.sc takes it to the screen's linear light
// at the present. Light the effects added past 1 after the tone map (the lens flare's ghosts, the game's bloom on a
// bright core) keeps it; nothing goes past the peak (the brightest channel limited, the hue kept).
//   u_rmPost0  w: the peak
#include <bgfx_shader.sh>

SAMPLER2D(s_rmTex0, 0);
SAMPLER2D(s_rmTex1, 1);
uniform vec4 u_rmPost0;

void main()
{
    vec3 c = max(texture2DLod(s_rmTex0, v_texcoord0.xy, 0.0).rgb, vec3_splat(0.0));
    float g = texture2DLod(s_rmTex1, v_texcoord0.xy, 0.0).r;
    c *= max(g, 1.0);
    float m = max(c.r, max(c.g, c.b));
    float W = max(u_rmPost0.w, 1.0);
    if (m > W)
        c *= W / m;
    gl_FragColor = vec4(c, 1.0);
}
