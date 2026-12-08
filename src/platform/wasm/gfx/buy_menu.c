/* The Buy Menu's owned-moves toggle (wbuy1, the user 12-07; docs/wasm-port.md "The Buy Menu's owned moves";
 * HULK_WASM_GFX=1 builds only).
 *
 * The church's Buy Menu (fe_real.txt's "buy_menu": one text selector, "enabled_moves_selector", over the moves store)
 * lists every move the story has unlocked, the bought ones marked "Acquired". Remastered, Y on that screen hides the
 * bought moves (the list shows only what is left to buy) and shows them again; the button's prompt joins the screen's
 * own ("A Select  B Back  Y Hide Acquired" / "Y Show Acquired"). The choice is the setting `buy_hide_owned`
 * (port_settings.c, no menu row: the toggle is on the screen), so it is kept across launches.
 *
 * How it hides: the store's rows are its order positions (row n is order position n: the list 0x000c21b0 builds them
 * from the order getter 0x000932a0, the detail screen 0x000c2c20 and the purchase DoUnlockable 0x000c31e0 map the
 * selected row back through it). Site hooks on those three functions' calls of the getter (tools/wasm_port.py
 * GFX_APP_SITE_HOOKS) answer position n with the n-th entry of the order that is not hidden, so the list, the detail
 * screen and the purchase agree on which move a row is. Nothing is written: the order (+0xbf8), the purchase bits,
 * smash points and the save are the game's; other readers of the order (the Enabled Moves list 0x000bc1e0, Lua) see
 * it as it is.
 *
 * Which moves are hidden is a snapshot (the moves bought, +0x20 of a CUnlockableMove), taken when the screen opens
 * (its OnTransitionInStart "Port_BuyMenuShow", fe_options.c), at the toggle and when the list is refreshed while the
 * store's screens are not in front (the computer interface's refresh: traversal.c's store-list hook sees every call
 * but the defining TU's own, the detail screen's and the purchase's included, since they name it by another class). A
 * move bought on the detail screen stays listed while the detail screen is in front: the purchase rebuilds the list and
 * shows the detail of the selected row again (0x000c31e0 -> 0x000c21b0, 0x000c2c20), which must still be the move just
 * bought; B back to the list refreshes it with the detail screen gone, and the move leaves the list then. When every
 * listed move is bought, nothing is hidden (an empty list would grey out the church's Buy Menu item, 0x000c21b0's
 * `menu_item_buy_menu`, and lock the toggle away).
 *
 * Game state: the menus are game state in a co-op session (every peer's menus follow the host's pad), so the rows must
 * be the same on every peer. The setting is in the session's settings line (the guests run the host's value), and the
 * toggle and the snapshot live in hulk_game_state: a toggle sets the value the game holds from the value it held, so a
 * rollback's resimulation toggles the same way, and the setting is written from it (by value). Remastered only; with
 * the edition off (faithful, replays, HULK_INPUT unless pinned) every hook passes through and Y does what it did
 * (nothing on this screen). HULK_BUY_LOG=1 logs snapshots and toggles. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"
#include "port_settings.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

#define FN_ORDER 0x000932a0u            /* UnlockablesManager: order position -> unlockable index (-1 none) */
#define FN_STORE_LIST 0x000c21b0u       /* UnlockMenu (the FE manager): the list of an unlockable range */
#define FN_FIND 0x000fc260u             /* the front end's control by name */
#define FN_CAST 0x00344e74u             /* __RTDynamicCast */
#define FN_PROMPT_PART 0x000bc900u      /* (FE manager) "  <button> <text>" appended to a prompt */
#define FN_TEXT_SET 0x000f79a0u         /* a text entry's wide text */
#define FN_FE_OF 0x00086280u            /* (fastcall) CGame -> the FE manager */
#define FN_BANNER 0x000893c0u           /* the Savage Banner cheat's row is on (the list's row 0) */
#define WORLD_PTR 0x004dd700u
#define FE_MGR 0x004e0a60u              /* the screens' manager: the current screen at +0x175c */
#define FE_MGR_CUR 0x175c
#define SCREEN_ACTIVE 0xab8
#define SCREEN_FOCUS 0x48
#define TD_BASE 0x0049dba4u
#define TD_TEXT_SELECTOR 0x0049dbbcu
#define TD_TEXT_BUTTON 0x0049f4a4u
#define SEL_INDEX 0x154                 /* TextSelector: the selected row */
#define FEM_PAGE 0x34                   /* UnlockMenu (the FE manager): the cheats page, the unlockables manager */
#define FEM_TABLE 0x4c
#define MOVE_BOUGHT 0x20                /* CUnlockableMove: bought (0x00091f40) */
#define MOVE_LOCKED 0x08                /* CUnlockable: locked (not listed) */
#define FIRST 0x266                     /* the store's unlockables 0x266..0x2c9 */
#define N 100
#define KEY_Y 9                         /* the front end's key for Y (A 8, B 10, START 11) */
#define LIST_NAME "enabled_moves_selector"

