/* The port's options in the game's menus (D224, D232; docs/wasm-port.md "Settings and the remastered edition";
 * HULK_WASM_GFX=1 builds only).
 *
 * Options gets two more entries, "Video Options" and "Gameplay Options", in the front end and in the pause menu; each
 * opens a screen listing the settings of port_settings.c's table on that screen in its nine item places (a text
 * selector bound to a named int each); a screen with more settings scrolls (wmenu1, below). The menus are game data (misc.rcf's frontend\fe_real.txt and fe_run.txt, the English strings in
 * frontend\lang\str_*.txt): nothing of them is in the repository. When the game opens misc.rcf the host serves it with
 * those files patched (an overlay: the archive's directory names the patched copies, appended after its end; every
 * other byte is the disc's), so the parser builds our screens like its own. The text below holds only what we insert
 * and our own strings; the game's text is located by anchors at run time:
 *
 *   AddNamedValueInt "Port_<screen>_<k>" 0 "Port_<screen>_<k>_Changed"   (after CameraInvertY's)
 *   AddTextButton "FEmain_left_item5" / "FEpause_text4" ... gotoscreen "port_video_options"   (in "options")
 *   AddScreen "port_video_options" { ... AddTextSelector "FEsubMenu_text<k>" / "FEpause_text<k>" { name
 *       "port_<screen>_<k>" ... NamedValue "Port_<screen>_<k>" ... } }  (before "camera_options")
 *
 * Three entry hooks (tools/wasm_port.py GFX_APP_HOOKS) connect the items to the settings:
 * - 0x000df9e0, the front end's lookup of an int callback by name: "Port_<screen>_<k>_Changed" is a handler object of
 *   the host's (a vftable whose call slot is a host method, ff_host_method; the object's second word is the place),
 *   which NamedValueInt::vfunc_1 0x000f8dd0 calls with the value when the selector changes it;
 * - 0x000f8e70, NamedValueInt's Create(name, default, callback): "Port_<screen>_<k>" starts at the choice index of the
 *   setting its place shows, and the host remembers the latest parse's object to keep it showing it;
 * - 0x000b5ad0, which sets the camera selectors from the stored flags (the front end's set-up 0x000c3ea0 and the pause
 *   menu's 0x000bcf40): a selector shows its first choice until the game's code sets it, so the hook sets ours to the
 *   settings the same way (vfunc_25, the choice's index = the named int's value).
 *
 * A fourth hook, 0x000df970 (the lookup of a front-end function by name, FEDoFunction's constructor 0x000e19d0), gives
 * the app's Quit item its action: "Port_Quit" is a host handler object like the callbacks' (wquit1). The main menu's
 * Story Mode column gets "Quit Game" (FEmain_center_item5, last, after Join Online Game), which asks the app to quit
 * (gfx.c hulk_app_request_quit: the same clean exit as the window's close button and Cmd+Q). No confirm screen and no
 * pause-menu item: see gen_story_entries.
 *
 * The screen with the Texture Pack item (Gameplay Options) ends with two read-only lines, the texture and model packs'
 * status (labels "port_pack_status" and "port_pack_status2": the runner's texpack_status through gfx.c): their text is
 * set when the screen opens (its entry's first OnSelect is the function "Port_PackStatus", through the same hook) and
 * when the Texture Pack item changes, with the label's own setter 0x000f8500 (a text that is no string id is shown as
 * it is). Only then: a run that never opens the screen never sets them (the string table holds a fixed placeholder).
 *
 * Screens and heap are scarce: the front end's parser holds at most 66 screens of fe_real.txt (the disc has 63; a
 * 67th crashes the parse with a call through null at frame ~92), and the menus' text is parsed again in play (play3
 * at frame 26,654), where one more screen ran a later level load out of game heap (wquit1). Add rows to existing
 * screens, and test a menu change with play3 past frame 27,000.
 *
 * Scrolling (wmenu1, D238): a screen has nine places (FEsubMenu_text1..9 / FEpause_text1..9, all the locators there
 * are), and a screen with more rows shows a window of nine of them. Two more entry hooks, the screens' key handlers
 * 0x000e5710 / 0x000e6050, move it: down on the last place shows the next row there (the places are relabelled with the
 * selectors' own text setters and choice list, show_place), up on the first the row before; at the ends the cursor goes
 * round to the other end and the window with it. The window is game-facing state (g_top), the places' objects are the
 * nine the screen always had: scrolling adds no screen, no item and no named int.
 *
 * The church (the front end's "computer_interface") gets a ninth place, the Skin selector (wskin3, "the church's Skin
 * item" below): player 0's skin, chosen the cheats screen's way.
 *
 * The named ints hold choice indices; the settings hold values (port_settings.h). With the remastered-edition switch
 * off a remastered-only item shows its faithful choice and turns back to it when changed. HULK_FE_OPTIONS=0 serves the
 * disc's misc.rcf unpatched; HULK_FE_OPTIONS_LOG=1 logs the items. */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "../host/hulk_host.h"
#include "../host/hulk_io.h"
#include "../host/sim.h"
#include "port_settings.h"
#include "../host/room_code.h"


/* Game-facing state of this host file (the game objects and the handlers the game holds, the screens' scroll
 * positions) lives in the tree's snapshotted section (tools/wasm_port.py GAME_STATE_SECTION), so a restore puts back
 * the menus' objects with the game (wroll1). The settings are host state (port_settings.c). */
#define GAME_STATE __attribute__((section("hulk_game_state")))
/* PLACES: a screen's item places (FEsubMenu_text1..9 / FEpause_text1..9); ROWS: settings on one screen at most */
enum { PLACES = 9, NPLACE = PS_SCREENS * PLACES, ROWS = 64 };

static int log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_FE_OPTIONS_LOG") ? atoi(getenv("HULK_FE_OPTIONS_LOG")) : 0;
    return on;
}

/* the screens and their entries in Options (key: the places' names) */
static const struct { const char* screen; const char* key; const char* id; const char* label; } k_screens[PS_SCREENS] = {
    {"port_video_options", "video", "TBS_PORT_VIDEO_OPTIONS", "Video Options"},
    {"port_gameplay_options", "gameplay", "TBS_PORT_GAMEPLAY_OPTIONS", "Gameplay Options"},
};

/* ------------------------------------------------------------------------------------------- rows and places */
/* A screen's rows are the settings of port_settings.c's table on it, in the table's order (developer rows only in
 * developer mode, read at launch: wdev1). It shows them in its nine
 * places as a window (wmenu1, D238): place k shows row top + k. The places are the game's objects (a text selector
 * and its named int each), parsed once; the window moves by relabelling them (show_place), so a screen with more rows
 * than places costs no more game objects than one with nine. */
static int rows_of(int sc, int* out) {
    int n = 0;
    for (int i = 0; i < hulk_settings_count() && n < ROWS; i++)
        if (hulk_settings_at(i)->screen == sc && hulk_setting_listed(i)) out[n++] = i;
    return n;
}
static int places_of(int sc) {
    int r[ROWS], n = rows_of(sc, r);
    return n < PLACES ? n : PLACES;
}
GAME_STATE static int32_t g_top[PS_SCREENS];       /* each screen's first shown row */
static int top_of(int sc) {
    int r[ROWS], n = rows_of(sc, r), t = g_top[sc];
    return t < 0 ? 0 : t > n - PLACES ? (n > PLACES ? n - PLACES : 0) : t;
}
/* the setting place p shows (-1: no such place) */
static int place_setting(int p) {
    int sc = p / PLACES, k = p % PLACES, r[ROWS], n = rows_of(sc, r);
    return k < (n < PLACES ? n : PLACES) ? r[top_of(sc) + k] : -1;
}
/* ------------------------------------------------------------------------------------------- names */
static void nv_name(int p, char* out, size_t cap) { snprintf(out, cap, "Port_%s_%d", k_screens[p / PLACES].key, p % PLACES + 1); }
static void cb_name(int p, char* out, size_t cap) { snprintf(out, cap, "Port_%s_%d_Changed", k_screens[p / PLACES].key, p % PLACES + 1); }
static void sel_name(int p, char* out, size_t cap) { snprintf(out, cap, "port_%s_%d", k_screens[p / PLACES].key, p % PLACES + 1); }
/* rows whose choices are another row's (the same texts): they show that row's string ids and add only their label
 * (wtext2). The source row is always listed (its strings are always added). Every string the port adds takes a
 * string-table entry: faithful runs keep the game's 2,300 (the disc takes 2,075), remastered ones get 4,096 ("the
 * string table" below); strings past the cap show as their raw ids, so shared ids stay cheaper. */
static const struct { const char* key; const char* from; } k_borrow[] = {
    {"text_spacing", "hdr"},            /* Off (Original) / On */
    {"move_prompts", "hdr"},            /* Off (Original) / On */
    {"contact", "hdr"},                 /* Off (Original) / On (wshadow1) */
    {"bounce", "hdr"},                  /* Off (Original) / On (wshadow1) */
    {"decals", "hdr"},                  /* Off (Original) / On (wdecal1) */
    {"dof", "hdr"},                     /* Off (Original) / On (wlens1) */
    {"lens_flare", "hdr"},
    {"vignette", "hdr"},
    {"aberration", "hdr"},
    {"grain", "hdr"},
    {"water", "char_light"},            /* Original / Enhanced (wwater1) */
    {"light_shafts", "hdr"},            /* Off (Original) / On (wrays1) */
    {"motion_blur", "hdr"},             /* Off (Original) / On (wblur1) */
    {"debris", "hdr"},                  /* Off (Original) / On (wdebris1) */
    {"foliage_wind", "hdr"},            /* Off (Original) / On (wsway1) */
    {"menu_clip", "hdr"},               /* Off (Original) / On (wbars1) */
    {"shake", "fog"},                   /* On (Original) / Reduced / Off (wcam1) */
    {"dev_quick", "dev_charge"},        /* Off / I / II (wcharge1) */
    {"dev_weapon", "hdr"},              /* Off (Original) / On (wcharge1) */
};
static const char* borrowed_from(int i) {
    for (unsigned k = 0; k < sizeof k_borrow / sizeof k_borrow[0]; k++)
        if (!strcmp(hulk_settings_at(i)->key, k_borrow[k].key)) return k_borrow[k].from;
    return 0;
}
/* rows whose choices are the game's own strings (no new strings, the game's languages; wskin1): the skins by their
 * cheats' names, on/off by the menus'; and a choice that is another row's string (the string table's cap: wedr1) */
