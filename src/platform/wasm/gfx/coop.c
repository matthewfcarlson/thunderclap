commit 430305c9cb506370c55064be10d077586d9e5c33
Author: Matthew Carlson <matthewfcarlson@users.noreply.github.com>
Date:   Tue Dec 1 23:02:37 2026 -0600

    wasm co-op: the minimap turns with the local camera, centres on the local Hulk and shows a tinted blip per partner (wmap1)
    
    Entry hook on the map's draw 0x000c8850 (gfx/minimap.c): in a session the logic view's forward row, the map centre and the
    Hulk icon are this peer's own and each other player gets a pink / purple / orange icon (a second generic-combiner stage,
    minimap_pkt.cpp), all put back when the draw returns. Picture only; faithful runs never take it.
    Tests: Metal co-op shots 115492 (guest view), 115495 (host view), 115494 (control, HULK_MAP_OFF); play3 to 60,000 against
    control 115496: records identical (115503).
    
    Co-Authored-By: Claude Sonnet 5.5 <noreply@anthropic.com>
    Claude-Session: https://claude.ai/code/session_01DvFenTT9iu2VmdWfMzGfcq

diff --git a/docs/journal.md b/docs/journal.md
index 6dc04cb71..5ec64f1a0 100644
--- a/docs/journal.md
+++ b/docs/journal.md
@@ -4837,3 +4837,15 @@ queue shots, the player's settings, TAA, 1280x960):
   invisible on the host, before and after this change. That is the invisible-Hulk bug the wvis lane has (coop.c wvis2:
   the bone lists put back at World::Render's end, before pure3d flushes its display lists); the player's Linux guest sees
   the same. Verify the skins with that fix in: shots of both peers' own Hulks.
+
+## 2026-12-01 wmap1: the minimap in co-op (own camera, own centre, a coloured blip per partner)
+
+- The map (0x000c8850) reads the logic view's forward row and the "hulk" mark's centre: the main actor's on every peer.
+  Entry hook gfx/minimap.c swaps in the local player's camera, centre and icon for the draw and adds a tinted id-0 shot
+  per other Hulk, restoring game memory at its end; the tint is a second generic-combiner stage (subtract the current colour
+  from the texture factor) on the icon's `c4.0.2a4.0.2r1` quad, applied at prepare_pipeline (the key is resolved there, not
+  at submit). The generic combiner reads its stages from frag[6+2i], not from the key string.
+- A tint set by the id-0 heading call leaked onto id 1's icon (the shot order is ... 2, 0, 1): cleared at the next icon's
+  position call. `HULK_COOP_FROM` + `developer=1,dev_coop_local=2` gives a Metal city scene with two Hulks and a minimap;
+  without `developer=1` the pinned `dev_coop_local` stays 1.
+- Jobs: view 1 115492, host view 115495, control (HULK_MAP_OFF) 115494, play3 to 60,000 vs control 115503 identical.
diff --git a/docs/multiplayer.md b/docs/multiplayer.md
index 4cca9ea58..6783c00a5 100644
--- a/docs/multiplayer.md
+++ b/docs/multiplayer.md
@@ -827,7 +827,7 @@ same update on every instance because it depends only on game state.
 - **Skins and tints (6.5):** per-player skins done in section 20 (wskin1); the tint of a forced skin's extra copies
   too (wskin2: the runner draws an extra Hulk who wears player 0's skin with a tint of his own, knowing his draws by
   their bone matrices).
