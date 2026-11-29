// Soft particles (wfx1, run/app/particles.cpp, docs/particles.md): the game's smoke, dust, fire and explosion sprites
// with the faithful texture-stage combiner (shaders/vp/fs_vp_stage.sh: fs_px_soft.sc the generic one, its stages from
// u_pddiFrag; wbatt1: fs_pxsoft_<hash>.sc the `simple` shader's combiner keys with their stages as constants, as the
// faithful fs_cmb_<hash> draws them: the generic one samples all four stages and branches on each pixel),
// fog and alpha test, and three changes:
//   - a depth fade: the sprite's coverage goes to zero where it meets the scene behind it (a copy of the scene's depth
//     taken before the game's sprites), so it no longer ends in a hard line at the ground and the walls; and near the
//     camera, so a sprite the camera is in does not fill the frame;
//   - lighting (smoke and dust, blended over the scene; never additive glows, which are light themselves): darker in
//     the sun's shadow (the shadow atlas, as fs_rm_grass.sc reads it) and lit by the Night Lights' city lights
//     (rm_city.sh), as a volume (no normal: a sprite faces the camera);
//   - additive sprites scaled by a gain (HDR: big flashes no longer white out the frame).
// The fade, the point and the pixel are kept in private globals from the vertex colour (v_color0 below, the combiner's
// first read) to the final clamp (`saturate(c)`, the combiner's last statement), where the light and the fade are
// applied: bgfx hands the varyings and gl_FragColor to main only.
//
// Uniforms:
//   u_rmSoft[0]  x 1 / the fade distance (camera units; 0: no depth fade), y the near fade's start, z 1 / its length,
//                w 1: the fade scales colour and alpha (one / x blends), 0: alpha only (src-alpha / x blends)
//   u_rmSoft[1]  wrays2 (Light Shafts on, smoke): rgb the key light's scattering (its colour x the share), w the phase's
//                g (0: off; the wfx1 lighting alone)
//   u_rmSoft[2]  xy 1 / the scene target's size (pixels), z the city lights' strength (0: unlit), w the shadow's
//                darkening (0: none)
//   u_rmSoft[3]  x the colour gain (additive draws under HDR; 1 otherwise), y wrays2: the city and fire lights'
//                forward scattering (0: none), z the depth through the sprite the shadow is taken over (camera units)
#include <bgfx_shader.sh>

uniform vec4 u_vc[96];
uniform vec4 u_rmSoft[4];
uniform vec4 u_rmShadow[12];
SAMPLER2DSHADOW(s_rmShadow, 4);
#include "rm_city.sh"
SAMPLER2D(s_rmSoftDepth, 6);

#if BGFX_SHADER_LANGUAGE_GLSL
#define PX_PRIVATE
#else
#define PX_PRIVATE static
#endif
PX_PRIVATE float g_pxSoft;
PX_PRIVATE vec3 g_pxPos;
PX_PRIVATE vec2 g_pxFc;

// a wide, soft lookup (five taps 6 texels apart): a sprite is a flat card standing in a volume, so the shadow's own edge
// across it would cut the cloud into hard dark wedges (play3 f54000); smoke takes the shadow as a soft gradient
float pxSoftShadowTap(vec3 q)
{
    float t = u_rmShadow[10].w * 6.0;
    return 0.2 * (shadow2D(s_rmShadow, q) + shadow2D(s_rmShadow, vec3(q.x - t, q.y - t, q.z)) +
                  shadow2D(s_rmShadow, vec3(q.x + t, q.y - t, q.z)) + shadow2D(s_rmShadow, vec3(q.x - t, q.y + t, q.z)) +
                  shadow2D(s_rmShadow, vec3(q.x + t, q.y + t, q.z)));
}

// the sun's visibility at a camera-space point (1: lit); the point is pushed a little towards the sun (no normal)
float pxSoftShadow(vec3 pos)
{
    if (u_rmShadow[8].x < 0.5 || pos.z > u_rmShadow[11].x)
        return 1.0;
    bool second = u_rmShadow[8].x > 1.5 && pos.z > u_rmShadow[8].y;
    vec4 b = second ? u_rmShadow[7] : u_rmShadow[3];
    vec4 p = vec4(pos + u_rmShadow[9].xyz * (b.x + 0.3), 1.0);
    vec3 q = second ? vec3(dot(p, u_rmShadow[4]), dot(p, u_rmShadow[5]), dot(p, u_rmShadow[6]))
                    : vec3(dot(p, u_rmShadow[0]), dot(p, u_rmShadow[1]), dot(p, u_rmShadow[2]));
    if (q.z >= 1.0 || q.z <= 0.0)
        return 1.0;
    q.z -= b.z;
    float vis = pxSoftShadowTap(q);
    if (u_rmShadow[10].y > 0.5)
        vis = min(vis, pxSoftShadowTap(vec3(q.x, q.y + u_rmShadow[10].x, q.z)));
    float fade = clamp((pos.z - u_rmShadow[11].x * 0.85) / (u_rmShadow[11].x * 0.15), 0.0, 1.0);
    return mix(vis, 1.0, fade);
}

