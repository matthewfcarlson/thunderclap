// The status overlay (wguest2, docs/multiplayer.md 26): short messages over the picture in an online co-op session
// ("Waiting for host", "Partner dropped", "Out of sync", the leash's warning, "report sent: ID") and, on a guest, a small
// partner panel: the host's health (whud1; until then the guest's own, which the game's HUD now shows). Picture only, remastered only (a session exists only there) and never in a replay (a replay has no session): it
// is made of what netplay.cpp tells the runner each frame, never of the game's state, and the game's HUD is not touched.
// A render pass at the end of the frame draws two small images in the sink's fifth and sixth overlay slots (bgfx_sink.cpp:
// 4 the banner, top and centred; 5 the partner panel, bottom left), made again only when their contents change. The text
// is photo.cpp's 5x7 font, scaled in whole pixels.
// HULK_STATUS_SHOW=N (tests: Metal shots) draws without a session: bit 0 waiting for the host, 1 the leash, 2 partner
// dropped, 3 out of sync, 4 report sent, 5 the partner panel at 60% health, 6 the panel's Hulk (the host) down.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include "rm_pass.h"

using namespace hulk::pddi;

extern "C" void hulk_gfx_sink_overlay_slot(unsigned slot, const void* bgra, unsigned w, unsigned h, int x, int y,
                                           unsigned version);
extern "C" const uint8_t* hulk_app_glyph5x7(char c);     // photo.cpp

namespace {

using Clock = std::chrono::steady_clock;
enum : uint32_t { F_WAIT = 1, F_LEASH = 2 };            // the persistent messages (hulk_status_flags)
enum : uint32_t { C_WARN = 0xFFFFC83Cu, C_BAD = 0xFFFF5040u, C_OK = 0xFF60E070u, C_INFO = 0xFFD0D8E0u };

struct Note {
    std::string text;
    uint32_t colour;
    Clock::time_point until;
};
std::mutex s_mu;
std::vector<Note> s_notes;                // the timed messages, newest last
std::atomic<uint32_t> s_flags{0};
std::atomic<uint32_t> s_vitals{0}, s_hp{0}, s_max{0};   // the partner (the host's Hulk: bit 0 valid, 1 down); health, maximum as float bits
std::atomic<uint32_t> s_gen{0};           // bumped when a timed message is added

struct Img {
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    void make(int nw, int nh) { w = nw, h = nh, px.assign((size_t)w * h, 0); }
    void rect(int x0, int y0, int x1, int y1, uint32_t argb)
    {
        for (int y = std::max(0, y0); y < std::min(h, y1); y++)
            for (int x = std::max(0, x0); x < std::min(w, x1); x++)
                px[(size_t)y * w + x] = argb;
    }
    // the text from (x, y), K pixels to a font pixel; 6 columns a character
    void text(int x, int y, int k, const std::string& s, uint32_t argb)
    {
        for (char c : s) {
            const uint8_t* g = hulk_app_glyph5x7(c);
            if (g)
                for (int r = 0; r < 7; r++)
                    for (int b = 0; b < 5; b++)
                        if (g[r] >> (4 - b) & 1)
                            rect(x + b * k, y + r * k, x + (b + 1) * k, y + (r + 1) * k, argb);
            x += 6 * k;
        }
    }
};
int textW(const std::string& s, int k) { return (int)s.size() * 6 * k - k; }

class StatusPass final : public rm::Pass {
  public:
    const char* name() const override { return "status overlay"; }
    int order() const override { return 2004; }
    void postScene(const rm::Scene&, uint16_t&) override
    {
        const SinkPresent* p = rm::currentPresent();
        if (!p || p->w <= 0 || p->h <= 0 || p->w > 8192 || p->h > 8192)
            return;
        static const uint32_t forced = getenv("HULK_STATUS_SHOW") ? (uint32_t)atoi(getenv("HULK_STATUS_SHOW")) : 0;
        auto now = Clock::now();
        // what to say now: the persistent ones first, then the timed messages still on
        std::vector<Note> lines;
        uint32_t fl = s_flags.load() | (forced & 3);
        if (fl & F_WAIT) lines.push_back({"Waiting for host", C_INFO, {}});
        if (fl & F_LEASH) lines.push_back({"Too far from the host - move closer", C_WARN, {}});
        {
            std::lock_guard<std::mutex> lk(s_mu);
            s_notes.erase(std::remove_if(s_notes.begin(), s_notes.end(), [&](const Note& n) { return n.until <= now; }),
                          s_notes.end());
            for (const Note& n : s_notes) lines.push_back(n);
        }
        if (forced & 4) lines.push_back({"Partner dropped", C_BAD, {}});
        if (forced & 8) lines.push_back({"Out of sync - rejoin to resync", C_BAD, {}});
        if (forced & 16) lines.push_back({"report sent: a1b2c3d4", C_OK, {}});
        std::string key;
        for (const Note& n : lines) key += n.text + "|";
        char geo[64];
        snprintf(geo, sizeof geo, "%d,%d,%d,%d", p->x, p->y, p->w, p->h);
        std::string gs = geo;
        key += gs;
        if (key != m_key) {
            m_key = key;
            if (lines.empty())
                hulk_gfx_sink_overlay_slot(4, nullptr, 0, 0, 0, 0, ++m_version);
            else
                banner(*p, lines);
        }
        // the partner panel
        uint32_t v = s_vitals.load();
        float hp = 0, mx = 0;
        uint32_t hb = s_hp.load(), mb = s_max.load();
        memcpy(&hp, &hb, 4), memcpy(&mx, &mb, 4);
        if (forced & 96) v = 1 | (forced & 64 ? 2u : 0u), hp = forced & 64 ? 0.0f : 60.0f, mx = 100.0f;
        int pct = mx > 1.0f ? (int)std::min(100.0f, std::max(0.0f, hp / mx * 100.0f) + 0.5f) : 0;
        if (!(v & 1))
            pct = -1;
        uint32_t pkey = (uint32_t)(pct + 1) | (v & 2) << 8;
        if (pkey != m_pkey || m_pgeo != gs) {
            m_pkey = pkey, m_pgeo = gs;
            if (pct < 0) hulk_gfx_sink_overlay_slot(5, nullptr, 0, 0, 0, 0, ++m_pversion);
            else panel(*p, pct, (v & 2) != 0);
        }
    }

