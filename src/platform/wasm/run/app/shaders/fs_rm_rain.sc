$input v_texcoord0

// Weather (wrain1, docs/weather.md; run/app/weather.cpp): the rain, added over the scene at the frame's first effect
// (blend one / one; before HDR's tone map, after the reflections' composite, never over the HUD).
// - Streaks: four cylinders around the camera (1.3 .. 12 units out) each hold falling streaks in a grid keyed to the
//   cylinder's arc length and the world's height, so they fall in world space and turn with the camera; a cylinder's
//   streak is hidden where the scene is nearer (the depth). Lit by the sky's light and the city's lamps and fires near
//   it (the Night Lights' list, rm_city.sh), brightest looking towards a light (raindrops scatter forwards).
// - Splashes: small crowns on the world's ground (the reflections' G-buffer class 1), keyed to world (x, z).
// - A faint mist in the distance, and a lightning flash's light (mostly on the sky).
// - The overcast's sky (blend one / src-alpha: the sky's pixels x a + rgb, every other pixel x 1): dimmer and greyer.
//   u_rmRain[0..2]  the projection (as fs_rm_wet.sc), [2].z the view depth counted as sky
//   u_rmRain[3..5]  camera space -> world (rows; w the translation)
//   u_rmRain[6]     x the rain (0 .. 1), y the display clock (seconds, mod 3600), z the flash (0 .. 1), w 1: the
//                   G-buffer is bound
//   u_rmRain[7]     rgb the rain's light from the sky (scene units), w the streaks' brightness
//   u_rmRain[8]     x the wind's slant (horizontal units per unit of fall), y the fall speed (units / s), z the
//                   splashes' strength, w the mist's strength
//   u_rmRain[9]     rgb the flash's colour, w the city lights' share in the streaks
//   u_rmRain[10]    rgb the overcast's grey light on the sky (added), w the sky's dimming
// wpol2: no streaks or splashes under cover (rm_cover.sh: a room above the point, the cover map at stage 7).
#include <bgfx_shader.sh>
#include "rm_weather.sh"
#include "rm_cover.sh"

SAMPLER2D(s_rmTex0, 0);         // the scene's depth
SAMPLER2D(s_rmTex1, 1);         // the G-buffer's depth
SAMPLER2D(s_rmTex2, 2);         // the G-buffer
SAMPLER2D(s_rmTex3, 3);         // three columns of the scene (3 x height): the letterbox bars' rows
uniform vec4 u_rmRain[11];
#include "rm_city.sh"

float viewZ(float d)
{
    return (u_rmRain[1].y - d * u_rmRain[1].w) / min(d * u_rmRain[1].z - u_rmRain[1].x, -1e-7);
}
// the camera-space point at view depth z under the pixel
vec3 atDepth(vec2 uv, float z)
{
    float w = u_rmRain[1].z * z + u_rmRain[1].w;
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return vec3((ndc.x * w - u_rmRain[0].z * z - u_rmRain[2].x) / u_rmRain[0].x,
                (ndc.y * w - u_rmRain[0].w * z - u_rmRain[2].y) / u_rmRain[0].y, z);
}
vec3 toWorldDir(vec3 c)
{
    return vec3(dot(c, u_rmRain[3].xyz), dot(c, u_rmRain[4].xyz), dot(c, u_rmRain[5].xyz));
}

