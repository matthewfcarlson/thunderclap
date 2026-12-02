// The guest's co-op menu (wcoopmenu1, docs/multiplayer.md "The guest's menu"). In an online session every peer's menus
// (the pause menu, the front end) follow the host's pad, so a guest has no menu of its own and no way out but the host's
// Online Co-op row. A guest's own START opens this one instead: Resume and Leave Game (a second A confirms), chosen with
// the d-pad (or the left stick), A and B: a gamepad is all it needs.
// Picture and input only, never game state: the menu lives in the runner. While it is open the pad this guest publishes
// is neutral (its Hulk stands still; the skin request in wButtons' bits 8..11 stays, skins.c), so nothing it presses
// reaches the host's game or the guest's own copy, and the session sees an ordinary pad; after it closes the pad stays
// neutral until every button is up (the A that chose Resume is not a punch). Leave Game is the Online Co-op row's Off:
// netplay.cpp stop() (the slot says goodbye, the host plays on without it, this peer plays on alone). The menu is drawn
// by photo.cpp's text box in the sink's fourth overlay slot (photo mode is never on in a session). Remastered only
// (there is no online session otherwise). HULK_COOPMENU_SHOW=N (tests: Metal shots) draws state N without a session:
// 1 the menu, 3 with Leave Game chosen, 7 the confirmation.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" void hulk_app_coopmenu_state(uint32_t state);     // photo.cpp

namespace {

enum : uint16_t { B_UP = 0x1, B_DOWN = 0x2, B_START = 0x10, B_SKIN = 0x0f00 };

struct Menu {
    bool open = false, confirm = false, latch = false;
    int sel = 0;                    // 0 Resume, 1 Leave Game
    bool pUp = false, pDown = false, pStart = false, pA = false, pB = false;
    uint32_t shown = 0;
};
Menu g;

void publish(uint32_t st)
{
    if (st != g.shown) {
        g.shown = st;
        fprintf(stderr, "hulk-app: co-op menu: %s\n", !(st & 1) ? "closed" : st & 4 ? "leave? (A: yes, B: no)"
                                                         : st & 2 ? "open, Leave Game chosen" : "open, Resume chosen");
        hulk_app_coopmenu_state(st);
    }
}

}  // namespace

// each frame's published pad (netplay.cpp w2c_hulk_net_frame, S->mu held), IN_GAME: this peer is a guest in a session.
// The pad is changed in place while the menu is open. Returns 1 when the player chose Leave Game.
extern "C" int hulk_coopmenu_pad(uint8_t* pad, int in_game)
{
    uint16_t b;
    memcpy(&b, pad, 2);
    int16_t ly;
    memcpy(&ly, pad + 12, 2);
    bool start = b & B_START, up = (b & B_UP) || ly > 16000, down = (b & B_DOWN) || ly < -16000;
    bool a = pad[2] > 30, bk = pad[3] > 30;
    bool eStart = start && !g.pStart, eUp = up && !g.pUp, eDown = down && !g.pDown, eA = a && !g.pA, eB = bk && !g.pB;
    g.pStart = start, g.pUp = up, g.pDown = down, g.pA = a, g.pB = bk;
    if (!in_game) {
        g.open = g.confirm = g.latch = false;
        g.sel = 0;
        publish(0);
        return 0;
    }
    bool held = (b & ~B_SKIN) != 0;
    for (int i = 2; i < 10; i++)
        held = held || pad[i] > 30;
    int leave = 0;
    if (!g.open) {
        if (g.latch && !held)
            g.latch = false;
        if (!g.latch && eStart) {
            g.open = true, g.confirm = false, g.sel = 0;
        }
    } else if (g.confirm) {
        if (eA)
            leave = 1;
        else if (eB || eStart)
            g.confirm = false;
    } else {
        if (eUp || eDown)
            g.sel ^= 1;
        else if (eStart || eB || (eA && g.sel == 0)) {
            g.open = false, g.latch = true;
        } else if (eA)
            g.confirm = true;
    }
    if (leave)
        g.open = g.confirm = false, g.latch = true;
    if (g.open || g.latch || leave) {
        b = (uint16_t)(b & B_SKIN);
        memset(pad, 0, 18);
        memcpy(pad, &b, 2);
    }
    publish(g.open ? 1u | (uint32_t)g.sel << 1 | (g.confirm ? 4u : 0u) : 0u);
    return leave;
}
