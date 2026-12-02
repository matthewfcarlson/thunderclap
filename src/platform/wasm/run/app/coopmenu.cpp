// The guest's co-op menu (wcoopmenu1/2, docs/multiplayer.md "The guest's menu"). In an online session every peer's menus
// (the pause menu, the front end) follow the host's pad, so a guest has no menu of its own and no way out but the host's
// Online Co-op row. A guest's own START opens this one instead: Resume and Leave Game (which asks once more: Stay or
// Leave), chosen with the d-pad (or the left stick), A and B: a gamepad is all it needs.
// Picture and input only, never game state: the menu lives in the runner. While it is open the pad this guest publishes
// is neutral (its Hulk stands still; the skin request in wButtons' bits 8..11 stays, skins.c), so nothing it presses
// reaches the host's game or the guest's own copy, and the session sees an ordinary pad; after it closes the pad stays
// neutral until every button is up (the A that chose Resume is not a punch). Leave Game is the Online Co-op row's Off
// (netplay.cpp stop(), then the module puts the guest back in its own game: gfx/netplay.c command 4).
// The picture is the front end's look (the Code Input and Story Mode screens): grey bands with light lines, the title on
// a plate with slanted corners, a green bar behind the chosen row, and the prompt band at the bottom with the A and B
// buttons. It is one image the size of the picture in the sink's fourth overlay slot (photo mode is never on in a
// session), drawn by a render pass at the end of the frame and made again only while it slides in (about 0.2 s) or when
// a choice changes; the text is photo.cpp's 5x7 font smoothed up to the size of the picture. Remastered only (there is
// no online session otherwise). HULK_COOPMENU_SHOW=N (tests: Metal shots) draws state N without a session: bit 0 the
// menu, bit 1 the lower row, bit 2 the confirmation.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "rm_pass.h"

using namespace hulk::pddi;

extern "C" void hulk_gfx_sink_overlay_slot(unsigned slot, const void* bgra, unsigned w, unsigned h, int x, int y,
                                           unsigned version);
extern "C" const uint8_t* hulk_app_glyph5x7(char c);     // photo.cpp

namespace {

enum : uint16_t { B_UP = 0x1, B_DOWN = 0x2, B_START = 0x10, B_SKIN = 0x0f00 };

// ------------------------------------------------------------------------------------------------ the input
struct Menu {
    bool open = false, confirm = false, latch = false;
    int sel = 0;                    // 0 Resume, 1 Leave Game (confirming: 0 Stay, 1 Leave)
    bool pUp = false, pDown = false, pStart = false, pA = false, pB = false;
    uint32_t shown = 0;
};
Menu g;

std::atomic<uint32_t> s_state;      // bit 0 open, 1 the lower row, 2 confirming
std::atomic<uint32_t> s_players;    // the session's players
char s_code[16];                    // the room's code as it is typed ("ABC-DEFG"), set before s_state

void publish(uint32_t st)
{
    if (st != g.shown) {
        g.shown = st;
        fprintf(stderr, "hulk-app: co-op menu: %s\n", !(st & 1) ? "closed" : st & 4 ? (st & 2 ? "leave? Leave chosen" : "leave? Stay chosen")
                                                         : st & 2 ? "open, Leave Game chosen" : "open, Resume chosen");
        s_state = st;
    }
}

// ------------------------------------------------------------------------------------------------ the picture
using Clock = std::chrono::steady_clock;
Clock::time_point s_openedAt;

struct Img {
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    void make(int nw, int nh)
    {
        w = nw, h = nh;
        px.assign((size_t)w * h, 0);
    }
    // straight alpha over what is there (a uint32 0xAARRGGBB)
    void over(int x, int y, uint32_t rgb, float a)
    {
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0.0f)
            return;
        a = std::min(a, 1.0f);
        uint32_t& d = px[(size_t)y * w + x];
        float da = (d >> 24) / 255.0f, oa = a + da * (1.0f - a);
        if (oa <= 0)
            return;
        auto ch = [&](int sh) {
            float s = (float)(rgb >> sh & 255), t = (float)(d >> sh & 255);
            return (uint32_t)lroundf(std::min(255.0f, (s * a + t * da * (1.0f - a)) / oa));
        };
        d = (uint32_t)lroundf(oa * 255.0f) << 24 | ch(16) << 16 | ch(8) << 8 | ch(0);
    }
    void rect(int x0, int y0, int x1, int y1, uint32_t rgb, float a)
    {
        for (int y = std::max(0, y0); y < std::min(h, y1); y++)
            for (int x = std::max(0, x0); x < std::min(w, x1); x++)
                over(x, y, rgb, a);
    }
};

