$input v_texcoord0

// HDR output (wedr1, edr.cpp): the present's program while the back buffer is extended-range half floats (EDR). The
// game's picture is gamma-encoded (shown as sRGB), the back buffer linear (extended linear Display P3 or sRGB, where
// 1.0 is SDR white: paper white), so each channel goes through the sRGB curve, extended past 1 as the curve continues.
// 0..1 then shows as it did on the SDR back buffer; the gain's highlights above 1 reach the screen's headroom. The
// sink draws its present quad and its overlays (movie ring, performance overlay, menu arrows) with it; the sampler and
// the vertex layout are the sink's (s_pddiPresent; position, uv).
#include <bgfx_shader.sh>

SAMPLER2D(s_pddiPresent, 0);

vec3 srgbToLinear(vec3 c)
{
    vec3 a = abs(c);
    vec3 lo = a / 12.92;
    vec3 hi = pow((a + 0.055) / 1.055, vec3_splat(2.4));
    vec3 l = mix(lo, hi, step(vec3_splat(0.04045), a));
    return sign(c) * l;
}

void main()
{
    vec4 c = texture2D(s_pddiPresent, v_texcoord0.xy);
    gl_FragColor = vec4(srgbToLinear(c.rgb), c.a);
}
