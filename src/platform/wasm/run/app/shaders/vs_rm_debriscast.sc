$input a_position, a_normal, i_data0, i_data1, i_data2
$output v_pxpos

// Extra Debris chunks into the sun's shadow atlas (wpol2, run/app/debris.cpp, rm::shadowCasters): vs_rm_debris.sc's
// chunk in world space, to camera space by the room draw's view (u_vc c0..c2), then the cascade's u_rmCast rows
// (camera space -> the sun's clip space, as vs_px_ff.sh's PX_CAST). Instances as vs_rm_debris.sc's.
#include <bgfx_shader.sh>

uniform vec4 u_vc[96];
uniform vec4 u_rmCast[4];

vec3 debRot(vec4 q, vec3 v) { return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }

void main()
{
    vec3 p = i_data0.xyz + debRot(i_data1, a_position * i_data0.w);
    vec4 view = vec4(dot(vec4(p, 1.0), u_vc[0]), dot(vec4(p, 1.0), u_vc[1]), dot(vec4(p, 1.0), u_vc[2]), 1.0);
    gl_Position = vec4(dot(view, u_rmCast[0]), dot(view, u_rmCast[1]), dot(view, u_rmCast[2]), 1.0);
    if (i_data0.w <= 0.0)
        gl_Position = vec4(0.0, 0.0, -2.0, 1.0);
    v_pxpos = view.xyz;
}
