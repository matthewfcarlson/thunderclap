$input v_texcoord0

// Screen-space reflections, an in-between present (winterp2, docs/performance.md 11): the G-buffer the last update's
// last present drew (fs_rm_ssrmask.sc), moved to this present's camera instead of drawn again. Each pixel finds the old
// pixel that lands on it (backward reprojection by a few fixed-point steps over the old depth: exact for the world,
// which does not move), and writes its G-buffer word (the camera-space normal turned to the new camera) and its depth
// in the new projection. The draws that moved since (characters, moving props) are drawn over it as usual (ssr.cpp).
//   u_rmRp[0..2] the old projection: [0] c4.x c5.y c4.z c5.z, [1] c6.z c6.w c7.z c7.w, [2] c4.w c5.w, z 1: textures have
//                v = 0 at the bottom; [3..5] the new one alike; [6..8] old camera space -> new camera space (rows)
#include <bgfx_shader.sh>

SAMPLER2D(s_rmTex0, 0);         // the old G-buffer's depth
SAMPLER2D(s_rmTex1, 1);         // the old G-buffer
uniform vec4 u_rmRp[9];

vec2 texUv(vec2 s) { return u_rmRp[2].z > 0.5 ? vec2(s.x, 1.0 - s.y) : s; }
vec3 oldPos(vec2 s, float d)
{
    vec4 p0 = u_rmRp[0], p1 = u_rmRp[1], p2 = u_rmRp[2];
    float z = (p1.y - d * p1.w) / min(d * p1.z - p1.x, -1e-7);
    float w = p1.z * z + p1.w;
    vec2 ndc = vec2(s.x * 2.0 - 1.0, 1.0 - s.y * 2.0);
    return vec3((ndc.x * w - p0.z * z - p2.x) / p0.x, (ndc.y * w - p0.w * z - p2.y) / p0.y, z);
}
vec3 toNew(vec3 p)
{
    return vec3(dot(u_rmRp[6].xyz, p) + u_rmRp[6].w, dot(u_rmRp[7].xyz, p) + u_rmRp[7].w,
                dot(u_rmRp[8].xyz, p) + u_rmRp[8].w);
}
vec2 newScreen(vec3 p)
{
    vec4 p0 = u_rmRp[3], p1 = u_rmRp[4], p2 = u_rmRp[5];
    float k = 1.0 / (p1.z * p.z + p1.w);
    vec2 ndc = vec2(p0.x * p.x + p0.z * p.z + p2.x, p0.y * p.y + p0.w * p.z + p2.y) * k;
    return vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}
vec3 octDecode(vec2 o)
{
    vec3 n = vec3(o, 1.0 - abs(o.x) - abs(o.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}
vec2 octEncode(vec3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 o = n.xy;
    if (n.z < 0.0)
        o = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return o;
}

void main()
{
    vec2 s = texUv(v_texcoord0.xy);                        // (this pixel on the screen, top-left origin)
    vec2 s0 = s;
    for (int i = 0; i < 4; i++) {
        float d = texture2DLod(s_rmTex0, texUv(clamp(s0, 0.0, 1.0)), 0.0).x;
        s0 += s - newScreen(toNew(oldPos(s0, min(d, 0.99999))));
    }
    if (s0.x < 0.0 || s0.y < 0.0 || s0.x > 1.0 || s0.y > 1.0) {
        gl_FragColor = vec4_splat(0.0);                    // (nothing of the old frame lands here: as the sky)
        gl_FragDepth = 1.0;
        return;
    }
    vec2 t0 = texUv(s0);
    vec4 g = texture2DLod(s_rmTex1, t0, 0.0);
    float d = texture2DLod(s_rmTex0, t0, 0.0).x;
    if (d >= 0.99999) {
        gl_FragColor = g;
        gl_FragDepth = 1.0;
        return;
    }
    vec3 p = toNew(oldPos(s0, d));
    vec3 n = octDecode(g.xy);
    n = vec3(dot(u_rmRp[6].xyz, n), dot(u_rmRp[7].xyz, n), dot(u_rmRp[8].xyz, n));
    g.xy = octEncode(normalize(n));
    vec4 p1 = u_rmRp[4];
    gl_FragColor = g;
    gl_FragDepth = clamp((p1.x * p.z + p1.y) / (p1.z * p.z + p1.w), 0.0, 1.0);
}