GAME_STATE static uint8_t g_override;           /* 0: the setting; 1 shown, 2 hidden (the toggle) */
GAME_STATE static uint8_t g_snap_ok, g_empty;   /* a snapshot taken; it would leave no row (nothing hidden then) */
GAME_STATE static uint8_t g_hidden[N];          /* by unlockable index - FIRST: bought when the snapshot was taken */
GAME_STATE static uint32_t g_prompt_this;       /* the FE manager the prompt was built with */

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static int log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_BUY_LOG") ? atoi(getenv("HULK_BUY_LOG")) : 0;
    return on;
}

static int hide_on(void) {
    if (!hulk_remastered()) return 0;
    return g_override ? g_override == 2 : hulk_setting("buy_hide_owned") != 0;
}
static int filtering(void) { return hide_on() && g_snap_ok && !g_empty; }

static uint32_t fem(void) {
    uint32_t w = rd(WORLD_PTR), game = w ? rd(w + 0x54) : 0;
    return game ? ff_call_this(FN_FE_OF, game, 0) : 0;
}
static int32_t order_at(uint32_t table, int p) { return (int32_t)ff_call_this(FN_ORDER, table, 1, (uint32_t)p); }
static int hidden(int32_t v) { return v >= FIRST && v < FIRST + N && g_hidden[v - FIRST]; }

/* the moves bought now; g_empty when hiding them would leave no listed move */
static void snapshot(uint32_t table) {
    if (!table) return;
    int listed = 0, shown = 0;
    for (int i = 0; i < N; i++) {
        uint32_t m = rd(table + 4u * (uint32_t)(FIRST + i));
        g_hidden[i] = m && *(uint8_t*)PTR(m + MOVE_BOUGHT) ? 1 : 0;
    }
    for (int p = 0; p < N; p++) {
        int32_t v = order_at(table, p);
        if (v < FIRST || v >= FIRST + N) continue;
        uint32_t m = rd(table + 4u * (uint32_t)v);
        if (!m || *(uint8_t*)PTR(m + MOVE_LOCKED)) continue;
        listed++;
        if (!g_hidden[v - FIRST]) shown++;
    }
    g_snap_ok = 1;
    g_empty = listed > 0 && shown == 0;
    if (log_on())
        fprintf(stderr, "hulk: buy menu: frame %u: snapshot: %d listed, %d not bought%s\n", SIM->frame, listed, shown,
                g_empty ? " (nothing hidden)" : "");
}

/* position n of the order as the list sees it: the n-th entry that is not hidden */
static int32_t view(uint32_t table, int n) {
    if (n < 0 || n >= N) return -1;
    for (int p = 0, k = 0; p < N; p++) {
        int32_t v = order_at(table, p);
        if (hidden(v)) continue;
        if (k++ == n) return v;
    }
    return -1;
}

/* (site hooks) the store list's, the detail screen's and the purchase's calls of the order getter */
void ffg_000932a0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_buy_order(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (!filtering()) {
        ffg_000932a0(ecx, edx, st, rb);
        return;
    }
    RET((uint32_t)view(ecx, (int32_t)ARG(0)));
}

static uint32_t control(const char* name, uint32_t td) {
    uint32_t c = ff_call(FN_FIND, 1, (uint32_t)(uintptr_t)name);
    return c ? ff_call(FN_CAST, 5, c, 0, TD_BASE, td, 0) : 0;
}
static uint32_t list_sel(void) { return control(LIST_NAME, TD_TEXT_SELECTOR); }

/* is control c the focus of the screen (active; a layout holding it counts) */
static int focused(uint32_t screen, uint32_t c) {
    if (!screen || !c || !*(uint8_t*)PTR(screen + SCREEN_ACTIVE)) return 0;
    uint32_t focus = rd(screen + SCREEN_FOCUS);
    if (!focus) return 0;
    if (focus == c) return 1;
    for (int w = 1; w < 0x48 / 4; w++)          /* (SingleLayout is 0x48 bytes) */
        if (rd(focus + 4u * (uint32_t)w) == c) return 1;
    return 0;
}
static int buy_screen(uint32_t screen) { return focused(screen, list_sel()); }
static uint32_t current_screen(void) { return rd(rd(FE_MGR) + FE_MGR_CUR); }

/* traversal.c's store-list hook (every call of 0x000c21b0 but its own TU's: the computer interface's refresh, and the
 * detail screen's and the purchase's, whose callers name it by another class), before the original. While the store's
 * screens have the focus (the list, or the detail screen's buttons: a purchase rebuilds the list and shows the selected
 * row's detail again) the snapshot stays as it is */