static const char* game_choice_id(int i, int choice) {
    static const char* const skins[] = {"TBS_CHEAT_HULK", "TBS_CHEAT_GREY_HULK", "TBS_CHEAT_JOE_FIXIT",
                                        "TBS_CHEAT_ABOMINATION", "TBS_CHEAT_SAVAGE_BANNER", "TBS_CHEAT_FLAG_AUSTRALIA",
                                        "TBS_CHEAT_FLAG_CANADA", "TBS_CHEAT_FLAG_AMERICA", "TBS_CHEAT_FLAG_ENGLAND",
                                        "TBS_CHEAT_FLAG_FRANCE", "TBS_CHEAT_FLAG_GERMANY", "TBS_CHEAT_FLAG_ITALY",
                                        "TBS_CHEAT_FLAG_SPAIN", "TBS_CHEAT_FLAG_JAPAN"};
    const char* key = hulk_settings_at(i)->key;
    if (choice < 0) return 0;
    if (!strcmp(key, "coop_skin") && choice == 0) return "TBS_PORT_UPSCALER_1";    /* (Auto: the upscaler row's, wskin4) */
    if (!strcmp(key, "coop_skin") && choice <= (int)(sizeof skins / sizeof skins[0])) return skins[choice - 1];
    if (!strcmp(key, "comic_skins") || !strcmp(key, "breakable") || !strcmp(key, "missile_defense") ||
        !strcmp(key, "craters")) return choice ? "TBS_MENU_ITEM_CHOICE_ON" : "TBS_MENU_ITEM_CHOICE_OFF";
    if (!strcmp(key, "hdr_out") && choice == 2) return "TBS_PORT_UPSCALER_1";     /* (Auto: another row's, wedr1) */
    if (!strcmp(key, "weather") && choice == 0) return "TBS_PORT_HDR_0";          /* (Off (Original): hdr's, wrain1) */
    if (!strcmp(key, "spatial_audio") && choice == 0) return "TBS_PORT_CHAR_LIGHT_0";   /* (Original, waudio1) */
    if ((!strcmp(key, "density") || !strcmp(key, "military")) && choice == 0)
        return "TBS_PORT_CHAR_LIGHT_0";                                            /* (Original: char_light's, wcrowd1) */
    if (!strcmp(key, "rumble"))                                                   /* (wrumble1) */
        return choice == 0 ? "TBS_MENU_ITEM_CHOICE_OFF" : choice == 1 ? "TBS_PORT_CHAR_LIGHT_0" : "TBS_PORT_CHAR_LIGHT_1";
    if (!strcmp(key, "rumble_strength") && choice != 1)                           /* (Low / High: shadows') */
        return choice == 0 ? "TBS_PORT_SHADOWS_1" : "TBS_PORT_SHADOWS_2";
    if (!strcmp(key, "military") && choice > 0)
        return choice == 1 ? "TBS_PORT_DENSITY_1" : "TBS_PORT_DENSITY_2";          /* (More / Lots: density's) */
    if (!strcmp(key, "fov") && choice == 0) return "TBS_PORT_CHAR_LIGHT_0";       /* (Original: char_light's, wcam1) */
    return 0;
}
static void str_id(int i, int choice, char* out, size_t cap) {      /* TBS_PORT_<KEY> / TBS_PORT_<KEY>_<choice> */
    const char* g = game_choice_id(i, choice);
    if (g) {
        snprintf(out, cap, "%s", g);
        return;
    }
    const char* from = choice >= 0 ? borrowed_from(i) : 0;
    int n = snprintf(out, cap, "TBS_PORT_%s", from ? from : hulk_settings_at(i)->key);
    if (choice >= 0) snprintf(out + n, cap - (size_t)n, "_%d", choice);
    for (char* p = out; *p; p++) *p = (char)toupper((unsigned char)*p);
}

/* a row whose choices' string ids make a long TextSelection line (the Co-op Skin row's fourteen cheat names): the
 * front end's parser crashed on it (wskin1). Such a row is parsed with its first choice only and relabelled with all
 * of them when its screen is set up (show_place, as a scrolled place is) */
static int long_row(int i) {
    const port_setting* st = hulk_settings_at(i);
    int len = 0;
    for (int c = 0; c < st->n; c++) {
        char id[64];
        str_id(i, c, id, sizeof id);
        len += (int)strlen(id) + 1;
    }
    return len > 160;
}

/* ------------------------------------------------------------------------------------------- the hooks */
/* NamedValueInt (32-bit layout, src/game/global/unk_0f86f0.cpp): name at +0x18 (0x28 bytes), the committed value at
 * +0x40, the pending one at +0x44 (vfunc_1 commits it and calls the callback with it) */
#define NV_NAME_OFF 0x18
#define NV_VALUE 0x40
#define NV_PENDING 0x44
/* TextSelector (src/game/global/TextSelector*.cpp): its label's text entry at +0x18 (every FEObject's), the shown
 * choice at +0x154, the choices' entries at +0x158 (0x38 bytes each; a text entry first) and their count at +0x1d58 */
#define SEL_LABEL 0x18
#define SEL_INDEX 0x154
#define SEL_ITEMS 0x158
#define SEL_ITEM_SIZE 0x38
#define SEL_COUNT 0x1d58
/* Each place's named int: only the one of the latest parse of the menus' text (an earlier parse's objects go with its
 * menus, the front end's when the game starts, and a write into one would land in freed game heap). */
GAME_STATE static uint32_t g_nv[NPLACE], g_nv_vft;
GAME_STATE static uint32_t g_handler[NPLACE][2], g_handler_vft[4];
GAME_STATE static uint32_t g_sel[NPLACE];       /* each place's selector when last shown (the key hook's filter) */

static int nv_is(uint32_t a, int p) {
    char name[64];
    nv_name(p, name, sizeof name);
    return a && *(uint32_t*)PTR(a) == g_nv_vft && !strncmp((const char*)PTR(a + NV_NAME_OFF), name, 0x28);
}

/* the choice an item shows: the faithful one while the setting is locked */
static int shown_index(int i) {
    const port_setting* s = hulk_settings_at(i);
    return hulk_setting_index(s, hulk_setting_locked(i) ? s->faithful : hulk_setting_user(i));
}

/* place p's selector (0x000b5ad0's way: the control by name 0x000fc260, dynamic_cast 0x00344e74 to the selector) */
static uint32_t selector_of(int p) {
    char sel[64];
    sel_name(p, sel, sizeof sel);
    uint32_t c = ff_call(0x000fc260u, 1, (uint32_t)(uintptr_t)sel);
    return c ? ff_call(0x00344e74u, 5, c, 0, 0x0049dba4u, 0x0049dbbcu, 0) : 0;
}

static int g_busy;
GAME_STATE static int32_t g_shown[NPLACE];
GAME_STATE static int32_t g_row_mode[NPLACE];   /* (wjoin5) the Online Co-op row's choice texts a place shows (row_mode) */      /* the setting each place's selector shows (its parsed row after a parse) */
/* Place p shows its setting: its named int holds the choice; `screen`: the selector too (its shown choice written and
 * the selector refreshed, slot 0; not vfunc_25, which would commit the named int again: its callback and receivers).
 * When the window has moved since, the selector is relabelled first: its label and choices
 * re-pointed at the setting's string ids with the text entries' setter 0x000f8500 (which allocates nothing for an id),
 * choices it lacks appended with its own vfunc_19 (a copy of its first; a selector holds 128 in itself, no heap), the
 * count written, then measured (slot 3) and refreshed (slot 0) as the game does after a text change. Runs that never
 * scroll (replays) only ever take the vfunc_25 path. */
static void show_place(int p, int screen) {
    int i = place_setting(p);
    if (i < 0) return;
    uint32_t k = (uint32_t)shown_index(i);
    if (nv_is(g_nv[p], p)) {
        *(uint32_t*)PTR(g_nv[p] + NV_VALUE) = k;
        *(uint32_t*)PTR(g_nv[p] + NV_PENDING) = k;
    }
    if (!screen || g_busy) return;
    g_busy = 1;
    uint32_t s = selector_of(p);
    g_sel[p] = s;
    if (s) {
        uint32_t* vft = (uint32_t*)PTR(*(uint32_t*)PTR(s));
        if (g_shown[p] != i) {
            const port_setting* st = hulk_settings_at(i);
            int n = st->n < 128 ? st->n : 128;
            uint32_t mgr = ff_call(0x000fc1b0u, 0);
            char id[64];
            str_id(i, -1, id, sizeof id);
            ff_call_this(0x000f8500u, s + SEL_LABEL, 3, (uint32_t)(uintptr_t)id, mgr, 1);
            while (*(int32_t*)PTR(s + SEL_COUNT) < n)
                ff_call_this(vft[19], s, 3, s + SEL_ITEMS, 0, 0);
            for (int c = 0; c < n; c++) {
                str_id(i, c, id, sizeof id);
                ff_call_this(0x000f8500u, s + SEL_ITEMS + (uint32_t)c * SEL_ITEM_SIZE, 3, (uint32_t)(uintptr_t)id, mgr, 1);
            }
            *(uint32_t*)PTR(s + SEL_COUNT) = (uint32_t)n;
            if (*(uint32_t*)PTR(s + SEL_INDEX) >= (uint32_t)n) *(uint32_t*)PTR(s + SEL_INDEX) = 0;
            ff_call_this(vft[3], s, 0);
            ff_call_this(vft[0], s, 0);
            g_shown[p] = i;
            g_row_mode[p] = 0;          /* (wjoin5: the row's choices are its own string ids again) */
            if (log_on()) fprintf(stderr, "hulk: frame %u: place %s %d shows %s\n", SIM->frame, k_screens[p / PLACES].key, p % PLACES + 1, st->key);
        }
        if (*(uint32_t*)PTR(s + SEL_INDEX) != k) {
            *(uint32_t*)PTR(s + SEL_INDEX) = k;
            ff_call_this(vft[0], s, 0);
        }
    }
    g_busy = 0;
}
static void show_all(void) {
    for (int p = 0; p < NPLACE; p++) show_place(p, 1);
}

/* the Packs screen's status lines: the runner's text into the labels (a label's TextEntry at +0x18, 0x000f8500 with the
 * string manager 0x000fc1b0; dynamic_cast 0x00344e74 FEObject -> TextLabel 0x0049f48c, as 0x000b8f20 does) */
uint32_t hulk_wasm_texture_pack_status(char* buf, uint32_t cap);    /* gfx.c */
static char g_pack_status[200];
static void pack_status_show(void) {
    hulk_wasm_texture_pack_status(g_pack_status, sizeof g_pack_status);
    char* line[2] = {g_pack_status, strchr(g_pack_status, '\n')};
    if (line[1]) *line[1]++ = 0;
    for (int k = 0; k < 2; k++) {
        static const char* const names[2] = {"port_pack_status", "port_pack_status2"};
        if (!line[k] || !*line[k]) line[k] = (char*)" ";
        uint32_t c = ff_call(0x000fc260u, 1, (uint32_t)(uintptr_t)names[k]);
        uint32_t l = c ? ff_call(0x00344e74u, 5, c, 0, 0x0049dba4u, 0x0049f48cu, 0) : 0;
        if (l) ff_call_this(0x000f8500u, l + 0x18, 3, (uint32_t)(uintptr_t)line[k], ff_call(0x000fc1b0u, 0), 1);
        if (log_on()) fprintf(stderr, "hulk: frame %u: pack status %d \"%s\"%s\n", SIM->frame, k, line[k], l ? "" : " (no label)");
    }
}

/* the handlers' call slot: (this, choice index); the handler's second word is its place */
static void on_change(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)edx, (void)rb;
    if (g_busy) return;
    int p = (int)*(uint32_t*)PTR(ecx + 4), i = place_setting(p);
    const port_setting* s = i >= 0 ? hulk_settings_at(i) : 0;
    if (!s) return;
    uint32_t k = ARG(0);
    if (log_on()) fprintf(stderr, "hulk: frame %u: place %s %d (%s) -> %u\n", SIM->frame, k_screens[p / PLACES].key, p % PLACES + 1, s->key, k);
    int locked = hulk_setting_locked(i);
    if (!locked && k < (uint32_t)s->n) hulk_setting_choose(i, s->values[k]);
    if (i == 0 || hulk_setting_linked(i)) {   /* the edition switch, the Quality Preset (wperf3): every item shows
                                                 what it now stands for */
        for (int q = 0; q < NPLACE; q++) show_place(q, q != p);
    } else {
        show_place(p, locked);          /* a locked item turns back to its faithful choice */
    }
    if (!strcmp(s->key, "texture_pack")) pack_status_show();
}

/* The Online Co-op row's label shows co-op's status instead of its name while co-op is on (wnet1; netplay.c calls this
 * at each update with the text, "" when off): the place showing the row gets the text as written (0x000f8500 shows
 * a text that is no string id as it is), and its name again when the text goes. In a session the text is made from
 * what every peer knows alike and set at the same update everywhere, so the menu, which is game state, stays equal;
 * the text last set is game state too (a guest takes the host's with its state). */
