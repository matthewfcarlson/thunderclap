$input a_position, a_normal, a_color0, a_color1, a_texcoord0, a_texcoord1, a_texcoord2, a_texcoord3
$output v_pxbase, v_pxspec, v_fog, v_texcoord0, v_texcoord1, v_texcoord2, v_texcoord3, v_pxnormal, v_pxpos

// A shadow caster (vs_rm_cast_ff.sc) bent by Foliage Wind as its scene draw is (wsway1, rm_wind.sh): the trees'
// shadows stay attached.
#define PX_CAST 1
#define PX_WIND 1
#include "vs_px_ff.sh"
