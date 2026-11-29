$input v_pxbase, v_texcoord0, v_fog, v_pxpos

// Extra Debris dust (wdebris1, run/app/debris.cpp): a soft, lumpy puff lit as a ball of dust (the key light wrapped
// round it, the ambient light, the Night Lights' city lights as a volume), faded near the camera, in the room draw's fog.
#include <bgfx_shader.sh>
#include "rm_city.sh"
#include "rm_debris.sh"

void main()
{
    vec2 uv = v_texcoord0.xy;
    float d = length(uv);
    if (d >= 1.0)
        discard;
    float seed = v_texcoord0.z * 6.2831853;
    float ang = atan2(uv.y, uv.x);
    float lump = 0.78 + 0.13 * sin(ang * 3.0 + seed) + 0.09 * sin(ang * 5.0 - seed * 2.0);
    float a = smoothstep(lump, lump * 0.35, d);
    // (a ball's normal: towards the camera in the middle, out at the rim)
    vec3 n = vec3(uv.x, uv.y, -sqrt(max(1.0 - d * d, 0.0)));
    vec3 L = u_rmDebris[0].xyz;
    float wrap = saturate(dot(n, L) * 0.6 + 0.4);
    vec3 c = v_pxbase.rgb * (u_rmDebris[2].rgb * 1.05 + u_rmDebris[1].rgb * wrap * 0.85);
    if (u_rmCity[0].x > 0.5)
        c += v_pxbase.rgb * cityLight(v_pxpos, vec3(0.0, 0.0, 0.0), gl_FragCoord.xy) * (u_rmDebris[3].x * 2.0);
    float nearFade = saturate((v_pxpos.z - u_rmDebris[3].z) / max(u_rmDebris[3].w, 0.01));
    float alpha = a * v_pxbase.w * nearFade;
    if (alpha < 0.004)
        discard;
    gl_FragColor = vec4(debFog(c, v_fog), alpha);
}
