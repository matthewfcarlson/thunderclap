$input a_position, a_normal, i_data0, i_data1, i_data2
$output v_pxbase, v_pxspec, v_fog, v_pxpos, v_pxnormal

// Extra Debris chunks (wdebris1, run/app/debris.cpp, docs/destruction.md "Extra debris"): one instance is a chunk of
// the broken material in world space, drawn with the world pass's room constants.
//   a_position, a_normal  the chunk's mesh (flat faces, unit size)
//   i_data0   xyz its place (world), w its size
//   i_data1   its orientation (a unit quaternion)
//   i_data2   rgb its colour, w its material (0 rough, 1 metal, 2 glass, 3 glowing)
// Uniforms: u_vc (the room draw's constants: c0..c3 the view, c4..c7 the projection, c55 the HUD edge shift).
#include <bgfx_shader.sh>

uniform vec4 u_vc[96];

vec3 debRot(vec4 q, vec3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }

void main()
{
    vec3 p = i_data0.xyz + debRot(i_data1, a_position * i_data0.w);
    vec3 nw = debRot(i_data1, a_normal);
    vec4 view = vec4(dot(vec4(p, 1.0), u_vc[0]), dot(vec4(p, 1.0), u_vc[1]), dot(vec4(p, 1.0), u_vc[2]), 1.0);
    gl_Position = vec4(dot(view, u_vc[4]), dot(view, u_vc[5]), dot(view, u_vc[6]), dot(view, u_vc[7]));
    if (u_vc[55].x != 0.0 && gl_Position.w > 0.0) {
        float xn = gl_Position.x / gl_Position.w / u_vc[55].y;
        gl_Position.x += sign(xn) * u_vc[55].x * smoothstep(0.05, 0.2, abs(xn)) * gl_Position.w;
    }
    if (i_data0.w <= 0.0)
        gl_Position = vec4(0.0, 0.0, -2.0, 1.0);
    v_fog = view.z;
    v_pxpos = view.xyz;
    v_pxnormal = vec4(dot(nw, u_vc[0].xyz), dot(nw, u_vc[1].xyz), dot(nw, u_vc[2].xyz), 1.0);
    v_pxbase = i_data2;
    v_pxspec = vec4(normalize(vec3(u_vc[0].y, u_vc[1].y, u_vc[2].y)), 0.0);   // (the world's up, camera space)
}
