$input v_pxbase, v_pxspec, v_fog, v_texcoord0, v_texcoord1, v_texcoord2, v_texcoord3, v_pxnormal, v_pxpos

// Soft particles (wbatt1): px_soft.sh with the combiner's stages as constants (as the faithful fs_cmb_2b286276 and
// tools/rm_shaders.py's fs_pxcmb_<hash>): c4.0.2a4.0.2r1|c2.1.0a4.1.3r1
// (simple TEX LIT 0 BLMD 0 FADE 0.5)
#define CMB_N 2
#define CMB_K0 vec4(4.0, 0.0, 2.0, 4.0)
#define CMB_L0 vec4(0.0, 2.0, 1.0, 0.0)
#define CMB_K1 vec4(2.0, 1.0, 0.0, 4.0)
#define CMB_L1 vec4(1.0, 3.0, 1.0, 0.0)
#include "px_soft.sh"
