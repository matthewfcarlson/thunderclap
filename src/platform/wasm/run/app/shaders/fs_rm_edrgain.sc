$input v_texcoord0

// HDR output (wedr1, docs/hdr-shadows.md "HDR output"): the gain that takes the tone map's SDR picture to the screen's
// extended range. The same input as fs_rm_tonemap.sc (the half-float scene plus its glow) and the same brightest
// channel m; where the SDR curve rolls m off towards 1 above the knee, the EDR curve keeps m as it is up to 1 and
// rolls the rest off towards the peak (the headroom in the picture's gamma-encoded units), so the gain is
// edr(m) / sdr(m): 1 below the knee (the picture the game drew), up to peak / 1 on the brightest light. hdr.cpp's
// tone map writes the SDR picture as before; hud.cpp multiplies the finished frame (the game's effects, bloom, fader
// and the lens effects on it, the HUD not yet) by this gain at the present, so a fade or a colour pass dims the
// highlights with the rest.
//   u_rmPost0  x: the knee, y: the glow's strength, z: 1 when s_rmTex1 holds the glow, w: the peak (> 1)
//   u_rmPost1  x: 1 for the test pattern (HULK_EDR_TEST=1: the peak everywhere, so whatever stays at SDR is the HUD)
#include <bgfx_shader.sh>

SAMPLER2D(s_rmTex0, 0);
SAMPLER2D(s_rmTex1, 1);
uniform vec4 u_rmPost0;
uniform vec4 u_rmPost1;

void main()
{
    vec3 x = max(texture2D(s_rmTex0, v_texcoord0.xy).rgb, vec3_splat(0.0));
    if (u_rmPost0.z > 0.5)
        x += texture2D(s_rmTex1, v_texcoord0.xy).rgb * u_rmPost0.y;
    float m = max(x.r, max(x.g, x.b));
    float k = u_rmPost0.x;
    float W = max(u_rmPost0.w, 1.0001);
    float g = 1.0;
    if (m > k) {
        float s = 1.0 - k;
        float sdr = k + s * (1.0 - exp(-(m - k) / s));
        float edr = m <= 1.0 ? m : 1.0 + (W - 1.0) * (1.0 - exp(-(m - 1.0) / (W - 1.0)));
        g = edr / max(sdr, 1e-4);
    }
    if (u_rmPost1.x > 0.5)
        g = W;
    gl_FragColor = vec4(g, g, g, 1.0);
}
