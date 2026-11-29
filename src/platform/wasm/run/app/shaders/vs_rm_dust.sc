$input a_position, i_data0, i_data1, i_data2
$output v_pxbase, v_texcoord0, v_fog, v_pxpos

// Extra Debris dust (wdebris1, run/app/debris.cpp): one instance is a puff facing the camera.
//   a_position   the quad's corner (xy -1..1)
//   i_data0      xyz its centre (world), w its radius
//   i_data1      rgb its colour, w its opacity
//   i_data2      x a random number, y its turn (radians), z its age (0..1)
#include <bgfx_shader.sh>

uniform vec4 u_vc[96];

void main()
{
    vec3 c = i_data0.xyz;
    vec4 view = vec4(dot(vec4(c, 1.0), u_vc[0]), dot(vec4(c, 1.0), u_vc[1]), dot(vec4(c, 1.0), u_vc[2]), 1.0);
    float s = sin(i_data2.y), k = cos(i_data2.y);
    vec2 q = vec2(a_position.x * k - a_position.y * s, a_position.x * s + a_position.y * k);
    view.xy += q * i_data0.w;
    gl_Position = vec4(dot(view, u_vc[4]), dot(view, u_vc[5]), dot(view, u_vc[6]), dot(view, u_vc[7]));
    if (u_vc[55].x != 0.0 && gl_Position.w > 0.0) {
        float xn = gl_Position.x / gl_Position.w / u_vc[55].y;
        gl_Position.x += sign(xn) * u_vc[55].x * smoothstep(0.05, 0.2, abs(xn)) * gl_Position.w;
    }
    if (i_data0.w <= 0.0)
        gl_Position = vec4(0.0, 0.0, -2.0, 1.0);
    v_fog = view.z;
    v_pxpos = view.xyz;
    v_pxbase = i_data1;
    v_texcoord0 = vec4(a_position.xy, i_data2.x, i_data2.z);
}
