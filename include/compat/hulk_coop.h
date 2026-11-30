/* (wdesync3) The multi-Hulk rules' hook for tree sources (src/platform/wasm/gfx/coop.c, docs/multiplayer.md "Every
 * Hulk counts"): in the wasm build a block whose original measures a distance to the main actor asks for the Hulk
 * nearest to the item instead, which with co-op Hulks writes his place over the main actor's (one Hulk: nothing
 * changes). Everywhere else (MSVC 7.1, the Wine build, the native builds) it is nothing, so their code is unchanged. */
#ifndef HULK_COMPAT_HULK_COOP_H
#define HULK_COMPAT_HULK_COOP_H
#if defined(HULK_WASM)
extern "C" int hulk_coop_nearest_hulk(const float* pos, float* out);
#define HULK_COOP_NEAREST(pos, out) ((void)hulk_coop_nearest_hulk((const float*)(pos), (float*)(out)))
#else
#define HULK_COOP_NEAREST(pos, out) ((void)0)
#endif
#endif
