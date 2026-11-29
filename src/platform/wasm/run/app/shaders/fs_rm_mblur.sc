$input v_texcoord0

// Motion blur (wblur1, run/app/mblur.cpp): the scene copy (s_rmTex0) gathered along each pixel's blur
// (fs_rm_mbvec.sc, s_rmTex1: rg texels, b view depth), centred on the pixel. A tap nearer than the pixel (a sharper
// foreground: the Hulk in front of a turning street) counts only as far as its own blur reaches the pixel, so a crisp
// subject never smears into the blurred background behind it; a pixel with no blur is the scene's own.
//   u_rmMb2  xy the texel, z the taps
#include <bgfx_shader.sh>

SAMPLER2D(s_rmTex0, 0);
SAMPLER2D(s_rmTex1, 1);
uniform vec4 u_rmMb2;

void main()
{
    vec2 uv = v_texcoord0.xy;
    vec4 c0 = texture2DLod(s_rmTex0, uv, 0.0);
    vec4 m0 = texture2DLod(s_rmTex1, uv, 0.0);
    float l0 = length(m0.xy);
    if (l0 < 0.01) {
        gl_FragColor = c0;
        return;
    }
    vec3 sum = c0.rgb;
    float wsum = 1.0;
    int n = int(u_rmMb2.z);
    for (int i = 0; i < 8; i++) {
        if (i >= n)
            break;
        float f = (float(i) + 0.5) / float(n) - 0.5;
        if (abs(f) < 1e-3)
            continue;
        vec2 o = m0.xy * f;
        vec2 tuv = uv + o * u_rmMb2.xy;
        vec4 mi = texture2DLod(s_rmTex1, tuv, 0.0);
        float dist = abs(f) * l0;
        // nearer than the pixel (past a depth band): only where its own blur covers the distance
        float w = mi.b < m0.b * 0.95 - 0.1 ? clamp(0.5 * length(mi.xy) - dist + 0.5, 0.0, 1.0) : 1.0;
        sum += texture2DLod(s_rmTex0, tuv, 0.0).rgb * w;
        wsum += w;
    }
    gl_FragColor = vec4(sum / wsum, c0.a);
}