-- **One-player notions left:** the HUD, minimap, rumble and audio listener follow the main actor (P0) on every instance;
+- **One-player notions left:** the HUD, rumble and audio listener follow the main actor (P0) on every instance (the minimap is each peer's own since section 25);
   attack tokens and the scripts' known-player positions mean the main actor; traversal.c's charge sprint follows one
   character (two players sprinting at once share its state).
 - **Heap:** each extra Hulk is a full CCharacter and its components on the game heap; the cost on a full city level is
@@ -1712,3 +1712,35 @@ minutes of converging. Nothing of it is game state: not in the snapshot's game r
 `ff_probe_digest`. Test knobs: `HULK_WEATHER_SHOT=S,...` (a shot at the first present whose game clock reaches S: the
 same frame on every peer) and `HULK_COOP_TEST_VIEW=k` (a guest's picture follows Hulk k). coop_loop.sh checks that
 every guest of the toy takes the host's seed.
+
+## 25. The minimap in co-op (wmap1, 2026-12-01)
+
+Two reports from a guest: the minimap turned with the host's camera, and the other player had no blip. The HUD's map
+(`CHudMap`, drawn by `Marker::FUN_000c8850` 0x000c8850 from `HUDOverlay`'s render) reads the logic view's forward row
+(the game camera, the main actor's), is centred by 0x000c9810 on the "hulk" mark (0x000c9720 stores the centre in +0x38 /
++0x3c) and draws one Hulk icon, the shots' id 0 (the shot table is at +0x258: 128 entries of 0x40 bytes, the icon's map
+point at +0x10, its heading at +0x18). All of it is the main actor's, so every peer's map followed the host.
+
+`gfx/minimap.c` (an entry hook on 0x000c8850, picture only, host state): while the original draws, in a session
+(`hulk_wasm_coop_map_info`, coop.c: the Hulks up, the local one, his camera's forward row) the logic view's forward row is
+this peer's own camera, the map's centre is his Hulk (0x000c9720), the id-0 icon is his (position by 0x000c9460, heading
+as 0x000c9810 builds it: facing 0x00035550 turned by 0x0022bab0(4.712389)), and each other Hulk gets one more id-0 shot in
+a free slot. Everything is put back byte for byte when the draw returns (game memory is the original's at every other
+moment, so snapshots, hashes and rollbacks see nothing). The extra icons are tinted (player 0 pink, 1 purple, 2 orange; a
+peer's own icon keeps the game's green): a site hook on the heading matrix call (0x0022cd50, once per id-0 icon, in shot
+order) names the icon about to be drawn, a second on 0x00293d00 (the position call before every icon) takes the tint off
+again so the icons drawn after id 0 (the shot order ends 2, 0, 1) stay green or red. `gfx.c` passes each packet drawn
+while the map is, at prepare and at submit, through `minimap_pkt.cpp`: the icon is an unlit quad (combiner
+`c4.0.2a4.0.2r1`: texture x diffuse, a green ring round a black glyph), and the packet gets a second stage in the generic
+combiner (frag[8] / frag[9]: D3D op 10, subtract, the texture factor minus the current colour, `forceGeneric`; the
+factor in frag[3]): fill and glyph come out as the tint, the ring as its saturated form, the rim black. A partner at the
+map's edge sits on the rim, as the game's own off-map icons do. Faithful runs and a session of one never take the hook's
+path. `HULK_MAP_LOG=1|2` (every 300th frame: the draw's players; 2 the icons' packets), `HULK_MAP_OFF=1` (the original's map).
+
+Tests (Metal, play3 replay with `HULK_SETTINGS=remastered=1,developer=1,dev_coop_local=2 HULK_COOP_FROM=38000`, shots at
+38,500..44,000; the guest's camera stays where it spawned while the host's follows the recording, so the maps differ):
+view 1 with the change (job 115492), view 0 (115495), view 1 with `HULK_MAP_OFF=1` as the control (115494). The control
+rotates with the host and is centred on him; with the change the view-1 map turns with the guest's camera and is centred
+on the grey Hulk, a pink blip is the host, and the host's own view shows a purple blip for player 1. play3 to 60,000
+against a control build (115496): records identical (115503). Not seen on an online session: the new game's tutorial has
+no minimap (`coop:9000:2` with Metal peers, 115497, drew none, and failed on "Hulk not spawned", unrelated to the map).
diff --git a/src/platform/wasm/gfx/coop.c b/src/platform/wasm/gfx/coop.c
index a6e925939..6a7d9bce4 100644
--- a/src/platform/wasm/gfx/coop.c
+++ b/src/platform/wasm/gfx/coop.c
@@ -627,6 +627,28 @@ static void view_apply(void) {
     *(uint8_t*)PTR(v + LV_STALE) = 0;
 }
 
+/* (wmap1) the minimap (gfx/minimap.c; picture only, host state): the session's Hulks for the map's draw. Returns the
+ * Hulks in the session (0 outside one) and fills ch[k] (his character, 0: none or down), *local (the Hulk this
+ * instance's picture follows: g_view when he is up and the game camera is active, else 0, the main actor) and fwd, the
+ * forward row of that Hulk's camera as the picture shows it (the logic view's own for the main actor). */
+int hulk_wasm_coop_map_info(uint32_t ch[MAXP], int* local, float fwd[3]) {
+    int n = coop_n();
+    if (n < 2) return 0;
+    for (int k = 0; k < MAXP; k++) ch[k] = k < n ? hulk_wasm_coop_player(k) : 0;
+    uint32_t v = rd(VIEW_PTR);
+    int k = g_view;
+    *local = 0;
+    if (v) memcpy(fwd, PTR(v + LV_MATRIX + 32), 12);
+    if (k > 0 && k < n && want(k) && g_co.p[k].ch && !g_co.p[k].down && game_camera()) {
+        float cam[16];
+        if (player_camera(k, cam, 0)) {
+            *local = k;
+            memcpy(fwd, cam + 8, 12);
+        }
+    }
+    return n;
+}
+
 /* (waudio1) the listener of this instance's Spatial Audio (gfx/audio.c): 1 and the game camera's and the local view's
  * camera-to-world matrices while the picture follows another player's Hulk, whether or not the local camera is in the
  * logic view right now (read only; host state) */
diff --git a/src/platform/wasm/gfx/gfx.c b/src/platform/wasm/gfx/gfx.c
index 2e508b702..98b57e4b6 100644
--- a/src/platform/wasm/gfx/gfx.c
+++ b/src/platform/wasm/gfx/gfx.c
@@ -444,11 +444,18 @@ uint32_t hulk_gfx_sink_create_query(void) {
 /* (wroll3) frames played again after a rollback (ring.c ff_ring_resim) reach the runner with no pass, draw, effect,
  * copy, present or frame: the picture stays on the last frame shown until the frontier's. Resources (textures,
  * buffers, targets, queries) and the pipeline answers still go: they are the front end's state */
+/* minimap.c / minimap_pkt.cpp (wmap1): while the minimap is drawn, each draw packet goes through the tint of its icon */
+extern int hulk_gfx_map_scope;
+extern uint32_t hulk_gfx_map_tint;
+void hulk_wasm_map_packet(void* p, uint32_t tint, int submit);
 void hulk_gfx_sink_set_pass(const void* p) { if (!ff_ring_resim()) gi_set_pass(p); }
 void hulk_gfx_sink_copy_frame(uint32_t pass, const void* dst) { if (!ff_ring_resim()) gi_copy_frame(pass, dst); }
 uint32_t hulk_gfx_sink_draw_resources(void) { return gi_draw_resources(); }
 uint32_t hulk_gfx_sink_has_vertex_program(uint32_t vp) { return gi_has_vertex_program(vp); }
-uint32_t hulk_gfx_sink_prepare_pipeline(void* p) { return gi_prepare_pipeline(p); }
+uint32_t hulk_gfx_sink_prepare_pipeline(void* p) {
+    if (hulk_gfx_map_scope && hulk_gfx_map_tint) hulk_wasm_map_packet(p, hulk_gfx_map_tint, 0);   /* (the key before its program) */
+    return gi_prepare_pipeline(p);
+}
 /* hud_prompt.c (Brief Move Prompts, wprompt1): while set, the draws the game's front end submits stay in the module
  * (the front end did all its work; only the picture lacks them) */
 extern int hulk_gfx_drop_draws;
@@ -463,6 +470,7 @@ void hulk_gfx_sink_submit_draw(const void* p) {
     uint32_t vp;
     memcpy(&vp, (const char*)p + PKT_VERTEX_PROGRAM, 4);
     if (hulk_gfx_skin_tag && (vp == 1 || vp == 2)) memcpy((char*)p + PKT_INSTANCE, &hulk_gfx_skin_tag, 8);
+    if (hulk_gfx_map_scope) hulk_wasm_map_packet((void*)p, hulk_gfx_map_tint, 1);
     if (ff_ring_resim()) {
         extern uint64_t hulk_gfx_resim_draws;
         hulk_gfx_resim_draws++;
diff --git a/src/platform/wasm/gfx/minimap.c b/src/platform/wasm/gfx/minimap.c
new file mode 100644
index 000000000..ebe32364a
--- /dev/null
+++ b/src/platform/wasm/gfx/minimap.c
@@ -0,0 +1,216 @@
+/* The minimap in a co-op session (wmap1; docs/multiplayer.md "The minimap"; HULK_WASM_GFX=1 builds only).
+ *
+ * The HUD's map (CHudMap, drawn by Marker::FUN_000c8850 0x000c8850 from the HUD's render) is a one-player notion: it
+ * turns by the logic view's forward row (the game camera, the main actor's), is centred on the main actor's mark
+ * (updated by 0x000c9810, which gives the map point of the mark named "hulk" through 0x000c9720) and shows one Hulk
+ * icon, the "hulk" mark's (the shots' id 0: position, heading). In a session every peer therefore saw a map that
+ * turned with the host's camera, centred on the host, with no blip for the other players.
+ *
+ * An entry hook on the draw (tools/wasm_port.py GFX_APP_HOOKS) shows each peer its own map, picture only: while the
+ * original draws, (1) the logic view's forward row is this peer's own camera, (2) the map's centre (+0x38, +0x3c) is
+ * this peer's Hulk, (3) the "hulk" icon is this peer's Hulk (position and heading) and one more Hulk icon, tinted, is
+ * each other player's, in free slots of the shot table. Everything is put back byte for byte when the original
+ * returns, so game memory holds the original's at every other moment (snapshots, hashes, rollbacks). The tint is the
+ * runner-side packets' (gfx.c: draws submitted while a tint is set are coloured by minimap_pkt.cpp): a site hook on the
+ * heading's matrix call (0x0022cd50, once per id-0 icon, in the shots' order) says which icon is about to be drawn.
+ * The second Hulk icons' colours: player 0 pink, player 1 purple, player 2 orange.
+ *
+ * Knobs: HULK_MAP_LOG=1 (what each map draw changed; 2: the icons' draw packets), HULK_MAP_OFF=1 (the original's map
+ * in a session: the control). */
+#include <math.h>
+#include <stdint.h>
+#include <stdio.h>
+#include <stdlib.h>
+#include <string.h>
+#include "../host/hulk_host.h"
+#include "../host/sim.h"
+
+#define MAXP 3
+#define MK_F10 0x10                     /* ready (0: nothing is drawn) */
+#define MK_FOLLOW 0x20                  /* byte: the map follows the Hulk's mark */
+#define MK_CX 0x38                      /* the map's centre */
+#define MK_CY 0x3c
+#define MK_SHOTS 0x258                  /* 128 shots of 0x40 bytes */
+#define SH_SIZE 0x40
+#define SH_N 128
+#define SH_ID 0x00
+#define SH_X 0x10                       /* the shot's map point */
+#define SH_Y 0x14
+#define SH_W 0x18                       /* the heading's vector */
+#define SH_FADE 0x34
+#define SH_B3C 0x3c
+#define SH_B3D 0x3d
+#define FN_MAP_POINT 0x000c9460u        /* (this: the map, out, x, y, z) -> out: the world point's map point */
+#define FN_MAP_TARGET 0x000c9720u       /* (this, x, y, z): the map's centre at the world point, clamped */
+#define FN_FACING 0x00035550u           /* CCharacter: (vec3*) his facing */
+#define FN_MAT_IDENT 0x0022b980u
+#define FN_MAT_ROT 0x0022bab0u          /* (this, angle) */
+#define FN_VEC_XFORM 0x0022d260u        /* (this: a vec3, mat*) */
+#define NODE_POS 0x00059a50u
+#define VIEW_PTR 0x004e231cu
+#define LV_FORWARD 0x3c
+#define HEADING_ROT 4.712389f           /* 0x000c9810's rotation of a heading */
+
+int hulk_wasm_coop_map_info(uint32_t ch[MAXP], int* local, float fwd[3]);   /* coop.c */
+
+/* gfx.c: draws submitted while g_scope is set go through minimap_pkt.cpp with the tint of the icon being drawn */
+int hulk_gfx_map_scope;
+uint32_t hulk_gfx_map_tint;                                     /* 0xRRGGBB, 0: the icon as the game draws it */
+
+static uint32_t A(const void* p) { return (uint32_t)(uintptr_t)p; }
+static uint32_t F(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
+static int log_on(void) {
+    static int v = -1;
+    if (v < 0) v = getenv("HULK_MAP_LOG") ? atoi(getenv("HULK_MAP_LOG")) : 0;
+    return v;
+}
+static int off(void) {
+    static int v = -1;
+    if (v < 0) v = getenv("HULK_MAP_OFF") && atoi(getenv("HULK_MAP_OFF")) != 0;
+    return v;
+}
+/* (a draw in every 300th frame) */
+int hulk_wasm_map_log(void) { return SIM->frame % 300 == 0 ? log_on() : 0; }
+
+static const uint32_t k_colour[MAXP] = {0xff4fc3u /* pink */, 0xa04dffu /* purple */, 0xffa600u /* orange */};
+
+/* the icons the map draws this time, in the shots' order: the player each shows (-1: the main actor's mark as it is) */
+static struct {
+    int n;
+    int who[SH_N];
+    int next;                           /* the next id-0 icon's turn (the site hook's count) */
+} g_m;
+static int g_armed;                      /* the icon's tint was set by the heading call just now */
+
+/* the world point of a character's node and his facing */
+static int node_pos(uint32_t ch, float out[3]) {
+    uint32_t node = *(uint32_t*)PTR(ch + 0x10);
+    uint32_t p[3] = {0, 0, 0};
+    if (!node || !(ff_call_this(NODE_POS, node, 1, A(p)) & 0xff)) return 0;
+    memcpy(out, p, sizeof p);
+    return 1;
+}
+static int facing(uint32_t ch, float out[3]) {
+    uint32_t p[3] = {0, 0, 0};
+    if (!(ff_call_this(FN_FACING, ch, 1, A(p)) & 0xff)) return 0;
+    memcpy(out, p, sizeof p);
+    return 1;
+}
+
+/* Hulk `ch`'s shot fields: his map point (unclamped, as 0x000c9810 stores it) and the heading vector it keeps */
+static int fill(uint32_t map, uint8_t* sh, uint32_t ch, int copy_fade_from) {
+    float p[3], f[3];
+    if (!node_pos(ch, p) || !facing(ch, f)) return 0;
+    float pt[2] = {0, 0};
+    ff_call_this(FN_MAP_POINT, map, 4, A(pt), F(p[0]), F(p[1]), F(p[2]));
+    float mat[16] __attribute__((aligned(16)));
+    float w[3] = {f[0], f[2], 0.0f};
+    ff_call_this(FN_MAT_IDENT, A(mat), 0);
+    ff_call_this(FN_MAT_ROT, A(mat), 1, F(HEADING_ROT));
+    ff_call_this(FN_VEC_XFORM, A(w), 1, A(mat));
+    (void)copy_fade_from;
+    memcpy(sh + SH_X, pt, 8);
+    memcpy(sh + SH_W, w, 12);
+    return 1;
+}
+
+void ffgo_000c8850(uint32_t, uint32_t, void*, void*);           /* the map's draw (the hook's original) */
+void ffh_hulk_app_map_draw(uint32_t ecx, uint32_t edx, void* st, void* rb) {
+    uint32_t chs[MAXP] = {0, 0, 0};
+    int local = 0;
+    float fwd[3] = {0, 0, 0};
+    uint8_t* map = (uint8_t*)PTR(ecx);
+    uint32_t view = *(uint32_t*)PTR(VIEW_PTR);
+    if (off() || !view || !*(uint32_t*)(map + MK_F10) || hulk_wasm_coop_map_info(chs, &local, fwd) < 2 ||
+        !chs[local]) {
+        ffgo_000c8850(ecx, edx, st, rb);
+        return;
+    }
+    uint8_t* shots = map + MK_SHOTS;
+    /* what we change: the view's forward row, the centre, the hulk shot and the free slots we fill */
+    float v0[3], c0[2];
+    memcpy(v0, PTR(view + LV_FORWARD), 12);
+    memcpy(c0, map + MK_CX, 8);
+    struct { int idx; uint8_t save[SH_SIZE]; } undo[MAXP + 1];
+    int nu = 0;
+    g_m.n = 0;
+    g_m.next = 0;
+    if (local) {                        /* this peer's camera, centre: his own */
+        memcpy(PTR(view + LV_FORWARD), fwd, 12);
+    }
+    float lp[3];
+    if (local && map[MK_FOLLOW] == 1 && node_pos(chs[local], lp))
+        ff_call_this(FN_MAP_TARGET, ecx, 3, F(lp[0]), F(lp[1]), F(lp[2]));
+    int hulk = -1, slot_who[SH_N];
+    for (int i = 0; i < SH_N; i++) slot_who[i] = -1;
+    for (int i = 0; i < SH_N; i++)
+        if (*(int32_t*)(shots + i * SH_SIZE + SH_ID) == 0) { hulk = i; break; }
+    if (hulk >= 0) {
+        uint8_t* h = shots + hulk * SH_SIZE;
+        uint8_t main_copy[SH_SIZE];
+        memcpy(main_copy, h, SH_SIZE);
+        undo[nu].idx = hulk;
+        memcpy(undo[nu++].save, h, SH_SIZE);
+        if (local) fill(ecx, h, chs[local], 0);      /* his icon, as the game draws the main actor's */
+        slot_who[hulk] = local;
+        /* the others' icons, in the free slots (the original draws a shot's slot in index order) */
+        int free_i = 0;
+        for (int j = 0; j < MAXP; j++) {
+            if (j == local || !chs[j]) continue;
+            while (free_i < SH_N && *(int32_t*)(shots + free_i * SH_SIZE + SH_ID) != -1) free_i++;
+            if (free_i >= SH_N) break;
+            uint8_t* e = shots + free_i * SH_SIZE;
+            undo[nu].idx = free_i;
+            memcpy(undo[nu++].save, e, SH_SIZE);
+            memcpy(e, main_copy, SH_SIZE);               /* the id, fade and flags of the real icon */
+            if (j == 0 && local) {
+                /* the main actor's own icon (the game's data), unchanged */
+            } else if (!fill(ecx, e, chs[j], 0)) {
+                memcpy(e, undo[nu - 1].save, SH_SIZE);
+                nu--;
+                continue;
+            }
+            slot_who[free_i] = 100 + j;
+            *(uint8_t*)(e + SH_B3C) = 0;
+            *(uint8_t*)(e + SH_B3D) = 0;
+            free_i++;
+        }
+        /* the shots' order and who each id-0 icon is */
+        for (int i = 0; i < SH_N; i++)
+            if (*(int32_t*)(shots + i * SH_SIZE + SH_ID) == 0) g_m.who[g_m.n++] = slot_who[i];
+    }
+    if (hulk_wasm_map_log())
+        fprintf(stderr, "hulk: map: frame %u: local %d players %u/%u/%u icons %d (hulk slot %d)\n", SIM->frame, local,
+                chs[0], chs[1], chs[2], g_m.n, hulk);
+    hulk_gfx_map_scope = 1;
+    hulk_gfx_map_tint = 0;
+    g_armed = 0;
+    ffgo_000c8850(ecx, edx, st, rb);
+    hulk_gfx_map_scope = 0;
+    hulk_gfx_map_tint = 0;
+    for (int u = 0; u < nu; u++) memcpy(shots + undo[u].idx * SH_SIZE, undo[u].save, SH_SIZE);
+    memcpy(map + MK_CX, c0, 8);
+    memcpy(PTR(view + LV_FORWARD), v0, 12);
+}
+
+/* the heading's matrix call (once per id-0 icon, just before its draw): the icon about to be drawn gets its tint; the
+ * next icon's position call (0x00293d00, before every icon's draw and the map's own) takes it off again, so the icons
+ * the shots' order draws after id 0 (id 1's) keep the game's colours */
+void ffg_0022cd50(uint32_t, uint32_t, void*, void*);            /* the site hooks' originals */
+void ffg_00293d00(uint32_t, uint32_t, void*, void*);
+void ffh_hulk_app_map_icon(uint32_t ecx, uint32_t edx, void* st, void* rb) {
+    if (hulk_gfx_map_scope) {
+        int who = g_m.next < g_m.n ? g_m.who[g_m.next] : -1;
+        g_m.next++;
+        hulk_gfx_map_tint = who >= 100 && who - 100 < MAXP ? k_colour[who - 100] : 0;
+        g_armed = 1;
+    }
+    ffg_0022cd50(ecx, edx, st, rb);
+}
+void ffh_hulk_app_map_pos(uint32_t ecx, uint32_t edx, void* st, void* rb) {
+    if (hulk_gfx_map_scope) {
+        if (!g_armed) hulk_gfx_map_tint = 0;
+        g_armed = 0;
+    }
+    ffg_00293d00(ecx, edx, st, rb);
+}
diff --git a/src/platform/wasm/gfx/minimap_pkt.cpp b/src/platform/wasm/gfx/minimap_pkt.cpp
new file mode 100644
index 000000000..e48fcc14c
--- /dev/null
+++ b/src/platform/wasm/gfx/minimap_pkt.cpp
@@ -0,0 +1,44 @@
+// The minimap's icon draws (wmap1; gfx/minimap.c): gfx.c passes every draw packet submitted while the map is drawn
+// through here with the tint of the icon being drawn (0: none). Picture only: the packet is the runner's copy.
+#include <stdint.h>
+#include <stdio.h>
+#include <string.h>
+
+#include "pddi/draw_sink.h"
+
+using namespace hulk::pddi;
+
+extern "C" int hulk_wasm_map_log(void);
+
+extern "C" void hulk_wasm_map_packet(void* vp, uint32_t tint, int submit)
+{
+    DrawPacket* p = (DrawPacket*)vp;
+    if (submit && hulk_wasm_map_log() >= 2) {
+        fprintf(stderr,
+                "hulk: map: packet tint %06x: vp %u prog '%s' key '%s' count %u view %u lighting %u blend %u/%u/%u wm %u "
+                "material %08x %08x %08x %08x tex %u/%u/%u/%u frag0 %.2f %.2f %.2f %.2f frag1 %.2f %.2f %.2f %.2f frag2 "
+                "%.2f %.2f %.2f %.2f\n",
+                tint, p->vertexProgram, p->programName ? p->programName : "", p->combinerKey ? p->combinerKey : "",
+                p->count, p->viewMode, p->lighting, p->state.blend, p->state.srcBlend, p->state.dstBlend,
+                p->state.writeMask, p->material[0], p->material[1], p->material[2], p->material[3], p->stage[0].texture,
+                p->stage[1].texture, p->stage[2].texture, p->stage[3].texture, (double)p->frag[0][0], (double)p->frag[0][1],
+                (double)p->frag[0][2], (double)p->frag[0][3], (double)p->frag[1][0], (double)p->frag[1][1],
+                (double)p->frag[1][2], (double)p->frag[1][3], (double)p->frag[2][0], (double)p->frag[2][1],
+                (double)p->frag[2][2], (double)p->frag[2][3]);
+    }
+    // a tinted icon: the game's unlit quad (colour = diffuse x texture: a green ring round a black glyph, white rim)
+    // gets a second stage in the generic combiner, which reads its stages from frag (bgfx_draw.cpp: frag[6 + 2i] = colour
+    // op, its two arguments, alpha op; frag[7 + 2i] = alpha argument 1 and 2, result): subtract (D3D op 10) with the
+    // texture factor (argument 3, frag[3]) and the current colour (1). The glyph and fill come out as the tint, the
+    // ring as its saturated form, the rim black; the alpha passes on. forceGeneric says to use that combiner.
+    if (!tint || !p->combinerKey || strcmp(p->combinerKey, "c4.0.2a4.0.2r1") != 0 || p->frag[8][0] > 1.5f)
+        return;
+    p->forceGeneric = 1;
+    p->frag[3][0] = (float)(tint >> 16 & 255) / 255.0f;
+    p->frag[3][1] = (float)(tint >> 8 & 255) / 255.0f;
+    p->frag[3][2] = (float)(tint & 255) / 255.0f;
+    p->frag[3][3] = 1.0f;
+    const float k[4] = {10.0f, 3.0f, 1.0f, 2.0f}, l[4] = {1.0f, 0.0f, 1.0f, 0.0f};
+    memcpy(p->frag[8], k, sizeof k);
+    memcpy(p->frag[9], l, sizeof l);
+}
diff --git a/tools/wasm_port.py b/tools/wasm_port.py
index b965c25ce..ad1a3cb57 100644
--- a/tools/wasm_port.py
+++ b/tools/wasm_port.py
@@ -931,10 +931,16 @@ GFX_APP_HOOKS = {0x000df9e0: "ffh_hulk_app_fe_callback", 0x000f8e70: "ffh_hulk_a
                  # force 0x00043ae0 (CCharacter's; callers in other TUs), the health's set 0x0003b1c0 (from 0x00043350's
                  # TU), AnimationAction::vfunc_3 (the tank grab's and hammer toss's animations; vftable calls)
                  0x000437a0: "ffh_hulk_app_hit_take", 0x00043ae0: "ffh_hulk_app_hit_push",
-                 0x0003b1c0: "ffh_hulk_app_health", 0x0013d410: "ffh_hulk_app_anim"}
+                 0x0003b1c0: "ffh_hulk_app_health", 0x0013d410: "ffh_hulk_app_anim",
+                 # (wmap1) the minimap's draw (Marker::FUN_000c8850, called from HUDOverlay's render): in a co-op session each peer's own
+                 # camera, centre and icons while it draws (src/platform/wasm/gfx/minimap.c)
+                 0x000c8850: "ffh_hulk_app_map_draw"}
 # site hooks of the app (a call inside its own TU, which an entry hook misses): Brief Move Prompts
 # (src/platform/wasm/gfx/hud_prompt.c, wprompt1): HUDOverlay::vfunc_4's call of the button hint's draw FUN_000cf740
-GFX_APP_SITE_HOOKS = {(0x000d05f0, 0x000cf740): "ffh_hulk_app_hud_prompt"}
+GFX_APP_SITE_HOOKS = {(0x000d05f0, 0x000cf740): "ffh_hulk_app_hud_prompt",
+                      # (wmap1) the minimap's heading matrix call, once per Hulk icon just before its draw (minimap.c)
+                      (0x000c8850, 0x0022cd50): "ffh_hulk_app_map_icon",
+                      (0x000c8850, 0x00293d00): "ffh_hulk_app_map_pos"}
 _HOOKS = None
 
 
