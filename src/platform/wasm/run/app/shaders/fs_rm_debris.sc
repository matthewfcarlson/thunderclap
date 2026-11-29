$input v_pxbase, v_pxspec, v_fog, v_pxpos, v_pxnormal

// Extra Debris chunks (wdebris1, run/app/debris.cpp): the key light (the frame's strongest directional light, as the
// game lights its characters and props) with the sun's shadows (the shadow atlas, as fs_rm_grass.sc reads it), the
// ambient light from above and less from below, a highlight on metal and glass, the Night Lights' city lights
// (rm_city.sh) and the room draw's fog.
#include <bgfx_shader.sh>
#include "rm_city.sh"
#include "rm_debris.sh"

uniform vec4 u_rmShadow[12];
SAMPLER2DSHADOW(s_rmShadow, 4);

float debShadowTap(vec3 q)
{
    float t = u_rmShadow[10].w * 0.5;
    return 0.25 * (shadow2D(s_rmShadow, vec3(q.x - t, q.y - t, q.z)) + shadow2D(s_rmShadow, vec3(q.x + t, q.y - t, q.z)) +
                   shadow2D(s_rmShadow, vec3(q.x - t, q.y + t, q.z)) + shadow2D(s_rmShadow, vec3(q.x + t, q.y + t, q.z)));
}

// the sun's visibility at a camera-space point with normal n (fs_px_stage.sh pxShadow's lookup and its cascade's
// bias: wpol2, the chunks cast into the atlas too, so a chunk's own depth is in it; 1: lit)
float debShadow(vec3 pos, vec3 n)
{
    if (u_rmShadow[8].x < 0.5 || pos.z > u_rmShadow[11].x)
        return 1.0;
    bool second = u_rmShadow[8].x > 1.5 && pos.z > u_rmShadow[8].y;
    vec4 b = second ? u_rmShadow[7] : u_rmShadow[3];
    float ndl = abs(dot(n, u_rmShadow[9].xyz));
    float sinT = sqrt(saturate(1.0 - ndl * ndl));
    float tanT = min(sinT / max(ndl, 0.05), 4.0);
    vec4 p = vec4(pos + n * (b.x + b.y * sinT), 1.0);
    vec3 q = second ? vec3(dot(p, u_rmShadow[4]), dot(p, u_rmShadow[5]), dot(p, u_rmShadow[6]))
                    : vec3(dot(p, u_rmShadow[0]), dot(p, u_rmShadow[1]), dot(p, u_rmShadow[2]));
    if (q.z >= 1.0 || q.z <= 0.0)
        return 1.0;
    q.z -= b.z + b.w * tanT;
    float vis = debShadowTap(q);
    float fade = saturate((pos.z - u_rmShadow[11].x * 0.85) / (u_rmShadow[11].x * 0.15));
    return mix(vis, 1.0, fade);
}

void main()
{
    vec3 n = normalize(v_pxnormal.xyz);
    vec3 eye = normalize(v_pxpos);
    if (dot(n, eye) > 0.0)
        n = -n;                                   // (thin shards: the side the camera sees)
    vec3 albedo = v_pxbase.rgb;
    float mat = v_pxbase.w;
    vec3 L = u_rmDebris[0].xyz;
    float vis = 1.0;
    if (u_rmShadow[8].x > 0.5)
        vis = mix(1.0, debShadow(v_pxpos, n), u_rmDebris[3].y);
    float ndl = saturate(dot(n, L));
    float up = dot(n, v_pxspec.xyz) * 0.5 + 0.5;
    vec3 amb = u_rmDebris[2].rgb * mix(0.55, 1.05, up);
    vec3 c = albedo * (amb + u_rmDebris[1].rgb * (ndl * vis * 0.85));
    if (mat > 0.5) {
        vec3 h = normalize(L - eye);
        float shin = mat > 1.5 ? 90.0 : 40.0;
        float ks = mat > 1.5 ? 0.9 : 0.5;
        c += u_rmDebris[1].rgb * (pow(saturate(dot(n, h)), shin) * ks * vis);
        if (mat > 1.5) {                          // (glass: a little sky in it, more at grazing angles)
            float fr = pow(1.0 - saturate(dot(n, -eye)), 3.0);
            c += amb * (0.25 + 0.6 * fr);
        }
    }
    if (mat > 2.5)
        c = albedo;                               // (energy walls: their own glow)
    if (u_rmCity[0].x > 0.5)
        c += albedo * cityLight(v_pxpos, n, gl_FragCoord.xy) * u_rmDebris[3].x;
    gl_FragColor = vec4(debFog(c, v_fog), 1.0);
}