float sstep(float a, float b, float v)
{
    float t = std::min(1.0f, std::max(0.0f, (v - a) / (b - a)));
    return t * t * (3.0f - 2.0f * t);
}
float lerp(float a, float b, float t) { return a + (b - a) * t; }
uint32_t mix(uint32_t a, uint32_t b, float t)
{
    auto c = [&](int sh) { return (uint32_t)lroundf(lerp((float)(a >> sh & 255), (float)(b >> sh & 255), t)); };
    return c(16) << 16 | c(8) << 8 | c(0);
}

// the 5x7 glyph as a smooth mask: its bits bilinearly sampled, thresholded with a one-pixel edge
float glyphCover(const uint8_t* g, float gx, float gy, float cell, float thr)
{
    auto bit = [&](int i, int j) { return i < 0 || i > 4 || j < 0 || j > 6 ? 0.0f : (float)(g[j] >> (4 - i) & 1); };
    float fx = gx - 0.5f, fy = gy - 0.5f;
    int i = (int)floorf(fx), j = (int)floorf(fy);
    float tx = fx - (float)i, ty = fy - (float)j;
    float v = lerp(lerp(bit(i, j), bit(i + 1, j), tx), lerp(bit(i, j + 1), bit(i + 1, j + 1), tx), ty);
    float fw = std::min(0.5f, 0.75f / cell);
    return sstep(thr - fw, thr + fw, v);
}
float textWidth(const char* s, float cell) { return (float)strlen(s) * 6.5f * cell - 1.5f * cell; }
// the text from (x, y) (its top), CELL pixels to a font cell, at ALPHA; a shadow first
void text(Img& im, float x, float y, float cell, const char* s, uint32_t rgb, float alpha, bool shadow = true)
{
    for (int pass = shadow ? 0 : 1; pass < 2; pass++) {
        float ox = pass ? 0.0f : cell * 0.35f, oy = pass ? 0.0f : cell * 0.45f;
        float cx = x + ox;
        for (const char* p = s; *p; p++, cx += 6.5f * cell) {
            const uint8_t* g = hulk_app_glyph5x7(*p);
            if (!g)
                continue;
            int x0 = (int)floorf(cx - cell), x1 = (int)ceilf(cx + 6.0f * cell), y0 = (int)floorf(y + oy - cell),
                y1 = (int)ceilf(y + oy + 8.0f * cell);
            for (int py = y0; py < y1; py++)
                for (int px = x0; px < x1; px++) {
                    float c = glyphCover(g, ((float)px + 0.5f - cx) / cell, ((float)py + 0.5f - (y + oy)) / cell, cell, 0.42f);
                    if (c > 0)
                        im.over(px, py, pass ? rgb : 0x000000u, c * alpha * (pass ? 1.0f : 0.55f));
                }
        }
    }
}
void textC(Img& im, float cx, float y, float cell, const char* s, uint32_t rgb, float alpha, bool shadow = true)
{
    text(im, cx - textWidth(s, cell) * 0.5f, y, cell, s, rgb, alpha, shadow);
}

// a round button with its letter (the Xbox's A is green, B red)
void button(Img& im, float cx, float cy, float r, char letter, uint32_t rgb, float alpha)
{
    int x0 = (int)floorf(cx - r - 2), x1 = (int)ceilf(cx + r + 2), y0 = (int)floorf(cy - r - 2), y1 = (int)ceilf(cy + r + 2);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy);
            float body = sstep(r + 0.7f, r - 0.7f, d);
            if (body <= 0)
                continue;
            float rim = sstep(r - 1.8f, r - 0.2f, d);
            float shade = 0.5f + 0.5f * (-dy / r);                         // (lighter at the top)
            uint32_t c = mix(mix(rgb, 0xffffff, 0.45f * shade * shade), 0x102010, 0.65f * rim);
            im.over(x, y, c, body * alpha);
        }
    char s[2] = {letter, 0};
    float cell = r * 0.2f;
    text(im, cx - textWidth(s, cell) * 0.5f, cy - 3.5f * cell, cell, s, 0x0c140c, alpha, false);
}

// the slide-in's eased progress 0..1
float progress()
{
    float t = std::chrono::duration<float>(Clock::now() - s_openedAt).count() / 0.22f;
    t = std::min(1.0f, std::max(0.0f, t));
    return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
}