void hulk_wasm_buy_refresh(uint32_t fe, uint32_t id) {
    if (!hide_on() || !((id >= FIRST && id < FIRST + N) || id == 0x1d)) return;
    uint32_t cur = current_screen();
    if (g_snap_ok && (buy_screen(cur) || focused(cur, control("purchase_move", TD_TEXT_BUTTON)) ||
                      focused(cur, control("return_to_move_list", TD_TEXT_BUTTON))))
        return;
    snapshot(rd(fe + FEM_TABLE));
}
static int banner(uint32_t fe) {
    uint32_t page = rd(fe + FEM_PAGE);
    return page && (ff_call_this(FN_BANNER, page, 0) & 0xff) ? 1 : 0;
}

/* a new snapshot and the list again, the cursor kept on the move it was on (or the nearest one still listed) */
static void rebuild(uint32_t fe, int was_filtering) {
    uint32_t table = rd(fe + FEM_TABLE), sel = list_sel();
    if (!table) return;
    int b = banner(fe), row = sel ? (int32_t)rd(sel + SEL_INDEX) : -1;
    int32_t move = -1;
    if (row >= b) {
        int n = row - b;
        if (was_filtering) {
            move = view(table, n);
        } else {
            move = order_at(table, n);
        }
    }
    snapshot(table);
    if (sel && move >= 0) {
        int target = -1, k = 0, after = 0, last = -1, f = filtering();
        for (int p = 0; p < N && target < 0; p++) {
            int32_t v = order_at(table, p);
            if (v == move) after = 1;
            if (f && hidden(v)) continue;
            if (after) target = k;
            else last = k;
            k++;
        }
        if (target < 0) target = last;
        if (target >= 0) *(uint32_t*)PTR(sel + SEL_INDEX) = (uint32_t)(target + b);
    }
    ff_call_this(FN_STORE_LIST, fe, 1, (uint32_t)FIRST);
}

/* the screen's OnTransitionInStart "Port_BuyMenuShow" (fe_options.c): the snapshot and the list as the menu opens */
void hulk_wasm_buy_show(void) {
    if (!hide_on()) return;
    uint32_t fe = fem();
    if (fe) rebuild(fe, filtering());
}

static void prompt_show(uint32_t fe, uint32_t name);

/* fe_options.c's screen key hook: Y on the Buy Menu's list toggles (returns 1: the key is taken) */
int hulk_wasm_buy_key(uint32_t screen, uint32_t key) {
    if (key != KEY_Y || !hulk_remastered() || !buy_screen(screen)) return 0;
    uint32_t fe = fem();
    if (!fe) return 0;
    int was = filtering(), on = !hide_on();
    g_override = on ? 2 : 1;
    int i = hulk_settings_find("buy_hide_owned");
    if (i >= 0) hulk_setting_choose(i, on);     /* (by value: kept for the next launch; a guest's is not saved) */
    if (log_on()) fprintf(stderr, "hulk: buy menu: frame %u: Y: owned moves %s\n", SIM->frame, on ? "hidden" : "shown");
    rebuild(fe, was);
    if (g_prompt_this == fe) prompt_show(fe, (uint32_t)(uintptr_t)"DynamicControlButtonLabel");
    return 1;
}

/* the prompt: the screen's own "A Select  B Back" (0x000bc9f0's code 1) and "Y Hide Acquired" / "Y Show Acquired" (the
 * prompt entry 2 is Y's button, as the save screens' Delete uses it) */
static uint16_t g_text[0x100];
static void prompt_show(uint32_t fe, uint32_t name) {
    uint32_t owner = ff_call(FN_FIND, 1, name);
    if (!owner) return;
    uint32_t t = (uint32_t)(uintptr_t)g_text;
    uint32_t pos =
        ff_call_this(FN_PROMPT_PART, fe, 4, t, 0u, (uint32_t)(uintptr_t)"TBS_MENU_ITEM_BONUS_FEATURES_SELECT", 0u);
    pos = ff_call_this(FN_PROMPT_PART, fe, 4, t, pos, (uint32_t)(uintptr_t)"TBS_MENU_ITEM_BUTTON_BACK", 1u);
    ff_call_this(FN_PROMPT_PART, fe, 4, t, pos,
                 (uint32_t)(uintptr_t)(hide_on() ? "TBS_PORT_BUY_SHOW" : "TBS_PORT_BUY_HIDE"), 2u);
    ff_call_this(FN_TEXT_SET, owner + 0x18, 2, t, 0u);
}

/* (entry hook) 0x000bc9f0, the screens' control-button prompt (UpdateControlButtonString): on the Buy Menu's list, Y's
 * part after the original's */
void ffgo_000bc9f0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_fe_prompt(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_000bc9f0(ecx, edx, st, rb);
    if (ARG(1) != 1 || !hulk_remastered() || !ARG(0)) return;
    if (!buy_screen(current_screen())) return;
    g_prompt_this = ecx;
    prompt_show(ecx, ARG(0));
}
