// The rain's cover (wpol2, run/app/raincover.cpp, docs/weather.md "Cover"): a top-down depth map of the world's rooms
// around the camera; a point with a room surface more than the bias above it is under cover. A program including this
// binds it with rm::rainCoverBind() (s_rmCover at stage 7, a compare sampler).
//   u_rmCover[0]  xy the map's centre (world x, z), z 2 / its extent, w 1: a map (0: none: everything open; 2: a map,
//                 and fs_rm_wet.sc shows the ground under cover in red: HULK_COVER_SHOW=1)
//   u_rmCover[1]  x the map's top (world y), y 1 / its depth range, z the bias (units), w the v axis' sign
uniform vec4 u_rmCover[2];
SAMPLER2DSHADOW(s_rmCover, 7);

// the sky's openness above world point w: 1 open, 0 under cover (a 2x2 filtered lookup: soft by a texel)
float rmRainOpen(vec3 w)
{
    if (u_rmCover[0].w < 0.5)
        return 1.0;
    vec2 n = (w.xz - u_rmCover[0].xy) * u_rmCover[0].z;
    if (abs(n.x) > 0.995 || abs(n.y) > 0.995)
        return 1.0;
    float ref = (u_rmCover[1].x - w.y - u_rmCover[1].z) * u_rmCover[1].y;
    if (ref <= 0.0)
        return 1.0;
    vec2 uv = vec2(0.5 + 0.5 * n.x, 0.5 + 0.5 * u_rmCover[1].w * n.y);
    return shadow2D(s_rmCover, vec3(uv, min(ref, 0.9999)));
}