void main()
{
    vec2 uv = v_texcoord0.xy;
    vec2 fc = gl_FragCoord.xy;
    // a letterbox bar's row (black across the scene: wsweep2): no rain
    float bar = 0.0;
    for (int i = 0; i < 3; i++)
        bar = max(bar, dot(texture2DLod(s_rmTex3, vec2((float(i) + 0.5) / 3.0, uv.y), 0.0).rgb, vec3_splat(1.0)));
    float open_ = bar < 0.004 ? 0.0 : 1.0;          // (applied at the end: derivatives below stay in uniform flow)
    float rain = u_rmRain[6].x;
    float t = u_rmRain[6].y;
    float d = texture2DLod(s_rmTex0, uv, 0.0).x;
    float zs = d >= 0.99999 ? 1e4 : viewZ(d);
    bool sky = zs > u_rmRain[2].z;
    vec3 col = vec3(0.0, 0.0, 0.0);
    vec3 amb = u_rmRain[7].rgb;

    // the streaks
    vec3 p1 = atDepth(uv, 1.0);                     // (the ray to view depth 1)
    vec3 wd = toWorldDir(p1);
    float hd = length(wd.xz);
    vec3 camW = vec3(u_rmRain[3].w, u_rmRain[4].w, u_rmRain[5].w);
    float az = atan2(wd.z, wd.x);
    float slant = u_rmRain[8].x;
    // (screen derivatives in uniform control flow: the azimuth's across its seam behind the camera taken from the
    // opposite azimuth, the height slope's for the cylinders' depths below)
    float faz = min(fwidth(az), fwidth(atan2(-wd.z, -wd.x)));
    float fslope = fwidth(wd.y / max(hd, 0.05));
    if (rain > 0.0 && hd > 0.05) {
        for (int i = 0; i < 4; i++) {
            float fi = float(i);
            float D = 1.3 * pow(2.1, fi);                // (1.3, 2.7, 5.7, 12 units)
            float zc = D / hd;
            if (zc > zs)
                continue;
            float occl = saturate((zs - zc) * 2.0);
            float wy = camW.y + wd.y * zc;
            float cw = 0.06 * (1.0 + fi * 0.5);         // (column width, units)
            float u = (az * D + wy * slant) / cw;
            float colIdx = floor(u);
            float h = wxHash(vec2(colIdx, fi * 7.13 + 1.0));
            float fx = fract(u) - 0.5 - (h - 0.5) * 0.7;
            float spacing = 1.6 + fi * 0.8;
            float vv = (wy + t * u_rmRain[8].y * (0.85 + 0.3 * h)) / spacing + h * 13.0;
            float cell = floor(vv);
            float h2 = wxHash(vec2(colIdx + 0.5, cell + fi * 31.0));
            if (h2 > rain * 0.85 + 0.05)
                continue;
            float fy = fract(vv);
            float len = 0.14 + 0.08 * h2;               // (the streak's share of its cell)
            float along = smoothstep(0.0, 0.04, fy) * (1.0 - smoothstep(len * 0.5, len, fy));
            // the streak's width: about a pixel at the nearest cylinder's distance; thinner than a pixel, it fades
            float pw = max(D * (faz + abs(slant) * fslope) / cw, 1e-4);
            float hw = max(0.035, pw * 0.75);
            float across = 1.0 - smoothstep(hw * 0.4, hw, abs(fx));
            float a = along * across * occl * min(1.0, 0.035 / hw) * (0.45 + 0.55 * h2) * (1.0 - fi * 0.15);
            if (a < 0.002)
                continue;
            vec3 pc = p1 * zc;
            a *= rmRainOpen(toWorldDir(pc) + camW);
            if (a < 0.002)
                continue;
            vec3 lit = amb;
            if (u_rmRain[9].w > 0.0)
                lit += cityLight(pc, -normalize(pc), fc) * u_rmRain[9].w;
            col += lit * a;
        }
        col *= u_rmRain[7].w;
    }

    // the splashes on the ground
    vec4 g = texture2DLod(s_rmTex2, uv, 0.0);
    float gd = texture2DLod(s_rmTex1, uv, 0.0).x;
    float gz = gd >= 0.99999 ? 1e4 : viewZ(gd);
    // the sky for the overcast: with the G-buffer, no opaque world draw there (the sky dome is drawn before the first
    // room, which the G-buffer never sees) or a far one that is not a room's (the sky's own layers, hundreds of units
    // out at depths that vary by location: a depth threshold alone cut outskirts_day's sky in two); without it, depth
    bool skyLit = u_rmRain[6].w > 0.5 ? (gz > 1e3 || (g.w < 4.0 && gz > 150.0)) : sky;
    vec4 c = vec4(atDepth(uv, min(gz, 1e3)), 1.0);
    vec2 xz = vec2(dot(c, u_rmRain[3]), dot(c, u_rmRain[5]));
    float px = length(fwidth(xz));                  // (none where a pixel covers more than a crown: they would sparkle)
    float gcls = mod(floor(g.w), 4.0);
    if (u_rmRain[6].w > 0.5 && rain > 0.0 && !sky && zs < 30.0) {
        if (g.w >= 4.0 && gcls > 0.5 && gcls < 1.5 && abs(gz - zs) < 0.03 * zs + 0.05) {
            float fade = (1.0 - smoothstep(0.03, 0.08, px)) * (1.0 - smoothstep(18.0, 30.0, zs));
            if (fade > 0.0) {
                float s = wxSplash(xz, t, rain) * fade * rmRainOpen(vec3(xz.x, dot(c, u_rmRain[4]), xz.y));
                vec3 lit = amb * 1.5;
                if (s > 0.01 && u_rmRain[9].w > 0.0)
                    lit += cityLight(c.xyz, normalize(-c.xyz), fc) * u_rmRain[9].w;
                col += lit * s * u_rmRain[8].z;
            }
        }
    }

    // the mist (rain in the distance), the flash
    float far = sky ? 1.0 : saturate(zs / 80.0);
    col += amb * (rain * u_rmRain[8].w * far);
    col += u_rmRain[9].rgb * (u_rmRain[6].z * (sky ? 1.0 : 0.12));
    float keep = 1.0;
    if (skyLit && open_ > 0.5) {
        col += u_rmRain[10].rgb;
        keep = u_rmRain[10].w;
    }
    gl_FragColor = vec4(col * open_, keep);
}