GAME_STATE static char g_coop_label[96];
static void join_status(const char* text);         /* (wjoin1, below) */
static void story_join_item(const char* text);     /* (wjoin4, below) */
/* (wjoin5) the Online Co-op row's choices follow what co-op is doing outside a session (netplay.c
 * hulk_wasm_net_row_mode, which also keeps the row's value): mode 1, hosting or making a room: Stop Hosting / Hosting /
 * Join Another (it closes the room: the keyboard says so first); mode 0 the row's own Off / Host a Game / Join a Game.
 * A place showing the row is relabelled when the mode moves, and its index put back only when the value was set (a
 * per-frame show_place would undo a left/right press the game has not committed yet). In a session nothing changes
 * here (mode 0: the texts as the session found them on every peer, G alone). (The user, 12-07: hosting and joining at
 * once looked odd.) */
int hulk_wasm_net_row_mode(int* changed);           /* netplay.c */
static void coop_row_choices(void) {
    static const char* const k_hosting[3] = {"Stop Hosting", "Hosting", "Join Another"};
    if (g_busy) return;
    int changed, mode = hulk_wasm_net_row_mode(&changed), i = hulk_settings_find("coop");
    if (i < 0) return;
    for (int p = 0; p < NPLACE; p++) {
        if (place_setting(p) != i || g_shown[p] != i || (!changed && g_row_mode[p] == mode)) continue;
        uint32_t sel = selector_of(p);
        if (!sel) continue;
        if (changed) show_place(p, 1);          /* (the index and the named int: the row's value now) */
        if (g_row_mode[p] == mode) continue;
        g_row_mode[p] = mode;
        uint32_t mgr = ff_call(0x000fc1b0u, 0);
        uint32_t* vft = (uint32_t*)PTR(*(uint32_t*)PTR(sel));
        for (int c = 0; c < 3 && c < *(int32_t*)PTR(sel + SEL_COUNT); c++) {
            char id[64];
            str_id(i, c, id, sizeof id);
            ff_call_this(0x000f8500u, sel + SEL_ITEMS + (uint32_t)c * SEL_ITEM_SIZE, 3,
                         (uint32_t)(uintptr_t)(mode ? k_hosting[c] : id), mgr, 1);
        }
        ff_call_this(vft[3], sel, 0);
        ff_call_this(vft[0], sel, 0);
        if (log_on()) fprintf(stderr, "hulk: frame %u: the Online Co-op row's choices: %s\n", SIM->frame,
                              mode ? "hosting" : "its own");
    }
}
void hulk_wasm_net_label(const char* text) {
    join_status(text);
    story_join_item(text);
    coop_row_choices();
    if (!strncmp(text, g_coop_label, sizeof g_coop_label - 1) || g_busy) return;
    snprintf(g_coop_label, sizeof g_coop_label, "%s", text);
    int i = hulk_settings_find("coop");
    for (int p = 0; p < NPLACE; p++) {
        if (place_setting(p) != i || g_shown[p] != i) continue;
        uint32_t sel = selector_of(p);
        if (!sel) continue;
        char id[64];
        str_id(i, -1, id, sizeof id);
        uint32_t* vft = (uint32_t*)PTR(*(uint32_t*)PTR(sel));
        ff_call_this(0x000f8500u, sel + SEL_LABEL, 3, (uint32_t)(uintptr_t)(g_coop_label[0] ? g_coop_label : id),
                     ff_call(0x000fc1b0u, 0), 1);
        ff_call_this(vft[3], sel, 0);
        ff_call_this(vft[0], sel, 0);
    }
}

void ffgo_000df9e0(uint32_t, uint32_t, void*, void*);   /* the game's int-callback lookup (the hook's original) */
static uint32_t church_handler(void);                   /* (wskin3, below) */
static void church_named_int(uint32_t a);
void ffh_hulk_app_fe_callback(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    const char* name = ARG(0) ? (const char*)PTR(ARG(0)) : 0;
    if (name && !strcmp(name, "Port_church_skin_Changed")) {
        RET(church_handler());
        return;
    }
    if (name && !strncmp(name, "Port_", 5)) {
        for (int p = 0; p < NPLACE; p++) {
            char cb[64];
            cb_name(p, cb, sizeof cb);
            if (strcmp(name, cb) || place_setting(p) < 0) continue;
            if (!g_handler_vft[0])
                for (int k = 0; k < 4; k++) g_handler_vft[k] = ff_host_method(on_change);
            g_handler[p][0] = (uint32_t)(uintptr_t)g_handler_vft;
            g_handler[p][1] = (uint32_t)p;
            RET((uint32_t)(uintptr_t)g_handler[p]);
            return;
        }
    }
    ffgo_000df9e0(ecx, edx, st, rb);
}

void ffgo_000f8e70(uint32_t, uint32_t, void*, void*);   /* NamedValueInt's Create (the hook's original) */
void ffh_hulk_app_named_int(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    const char* name = ARG(0) ? (const char*)PTR(ARG(0)) : 0;
    int ours = -1;
    if (name && !strncmp(name, "Port_", 5))
        for (int p = 0; p < NPLACE; p++) {
            char nv[64];
            nv_name(p, nv, sizeof nv);
            if (!strcmp(name, nv) && place_setting(p) >= 0) ours = p;
        }
    if (ours >= 0) ARG(1) = long_row(place_setting(ours)) ? 0u : (uint32_t)shown_index(place_setting(ours));
    ffgo_000f8e70(ecx, edx, st, rb);
    uint32_t a = (uint32_t)*(uint64_t*)rb;
    if (name && !strcmp(name, "Port_church_skin")) church_named_int(a);
    if (ours >= 0 && a) {
        g_nv_vft = *(uint32_t*)PTR(a);
        g_nv[ours] = a;
        int r[ROWS];
        rows_of(ours / PLACES, r);
        g_shown[ours] = long_row(r[ours % PLACES]) ? -1 : r[ours % PLACES];   /* (a parse: the place's new selector
                                                                                 * shows its parsed row; a long row
                                                                                 * is relabelled in full when shown) */
        if (log_on()) fprintf(stderr, "hulk: frame %u: %s at 0x%08x = %u\n", SIM->frame, name, a, ARG(1));
    }
}

void ffgo_000b5ad0(uint32_t, uint32_t, void*, void*);   /* the camera selectors' sync (the hook's original) */
void ffh_hulk_app_fe_sync(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_000b5ad0(ecx, edx, st, rb);
    show_all();
}

/* Scrolling (wmenu1): the screens' key handlers (FEScreenBase::vfunc_3 0x000e5710, FEMenuBase::vfunc_3 0x000e6050;
 * key 4 down, 0 up; the focused layout at +0x48, the screen's active flag at +0xab8). Down on a screen's last place
 * with rows below the window moves the window one row (the cursor stays, the places are relabelled, and the place is
 * focused again through the screen's slot 52 as the game does when nothing else can take the focus); up on the first
 * place with rows above, likewise. At the ends the game moves the cursor round (last place -> first, first -> last)
 * and the window follows it to the top / the bottom. Any other key or screen goes to the game untouched: the hook
 * reads only the focus before it compares it with the places' selectors. */
static int focus_is(uint32_t focus, uint32_t sel) {
    if (!focus || !sel) return 0;
    if (focus == sel) return 1;
    for (int w = 1; w < 0x48 / 4; w++)          /* (a layout holding the control: SingleLayout is 0x48 bytes) */
        if (*(uint32_t*)PTR(focus + 4 * (uint32_t)w) == sel) return 1;
    return 0;
}
int hulk_wasm_buy_key(uint32_t screen, uint32_t key);   /* buy_menu.c (wbuy1): Y on the Buy Menu */
static void fe_key(uint32_t ecx, uint32_t edx, void* st, void* rb, ffg_t original) {
    if (hulk_wasm_buy_key(ecx, ARG(0))) {
        RET(1);
        return;
    }
    uint32_t key = ARG(0), focus = (key == 0 || key == 4) && *(uint8_t*)PTR(ecx + 0xab8) ? *(uint32_t*)PTR(ecx + 0x48) : 0;
    if (log_on() >= 2) {                        /* (HULK_FE_OPTIONS_LOG=2: every key a screen takes) */
        fprintf(stderr, "hulk: frame %u: key %u on screen 0x%08x (active %u, focus 0x%08x)\n", SIM->frame, key, ecx,
                *(uint8_t*)PTR(ecx + 0xab8), *(uint32_t*)PTR(ecx + 0x48));
    }
    int wrap = -1, wrap_top = 0;
    for (int sc = 0; focus && sc < PS_SCREENS; sc++) {
        int r[ROWS], n = rows_of(sc, r);
        if (n <= PLACES) continue;
        int p = sc * PLACES + (key == 4 ? PLACES - 1 : 0), t = top_of(sc), last = n - PLACES;
        if (!focus_is(focus, g_sel[p]) || selector_of(p) != g_sel[p]) continue;
        if (key == 4 ? t < last : t > 0) {
            g_top[sc] = key == 4 ? t + 1 : t - 1;
            if (log_on()) fprintf(stderr, "hulk: frame %u: %s rows %d..%d\n", SIM->frame, k_screens[sc].key, g_top[sc] + 1, g_top[sc] + PLACES);
            for (int k = 0; k < PLACES; k++) show_place(sc * PLACES + k, 1);
            ff_call_this(((uint32_t*)PTR(*(uint32_t*)PTR(ecx)))[52], ecx, 2, focus, key == 4 ? 2 : 1);
            RET(1);
            return;
        }
        wrap = sc;
        wrap_top = key == 4 ? 0 : last;
    }
    original(ecx, edx, st, rb);
    if (wrap >= 0 && *(uint32_t*)PTR(ecx + 0x48) != focus) {
        g_top[wrap] = wrap_top;
        if (log_on()) fprintf(stderr, "hulk: frame %u: %s rows %d..%d (round)\n", SIM->frame, k_screens[wrap].key, wrap_top + 1, wrap_top + PLACES);
        for (int k = 0; k < PLACES; k++) show_place(wrap * PLACES + k, 1);
    }
}
void ffgo_000e5710(uint32_t, uint32_t, void*, void*);   /* FEScreenBase::vfunc_3 (the hook's original) */
void ffgo_000e6050(uint32_t, uint32_t, void*, void*);   /* FEMenuBase::vfunc_3 (the hook's original) */
void ffh_hulk_app_fe_key_screen(uint32_t ecx, uint32_t edx, void* st, void* rb) { fe_key(ecx, edx, st, rb, ffgo_000e5710); }
void ffh_hulk_app_fe_key_menu(uint32_t ecx, uint32_t edx, void* st, void* rb) { fe_key(ecx, edx, st, rb, ffgo_000e6050); }

/* Scroll arrows (wmenu2): while one of these screens is the front end's current one with rows hidden above / below its
 * window, the runner draws an up / a down arrow above the first place / below the last (run/app/menuarrows.cpp, a sink
 * overlay). Called at each present (gfx.c); it only reads memory (the FE manager *0x004e0a60's current screen at
 * +0x175c, that screen's active flag +0xab8 and focus +0x48, which is one of the screen's places), and the packed word
 * goes to the runner, picture only: bit 0 up, bit 1 down, bits 2..11 the arrows' x, 12..20 the up arrow's y, 21..29
 * the down arrow's y (frame pixels, 640x480); 0 none. The places are fixed: FEsubMenu_text1..9 (front end) and
 * FEpause_text1..9 (pause menu) both put row k's text at y 118 + 25k with full-width bars (the selectors hold no
 * screen position: only the entry animations' timing). */