// a band above (up) or below the boundary BY(x) (a polyline of x, y pairs, image pixels), grey with a light line along it
void band(Img& im, const std::vector<float>& by, bool up, uint32_t fill, float fa, uint32_t line, float lw, float la)
{
    for (int x = 0; x < im.w; x++) {
        float b = by[(size_t)x], slope = x + 1 < im.w ? by[(size_t)x + 1] - b : (x ? b - by[(size_t)x - 1] : 0.0f);
        float k = 1.0f / sqrtf(1.0f + slope * slope);      // (the line's thickness is across it)
        int y0 = up ? 0 : (int)floorf(b) - 1, y1 = up ? (int)ceilf(b) + 2 : im.h;
        for (int y = std::max(0, y0); y < std::min(im.h, y1); y++) {
            float yc = (float)y + 0.5f;
            float cov = up ? std::min(1.0f, std::max(0.0f, b - yc + 0.5f)) : std::min(1.0f, std::max(0.0f, yc - b + 0.5f));
            if (cov > 0)
                im.over(x, y, fill, fa * cov);
            float lc = std::min(1.0f, std::max(0.0f, lw * 0.5f + 0.5f - fabsf(yc - b) * k));
            if (lc > 0)
                im.over(x, y, line, la * lc);
        }
    }
}
// the boundary of a band: LEVEL at the sides, NOTCH at the middle (a plate CW wide at its foot, slanted edges SL wide)
std::vector<float> boundary(int w, float level, float notch, float cw, float sl)
{
    std::vector<float> by((size_t)w);
    float mid = (float)w * 0.5f;
    for (int x = 0; x < w; x++) {
        float d = fabsf((float)x + 0.5f - mid);
        float t = std::min(1.0f, std::max(0.0f, (cw * 0.5f + sl - d) / sl));
        by[(size_t)x] = lerp(level, notch, t);
    }
    return by;
}

class CoopMenuPass final : public rm::Pass {
  public:
    const char* name() const override { return "co-op menu"; }
    int order() const override { return 2003; }
    void postScene(const rm::Scene&, uint16_t&) override
    {
        static const uint32_t forced = getenv("HULK_COOPMENU_SHOW") ? (uint32_t)atoi(getenv("HULK_COOPMENU_SHOW")) : 0;
        uint32_t st = s_state.load() | forced;
        const SinkPresent* p = rm::currentPresent();
        if (!(st & 1) || !p || p->w <= 0 || p->h <= 0 || p->w > 8192 || p->h > 8192) {
            if (m_shown)
                hulk_gfx_sink_overlay_slot(3, nullptr, 0, 0, 0, 0, ++m_version);
            m_shown = false;
            m_open = false;
            return;
        }
        if (!m_open) {
            m_open = true;
            s_openedAt = Clock::now();
        }
        float e = progress();
        uint32_t players = s_players.load();
        if (m_shown && e >= 1.0f && m_done && st == m_st && players == m_players && p->x == m_px && p->y == m_py &&
            p->w == m_pw && p->h == m_ph)
            return;
        m_done = e >= 1.0f, m_st = st, m_players = players, m_px = p->x, m_py = p->y, m_pw = p->w, m_ph = p->h;
        render(*p, st, e, players);
        hulk_gfx_sink_overlay_slot(3, m_img.px.data(), (unsigned)m_img.w, (unsigned)m_img.h, p->x, p->y, ++m_version);
        m_shown = true;
    }

