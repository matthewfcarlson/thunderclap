/* (wdesync3) the multi-Hulk rules' answer where gfx/coop.c is not linked (the headless hulk-aot): no co-op Hulks, so
 * the tree's blocks keep their main actor (include/compat/hulk_coop.h) */
__attribute__((weak)) int hulk_coop_nearest_hulk(const float* pos, float* out) {
    (void)pos;
    (void)out;
    return 0;
}