#define FE_MGR 0x004e0a60u
#define FE_MGR_CUR 0x175c
static uint32_t rd32(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
uint32_t hulk_wasm_fe_arrows(void) {
    uint32_t mgr = rd32(FE_MGR), cur = rd32(mgr + FE_MGR_CUR);
    if (!cur || !*(uint8_t*)PTR(cur + 0xab8)) return 0;
    uint32_t focus = rd32(cur + 0x48);
    for (int sc = 0; focus && sc < PS_SCREENS; sc++) {
        int r[ROWS], n = rows_of(sc, r), k = 0;
        if (n <= PLACES) continue;
        while (k < PLACES && !focus_is(focus, g_sel[sc * PLACES + k])) k++;
        if (k == PLACES) continue;
        int t = top_of(sc), up = t > 0, down = t < n - PLACES;
        uint32_t x = 320, yu = 97, yd = 341;     /* (centred; the places' rows are at y 118 + 25k in both layouts) */
        return (uint32_t)up | (uint32_t)down << 1 | x << 2 | yu << 12 | yd << 21;
    }
    return 0;
}

/* The front end's current screen while it is up (wbars1): its address, else 0. The runner clips the menus' bars to the
 * 4:3 frame only while a screen is up (run/app/menuclip.cpp), so the game's HUD is never clipped. Read at each present
 * (gfx.c), picture only. */
uint32_t hulk_wasm_fe_screen(void) {
    uint32_t mgr = rd32(FE_MGR), cur = rd32(mgr + FE_MGR_CUR);
    return cur && *(uint8_t*)PTR(cur + 0xab8) ? cur : 0;
}

/* ------------------------------------------------------------------------------------------- the string table */
/* The front end's string table (wstr1) is made once, by FEThings' set-up 0x000dddc0 (from 0x000fc060), which hands
 * 0x000f86f0 the game's sizes: 2,300 entries (a pointer, a key hash and a bit each, 12 bytes) and a pool of 0x27290
 * UTF-16 characters. The loader 0x000f7a80 (StringTable_f7a80) fills them from str_en.txt and silently stops at either
 * limit (strings past it show as their raw ids). The disc's str_en.txt takes 2,075 entries; every string this file adds
 * (str_id) takes one more. Where the game's heaps are scaled (remastered or co-op: stream.c's ff_boot_image_loaded,
 * the same condition, decided before any game code) the hook makes the table with STR_CAP entries; faithful runs,
 * replays and scripted tests keep the game's 2,300 (and their records). The pool grows with the entries (the disc's
 * strings already fill 140,273 of its 160,400 characters). The loader's hook prints the tables' use at each load
 * (FULL when strings were lost). Knob: HULK_STR_CAP=N (entries, 0x8fc..16384; measurements, in any run). */
#define STR_CAP_GAME 0x8fcu
#define STR_POOL_GAME 0x27290u
#define STR_CAP 4096u
#define FN_STR_ALLOC 0x000f86f0u        /* Obj_f86f0::FUN_000f86f0(entries, pool characters) */
#define FN_HEAP_CUR 0x00266d90u         /* the current heap's id */
#define FET_TABLE 0x2230                /* FEThings: the string table, the sound manager */
#define FET_SOUND 0x2234
#define ST_POOL_CAP 0x04                /* the table: pool bytes, used characters, entries, count */
#define ST_USED 0x08
#define ST_MAX 0x10
#define ST_COUNT 0x14
int hulk_wasm_heap_scale(void);         /* stream.c */
static uint32_t str_cap(void) {
    const char* e = getenv("HULK_STR_CAP");
    uint32_t n = e && *e ? (uint32_t)strtoul(e, 0, 0) : hulk_wasm_heap_scale() > 100 ? STR_CAP : STR_CAP_GAME;
    return n < STR_CAP_GAME ? STR_CAP_GAME : n > 16384 ? 16384 : n;
}
uint32_t hulk_wasm_str_cap(void) { return str_cap(); }    /* (wmatrix1: the co-op join's config digest) */
void ffh_hulk_app_fe_strings(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)edx, (void)rb;
    uint32_t cap = str_cap(), heap = ff_call(FN_HEAP_CUR, 0);
    uint32_t pool = (uint32_t)(((uint64_t)STR_POOL_GAME * cap / STR_CAP_GAME + 0xff) & ~0xffull);
    if (cap == STR_CAP_GAME) pool = STR_POOL_GAME;
    ff_call_this(FN_STR_ALLOC, rd32(ecx + FET_TABLE), 2, cap, pool);
    *(uint32_t*)PTR(ecx + FET_SOUND) = ARG(1);
    fprintf(stderr, "hulk: string table: %u entries, %u-character pool (heap %u, allocator vftable 0x%08x)\n", cap,
            pool, heap, rd32(rd32(0x00527c60u + 16 * heap)));
}
void ffgo_000f7a80(uint32_t, uint32_t, void*, void*);   /* the string table's loader (the hook's original) */
void ffh_hulk_app_fe_strings_load(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_000f7a80(ecx, edx, st, rb);
    uint32_t n = rd32(ecx + ST_COUNT), max = rd32(ecx + ST_MAX), used = rd32(ecx + ST_USED);
    uint32_t pool = rd32(ecx + ST_POOL_CAP) / 2;
    /* (the loader counts the entry it could not store: count > entries means strings were lost; it stops on the pool
     * before copying a line that does not fit, so a pool within a long line of its end may have lost one) */
    fprintf(stderr, "hulk: strings: %u of %u entries, %u of %u pool characters%s (frame %u)\n", n > max ? max : n,
            max, used, pool, n > max ? ": FULL, strings lost" : used + 512 > pool ? ": pool nearly full" : "",
            SIM->frame);
}

/* the Quit item's function: (this, argument count, arguments) -> 0, as the game's front-end functions return */
void hulk_app_request_quit(const char* why);    /* gfx.c */
static void on_quit(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx, (void)st;
    hulk_app_request_quit("the menu's Quit");
    RET(0);
}
static void on_pack_status(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx, (void)st;
    pack_status_show();
    RET(0);
}
GAME_STATE static uint32_t g_quit_handler[2], g_quit_vft[4], g_status_handler[2], g_status_vft[4];

/* ------------------------------------------------------------------------------------------- the join keyboard
 * Online co-op's room code is typed on the game's own code keyboard (wjoin1): the front end's Code Input screen
 * ("cheats", fe_real.txt) holds an FETextInput, "FE_code_input_widget": 7 boxes, A to start typing, left / right to move
 * between boxes, up / down to step a box through A-Z then 0-9 (the XBE's alphabet DAT_004a0d38), A again to enter
 * (FETextInput::vfunc_12 0x000dd040: the text is built into +0x158 by 0x000dca40, then the widget's OnSelect runs,
 * the front-end function "DoFECodeInput", CFEManager's 0x000c2b90, which checks the text as a cheat through
 * 0x000bfa10). Story Mode gets "Join Online Game" (FEmain_center_item4, after Load Game; wjoin2, at first Extras'
 * sixth place), whose OnSelect runs "Port_JoinMode" and goes to that screen; Extras' Code Input item
 * itself gets "Port_CheatMode" before its own goto, and the Online Co-op row's Join a Game sets join mode and goes
 * there through FEThings' goto by name (0x000fc280). In join mode the screen's prompt label ("enter_code_text") shows
 * the co-op status, and the entered text goes to netplay.c's join instead of the cheat check: the function lookup hook
 * below answers "DoFECodeInput" with a handler of ours that forwards to the game's own outside join mode (the
 * holder's one slot, CallbackHolder::vfunc_0 0x000be1c0: (argument count, arguments)). No screen is added; the mode is
 * game state (a guest takes the host's, off, with its state). HULK_COOP_TYPE=CODE (tests; or @FILE, the host's
 * HULK_COOP_CODE_FILE, waited for) types a code into the widget's boxes and enters it as a player would, at the first
 * frame end the screen is in join mode (and the file holds a code). */
#define TEXT_INPUT_TD 0x0049faf4u       /* FETextInput's type descriptor */
#define TEXT_LABEL_TD 0x0049f48cu       /* TextLabel's */
#define TI_COUNT 0x150                  /* FETextInput: boxes */
#define TI_CURSOR 0x154
#define TI_TEXT 0x158
#define TI_SLOTS 0x16c                  /* each box's character index (-1 empty) */
#define TI_STATE 0x178                  /* 1 idle, 2 typing */
#define CODE_WIDGET "FE_code_input_widget"
int hulk_wasm_net_join(const char* typed);          /* netplay.c */
uint32_t hulk_wasm_net_status(char* buf, uint32_t cap);
void hulk_wasm_net_join_note(char* buf, uint32_t cap);   /* netplay.c (wjoin5): what join mode says before a code */
GAME_STATE static int32_t g_join;                   /* the Code Input screen is in join mode */
GAME_STATE static uint32_t g_code_orig, g_code_handler[2], g_code_vft[4], g_mode_handler[2][2], g_mode_vft[2][4];
GAME_STATE static char g_join_shown[96];            /* the prompt's text last set */
static const char k_join_prompt[] = "Enter the host's room code";
static const char k_join_locked[] = "Online co-op needs Remastered Edition (Gameplay Options)";
static int join_locked(void) { return hulk_setting_locked(hulk_settings_find("coop")); }
static uint32_t fe_find(const char* name, uint32_t td) {
    uint32_t c = ff_call(0x000fc260u, 1, (uint32_t)(uintptr_t)name);
    return c ? ff_call(0x00344e74u, 5, c, 0, 0x0049dba4u, td, 0) : 0;
}
/* (wjoin2) a status fits the prompt's line: the label is one centred line over the screen's full width with no
 * clip, so a long reason ran off both edges. The width is measured in the font (text_spacing.c, the advances as they
 * are now) against the screen's own prompt, whose width at 640x480 is known: PROMPT_REF_PX for k_join_prompt (Metal
 * shots: 185 font units, 1.13 px a unit), PROMPT_MAX_PX allowed (20 px inside each edge). The statuses seen so far fit
 * as they are ("No lobby server: ..." 448 px, the faithful refusal 464 px); a host's refusal can be long. Too wide: a
 * reason's details in brackets go first, then whole words from the end, with "..." after the last kept one. No font
 * loaded yet: PROMPT_MAX_CHARS characters. */
float hulk_wasm_text_units(const char* s);          /* text_spacing.c: -1 with no font */
#define PROMPT_REF_PX 209.0f
#define PROMPT_MAX_PX 600.0f
#define PROMPT_MAX_CHARS 64
static int prompt_fits(const char* t, float budget) {
    return budget > 0 ? hulk_wasm_text_units(t) <= budget : strlen(t) <= PROMPT_MAX_CHARS;
}
static void prompt_fit(const char* text, char* out, size_t cap) {
    snprintf(out, cap, "%s", text);
    float ref = hulk_wasm_text_units(k_join_prompt);
    float budget = ref > 0 ? ref * (PROMPT_MAX_PX / PROMPT_REF_PX) : 0;
    if (prompt_fits(out, budget)) return;
    char* br = strstr(out, " (");
    if (br && strchr(br, ')')) {
        *br = 0;
        if (prompt_fits(out, budget)) return;
    }
    size_t n = strlen(out);
    char keep[200] = {0};
    if (n + 4 > sizeof keep) n = sizeof keep - 4;
    while (n > 1) {
        size_t k = n - 1;
        while (k > 0 && out[k] != ' ') k--;     /* (the last word goes; one word too long: its characters) */
        n = k > 0 ? k : n - 1;
        while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == ':' || out[n - 1] == ',')) n--;
        memcpy(keep, out, n);
        memcpy(keep + n, "...", 4);
        if (prompt_fits(keep, budget)) break;
    }
    snprintf(out, cap, "%s", keep);
}
/* the prompt label: TEXT as written (a status, fitted to its line), or the game's own string id (cheat mode) */
static void join_prompt(const char* text) {
    char fit[sizeof g_join_shown];
    if (strncmp(text, "TBS_", 4)) prompt_fit(text, fit, sizeof fit);
    else snprintf(fit, sizeof fit, "%s", text);
    if (!strncmp(fit, g_join_shown, sizeof g_join_shown - 1)) return;
    if (log_on() && strcmp(fit, text))
        fprintf(stderr, "hulk: frame %u: join prompt cut from \"%s\" (%.1f units, the prompt's %.1f)\n", SIM->frame,
                text, (double)hulk_wasm_text_units(text), (double)hulk_wasm_text_units(k_join_prompt));
    text = fit;
    snprintf(g_join_shown, sizeof g_join_shown, "%s", text);
    uint32_t l = fe_find("enter_code_text", TEXT_LABEL_TD);
    if (l) ff_call_this(0x000f8500u, l + 0x18, 3, (uint32_t)(uintptr_t)g_join_shown, ff_call(0x000fc1b0u, 0), 1);
    if (log_on())
        fprintf(stderr, "hulk: frame %u: join prompt \"%s\"%s (%.1f font units, \"%s\" %.1f)\n", SIM->frame, text,
                l ? "" : " (no label)", (double)hulk_wasm_text_units(text), k_join_prompt,
                (double)hulk_wasm_text_units(k_join_prompt));
}
/* (wjoin3) the Code Input screen also holds the "unlocked_cheats" selector (the unlocked cheats and their settings, built
 * by 0x000b64f0 when the world is set up): a room code screen shows no cheats. Join mode empties it (0x000e36c0, the
 * rebuild's own first step); leaving join mode (Code Input's Port_CheatMode) builds it again with the manager 0x000b64f0
 * belongs to (the one 0x00089d30 calls 0x000c3ea0 on: *(*0x004dd700 + 0x54), accessor 0x00086280). Nothing is built
 * without a world, and the cheat list is front-end state, not simulation state. */
