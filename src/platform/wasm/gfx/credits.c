/* The remastered edition's credit (wcredit1; docs/wasm-port.md "The remastered credit"; HULK_WASM_GFX=1 builds only).
 *
 * The Extras credits are drawn by FUN_001baab0 (src/game/global/CRenderManager.GS.cpp, from 0x000b9620 in another TU)
 * from the table 0x004c3c18: 661 string pointers, read nowhere else. An empty string adds a line's gap and makes the next
 * entry a heading (scale 1.25, green); any other entry is a string id looked up in the string table, or, when the
 * table has no such id, drawn as written (the people's names). Each drawn line advances 23 units, so the credits'
 * height (and their end, FUN_001b8b30: the scroll past a fixed threshold) depends only on the line count.
 *
 * In a remastered session with a name compiled in (tools/wasm_app.py: the untracked credits.local.json ->
 * app-gen/hulk_credits_config.h -> the runner's plat_credit import), an entry hook (tools/wasm_port.py GFX_APP_HOOKS)
 * draws the table with a "Remastered by" heading and the name after "Developed by Radical Games"
 * (TBS_CREDIT_RG_RADICAL):
 *
 *     ""  "Credits List"  ""  ""  "Developed by ..."  ""  "Co Producers" ...  ""  ""  ""  "Very special thanks ..."
 *     ""  "Credits List"  ""      "Developed by ..."  ""  "Remastered by"  NAME  ""  "Co Producers" ...  ""  "Very ..."
 *
 * Three gaps make room (one of the two after "Credits List", two of the three before the closing thanks), so the
 * count, the height and the scroll's end stay the original's. The table is rewritten only while FUN_001baab0 runs and
 * put back when it returns: game memory holds the original at every other moment (snapshots, the game hash, faithful
 * sessions, replays). Another disc's table (anchors missing) is drawn as it is. The two added strings are drawn as
 * written (no string-table entries: wstr1's cap is untouched); a name longer than 21 characters wraps at a space as
 * the game wraps its own lines (FUN_001b8970). HULK_CREDIT_LOG=1 logs the rewrite (never the name). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"

#define GI(name) __attribute__((import_module("hulk"), import_name(#name)))
GI(plat_credit) uint32_t gi_plat_credit(char* buf, uint32_t cap);

#define CREDITS 0x004c3c18u
#define CREDITS_N 661

int hulk_remastered(void);              /* port_settings.c */
int ff_replay_active(void);             /* replay.cpp */

static char g_heading[] = "Remastered by";
static char g_name[64];
static int g_state;                     /* 0 not read, 1 a name, -1 none */
static int g_logged;

static int blank(uint32_t p) { return p && !*(const char*)PTR(p); }

/* the rewritten table into `out`: 0 when the anchors are missing */
static int rewrite(const uint32_t* t, uint32_t* out) {
    int r = -1, e = -1;
    for (int i = 2; i < CREDITS_N - 1; i++)
        if (t[i] && !strcmp((const char*)PTR(t[i]), "TBS_CREDIT_RG_RADICAL")) { r = i; break; }
    if (r < 0 || !blank(t[r - 1]) || !blank(t[r - 2]) || !blank(t[r + 1])) return 0;
    for (int i = CREDITS_N - 3; i > r + 1; i--)
        if (blank(t[i]) && blank(t[i + 1]) && blank(t[i + 2])) { e = i; break; }
    if (e < 0) return 0;
    int n = 0;
    for (int i = 0; i < r - 1; i++) out[n++] = t[i];            /* (one gap of the two before the heading dropped) */
    out[n++] = t[r];
    out[n++] = t[r + 1];                                        /* a gap: the next entry is a heading */
    out[n++] = (uint32_t)(uintptr_t)g_heading;
    out[n++] = (uint32_t)(uintptr_t)g_name;
    for (int i = r + 1; i < e; i++) out[n++] = t[i];
    for (int i = e + 2; i < CREDITS_N; i++) out[n++] = t[i];   /* (two gaps of the run of three dropped) */
    return n == CREDITS_N;
}

void ffgo_001baab0(uint32_t, uint32_t, void*, void*);   /* the credits' draw (the hook's original) */
void ffh_hulk_app_credits(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (!g_state) {
        uint32_t n = gi_plat_credit(g_name, sizeof g_name);
        g_state = n && n < sizeof g_name ? 1 : -1;
        if (g_state < 0) g_name[0] = 0;
    }
    uint32_t* t = (uint32_t*)PTR(CREDITS);
    static uint32_t orig[CREDITS_N], mine[CREDITS_N];
    if (g_state < 0 || !hulk_remastered() || ff_replay_active()) {
        ffgo_001baab0(ecx, edx, st, rb);
        return;
    }
    memcpy(orig, t, sizeof orig);
    if (!rewrite(orig, mine)) {
        if (!g_logged++ && getenv("HULK_CREDIT_LOG"))
            fprintf(stderr, "hulk: credits: the table's anchors are missing: drawn as it is\n");
        ffgo_001baab0(ecx, edx, st, rb);
        return;
    }
    if (!g_logged++ && getenv("HULK_CREDIT_LOG"))
        fprintf(stderr, "hulk: credits: the remastered credit drawn (%u characters)\n", (unsigned)strlen(g_name));
    memcpy(t, mine, sizeof mine);
    ffgo_001baab0(ecx, edx, st, rb);
    memcpy(t, orig, sizeof orig);
}