  private:
    void banner(const SinkPresent& p, const std::vector<Note>& lines)
    {
        int k = std::max(2, p.h / 300), pad = 3 * k, lh = 7 * k + 2 * pad + k;
        int w = 0;
        for (const Note& n : lines) w = std::max(w, textW(n.text, k));
        w += 2 * pad + 3 * k;
        int h = (int)lines.size() * lh - k;
        m_img.make(w, h);
        for (size_t i = 0; i < lines.size(); i++) {
            int y = (int)i * lh;
            m_img.rect(0, y, w, y + lh - k, 0xC0101418u);
            m_img.rect(0, y, 3 * k, y + lh - k, lines[i].colour);
            m_img.text(3 * k + pad, y + pad, k, lines[i].text, lines[i].colour);
        }
        hulk_gfx_sink_overlay_slot(4, m_img.px.data(), (unsigned)w, (unsigned)h, p.x + (p.w - w) / 2, p.y + p.h / 40,
                                   ++m_version);
    }
    void panel(const SinkPresent& p, int pct, bool down)
    {
        int k = std::max(2, p.h / 300), pad = 3 * k, barW = 40 * k, barH = 5 * k;
        std::string label = down ? "HOST - DOWN" : "HOST";
        int w = std::max(barW, textW(label, k)) + 2 * pad, h = pad + 7 * k + 2 * k + barH + pad;
        m_pimg.make(w, h);
        m_pimg.rect(0, 0, w, h, 0xC0101418u);
        m_pimg.text(pad, pad, k, label, down ? C_BAD : C_INFO);
        int bx = pad, by = pad + 9 * k;
        m_pimg.rect(bx - k, by - k, bx + barW + k, by + barH + k, 0xFF000000u);
        m_pimg.rect(bx, by, bx + barW, by + barH, 0xFF303840u);
        uint32_t c = pct > 50 ? C_OK : pct > 25 ? C_WARN : C_BAD;
        m_pimg.rect(bx, by, bx + barW * pct / 100, by + barH, c);
        hulk_gfx_sink_overlay_slot(5, m_pimg.px.data(), (unsigned)w, (unsigned)h, p.x + p.w / 40,
                                   p.y + p.h - h - p.h / 24, ++m_pversion);
    }
    Img m_img, m_pimg;
    std::string m_key, m_pgeo;
    uint32_t m_pkey = 0xffffffffu;
    unsigned m_version = 0, m_pversion = 0;
};
HULK_RM_REGISTER_PASS(StatusPass);

}  // namespace

// a timed message (any thread): shown for MS milliseconds, the same text not twice at once
extern "C" void hulk_status_notice(const char* text, int ms)
{
    if (!text || !*text)
        return;
    uint32_t c = strstr(text, "sent") || strstr(text, "back in sync") ? C_OK : strstr(text, "dropped") || strstr(text, "sync") ||
                 strstr(text, "left") || strstr(text, "not sent") ? C_BAD : C_INFO;
    std::lock_guard<std::mutex> lk(s_mu);
    auto until = Clock::now() + std::chrono::milliseconds(ms);
    for (Note& n : s_notes)
        if (n.text == text) {
            n.until = until;
            return;
        }
    if (s_notes.size() >= 3)
        s_notes.erase(s_notes.begin());
    s_notes.push_back({text, c, until});
    s_gen++;
}
// the persistent messages: bit 0 waiting for the host, bit 1 the leash is drawing this guest back
extern "C" void hulk_status_flags(uint32_t flags) { s_flags = flags; }
// a guest's partner panel: the host's Hulk (bit 0 valid, bit 1 down; the module's notes of the frame, netplay.cpp)
extern "C" void hulk_status_vitals(uint32_t w, float hp, float mx)
{
    uint32_t a, b;
    memcpy(&a, &hp, 4), memcpy(&b, &mx, 4);
    s_hp = a, s_max = b, s_vitals = w;
}