#define WORLD_PTR 0x004dd700u
#define CODE_TEXT_SIZE "24"
static void join_cheats(int on) {
    uint32_t sel = ff_call(0x000fc260u, 1, (uint32_t)(uintptr_t)"unlocked_cheats");
    if (on) {
        if (sel) ff_call_this(0x000e36c0u, sel, 0);
        return;
    }
    uint32_t world = rd32(WORLD_PTR), mgr = world ? rd32(world + 0x54) : 0;
    uint32_t fin = mgr ? ff_call_this(0x00086280u, mgr, 0) : 0;
    if (sel && fin) ff_call_this(0x000b64f0u, fin, 0);
}
static void join_mode(int on) {
    int was = g_join;
    g_join = on;
    if (on != was) join_cheats(on);
    const char* t = getenv("HULK_JOIN_PROMPT_TEST");     /* (tests: a status to fit, shown when join mode starts) */
    char note[96] = {0};
    if (on && !join_locked()) hulk_wasm_net_join_note(note, sizeof note);
    join_prompt(!on ? "TBS_MENU_ITEM_CI_ENTER_CODE" : t && *t ? t : join_locked() ? k_join_locked
                : note[0] ? note : k_join_prompt);
}
/* the co-op status while the screen is in join mode (netplay.c, at frame ends and updates): shown when it changes, so
 * a refusal of the typed text stays until the status moves */
GAME_STATE static char g_join_status[96];
static void join_status(const char* text) {
    if (!strncmp(text, g_join_status, sizeof g_join_status - 1)) return;
    snprintf(g_join_status, sizeof g_join_status, "%s", text);
    char t[160];                                /* (the screen says what it is for: "Co-op: " goes; join_prompt fits it) */
    snprintf(t, sizeof t, "%s", strncmp(text, "Co-op: ", 7) ? text : text + 7);
    t[0] = (char)toupper((unsigned char)t[0]);
    char note[96] = {0};                        /* (wjoin5) a room of this peer's (or a session): what a code would do */
    if (g_join && !join_locked()) hulk_wasm_net_join_note(note, sizeof note);
    if (g_join) join_prompt(note[0] ? note : t[0] ? t : join_locked() ? k_join_locked : k_join_prompt);
}
/* (wjoin4) Story Mode's Join Online Game (FEmain_center_item4) has nothing to join while this peer hosts a room or is in
 * a game: its text becomes "Room ABC-DEFG" (the code the host reads out; the status text "Co-op: room ABC-DEFG, ..." of
 * hulk_wasm_net_status has it), and the item's own name again when the status goes. Front-end picture only: the text
 * is set on the button when the screen has it (a rebuilt screen is found again), the choice itself opens the join
 * screen, where the prompt says the same (join_status). */
#define TEXT_BUTTON_TD 0x0049f4a4u
static void story_join_item(const char* text) {
    static char shown[48];
    static uint32_t last_btn;
    char want[48];
    const char* r = !strncmp(text, "Co-op: room ", 12) ? text + 12 : 0;
    const char* e = r ? strchr(r, ',') : 0;
    if (e && e - r < 16) snprintf(want, sizeof want, "Room %.*s", (int)(e - r), r);
    else snprintf(want, sizeof want, "TBS_PORT_JOIN_ONLINE");
    if (!strcmp(want, "TBS_PORT_JOIN_ONLINE") && !shown[0] && !last_btn) return;     /* (nothing ever changed it) */
    uint32_t b = fe_find("FEmain_center_item4", TEXT_BUTTON_TD);
    if (!b) return;
    if (b == last_btn && !strcmp(want, shown)) return;
    last_btn = b;
    snprintf(shown, sizeof shown, "%s", want);
    ff_call_this(0x000f8500u, b + 0x18, 3, (uint32_t)(uintptr_t)shown, ff_call(0x000fc1b0u, 0), 1);
    uint32_t* vft = (uint32_t*)PTR(*(uint32_t*)PTR(b));
    ff_call_this(vft[3], b, 0);
}
/* the Online Co-op row's Join a Game (netplay.c): 0 when there is no keyboard (the pause menu) */
int hulk_wasm_join_keyboard(void) {
    if (!fe_find(CODE_WIDGET, TEXT_INPUT_TD)) return 0;
    join_mode(1);
    ff_call(0x000fc280u, 1, (uint32_t)(uintptr_t)"cheats");
    return 1;
}
static void on_join_mode(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)edx, (void)st;
    join_mode(*(uint32_t*)PTR(ecx + 4) != 0);
    RET(0);
}
/* DoFECodeInput: (this, argument count, arguments: the widget's name) */
static void on_code_input(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx;
    uint32_t argc = ARG(0), argv = ARG(1);
    if (!g_join) {
        uint32_t h = g_code_orig;
        RET(h ? ff_call_this(rd32(rd32(h)), h, 2, argc, argv) : (uint32_t)-1);
        return;
    }
    uint32_t w = argc == 1 && argv ? fe_find((const char*)PTR(rd32(argv)), TEXT_INPUT_TD) : 0;
    const char* text = w && rd32(w + TI_TEXT) ? (const char*)PTR(rd32(w + TI_TEXT)) : "";
    int locked = join_locked();
    int r = locked ? 0 : hulk_wasm_net_join(text);
    int ok = r > 0;
    fprintf(stderr, "hulk: frame %u: co-op: join code \"%s\" %s\n", SIM->frame, text,
            ok ? "entered" : locked ? "refused (not remastered)" : r == -3 ? "refused (in a co-op game)"
            : r < 0 ? "refused (a player is in this peer's room)" : "is no room code");
    if (ok) g_join_status[0] = 0;               /* (wjoin4: the next status shows even when it repeats the last one's text) */
    char note[96] = {0};                        /* (wjoin5: a refusal says what the screen said when it opened) */
    if (r < 0) hulk_wasm_net_join_note(note, sizeof note);
    join_prompt(ok ? "Joining..." : locked ? k_join_locked : r < 0 && note[0] ? note
                : r == -1 ? "A player is in your room: turn Online Co-op off first"
                : r == -3 ? "You are in a co-op game: turn Online Co-op off first"
                : "That is no room code: check it and try again");
    RET(0);
}
/* (tests) HULK_COOP_TYPE=CODE: the widget's boxes get the code and the widget takes an A press, as a player's last
 * one, so the entry runs through the widget's own OnSelect; once, at the first frame end the screen is in join mode
 * (the test's pad chose Join Online Game, or the row's Join a Game: wjoin2) */
static void join_test_type(void) {
    static int done;
    const char* code = getenv("HULK_COOP_TYPE");
    if (done || !code || !*code || !g_join) return;
    uint32_t w = fe_find(CODE_WIDGET, TEXT_INPUT_TD);
    if (!w) return;
    static char typed[16];
    if (code[0] == '@') {                       /* the host's code file (eight digits), once it is there */
        char digits[16] = {0};
        int32_t fd = hio_open(code + 1, HIO_READ);
        int32_t got = fd >= 0 ? hio_read(fd, digits, 8, 0) : -1;
        if (fd >= 0) hio_close(fd);
        if (got != 8 || !room_code_typed(digits, typed)) return;
        code = typed;
    }
    done = 1;
    int n = (int)rd32(w + TI_COUNT), k = 0;
    uint32_t slots = rd32(w + TI_SLOTS);
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";     /* (the widget's alphabet) */
    for (const char* p = code; *p && k < n; p++) {
        const char* c = strchr(abc, toupper((unsigned char)*p));
        if (c && *p) *(int32_t*)PTR(slots + 4u * (uint32_t)k++) = (int32_t)(c - abc);
    }
    *(int32_t*)PTR(w + TI_STATE) = 2;
    *(int32_t*)PTR(w + TI_CURSOR) = 0;
    fprintf(stderr, "hulk: frame %u: co-op: typing \"%s\" into the code keyboard\n", SIM->frame, code);
    ff_call_this(((uint32_t*)PTR(rd32(w)))[12], w, 2, 8, 0);       /* (vfunc_12: 8, the A press) */
}
void hulk_wasm_join_frame(void) { join_test_type(); }
/* (wjoin5) FETextInput::vfunc_12 (this, key, argument) -> handled: in join mode up (4) and down (0) on the code
 * widget's box step through the room code's symbols only (host/room_code.h: in the widget's own order, A C E ... Y
 * then 2 3 4 6 7 9), never 0, O or another character no code holds (the user, 12-07). The box is set one step short of
 * the next symbol and the original takes the step (its sound, its wrap); the cheat screen keeps the whole alphabet. */
void ffgo_000dd040(uint32_t, uint32_t, void*, void*);   /* the original */
void ffh_hulk_app_text_input_key(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t key = ARG(0);
    if (g_join && (key == 0 || key == 4) && ecx && *(uint8_t*)PTR(ecx + 0x74) && rd32(ecx + TI_STATE) == 2 &&
        ecx == fe_find(CODE_WIDGET, TEXT_INPUT_TD)) {
        static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";     /* (the widget's 36) */
        int cur = (int)rd32(ecx + TI_CURSOR), n = (int)rd32(ecx + TI_COUNT);
        uint32_t slots = rd32(ecx + TI_SLOTS);
        int32_t* p = cur >= 0 && cur < n && slots ? (int32_t*)PTR(slots + 4u * (uint32_t)cur) : 0;
        if (p && *p >= 0 && *p < 36) {
            int d = key == 4 ? 1 : -1, t = *p;
            for (int k = 0; k < 36; k++) {
                t = (t + d + 36) % 36;
                if (room_sym(abc[t]) >= 0) break;
            }
            *p = key == 4 ? (t == 0 ? 35 : t - 1) : (t == 35 ? 0 : t + 1);
            ffgo_000dd040(ecx, edx, st, rb);
            if (log_on()) fprintf(stderr, "hulk: frame %u: join keyboard: key %u, box %d shows %c\n", SIM->frame, key, cur,
                                  *p >= 0 && *p < 36 ? abc[*p] : '?');
            return;
        }
    }
    ffgo_000dd040(ecx, edx, st, rb);
}

