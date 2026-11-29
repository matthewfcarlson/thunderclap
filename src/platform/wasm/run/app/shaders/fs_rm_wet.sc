$input v_texcoord0

// Weather (wrain1, docs/weather.md; run/app/weather.cpp): the wet look and the overcast, over the scene once the world
// pass's opaque draws are done (blend one / src-alpha: scene x a + rgb): a room's ground darker as it gets wet, darker
// still in the damp rims and under the puddles (their light is the reflection, fs_rm_ssrapply.sc, drawn after this), its
// walls a little; the overcast dims everything and adds a grey cloud light (the sky's own grey is fs_rm_rain.sc's, at the
// frame's first effect: some skies' layers are drawn after the world's first translucent draw). The mask
// is the reflections' G-buffer (fs_rm_ssrmask.sc: class + 4 on a wet room's surfaces, class 1 its ground).
//   u_rmWet[0..2]  the projection: [0] c4.x c5.y c4.z c5.z, [1] c6.z c6.w c7.z c7.w, [2] c4.w c5.w (as fs_rm_rays.sc)
//   u_rmWet[3..5]  camera space -> world (rows; w the translation)
//   u_rmWet[6]     x the wetness, y the puddles' spread, z 1: the G-buffer is bound, w the ground's darkening when wet
//   u_rmWet[7]     rgb the overcast's grey light (added), w the walls' darkening when wet
//   u_rmWet[8]     x the view depth where the wet look has faded into the fog, y the puddles' darkening, z the
//                  overcast's dimming (scene x z)
// wpol2: the ground under cover stays dry (rm_cover.sh: a room above the point); walls keep their wind-driven wet.
#include <bgfx_shader.sh>
#include "rm_weather.sh"
#include "rm_cover.sh"

SAMPLER2D(s_rmTex0, 0);         // the G-buffer's depth
SAMPLER2D(s_rmTex1, 1);         // the G-buffer
uniform vec4 u_rmWet[9];

float viewZ(float d)
{
    return (u_rmWet[1].y - d * u_rmWet[1].w) / min(d * u_rmWet[1].z - u_rmWet[1].x, -1e-7);
}
vec3 viewPos(vec2 uv, float d)
{
    float z = viewZ(d);
    float w = u_rmWet[1].z * z + u_rmWet[1].w;
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3((ndc.x * w - u_rmWet[0].z * z - u_rmWet[2].x) / u_rmWet[0].x,
                (ndc.y * w - u_rmWet[0].w * z - u_rmWet[2].y) / u_rmWet[0].y, z);
}

void main()
{
    vec2 uv = v_texcoord0.xy;
    float k = u_rmWet[8].z;
    vec3 add = u_rmWet[7].rgb;
    if (u_rmWet[6].z > 0.5) {
        vec4 g = texture2DLod(s_rmTex1, uv, 0.0);
        float d = texture2DLod(s_rmTex0, uv, 0.0).x;
        if (d < 0.99999 && g.w >= 4.0) {
            vec3 p = viewPos(uv, d);
            float fade = 1.0 - saturate(p.z / u_rmWet[8].x);
            float wet = u_rmWet[6].x * fade * fade;
            float cls = mod(floor(g.w), 4.0);
            float dark;
            if (cls > 0.5 && cls < 1.5) {
                vec4 c = vec4(p, 1.0);
                vec2 xz = vec2(dot(c, u_rmWet[3]), dot(c, u_rmWet[5]));
                float pd = wxPuddle(xz, u_rmWet[6].y);
                float damp = wxDamp(xz, u_rmWet[6].y);
                dark = wet * mix(u_rmWet[6].w, u_rmWet[8].y, max(pd, damp * 0.5));
                dark *= rmRainOpen(vec3(xz.x, dot(c, u_rmWet[4]), xz.y));
            } else {
                dark = wet * u_rmWet[7].w;
            }
            k *= 1.0 - dark;
            if (u_rmCover[0].w > 1.5 && cls > 0.5 && cls < 1.5) {   // (HULK_COVER_SHOW=1: ground under cover, red)
                vec4 c = vec4(p, 1.0);
                add.r += 0.6 * (1.0 - rmRainOpen(vec3(dot(c, u_rmWet[3]), dot(c, u_rmWet[4]), dot(c, u_rmWet[5]))));
            }
        }
    }
    gl_FragColor = vec4(add, saturate(k));
}
