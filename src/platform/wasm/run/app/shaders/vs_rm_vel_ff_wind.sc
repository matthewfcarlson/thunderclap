$input a_position
$output v_texcoord0, v_texcoord1

// TAA's motion vectors (vs_rm_vel.sh) of a draw Foliage Wind bends (wsway1, rm_wind.sh): now and in the last
// presented frame, each with its own sway
#define VEL_SKIN 0
#define VEL_WIND 1
#include "vs_rm_vel.sh"