/* ------------------------------------------------------------------------------------------- the church's Skin item
 * (wskin3) The church is the front end's "computer_interface" screen (fe_real.txt: the game exits to it from the
 * church, and Continue Game opens it), eight buttons in FEsubMenu_text1..8. Its ninth place gets a text selector,
 * "port_church_skin" (label TBS_PORT_CHURCH_SKIN, "Skin"), over the skins player 0 may wear (skins.c: Savage Hulk and
 * the unlocked ones, by the game's own cheat names), showing the one he wears; left / right choose (skins.c
 * hulk_wasm_skin_menu_choose: the cheats screen's path, so it applies from the next level load and saves as that
 * does). No screen: the selector's named int "Port_church_skin" (its callback "Port_church_skin_Changed", a
 * handler of ours through the int-callback hook, as the settings' places have) takes the choice, and the screen's
 * OnTransitionInStart "Port_ChurchSkinShow" sets its choices when the screen opens (they follow the save: a load, the
 * cheats screen and a comic change them), through the text entries' setter 0x000f8500 as
 * show_place relabels a place (parsed with one choice: fourteen ids make a line the parser crashes on, wskin1).
 * Remastered only: with the edition switch off it shows the worn skin and turns back to it when changed. A text
 * selector stops at its ends (no wrap). HULK_FE_OPTIONS_LOG=2 also logs every key a screen takes (scripted runs). */
#define TEXT_SELECTOR_TD 0x0049dbbcu
#define CHURCH_SEL "port_church_skin"
int hulk_wasm_skin_menu_list(int* out, int cap);        /* skins.c */
int hulk_wasm_skin_menu_current(void);
void hulk_wasm_skin_menu_choose(int sk);
const char* hulk_wasm_skin_menu_id(int sk);
GAME_STATE static int32_t g_church_n, g_church_sk[16];  /* the selector's choices (skin indices) as last set */
GAME_STATE static uint32_t g_church_handler[2][2], g_church_vft[2][4], g_church_nv, g_church_nv_vft;  /* [0] show, [1] change */
static void church_show(void) {
    uint32_t s = fe_find(CHURCH_SEL, TEXT_SELECTOR_TD);
    if (!s || g_busy) return;
    g_busy = 1;
    int n = hulk_wasm_skin_menu_list(g_church_sk, 16), cur = hulk_wasm_skin_menu_current(), k = 0;
    for (int c = 0; c < n; c++)
        if (g_church_sk[c] == cur) k = c;
    g_church_n = n;
    uint32_t* vft = (uint32_t*)PTR(*(uint32_t*)PTR(s));
    uint32_t mgr = ff_call(0x000fc1b0u, 0);
    while (*(int32_t*)PTR(s + SEL_COUNT) < n) ff_call_this(vft[19], s, 3, s + SEL_ITEMS, 0, 0);
    for (int c = 0; c < n; c++)
        ff_call_this(0x000f8500u, s + SEL_ITEMS + (uint32_t)c * SEL_ITEM_SIZE, 3,
                     (uint32_t)(uintptr_t)hulk_wasm_skin_menu_id(g_church_sk[c]), mgr, 1);
    *(uint32_t*)PTR(s + SEL_COUNT) = (uint32_t)n;
    *(uint32_t*)PTR(s + SEL_INDEX) = (uint32_t)k;
    if (g_church_nv && *(uint32_t*)PTR(g_church_nv) == g_church_nv_vft &&
        !strncmp((const char*)PTR(g_church_nv + NV_NAME_OFF), "Port_church_skin", 0x28)) {
        *(uint32_t*)PTR(g_church_nv + NV_VALUE) = (uint32_t)k;      /* (the named int holds the shown choice) */
        *(uint32_t*)PTR(g_church_nv + NV_PENDING) = (uint32_t)k;
    }
    ff_call_this(vft[3], s, 0);
    ff_call_this(vft[0], s, 0);
    g_busy = 0;
    if (log_on()) fprintf(stderr, "hulk: frame %u: the church's Skin item: %d choices, shows %s\n", SIM->frame, n,
                          hulk_wasm_skin_menu_id(cur));
}
/* the screen's function (this, argument count, arguments) -> 0 */
static void on_church_show(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx, (void)st;
    church_show();
    RET(0);
}
/* the named int's callback (this, choice index): a choice, remastered only (else back to the worn skin) */
static void on_church_change(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx, (void)rb;
    uint32_t k = ARG(0);
    if (g_busy || k >= (uint32_t)g_church_n) return;
    if (log_on()) fprintf(stderr, "hulk: frame %u: the church's Skin item -> %u (%s)\n", SIM->frame, k,
                          hulk_wasm_skin_menu_id(g_church_sk[k]));
    if (hulk_remastered()) hulk_wasm_skin_menu_choose(g_church_sk[k]);
    else church_show();
}
static uint32_t church_handler(void) {
    if (!g_church_vft[1][0])
        for (int k = 0; k < 4; k++) g_church_vft[1][k] = ff_host_method(on_church_change);
    g_church_handler[1][0] = (uint32_t)(uintptr_t)g_church_vft[1];
    return (uint32_t)(uintptr_t)g_church_handler[1];
}
static void church_named_int(uint32_t a) { g_church_nv = a, g_church_nv_vft = a ? *(uint32_t*)PTR(a) : 0; }

/* (wbuy1) the Buy Menu's OnTransitionInStart "Port_BuyMenuShow": the owned moves hidden or not as it opens */
void hulk_wasm_buy_show(void);                          /* buy_menu.c */
GAME_STATE static uint32_t g_buy_handler[2], g_buy_vft[4];
static void on_buy_show(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    (void)ecx, (void)edx, (void)st;
    hulk_wasm_buy_show();
    RET(0);
}

void ffgo_000df970(uint32_t, uint32_t, void*, void*);   /* the game's front-end function lookup (the hook's original) */
void ffh_hulk_app_fe_function(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    const char* name = ARG(0) ? (const char*)PTR(ARG(0)) : 0;
    if (name && !strcmp(name, "Port_Quit")) {
        if (!g_quit_vft[0])
            for (int k = 0; k < 4; k++) g_quit_vft[k] = ff_host_method(on_quit);
        g_quit_handler[0] = (uint32_t)(uintptr_t)g_quit_vft;
        RET((uint32_t)(uintptr_t)g_quit_handler);
        return;
    }
    if (name && !strcmp(name, "Port_PackStatus")) {
        if (!g_status_vft[0])
            for (int k = 0; k < 4; k++) g_status_vft[k] = ff_host_method(on_pack_status);
        g_status_handler[0] = (uint32_t)(uintptr_t)g_status_vft;
        RET((uint32_t)(uintptr_t)g_status_handler);
        return;
    }
    if (name && !strcmp(name, "Port_BuyMenuShow")) {       /* (wbuy1) the Buy Menu opens: buy_menu.c */
        if (!g_buy_vft[0])
            for (int k = 0; k < 4; k++) g_buy_vft[k] = ff_host_method(on_buy_show);
        g_buy_handler[0] = (uint32_t)(uintptr_t)g_buy_vft;
        RET((uint32_t)(uintptr_t)g_buy_handler);
        return;
    }
    if (name && !strcmp(name, "Port_ChurchSkinShow")) {    /* (wskin3) */
        if (!g_church_vft[0][0])
            for (int k = 0; k < 4; k++) g_church_vft[0][k] = ff_host_method(on_church_show);
        g_church_handler[0][0] = (uint32_t)(uintptr_t)g_church_vft[0];
        RET((uint32_t)(uintptr_t)g_church_handler[0]);
        return;
    }
    for (int m = 0; m < 2; m++)                     /* Port_CheatMode / Port_JoinMode (wjoin1) */
        if (name && !strcmp(name, m ? "Port_JoinMode" : "Port_CheatMode")) {
            if (!g_mode_vft[m][0])
                for (int k = 0; k < 4; k++) g_mode_vft[m][k] = ff_host_method(on_join_mode);
            g_mode_handler[m][0] = (uint32_t)(uintptr_t)g_mode_vft[m];
            g_mode_handler[m][1] = (uint32_t)m;
            RET((uint32_t)(uintptr_t)g_mode_handler[m]);
            return;
        }
    ffgo_000df970(ecx, edx, st, rb);
    if (name && !strcmp(name, "DoFECodeInput")) {   /* (wjoin1) the game's handler behind ours */
        uint32_t h = (uint32_t)*(uint64_t*)rb;
        if (h) {
            g_code_orig = h;
            if (!g_code_vft[0])
                for (int k = 0; k < 4; k++) g_code_vft[k] = ff_host_method(on_code_input);
            g_code_handler[0] = (uint32_t)(uintptr_t)g_code_vft;
            RET((uint32_t)(uintptr_t)g_code_handler);
        }
    }
}

