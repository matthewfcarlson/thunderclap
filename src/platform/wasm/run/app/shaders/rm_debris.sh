// Extra Debris (wdebris1, run/app/debris.cpp): the light both debris programs take.
//   u_rmDebris[0]  xyz towards the key light (camera space), w 1: known
//   u_rmDebris[1]  rgb the key light's colour
//   u_rmDebris[2]  rgb the ambient light, w the night (0..1)
//   u_rmDebris[3]  x the city lights' strength, y the shadow's strength, z the dust's near fade start, w its length
// The fog is the room draw's (u_pddiFrag[1..2], the faithful formula).
uniform vec4 u_rmDebris[4];
uniform vec4 u_pddiFrag[16];

vec3 debFog(vec3 c, float z)
{
    if (u_pddiFrag[1].w > 0.5) {
        float range = u_pddiFrag[2].y - u_pddiFrag[2].x;
        float k = range != 0.0 ? clamp((u_pddiFrag[2].y - z) / range, 0.0, 1.0) : 1.0;
        c = mix(u_pddiFrag[1].xyz, c, k);
    }
    return c;
}