// wrays2: the sun's visibility through the sprite: three points along the view ray (u_rmSoft[3].z before, at and
// behind the card), two taps each, each pair turned against the others, in the world's row (the buildings' and the
// canyon's shadow: six taps as wide as wfx1's five, so the shadow stays a soft gradient across the cloud, never a hard
// wedge); the characters' and objects' row takes two taps at the card. Eight taps in all against wfx1's ten. One
// projection: the cascade is the card's, and the points before and behind are the card's projection moved along the
// ray's (the map is affine).
float pxSoftShadowRay(vec3 pos, vec3 v)
{
    if (pos.z > u_rmShadow[11].x)
        return 1.0;
    bool second = u_rmShadow[8].x > 1.5 && pos.z > u_rmShadow[8].y;
    vec4 bs = second ? u_rmShadow[7] : u_rmShadow[3];
    vec4 r0 = second ? u_rmShadow[4] : u_rmShadow[0];
    vec4 r1 = second ? u_rmShadow[5] : u_rmShadow[1];
    vec4 r2 = second ? u_rmShadow[6] : u_rmShadow[2];
    vec4 p = vec4(pos + u_rmShadow[9].xyz * (bs.x + 0.3), 1.0);
    vec3 q = vec3(dot(p, r0), dot(p, r1), dot(p, r2) - bs.z);
    if (q.z >= 1.0 || q.z <= 0.0)
        return 1.0;
    float d = u_rmSoft[3].z;
    vec3 dq = vec3(dot(v, r0.xyz), dot(v, r1.xyz), dot(v, r2.xyz)) * d;
    float t = u_rmShadow[10].w * 6.0;
    vec3 qa = q - dq, qc = q + dq;
    vec3 k0 = vec3(qa.xy + vec2(-t, -t), qa.z), k1 = vec3(qa.xy + vec2(t, t), qa.z);
    vec3 k2 = vec3(q.xy + vec2(-t, t), q.z), k3 = vec3(q.xy + vec2(t, -t), q.z);
    vec3 k4 = vec3(qc.xy + vec2(-1.4 * t, 0.0), qc.z), k5 = vec3(qc.xy + vec2(1.4 * t, 0.0), qc.z);
    // (the characters' and objects' row: two taps at the card)
    float vis = 0.5 * (shadow2D(s_rmShadow, k2) + shadow2D(s_rmShadow, k3));
    if (u_rmShadow[10].y > 0.5) {                      // (the world's row: the six along the ray)
        vec3 w = vec3(0.0, u_rmShadow[10].x, 0.0);
        vis = min(vis, (shadow2D(s_rmShadow, k0 + w) + shadow2D(s_rmShadow, k1 + w) + shadow2D(s_rmShadow, k2 + w) +
                        shadow2D(s_rmShadow, k3 + w) + shadow2D(s_rmShadow, k4 + w) + shadow2D(s_rmShadow, k5 + w)) *
                           (1.0 / 6.0));
    }
    float fade = clamp((pos.z - u_rmShadow[11].x * 0.85) / (u_rmShadow[11].x * 0.15), 0.0, 1.0);
    return mix(vis, 1.0, fade);
}

// wrays2: the forward-scattering share of a phase lobe (Henyey-Greenstein over its side-on value, less 1; capped):
// 0 side-on and away, up to `cap` - 1 looking into the light
float pxSoftForward(float mu, float g, float cap)
{
    // (hg / hg0 = ((1 + g^2) / (1 + g^2 - 2 g mu))^1.5)
    float r = (1.0 + g * g) / max(1.0 + g * g - 2.0 * g * mu, 1e-4);
    return clamp(r * sqrt(r) - 1.0, 0.0, cap - 1.0);
}

// wrays2: light i in the smoke as a volume (cityOne with no normal), stronger where the camera looks through the smoke
// into it (forward scattering: a fire behind its own smoke); the lobe only for the lights that reach the point
vec3 pxSoftCityOne(float i, vec3 pos, vec3 v, float fwd)
{
    vec3 c = cityOne(i, pos, vec3(0.0, 0.0, 0.0));
    if (c.r + c.g + c.b > 0.0) {
        vec3 l = cityTexel(3.0 * i).xyz - pos;
        float ll = dot(l, l);
        float mu = ll > 1e-6 ? dot(v, l) * inversesqrt(ll) : 0.0;
        c *= 1.0 + fwd * pxSoftForward(mu, 0.5, 3.0);
    }
    return c;
}