/* ------------------------------------------------------------------------------------------- the menus' text */
typedef struct { char* p; uint32_t n, cap; } buf_t;
static void put(buf_t* b, const void* s, uint32_t n) {
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 4096;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void puts_(buf_t* b, const char* s) { put(b, s, (uint32_t)strlen(s)); }
static void printf_(buf_t* b, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void printf_(buf_t* b, const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) put(b, line, (uint32_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
}

static const char* find(const char* s, uint32_t n, const char* from, const char* what) {
    size_t w = strlen(what);
    for (const char* p = from; p + w <= s + n; p++)
        if (!memcmp(p, what, w)) return p;
    return 0;
}
static const char* line_end(const char* s, uint32_t n, const char* p) {
    while (p < s + n && *p != '\n') p++;
    return p < s + n ? p + 1 : p;
}
static const char* line_start(const char* s, const char* p) {
    while (p > s && p[-1] != '\n') p--;
    return p;
}

/* the screen with the Texture Pack item: it ends with the packs' status lines */
static int pack_screen(void) {
    const port_setting* s = hulk_settings_at(hulk_settings_find("texture_pack"));
    return s ? s->screen : -1;
}

/* The inserted text: `pause` 0 for fe_real.txt (the front end: FEmain_left_item<n> entries, FEsubMenu_text<k> items),
 * 1 for fe_run.txt (the pause menu: FEpause_text<n>, its bars and slide animations) */
#define CRLF "\r\n"
/* One named int per place (not per setting): each is game heap the pause menu's text holds through gameplay, and that
 * heap is short: play3's re-parse of the menus at frame 26,654 runs near its end, and one more screen there ran a
 * later load out of memory (the 0x0008d320 spin) (wquit1). */
static void gen_values(buf_t* b) {
    for (int p = 0; p < NPLACE; p++) {
        if (place_setting(p) < 0) continue;
        char nv[64], cb[64];
        nv_name(p, nv, sizeof nv);
        cb_name(p, cb, sizeof cb);
        printf_(b, "AddNamedValueInt \"%s\" 0 \"%s\"" CRLF, nv, cb);
    }
}
static void gen_entries(buf_t* b, int pause) {
    for (int sc = 0; sc < PS_SCREENS; sc++) {
        int slot = (pause ? 4 : 5) + sc;
        printf_(b, "    AddTextButton \"%s%d\"" CRLF "    {" CRLF "        text \"%s\" 1" CRLF "%s"
                   "        OnSelect gotoscreen \"%s\"" CRLF
                   "        OnHighlight function \"UpdateControlButtonString\" \"DynamicControlButtonLabel\"  \"1\"" CRLF,
                pause ? "FEpause_text" : "FEmain_left_item", slot, k_screens[sc].id,
                !pause && sc == pack_screen() ? "        OnSelect function \"Port_PackStatus\"" CRLF : "", k_screens[sc].screen);
        if (pause)
            printf_(b, "        $MACRO_INSERT FormatText" CRLF "        SelectedDrawable \"FE_selectBar\"" CRLF
                       "        NotSelectedDrawable \"FE_backgroundBar\"" CRLF
                       "        TransitionAnimEnter \"slide_down%d\"" CRLF "        TransitionAnimExit  \"slide_down%d\"" CRLF,
                    slot, slot);
        else
            printf_(b, "        $MACRO_INSERT menu_item_%d" CRLF "        halign left" CRLF, slot);
        puts_(b, "    }" CRLF CRLF);
    }
}
/* Each place is parsed showing the row it shows at the top of the list (show_place relabels it when the window moves). */
static void gen_screens(buf_t* b, int pause) {
    for (int sc = 0; sc < PS_SCREENS; sc++) {
        printf_(b, "AddScreen \"%s\"" CRLF "{" CRLF "    $MACRO_INSERT typicalScreenSetup" CRLF CRLF
                   "    AddLabel \"%s\"" CRLF "    {" CRLF "        text \"%s\" 1" CRLF
                   "        $MACRO_INSERT FormatTitleText" CRLF CRLF "        TransitionAnimEnter \"fadein\"" CRLF
                   "        TransitionAnimExit  \"fadeout\"" CRLF "    }" CRLF CRLF,
                k_screens[sc].screen, pause ? "FEpause_title" : "FEsubMenu_title", k_screens[sc].id);
        int r[ROWS], places = places_of(sc);
        rows_of(sc, r);
        for (int k = 1; k <= places; k++) {
            int p = sc * PLACES + k - 1, i = r[k - 1];
            const port_setting* s = hulk_settings_at(i);
            char nv[64], sel[64], id[64];
            nv_name(p, nv, sizeof nv);
            sel_name(p, sel, sizeof sel);
            str_id(i, -1, id, sizeof id);
            printf_(b, "    AddTextSelector \"%s%d\"" CRLF "    {" CRLF "        text \"%s\" 1" CRLF CRLF
                       "        name \"%s\"" CRLF "        TextSelection \"\"",
                    pause ? "FEpause_text" : "FEsubMenu_text", k, id, sel);
            for (int c = 0; c < (long_row(i) ? 1 : s->n); c++) {
                str_id(i, c, id, sizeof id);
                printf_(b, " %s", id);
            }
            printf_(b, CRLF "        NamedValue \"%s\"" CRLF CRLF
                       "        OnHighlight function \"UpdateControlButtonString\" \"DynamicControlButtonLabel\"  \"2\"" CRLF,
                    nv);
            if (pause)
                printf_(b, CRLF "        SelectedDrawable \"FE_selectBar\"" CRLF
                           "        NotSelectedDrawable \"FE_backgroundBar\"" CRLF CRLF
                           "        TransitionAnimEnter \"slide_down%d\"" CRLF "        TransitionAnimExit  \"slide_down%d\"" CRLF,
                        k, k);
            else
                printf_(b, "        $MACRO_INSERT menu_item_%d" CRLF, k);
            puts_(b, "    }" CRLF CRLF);
        }
        for (int l = 0; !pause && sc == pack_screen() && l < 2 && places + 1 + l <= PLACES; l++)    /* the packs' status (read-only) */
            printf_(b, "    AddLabel \"%s%d\"" CRLF "    {" CRLF "        text \"TBS_PORT_PACK_STATUS\" 1" CRLF
                       "        name \"port_pack_status%s\"" CRLF "        $MACRO_INSERT FormatText" CRLF "        halign center" CRLF
                       "    }" CRLF CRLF,
                    pause ? "FEpause_text" : "FEsubMenu_text", places + 1 + l, l ? "2" : "");
        puts_(b, "    $MACRO_INSERT SetupControlButtonLabel" CRLF "}" CRLF CRLF);
    }
}


/* the Story Mode column's two port items, after Load Game (fe_real.txt only; the column's locators run to
 * FEmain_center_item8 in screens.p3d, the disc uses three):
 * - (wjoin2) Join Online Game, FEmain_center_item4: the Code Input screen in join mode ("the join keyboard" above).
 *   wjoin1 had it as Extras' sixth item (where the disc's debug build has its cheats item); the user wanted it with
 *   the story (11-28), and Extras is the disc's again.
 * - the Quit item, FEmain_center_item5, last: it quits at once (Port_Quit). A confirm screen cost too much: the front
 *   end's text is parsed again in play (play3 at frame 26,654), and one more screen there (or the pause menu's "Quit to
 *   Desktop" and its screen) ran a later level load out of game heap (0x00266e00 ends in the out-of-memory spin
 *   0x0008d320); an item alone fits (wquit1). */
static void gen_story_entries(buf_t* b) {
    puts_(b, "    AddTextButton \"FEmain_center_item4\"" CRLF "    {" CRLF "        text \"TBS_PORT_JOIN_ONLINE\" 1" CRLF
             "        OnSelect function \"Port_JoinMode\"" CRLF "        OnSelect gotoscreen \"cheats\"" CRLF
             "        OnHighlight function \"UpdateControlButtonString\" \"DynamicControlButtonLabel\"  \"1\"" CRLF
             "        $MACRO_INSERT menu_item_4" CRLF "    }" CRLF CRLF);
    puts_(b, "    AddTextButton \"FEmain_center_item5\"" CRLF "    {" CRLF "        text \"TBS_PORT_QUIT_GAME\" 1" CRLF
             "        OnSelect function \"Port_Quit\"" CRLF
             "        OnHighlight function \"UpdateControlButtonString\" \"DynamicControlButtonLabel\"  \"1\"" CRLF
             "        $MACRO_INSERT menu_item_5" CRLF "    }" CRLF CRLF);
}
static const struct { const char* id; const char* text; } k_quit_strings[] = {
    {"TBS_PORT_QUIT_GAME", "Quit Game"},
    {"TBS_PORT_JOIN_ONLINE", "Join Online Game"},
    {"TBS_PORT_CHURCH_SKIN", "Skin"},                     /* (wskin3) */
};
/* (wskin3) the church's Skin item: the computer interface's ninth place (before its control-button label), and the
 * screen's function that sets its choices when it opens (after that line, where the Blonsky file screen has its own) */
static void gen_church_item(buf_t* b) {
    puts_(b, "    AddTextSelector \"FEsubMenu_text9\"" CRLF "    {" CRLF "        text \"TBS_PORT_CHURCH_SKIN\" 1" CRLF CRLF
             "        name \"" CHURCH_SEL "\"" CRLF "        TextSelection \"\" TBS_CHEAT_HULK" CRLF
             "        NamedValue \"Port_church_skin\"" CRLF
             "        OnHighlight function \"UpdateControlButtonString\" \"DynamicControlButtonLabel\"  \"2\"" CRLF
             "        $MACRO_INSERT menu_item_9" CRLF "    }" CRLF CRLF);
}

/* the line where screen `name`'s control-button label is set up (its last line before the closing brace): 0 when the
 * screen or the line is missing */
static const char* screen_tail(const char* s, uint32_t n, const char* name) {
    char want[80];
    snprintf(want, sizeof want, "AddScreen \"%s\"", name);
    const char* sc = find(s, n, s, want);
    const char* t = sc ? find(s, n, sc, "$MACRO_INSERT SetupControlButtonLabel") : 0;
    const char* next = sc ? find(s, n, sc + 1, "AddScreen \"") : 0;
    return t && (!next || t < next) ? line_start(s, t) : 0;
}

/* fe_real.txt / fe_run.txt: the named values after CameraInvertY's, the entries at the end of "options" (before its
 * control-button label), the screens before "camera_options". 0 when an anchor is missing (another disc's text): the
 * file stays as it is. */
static int patch_fe(const char* s, uint32_t n, int pause, buf_t* out) {
    const char* a = find(s, n, s, "AddNamedValueInt \"CameraInvertY\"");
    const char* opt = find(s, n, s, "AddScreen \"options\"");
    const char* b = opt ? find(s, n, opt, "$MACRO_INSERT SetupControlButtonLabel") : 0;
    const char* next = opt ? find(s, n, opt + 1, "AddScreen \"") : 0;
    const char* c = find(s, n, s, "AddScreen \"camera_options\"");
    if (!a || !b || !c || (next && b > next) || !(a < b && b < c) || find(s, n, s, "\"Port_")) return 0;
    /* Join Online Game and Quit at the end of the Story Mode column (front end only), with cheat mode before Extras'
     * Code Input goto (the first `gotoscreen "cheats"` in "extras"): all or none (wjoin2) */
    const char* q = pause ? 0 : screen_tail(s, n, "story_mode");
    const char* ex = q ? screen_tail(s, n, "extras") : 0;
    const char* exs = ex ? find(s, n, s, "AddScreen \"extras\"") : 0;
    const char* ci = exs ? find(s, n, exs, "OnSelect gotoscreen \"cheats\"") : 0;
    if (!ci || ci > ex) q = ci = 0;
    /* (wskin3) the church's Skin item, unless the computer interface already has a ninth place (another disc's) */
    const char* ch = pause ? 0 : screen_tail(s, n, "computer_interface");
    const char* chs = ch ? find(s, n, s, "AddScreen \"computer_interface\"") : 0;
    const char* c9 = chs ? find(s, n, chs, "\"FEsubMenu_text9\"") : 0;
    if (c9 && c9 < ch) ch = 0;
    /* (wbuy1) the Buy Menu's OnTransitionInStart "Port_BuyMenuShow" (buy_menu.c), unless the screen has one already */
    const char* bm = pause ? 0 : screen_tail(s, n, "buy_menu");
    const char* bms = bm ? find(s, n, s, "AddScreen \"buy_menu\"") : 0;
    const char* bmt = bms ? find(s, n, bms, "OnTransitionInStart") : 0;
    if (bmt && bmt < bm) bm = 0;
    /* (wjoin3) the code boxes' characters are drawn larger: the widget's `TextSize 14` becomes CODE_TEXT_SIZE */
    const char* cs = find(s, n, s, "AddTextInput \"FEcodeInput_widget\"");
    const char* ts = cs ? find(s, n, cs, "TextSize 14") : 0;
    const char* cn = cs ? find(s, n, cs + 1, "AddScreen \"") : 0;
    if (cn && ts > cn) ts = 0;
    struct { const char* at; int what; } ins[9] = {
        {line_end(s, n, a), 0}, {line_start(s, b), 1}, {line_start(s, c), 2}, {q, 3}, {ci ? line_start(s, ci) : 0, 4},
        {ch, 5}, {ch ? line_end(s, n, ch) : 0, 6}, {ts, 7}, {bm ? line_end(s, n, bm) : 0, 8}};
    int k = 0;
    for (int i = 0; i < 9; i++)
        if (ins[i].at) ins[k++] = ins[i];
    for (int i = 1; i < k; i++)         /* in the file's order (a stable sort) */
        for (int j = i; j > 0 && ins[j].at < ins[j - 1].at; j--) {
            __typeof__(ins[0]) t = ins[j];
            ins[j] = ins[j - 1];
            ins[j - 1] = t;
        }
    const char* at = s;
    for (int i = 0; i < k; i++) {
        put(out, at, (uint32_t)(ins[i].at - at));
        at = ins[i].at;
        switch (ins[i].what) {
        case 0:
            gen_values(out);
            if (!pause && ch) puts_(out, "AddNamedValueInt \"Port_church_skin\" 0 \"Port_church_skin_Changed\"" CRLF);
            break;
        case 1: gen_entries(out, pause); break;
        case 2: gen_screens(out, pause); break;
        case 3: gen_story_entries(out); break;
        case 5: gen_church_item(out); break;
        case 6: puts_(out, "    OnTransitionInStart function \"Port_ChurchSkinShow\"" CRLF); break;
        case 8: puts_(out, "    OnTransitionInStart function \"Port_BuyMenuShow\"" CRLF); break;
        case 7:
            puts_(out, "TextSize " CODE_TEXT_SIZE);
            at += 11;                   /* ("TextSize 14") */
            break;
        default: puts_(out, "        OnSelect function \"Port_CheatMode\"" CRLF); break;
        }
    }
    put(out, at, (uint32_t)(s + n - at));
    return 1;
}

/* str_<lang>.txt (UTF-16LE, "KEY\tTEXT\r\n" lines): our strings, in English, appended */
static void put_string(buf_t* out, const char* id, const char* text) {
    char line[256];
    int l = snprintf(line, sizeof line, "%s\t%s\r\n", id, text);
    for (int k = 0; k < l && k < (int)sizeof line - 1; k++) put(out, (char[2]){line[k], 0}, 2);
}
/* the remastered moves' store text (traversal.c's keys; wtrav1) */
static const struct { const char* id; const char* text; } k_move_strings[] = {
    {"TBS_PORT_MV_CHARGE1", "+ Charge Sprint I"},
    {"TBS_PORT_MV_CHARGE2", "+ Charge Sprint II"},
    {"TBS_PORT_MV_CHARGE3", "+ Charge Sprint III"},
    {"TBS_PORT_MV_CHARGE_COMBO", "Sprint and keep holding the trigger"},
    {"TBS_PORT_MV_CHARGE1_DESC", "Keep holding the sprint trigger to build up speed, up to 30% faster. Let go and Hulk "
                                 "keeps charging ahead until he hits something. Charged hits deal up to 3x damage."},
    {"TBS_PORT_MV_CHARGE2_DESC", "Charge Sprint builds up to 50% more speed. Charged hits deal up to 5x damage and "
                                 "send enemies flying further."},
    {"TBS_PORT_MV_CHARGE3_DESC", "Charge Sprint builds up to 70% more speed. Charged hits deal up to 8x damage and "
                                 "send enemies flying further still."},
    {"TBS_PORT_MV_LEAP1", "+ Mega Leap I"},
    {"TBS_PORT_MV_LEAP2", "+ Mega Leap II"},
    {"TBS_PORT_MV_LEAP3", "+ Mega Leap III"},
    {"TBS_PORT_MV_LEAP_COMBO", "Jump"},
    {"TBS_PORT_MV_LEAP1_DESC", "Every jump goes 10% higher and further. Jump again just as you land to bounce higher, "
                               "up to 2 bounces in a row."},
    {"TBS_PORT_MV_LEAP2_DESC", "Every jump goes 20% higher and further. Chain up to 3 landing bounces."},
    {"TBS_PORT_MV_LEAP3_DESC", "Every jump goes 30% higher and further. Chain up to 4 landing bounces."},
    {"TBS_PORT_MV_FLING1", "+ Wall Fling I"},
    {"TBS_PORT_MV_FLING2", "+ Wall Fling II"},
    {"TBS_PORT_MV_FLING3", "+ Wall Fling III"},
    {"TBS_PORT_MV_FLING_COMBO", "Jump during a wall run"},
    {"TBS_PORT_MV_FLING1_DESC", "Jump off a wall run to be flung 30% further, carrying the run's speed. Running off the "
                                "top of a wall launches you higher."},
    {"TBS_PORT_MV_FLING2_DESC", "Wall Fling throws you 60% further off a wall run."},
    {"TBS_PORT_MV_FLING3_DESC", "Wall Fling throws you 90% further off a wall run: clear the street in one leap."},
    {"TBS_PORT_MV_AIR1", "+ Air Control I"},
    {"TBS_PORT_MV_AIR2", "+ Air Control II"},
    {"TBS_PORT_MV_AIR3", "+ Air Control III"},
    {"TBS_PORT_MV_AIR_COMBO", "Steer with the stick in the air"},
    {"TBS_PORT_MV_AIR1_DESC", "Turn faster in the air and steer sideways with the stick during jumps and falls."},
    {"TBS_PORT_MV_AIR2_DESC", "More air control: turn twice as fast and steer further."},
    {"TBS_PORT_MV_AIR3_DESC", "Full air control: turn almost three times as fast and line up any landing."},
    {"TBS_PORT_MV_QUICK1", "+ Quick Charge I"},
    {"TBS_PORT_MV_QUICK2", "+ Quick Charge II"},
    {"TBS_PORT_MV_QUICK_COMBO", "Hold any charged move"},
    {"TBS_PORT_MV_QUICK1_DESC", "Charged attacks, throws, jumps and Charge Sprint fill twice as fast. The moment you "
                                "start charging is the same."},
    {"TBS_PORT_MV_QUICK2_DESC", "Every charge fills three times as fast as the original."},
    {"TBS_PORT_MV_WEAPON", "+ Quick Weaponize"},
    {"TBS_PORT_MV_WEAPON_COMBO", "Y while holding a vehicle or object"},
    {"TBS_PORT_MV_WEAPON_DESC", "Weaponize 50% faster: crush a car into Steel Fists or tear a bus into a Shield in two "
                                "thirds of the time."},
};
static int patch_strings(const char* s, uint32_t n, buf_t* out) {
    if (n < 2 || (uint8_t)s[0] != 0xff || (uint8_t)s[1] != 0xfe || (n & 1)) return 0;
    put(out, s, n);
    if (n >= 4 && !(s[n - 4] == '\r' && s[n - 2] == '\n')) put(out, "\r\0\n\0", 4);
    for (int sc = 0; sc < PS_SCREENS; sc++) put_string(out, k_screens[sc].id, k_screens[sc].label);
    for (unsigned i = 0; i < sizeof k_quit_strings / sizeof k_quit_strings[0]; i++)
        put_string(out, k_quit_strings[i].id, k_quit_strings[i].text);
    put_string(out, "TBS_PORT_PACK_STATUS", " ");   /* (a fixed placeholder: the text is set when Video Options opens) */
    put_string(out, "TBS_PORT_BUY_HIDE", "Hide Acquired");    /* (wbuy1) the Buy Menu's Y prompt (buy_menu.c) */
    put_string(out, "TBS_PORT_BUY_SHOW", "Show Acquired");
    for (unsigned i = 0; i < sizeof k_move_strings / sizeof k_move_strings[0]; i++)
        put_string(out, k_move_strings[i].id, k_move_strings[i].text);
    for (int i = 0; i < hulk_settings_count(); i++) {
        const port_setting* st = hulk_settings_at(i);
        if (!hulk_setting_listed(i)) continue;      /* (the developer rows' text only in developer mode, wdev1) */
        char id[64];
        str_id(i, -1, id, sizeof id);
        put_string(out, id, st->label);
        for (int c = 0; c < st->n && !borrowed_from(i); c++) {
            if (game_choice_id(i, c)) continue;     /* (the game's own string: wskin1) */
            str_id(i, c, id, sizeof id);
            put_string(out, id, st->names[c]);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------- the archive overlay */
/* misc.rcf as the game reads it: bytes [0, head_n) (the header and the directory) from `head`, [tail_off, size)
 * (the patched files, 0x800-aligned) from `tail`, the rest from the disc. docs/formats/rcf.md. */
typedef struct {
    char path[1024];            /* the host path of misc.rcf (xapi.c HOST_PATH: a longer one never matched; wquit2) */
    int state;                  /* 0 not built, 1 patched, -1 served as it is */
    uint8_t* head;
    uint32_t head_n, disc_size, tail_off, size;
    buf_t tail;
} overlay_t;
static overlay_t g_ov;

static uint32_t rcf_hash(const char* s) {
    uint32_t h = 0;
    for (; *s; s++) {
        int c = (signed char)*s;
        if (c < 'a') c += 0x20;
        h = h * 31 + (uint32_t)c;
    }
    return h;
}

static int is_misc_rcf(const char* path) {
    const char* b = strrchr(path, '/');
    b = b ? b + 1 : path;
    return !strcasecmp(b, "misc.rcf");
}

static void overlay_build(overlay_t* o, int32_t fd) {
    o->state = -1;
    const char* e = getenv("HULK_FE_OPTIONS");
    if (e && *e == '0') return;
    uint8_t h[0x3c];
    if (hio_read(fd, h, sizeof h, 0) != (int32_t)sizeof h || memcmp(h, "ATG CORE CEMENT LIBRARY", 23)) return;
    uint32_t dir_off, dir_size, count;
    memcpy(&dir_off, h + 0x24, 4);
    memcpy(&dir_size, h + 0x28, 4);
    memcpy(&count, h + 0x38, 4);
    if (dir_off != 0x3c || dir_size != 12 * count || count > 100000) return;
    o->disc_size = hio_size(fd);
    o->head_n = dir_off + dir_size;
    o->head = malloc(o->head_n);
    if (hio_read(fd, o->head, o->head_n, 0) != (int32_t)o->head_n) return;
    o->tail_off = (o->disc_size + 0x7ff) & ~0x7ffu;
    static const char* const names[] = {"frontend\\fe_real.txt", "frontend\\fe_run.txt", "frontend\\lang\\str_en.txt",
                                        "frontend\\lang\\str_fr.txt", "frontend\\lang\\str_de.txt",
                                        "frontend\\lang\\str_es.txt", "frontend\\lang\\str_it.txt"};
    int patched = 0;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        uint32_t want = rcf_hash(names[i]);
        uint8_t* ent = 0;
        for (uint32_t k = 0; k < count; k++) {
            uint32_t hh;
            memcpy(&hh, o->head + dir_off + 12 * k, 4);
            if (hh == want) ent = o->head + dir_off + 12 * k;
        }
        if (!ent) continue;
        uint32_t off, size;
        memcpy(&off, ent + 4, 4);
        memcpy(&size, ent + 8, 4);
        char* s = malloc(size ? size : 1);
        if (hio_read(fd, s, size, off) != (int32_t)size) { free(s); continue; }
        buf_t out = {0};
        int ok = i == 0 ? patch_fe(s, size, 0, &out)
               : i == 1 ? patch_fe(s, size, 1, &out)
               : patch_strings(s, size, &out);
        free(s);
        if (!ok) { free(out.p); continue; }
        const char* dump = getenv("HULK_FE_OPTIONS_DUMP");     /* (a local directory: the patched files, to read) */
        if (dump && *dump) {
            char dp[600];
            snprintf(dp, sizeof dp, "%s/%s", dump, strrchr(names[i], '\\') + 1);
            int32_t df = hio_open(dp, HIO_CREATE);
            if (df >= 0) { hio_write(df, out.p, out.n, 0); hio_close(df); }
        }
        while (o->tail.n & 0x7ff) put(&o->tail, "", 1);
        uint32_t at = o->tail_off + o->tail.n;
        put(&o->tail, out.p, out.n);
        free(out.p);
        memcpy(ent + 4, &at, 4);
        memcpy(ent + 8, &out.n, 4);
        patched++;
    }
    if (!patched) return;
    o->size = o->tail_off + o->tail.n;
    o->state = 1;
    fprintf(stderr, "hulk: %s: the Video and Gameplay Options screens and Quit (%d files patched)\n", o->path, patched);
}

static overlay_t* overlay_of(const char* path, int32_t fd) {
    if (fd < 0 || !is_misc_rcf(path)) return 0;
    if (!g_ov.state) {
        snprintf(g_ov.path, sizeof g_ov.path, "%s", path);
        overlay_build(&g_ov, fd);
    }
    return g_ov.state == 1 && !strcmp(g_ov.path, path) ? &g_ov : 0;
}

/* xapi.c's ReadFile / GetFileSize (weak references there): -2 when the file has no overlay */
int64_t ff_overlay_size(const char* path, int32_t fd) {
    overlay_t* o = overlay_of(path, fd);
    return o ? (int64_t)o->size : -2;
}

int32_t ff_overlay_read(const char* path, int32_t fd, void* buf, uint32_t n, uint32_t off) {
    overlay_t* o = overlay_of(path, fd);
    if (!o) return -2;
    if (off >= o->size) return 0;
    if (n > o->size - off) n = o->size - off;
    uint8_t* d = buf;
    uint32_t done = 0;
    while (done < n) {
        uint32_t at = off + done, k;
        if (at < o->head_n) {
            k = o->head_n - at < n - done ? o->head_n - at : n - done;
            memcpy(d + done, o->head + at, k);
        } else if (at >= o->tail_off) {
            k = n - done;
            memcpy(d + done, o->tail.p + (at - o->tail_off), k);
        } else if (at >= o->disc_size) {
            k = o->tail_off - at < n - done ? o->tail_off - at : n - done;
            memset(d + done, 0, k);
        } else {
            k = o->disc_size - at < n - done ? o->disc_size - at : n - done;
            int32_t got = hio_read(fd, d + done, k, at);
            if (got <= 0) return done ? (int32_t)done : -1;
            k = (uint32_t)got;
        }
        done += k;
    }
    return (int32_t)done;
}
