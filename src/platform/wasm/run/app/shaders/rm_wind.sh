// Foliage Wind (wsway1, run/app/foliage.cpp, docs/foliage.md): a tree's or bush's vertex bent by the wind, in the draw's
// object space (so the modelview places the bent vertex, and the shadows' caster, the reflections' G-buffer and TAA's
// motion vectors, which draw the same vertex with the same constants, put it in the same place). foliage.cpp computes
// the draw's sway on the CPU from the display clock (interp_display_time: the same picture at every display rate);
// the shader only bends by height and adds the leaves' flutter. Zeros (the uniform's value for any draw foliage.cpp
// does not sway) leave the vertex where it was.
//
//   w0  the world's up in object space (unit), the foot's height along it (object units)
//   w1  the displacement at the top (object units), 1 / the height (object units)
//   w2  the leaves' flutter amplitude at the top (object units), the display time (s), world units an object unit,
//       the branches' share of the sway
vec3 rmWindAt(vec3 p, vec4 w0, vec4 w1, vec4 w2)
{
    float h = clamp((dot(p, w0.xyz) - w0.w) * w1.w, 0.0, 1.0);
    float bend = h * h;                                  // (a stiff trunk, a supple top)
    vec3 q = p * w2.z;                                   // (world units: the same rustle at any object scale)
    float t = w2.y;
    // the branches: a slow wave that runs through the crown, so its parts lag each other
    float br = sin(t * 1.9 + dot(q, vec3(0.43, 0.29, 0.37))) * w2.w;
    // the leaves: fast, by the vertex's own place
    float ph = dot(q, vec3(2.3, 1.7, 2.9));
    vec3 fl = vec3(sin(t * 6.7 + ph), 0.6 * sin(t * 8.3 + 1.37 * ph + 1.1), sin(t * 5.9 + 0.83 * ph + 2.3));
    return w1.xyz * (bend * (1.0 + br)) + fl * (w2.x * h);
}