// the tile's lights (cityLight's form)
vec3 pxSoftCity(vec3 pos, vec3 v, vec2 fc, float fwd)
{
    vec3 sum = vec3(0.0, 0.0, 0.0);
    if (u_rmCity[0].x < 0.5)
        return sum;
    float base = cityTile(fc);
    for (int j = 0; j < CITY_MAX_TEXELS; j++) {
        if (float(j) * 4.0 >= u_rmCity[1].z)
            break;
        vec4 idx = cityTexel(base + float(j));
        if (idx.x < 0.0) break;
        sum += pxSoftCityOne(idx.x, pos, v, fwd);
        if (idx.y < 0.0) break;
        sum += pxSoftCityOne(idx.y, pos, v, fwd);
        if (idx.z < 0.0) break;
        sum += pxSoftCityOne(idx.z, pos, v, fwd);
        if (idx.w < 0.0) break;
        sum += pxSoftCityOne(idx.w, pos, v, fwd);
    }
    return sum;
}

// the vertex colour as the combiner reads it; the fade, the camera-space point and the pixel for the final clamp
vec4 pxSoftColour(vec4 base, vec3 pos, vec2 fc)
{
    float f = 1.0;
    if (u_rmSoft[0].x > 0.0) {
        float z = texture2DLod(s_rmSoftDepth, fc * u_rmSoft[2].xy, 0.0).x;   // (the scene's linear depth there)
        f = smoothstep(0.0, 1.0, (z - pos.z) * u_rmSoft[0].x);
    }
    f *= smoothstep(0.0, 1.0, (pos.z - u_rmSoft[0].y) * u_rmSoft[0].z);
    g_pxSoft = f;
    g_pxPos = pos;
    g_pxFc = fc;
    return base;
}

float pxSat(float x) { return clamp(x, 0.0, 1.0); }
vec2 pxSat(vec2 x) { return clamp(x, 0.0, 1.0); }
vec3 pxSat(vec3 x) { return clamp(x, 0.0, 1.0); }
// the combiner's output (its only vec4 clamp): the light (smoke: the combiner modulates the texture by the vertex
// colour, so light scaling the output is light scaling the colour; only where the pixel shows, as most of a smoke
// sprite's texels are clear), the gain, then the fade
vec4 pxSat(vec4 x)
{
    x = clamp(x, 0.0, 1.0);
    float shows = u_rmSoft[0].w > 0.5 ? max(x.r, max(x.g, x.b)) : x.a;
    if (shows * g_pxSoft > 0.004) {
        float k = 1.0;
        vec3 light;
        vec3 v = normalize(g_pxPos);
        if (u_rmSoft[1].w > 0.0 && u_rmSoft[2].w > 0.0) {
            // wrays2: the sun along the view ray through the sprite; lit smoke scatters the key light towards the
            // camera, most looking towards the sun, and shadowed smoke darkens as before
            float vis = pxSoftShadowRay(g_pxPos, v);
            k = 1.0 - u_rmSoft[2].w * (1.0 - vis);
            float ph = 0.4 + 0.6 * (1.0 + pxSoftForward(dot(v, u_rmShadow[9].xyz), u_rmSoft[1].w, 4.0));
            light = vec3(k, k, k) + u_rmSoft[1].rgb * (ph * vis);
        } else {
            if (u_rmSoft[2].w > 0.0)
                k = 1.0 - u_rmSoft[2].w * (1.0 - pxSoftShadow(g_pxPos));
            light = vec3(k, k, k);
        }
        if (u_rmSoft[2].z > 0.0 && u_rmCity[0].x > 0.5)
            // (no normal: cityOne's wrap gives 0.15 for n = 0; the volume takes light from every side)
            light += (u_rmSoft[3].y > 0.0 ? pxSoftCity(g_pxPos, v, g_pxFc, u_rmSoft[3].y)
                                          : cityLight(g_pxPos, vec3(0.0, 0.0, 0.0), g_pxFc)) *
                     (u_rmSoft[2].z * (0.5 / 0.15));
        x.rgb = clamp(x.rgb * light * u_rmSoft[3].x, 0.0, 1.0);
    }
    return u_rmSoft[0].w > 0.5 ? x * g_pxSoft : vec4(x.rgb, x.a * g_pxSoft);
}

#define v_color0 pxSoftColour(v_pxbase, v_pxpos, gl_FragCoord.xy)
#define v_color1 v_pxspec
#undef saturate
#define saturate(_x) pxSat(_x)
#include "fs_vp_stage.sh"