  private:
    void render(const SinkPresent& p, uint32_t st, float e, uint32_t players)
    {
        const float u = (float)p.h / 480.0f;             // (a pixel of the front end's 480 lines)
        m_img.make(p.w, p.h);
        Img& im = m_img;
        const float W = (float)p.w, cx = W * 0.5f;
        const uint32_t kGrey = 0x3a3d3c, kLine = 0xc4c9c4, kText = 0xeef0e8, kDim = 0xa6aba4, kGreen = 0x5eb85e;
        im.rect(0, 0, im.w, im.h, 0x000000, 0.5f * e);   // the picture dims
        // the header: grey above a boundary that drops to a plate at the middle, the title on it
        float slide = (1.0f - e) * 90.0f * u;
        {
            auto by = boundary(im.w, 46 * u - slide, 84 * u - slide, 250 * u, 30 * u);
            band(im, by, true, kGrey, 0.92f, kLine, 2.2f * u, 0.95f * e);
        }
        textC(im, cx, 50 * u - slide, 3.0f * u, (st & 4) ? "LEAVE GAME" : "CO-OP", kText, e);
        // the line under the title: the room and who is in it
        {
            float a = e;
            int y0 = (int)(102 * u), y1 = (int)(130 * u);
            im.rect(0, y0, im.w, y1, kGrey, 0.88f * a);
            im.rect(0, y0, im.w, y0 + std::max(1, (int)(2 * u)), kLine, 0.9f * a);
            im.rect(0, y1 - std::max(1, (int)(2 * u)), im.w, y1, kLine, 0.9f * a);
            char t[96];
            if (st & 4)
                snprintf(t, sizeof t, "Leave this game and go back to your own");
            else if (s_code[0] || getenv("HULK_COOPMENU_SHOW"))
                snprintf(t, sizeof t, "Room %s   %u %s", s_code[0] ? s_code : "ABC-DEFG", players ? players : 2u,
                         players == 1 ? "player" : "players");
            else
                snprintf(t, sizeof t, "Online co-op");
            for (char* c = t; *c; c++)
                *c = (char)toupper((unsigned char)*c);
            textC(im, cx, 108 * u, 1.75f * u, t, kDim, a, false);
        }
        // the rows
        const char* rows[2] = {(st & 4) ? "STAY" : "RESUME", "LEAVE GAME"};
        int chosen = st >> 1 & 1;
        for (int i = 0; i < 2; i++) {
            float ro = (1.0f - e) * (i ? 60.0f : 40.0f) * u;                 // (the rows come in from the side, each a little late)
            float y0 = (136 + 30 * i) * u, y1 = y0 + 28 * u;
            float a = e;
            im.rect(0, (int)y0, im.w, (int)y1, i == chosen ? 0x000000 : kGrey, i == chosen ? 0.0f : 0.88f * a);
            if (i == chosen) {                                               // the green bar: lighter at the top, edges fading
                for (int y = (int)y0; y < (int)y1; y++) {
                    float t = ((float)y - y0) / (y1 - y0);
                    uint32_t c = mix(0x8fd68f, 0x4fa64f, sstep(0.0f, 0.8f, t));
                    for (int x = 0; x < im.w; x++) {
                        float edge = sstep(0.0f, 0.12f, (float)x / W) * sstep(0.0f, 0.12f, 1.0f - (float)x / W);
                        im.over(x, y, mix(kGreen, c, 0.8f), (0.55f + 0.4f * edge) * a);
                    }
                }
            }
            im.rect(0, (int)y0, im.w, (int)y0 + std::max(1, (int)(2 * u)), kLine, 0.9f * a);
            im.rect(0, (int)y1 - std::max(1, (int)(2 * u)), im.w, (int)y1, kLine, 0.9f * a);
            textC(im, cx + ro, y0 + 6.5f * u, 2.3f * u, rows[i], i == chosen ? 0x0b150b : kText, a, i != chosen);
        }
        // the prompts: the grey band below, rising to a plate at the middle, A and B and what they do
        {
            float slideB = (1.0f - e) * 90.0f * u;
            auto by = boundary(im.w, 428 * u + slideB, 392 * u + slideB, 250 * u, 30 * u);
            band(im, by, false, kGrey, 0.92f, kLine, 2.2f * u, 0.95f * e);
            float y = 412 * u + slideB, r = 9.5f * u, cell = 1.9f * u;
            const char* a = (st & 4) ? (chosen ? "LEAVE" : "STAY") : (chosen ? "SELECT" : "SELECT");
            const char* b = "BACK";
            float wa = textWidth(a, cell), wb = textWidth(b, cell), gap = 26 * u, bw = 2 * r + 7 * u;
            float total = bw + wa + gap + bw + wb, x = cx - total * 0.5f;
            button(im, x + r, y + 0.5f * r, r, 'A', 0x58d058, e);
            text(im, x + bw, y - 3.5f * cell + 0.5f * r, cell, a, kText, e);
            x += bw + wa + gap;
            button(im, x + r, y + 0.5f * r, r, 'B', 0xe04040, e);
            text(im, x + bw, y - 3.5f * cell + 0.5f * r, cell, b, kText, e);
        }
    }

    Img m_img;
    unsigned m_version = 0;
    bool m_shown = false, m_open = false, m_done = false;
    uint32_t m_st = 0, m_players = 0;
    int32_t m_px = 0, m_py = 0, m_pw = 0, m_ph = 0;
};
HULK_RM_REGISTER_PASS(CoopMenuPass);

}  // namespace

// each frame's published pad (netplay.cpp w2c_hulk_net_frame, S->mu held), IN_GAME: this peer is a guest in a session;
// CODE the room's code as it is typed and PLAYERS how many are in it (for the title). The pad is changed in place while
// the menu is open. Returns 1 when the player chose Leave Game.
extern "C" int hulk_coopmenu_pad(uint8_t* pad, int in_game, const char* code, int players)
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
            snprintf(s_code, sizeof s_code, "%s", code ? code : "");
            s_players = (uint32_t)players;
        }
    } else if (g.confirm) {
        if (eUp || eDown)
            g.sel ^= 1;
        else if (eA && g.sel)
            leave = 1;
        else if (eA || eB || eStart)
            g.confirm = false, g.sel = 1;
    } else {
        if (eUp || eDown)
            g.sel ^= 1;
        else if (eStart || eB || (eA && g.sel == 0)) {
            g.open = false, g.latch = true;
        } else if (eA)
            g.confirm = true, g.sel = 0;                    // (Stay is chosen first)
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
