/* Each co-op player's own health and rage in the game's HUD (whud1; docs/multiplayer.md 27 "The guest's own HUD";
 * HULK_WASM_GFX=1 builds only).
 *
 * The HUD's gauge (the health bar, its ghost bar and the rage segments) is HUDOverlay's: its update FUN_000cbc40 (from
 * vfunc_3 0x000d0240) reads the Hulk at HUDOverlay +0x14 (health +0x1b0c, FUN_00036090, the rage mode +0x1b28) into its
 * tweens (+0x14c..+0x194, the mode +0x1a0, the fade +0x160) and drives the gauge's animated parts (the lists at +0x168
 * and +0x19c); its draw FUN_000cc7e0 (from vfunc_4 0x000d05f0) reads the same Hulk's range (FUN_000360b0, FUN_00036090,
 * +0x1b0c's thresholds) and the tweens. vfunc_3 points +0x14 at the main actor (parent->target->ref, a counted
 * reference), so every peer showed the host's numbers.
 *
 * On a peer whose local view is an extra Hulk (a guest, or HULK_COOP_VIEW=k with the developer's Hulks), while
 * FUN_000cbc40 and FUN_000cc7e0 run, +0x14 holds that Hulk (coop.c hulk_wasm_coop_hud_actor: his actor in this level),
 * and is put back right after: vfunc_3 never sees the swap, so the counted reference (FUN_00025960, which would move
 * character reference counts and so the heap) never changes; while he is down it still reads him, so the bar empties.
 * Once his Hulk is removed (until it is made again) the update is skipped (the gauge holds) and the draw reads the main
 * actor's range. The host (local view 0) and faithful runs pass straight through.
 *
 * So the gauge's bytes (HUDOverlay +0x14c..+0x1a4 and the gauge parts' frame state) are each peer's own. They stay in
 * game memory: nothing of the simulation reads them (docs/multiplayer.md 27: the HUD's Lua bindings return only the
 * visibility, the button hint's id and icon handles; the desync check's digest and the checkpoint records never look at
 * the HUD), with one exception wdesync6 found: the gauge parts are ParticleControllers advanced in the simulation, whose
 * emitters drew from the shared particle generators (the particle tag parted), so the HUD's update runs with this peer's
 * own generators (ffh_hulk_app_hud_update below). A rollback restores this peer's own gauge with the rest of its memory
 * and the resimulated frames make the same updates (the choice depends only on game state and the local view), and a
 * join or resync hands a guest the host's gauge, which eases to his own numbers within a second. The score, the boss bar,
 * the button hint, the screen-space globals and the minimap (minimap.c) are not touched.
 *
 * HULK_HUD_COOP_OFF=1: the original's gauge (the main actor's) on every peer (the control); HULK_HUD_COOP_LOG=N prints the
 * gauge every N frames (which Hulk it reads, his health, the gauge's health and ghost tweens +0x154/+0x158, its mode). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define HUD_ACTOR 0x14                  /* HUDOverlay: the Hulk the gauge reads */

int hulk_wasm_coop_hud_actor(uint32_t* ch);     /* coop.c */

static int log_every(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_HUD_COOP_LOG") ? atoi(getenv("HULK_HUD_COOP_LOG")) : 0;
    return v;
}
static int hud_off(void) {
    static int v = -1;
    if (v < 0) v = getenv("HULK_HUD_COOP_OFF") && atoi(getenv("HULK_HUD_COOP_OFF")) ? 1 : 0;
    return v;
}

/* which Hulk the gauge reads now: 0 the original's, 1 *ch, 2 the update holds */
static int gauge_actor(uint32_t hud, uint32_t* ch) {
    if (!hud || hud_off() || !*(uint32_t*)PTR(hud + HUD_ACTOR)) return 0;
    return hulk_wasm_coop_hud_actor(ch);
}

void ffgo_000cbc40(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_hud_gauge(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t ch = 0;
    int how = gauge_actor(ecx, &ch);
    uint32_t* slot = (uint32_t*)PTR(ecx + HUD_ACTOR);
    uint32_t keep = how == 1 ? *slot : 0;
    if (how == 1) *slot = ch;
    if (how != 2) ffgo_000cbc40(ecx, edx, st, rb);
    if (how == 1) *slot = keep;
    if (log_every() > 0 && SIM->frame % (uint32_t)log_every() == 0) {
        const uint8_t* h = (const uint8_t*)PTR(ecx);
        uint32_t who = how == 1 ? ch : how == 2 ? 0 : *slot;
        fprintf(stderr, "hulk: hud: frame %u: gauge %s %08x health %.1f gauge %.1f/%.1f mode %d\n", SIM->frame,
                how == 1 ? "local" : how == 2 ? "held" : "main", who, who ? (double)*(const float*)PTR(who + 0x1b0c) : 0.0,
                (double)*(const float*)(h + 0x154), (double)*(const float*)(h + 0x158), *(const int32_t*)(h + 0x1a0));
    }
}

/* (wdesync6) HUDOverlay::vfunc_3 (the HUD's update, in the simulation): the particle generators are this peer's own while
 * it runs (coop.c hulk_wasm_coop_prng_hud_begin), so the gauge's parts, which follow this peer's own Hulk, never step
 * the shared ones. Without co-op Hulks or a session it passes straight through. */
int hulk_wasm_coop_prng_hud_begin(void);
void hulk_wasm_coop_prng_end(void);
void ffgo_000d0240(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_hud_update(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int mine = hulk_wasm_coop_prng_hud_begin();
    ffgo_000d0240(ecx, edx, st, rb);
    if (mine) hulk_wasm_coop_prng_end();
}

void ffg_000cc7e0(uint32_t, uint32_t, void*, void*);   /* the gauge's draw (the site hook's original) */
void ffh_hulk_app_hud_gauge_draw(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t ch = 0;
    int how = gauge_actor(ecx, &ch);
    uint32_t* slot = (uint32_t*)PTR(ecx + HUD_ACTOR);
    uint32_t keep = how == 1 ? *slot : 0;
    if (how == 1) *slot = ch;
    ffg_000cc7e0(ecx, edx, st, rb);
    if (how == 1) *slot = keep;
}
