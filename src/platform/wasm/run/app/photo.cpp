// Photo Mode's runner side (wcam1, docs/photo-mode.md; the module's side, the camera and the controls, is
// gfx/camera.c). The module hands its state over at each present as four words (gfx_quality what 0x130..0x133, app.cpp;
// not rm::Quality rows): on / help shown / the pause menu's hint / the chosen setting / the photo count, then the
// settings. Here:
//   - the help: two lines at the bottom of the picture (the controls, then the settings with the chosen one marked) in
//     the sink's fourth overlay slot (bgfx_sink.cpp hulk_gfx_sink_overlay_slot 3; 0 the movie ring and pad banner, 1 the
//     performance overlay, 2 the menus' arrows), a 5x7 pixel font scaled to the window; while the pause menu is up
//     (photo mode off) a one-line hint at the top right says how to start it;
//   - the lens: rm::photoLens for lens.cpp (depth of field at the chosen focus and blur, exposure, filter, vignette,
//     grain);
//   - the photo: when the count goes up, a screenshot of the presented frame (bgfx's, at the window's size) with every
//     overlay hidden for that frame (hulk_gfx_sink_overlays_hidden), cropped to the present's rectangle and written as a
//     PNG (SDL_SavePNG, on a thread of its own) to <app dir>/photos/hulk-YYYYMMDD-HHMMSS.png; the help says where.
// Output only: nothing here reads or writes the module's memory. HULK_PHOTO_DIR=DIR writes the photos there instead
// (else HULK_GFX_SHOT_DIR when set: a test's shots).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "rm_pass.h"

using namespace hulk::pddi;

extern "C" void hulk_gfx_sink_overlay_slot(unsigned slot, const void* bgra, unsigned w, unsigned h, int x, int y,
                                           unsigned version);
extern "C" void hulk_gfx_sink_overlays_hidden(unsigned hidden);
extern "C" void hulk_gfx_sink_request_screenshot(const char* path);
extern "C" const char* hulk_app_default_dir(void);      // start.cpp

namespace {

std::atomic<uint32_t> s_coopMenu;   // the guest's co-op menu (coopmenu.cpp, wcoopmenu1): bit 0 open, 1 Leave Game chosen, 2 confirming
uint32_t s_w[4];                // the module's words (camera.c hulk_wasm_photo_present)
int s_px, s_py, s_pw, s_ph;     // the present's rectangle when the last photo was asked for

// 5x7 glyphs: seven rows of five bits (bit 4 the left column)
struct Glyph { char c; uint8_t r[7]; };
const Glyph kFont[] = {
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}}, {'C', {14, 17, 16, 16, 16, 17, 14}},
    {'D', {30, 17, 17, 17, 17, 17, 30}}, {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
    {'G', {14, 17, 16, 23, 17, 17, 15}}, {'H', {17, 17, 17, 31, 17, 17, 17}}, {'I', {14, 4, 4, 4, 4, 4, 14}},
    {'J', {7, 2, 2, 2, 2, 18, 12}},      {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 17, 25, 21, 19, 17, 17}}, {'O', {14, 17, 17, 17, 17, 17, 14}},
    {'P', {30, 17, 17, 30, 16, 16, 16}}, {'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'S', {15, 16, 16, 14, 1, 1, 30}},   {'T', {31, 4, 4, 4, 4, 4, 4}},       {'U', {17, 17, 17, 17, 17, 17, 14}},
    {'V', {17, 17, 17, 17, 17, 10, 4}},  {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
    {'Y', {17, 17, 10, 4, 4, 4, 4}},     {'Z', {31, 1, 2, 4, 8, 16, 31}},     {'0', {14, 17, 19, 21, 25, 17, 14}},
    {'1', {4, 12, 4, 4, 4, 4, 14}},      {'2', {14, 17, 1, 2, 4, 8, 31}},     {'3', {31, 2, 4, 2, 1, 17, 14}},
    {'4', {2, 6, 10, 18, 31, 2, 2}},     {'5', {31, 16, 30, 1, 1, 17, 14}},   {'6', {6, 8, 16, 30, 17, 17, 14}},
    {'7', {31, 1, 2, 4, 8, 8, 8}},       {'8', {14, 17, 17, 14, 17, 17, 14}}, {'9', {14, 17, 17, 15, 1, 2, 12}},
    {':', {0, 12, 12, 0, 12, 12, 0}},    {'.', {0, 0, 0, 0, 0, 12, 12}},      {'/', {0, 1, 2, 4, 8, 16, 0}},
    {'-', {0, 0, 0, 31, 0, 0, 0}},       {'+', {0, 4, 4, 31, 4, 4, 0}},       {'<', {2, 4, 8, 16, 8, 4, 2}},
    {'>', {8, 4, 2, 1, 2, 4, 8}},        {'(', {2, 4, 8, 8, 8, 4, 2}},        {')', {8, 4, 2, 2, 2, 4, 8}},
    {'%', {24, 25, 2, 4, 8, 19, 3}},     {',', {0, 0, 0, 0, 12, 4, 8}},       {'&', {12, 18, 20, 8, 21, 18, 13}},
    {'=', {0, 0, 31, 0, 31, 0, 0}},      {'|', {4, 4, 4, 4, 4, 4, 4}},        {'_', {0, 0, 0, 0, 0, 0, 31}},
};
const uint8_t* glyph(char c)
{
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 32);
    for (const Glyph& g : kFont)
        if (g.c == c)
            return g.r;
    return nullptr;
}

// a line of text: runs of (text, colour)
struct Run { std::string text; uint32_t argb; };
const uint32_t kWhite = 0xffeeeee6u, kGrey = 0xffa8a8a0u, kYellow = 0xffffd23cu, kGreen = 0xff8cf08cu;

int lineWidth(const std::vector<Run>& l)
{
    int n = 0;
    for (const Run& r : l)
        n += (int)r.text.size();
    return n * 6 - 1;
}

const char* kFilters[] = {"NONE", "BLACK & WHITE", "SEPIA", "WARM", "COOL", "VIVID", "NOIR"};
const float kFocus[] = {0, 1, 1.5f, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 100};    // (camera.c's k_focus)

int focusIndex() { return (int)(s_w[1] >> 16 & 0xff); }
int blur() { return (int)(s_w[1] >> 24 & 0xff); }
int exposureSteps() { return (int)(s_w[2] & 0xff) - 64; }        // quarter stops
int filterId() { return (int)(s_w[2] >> 8 & 0xff); }
int vignette() { return (int)(s_w[2] >> 16 & 0xff); }
int grain() { return (int)(s_w[2] >> 24 & 0xff); }

std::string appDir()
{
    const char* a = getenv("HULK_APP_DIR");
    if (a && *a)
        return a;
    const char* d = hulk_app_default_dir();
    return d ? d : "";
}
std::string photoDir()
{
    const char* d = getenv("HULK_PHOTO_DIR");
    if (d && *d)
        return d;
    d = getenv("HULK_GFX_SHOT_DIR");        // (a test's shot run: the photos beside its shots)
    if (d && *d)
        return d;
    std::string a = appDir();
    return a.empty() ? "photos" : a + "/photos";
}

class PhotoPass final : public rm::Pass {
  public:
    const char* name() const override { return "photo"; }
    int order() const override { return 2002; }      // (after the menus' arrows: drawn in slot order anyway)
    void postScene(const rm::Scene&, uint16_t&) override
    {
        const SinkPresent* p = rm::currentPresent();
        uint32_t st = s_w[0];
        bool on = st & 1, help = st >> 1 & 1, hint = st >> 2 & 1;
        unsigned shots = st >> 8 & 0xff;
        if (m_hideFrames > 0 && --m_hideFrames == 0)
            hulk_gfx_sink_overlays_hidden(0);
        if (on && shots != m_shots && p && p->w > 0 && p->h > 0)
            take(*p);
        if (!on)
            m_shots = shots;
        if (!p || p->w <= 0 || p->h <= 0) {
            show(nullptr);
            return;
        }
        std::vector<std::vector<Run>> lines;
        bool top = false, centre = false;
        static const uint32_t forced = getenv("HULK_COOPMENU_SHOW") ? (uint32_t)atoi(getenv("HULK_COOPMENU_SHOW")) : 0;
        uint32_t menu = s_coopMenu.load() | forced;
        if (menu & 1) {             // (a guest's co-op menu: photo mode is never on in a session, so the slot is free)
            centre = true;
            if (menu & 4) {
                lines.push_back({{"LEAVE THE GAME?", kYellow}});
                lines.push_back({});
                lines.push_back({{"A: LEAVE   B: STAY", kWhite}});
            } else {
                lines.push_back({{"CO-OP GAME", kYellow}});
                lines.push_back({});
                lines.push_back({{menu & 2 ? "RESUME" : "<RESUME>", menu & 2 ? kGrey : kYellow}});
                lines.push_back({{menu & 2 ? "<LEAVE GAME>" : "LEAVE GAME", menu & 2 ? kYellow : kGrey}});
                lines.push_back({});
                lines.push_back({{"D-PAD: CHOOSE   A: SELECT   B: BACK", kWhite}});
                lines.push_back({{"THE HOST CONTROLS THE GAME MENUS", kGrey}});
            }
        } else if (on && help) {
            lines.push_back({{"PHOTO MODE   ", kYellow},
                             {"L STICK MOVE  R STICK LOOK  LT/RT DOWN/UP  LB/RB SLOW/FAST", kWhite}});
            lines.push_back({{"D-PAD CHOOSE/CHANGE  A TAKE PHOTO  X RESET CAMERA  Y HIDE HELP  B BACK", kWhite}});
            lines.push_back(settingsLine((int)(st >> 4 & 0xf)));
        }
        if (on && m_savedFor > 0) {
            m_savedFor--;
            lines.push_back({{m_saved, kGreen}});
        }
        if (!on && hint) {
            lines.push_back({{"R3 (CLICK RIGHT STICK): PHOTO MODE", kWhite}});
            top = true;
        }
        if (lines.empty()) {
            show(nullptr);
            return;
        }
        draw(lines, *p, top, centre);
    }

  private:
    std::vector<Run> settingsLine(int row)
    {
        char b[8][48];
        snprintf(b[0], sizeof b[0], "FOV %u", (unsigned)(s_w[1] & 0xff));
        snprintf(b[1], sizeof b[1], "ROLL %d", (int)(s_w[1] >> 8 & 0xff) - 64);
        int fi = focusIndex();
        if (fi <= 0 || fi >= (int)(sizeof kFocus / sizeof kFocus[0]))
            snprintf(b[2], sizeof b[2], "FOCUS AUTO");
        else
            snprintf(b[2], sizeof b[2], "FOCUS %g", (double)kFocus[fi]);
        if (blur())
            snprintf(b[3], sizeof b[3], "BLUR %d", blur());
        else
            snprintf(b[3], sizeof b[3], "BLUR OFF");
        int e = exposureSteps();
        snprintf(b[4], sizeof b[4], "EXPOSURE %s%d.%02d", e < 0 ? "-" : "+", abs(e) / 4, abs(e) % 4 * 25);
        int f = filterId();
        snprintf(b[5], sizeof b[5], "FILTER %s", kFilters[f >= 0 && f < 7 ? f : 0]);
        static const char* vg[3] = {"OFF", "LOW", "HIGH"};
        snprintf(b[6], sizeof b[6], "VIGNETTE %s", vg[vignette() < 3 ? vignette() : 0]);
        snprintf(b[7], sizeof b[7], "GRAIN %s", grain() ? "ON" : "OFF");
        std::vector<Run> l;
        for (int i = 0; i < 8; i++) {
            if (i)
                l.push_back({"  ", kWhite});
            if (i == row)
                l.push_back({std::string("<") + b[i] + ">", kYellow});
            else
                l.push_back({b[i], kGrey});
        }
        return l;
    }

    void draw(const std::vector<std::vector<Run>>& lines, const SinkPresent& p, bool top, bool centre = false)
    {
        int widest = 0;
        for (const auto& l : lines)
            widest = std::max(widest, lineWidth(l));
        // a font pixel: as many window pixels as fit the widest line in 96% of the picture, at most 3
        int k = 1;
        while (k < 3 && (widest + 8) * (k + 1) <= p.w * 96 / 100 && p.h >= 400 * (k + 1))
            k++;
        int pad = 3 * k, lh = 10 * k;
        int w = (widest + 4) * k + 2 * pad, h = (int)lines.size() * lh + 2 * pad - 3 * k;
        if (w > p.w)
            w = p.w;
        if (w <= 0 || h <= 0 || h > 4096)
            return;
        uint32_t key = 0;
        for (const auto& l : lines)
            for (const Run& r : l)
                for (char c : r.text)
                    key = key * 131 + (uint8_t)c + r.argb;
        key ^= (uint32_t)(w * 7 + h * 13 + k + (top ? 1000 : 0) + (centre ? 2000 : 0));
        int x = p.x + (top ? p.w - w - 8 * k : (p.w - w) / 2), y = p.y + (top ? 8 * k : p.h - h - 6 * k);
        if (centre)
            y = p.y + (p.h - h) / 2;
        if (key == m_key && x == m_x && y == m_y && m_shownNow)
            return;
        m_key = key, m_x = x, m_y = y;
        m_buf.assign((size_t)w * h, 0xb0000000u);           // (a dark box, 70% opaque)
        for (size_t li = 0; li < lines.size(); li++) {
            int cx = (w - lineWidth(lines[li]) * k) / 2, cy = pad + (int)li * lh;
            if (cx < pad)
                cx = pad;
            for (const Run& r : lines[li])
                for (char c : r.text) {
                    const uint8_t* g = glyph(c);
                    for (int j = 0; g && j < 7; j++)
                        for (int i = 0; i < 5; i++) {
                            if (!(g[j] >> (4 - i) & 1))
                                continue;
                            for (int yy = 0; yy < k; yy++)
                                for (int xx = 0; xx < k; xx++) {
                                    int px = cx + i * k + xx, py = cy + j * k + yy;
                                    if (px >= 0 && px < w && py >= 0 && py < h)
                                        m_buf[(size_t)py * w + px] = r.argb;
                                }
                        }
                    cx += 6 * k;
                }
        }
        hulk_gfx_sink_overlay_slot(3, m_buf.data(), (unsigned)w, (unsigned)h, x, y, ++m_version);
        m_shownNow = true;
    }
    void show(const void*)
    {
        if (m_shownNow)
            hulk_gfx_sink_overlay_slot(3, nullptr, 0, 0, 0, 0, ++m_version);
        m_shownNow = false;
    }

    void take(const SinkPresent& p)
    {
        m_shots = s_w[0] >> 8 & 0xff;
        std::string dir = photoDir();
        mkdir(dir.c_str(), 0755);
        time_t t = time(nullptr);
        struct tm tm;
        localtime_r(&t, &tm);
        char name[64];
        strftime(name, sizeof name, "hulk-%Y%m%d-%H%M%S", &tm);
        std::string path = dir + "/" + name + ".png";
        for (int n = 2; n < 100; n++) {
            struct stat sb;
            if (stat(path.c_str(), &sb) != 0)
                break;
            path = dir + "/" + name + "-" + std::to_string(n) + ".png";
        }
        s_px = p.x, s_py = p.y, s_pw = p.w, s_ph = p.h;
        hulk_gfx_sink_overlays_hidden(1);
        m_hideFrames = 4;                   // (bgfx reads the back buffer back a frame or two after the request)
        hulk_gfx_sink_request_screenshot(path.c_str());
        std::string shown = path;
        size_t sl = shown.rfind('/');
        size_t sl2 = sl == std::string::npos || sl == 0 ? std::string::npos : shown.rfind('/', sl - 1);
        if (sl2 != std::string::npos)
            shown = shown.substr(sl2 + 1);
        m_saved = "SAVED " + shown;
        m_savedFor = 150;
        fprintf(stderr, "hulk-app: photo: %s\n", path.c_str());
    }

    std::vector<uint32_t> m_buf;
    uint32_t m_key = 0;
    int m_x = 0, m_y = 0, m_hideFrames = 0, m_savedFor = 0;
    unsigned m_version = 0, m_shots = 0;
    bool m_shownNow = false;
    std::string m_saved;
};
HULK_RM_REGISTER_PASS(PhotoPass);

}  // namespace

bool rm::photoActive() { return s_w[0] & 1; }
bool rm::photoLens(rm::PhotoLens& o)
{
    if (!(s_w[0] & 1))
        return false;
    float focus;
    memcpy(&focus, &s_w[3], 4);
    o.focus = focus > 0.3f && focus < 2000.0f ? focus : 0.0f;     // (0: the nearest subject in the frame's middle)
    o.aperture = blur() ? 0.6f * (float)blur() : 0.0f;
    o.exposure = exp2f((float)exposureSteps() * 0.25f);
    o.filter = filterId();
    o.vignette = vignette() * 1.4f;
    o.grain = grain() ? 1.0f : 0.0f;
    return true;
}

// the guest's co-op menu (coopmenu.cpp)
extern "C" void hulk_app_coopmenu_state(uint32_t state) { s_coopMenu = state; }

// camera.c's words (app.cpp, gfx_quality what 0x130 + i)
extern "C" void hulk_app_photo_word(uint32_t i, uint32_t v)
{
    if (i < 4)
        s_w[i] = v;
}

// a screenshot whose path ends in ".png" (app.cpp's screenshot callback): a photo, cropped to the present's rectangle
// and written on a thread of its own (rows top-down, B, G, R, A when bgra)
extern "C" int hulk_app_photo_write(const char* path, uint32_t w, uint32_t h, uint32_t pitch, uint32_t bgra,
                                    const void* data, uint32_t yflip)
{
    size_t n = strlen(path);
    if (n < 4 || strcmp(path + n - 4, ".png"))
        return 0;
    int x0 = s_px > 0 ? s_px : 0, y0 = s_py > 0 ? s_py : 0;
    int cw = s_pw > 0 ? s_pw : (int)w, ch = s_ph > 0 ? s_ph : (int)h;
    if (x0 + cw > (int)w)
        cw = (int)w - x0;
    if (y0 + ch > (int)h)
        ch = (int)h - y0;
    if (cw <= 0 || ch <= 0)
        x0 = y0 = 0, cw = (int)w, ch = (int)h;
    std::vector<uint8_t> px((size_t)cw * ch * 4);
    for (int y = 0; y < ch; y++) {
        uint32_t sy = (uint32_t)(y0 + y);
        const uint8_t* s = (const uint8_t*)data + (size_t)(yflip ? h - 1 - sy : sy) * pitch + (size_t)x0 * 4;
        uint8_t* d = &px[(size_t)y * cw * 4];
        for (int x = 0; x < cw; x++, s += 4, d += 4) {     // (as RGBA, opaque)
            d[0] = bgra ? s[2] : s[0], d[1] = s[1], d[2] = bgra ? s[0] : s[2], d[3] = 255;
        }
    }
    std::string p(path);
    std::thread([p, px = std::move(px), cw, ch]() mutable {
        SDL_Surface* sf = SDL_CreateSurfaceFrom(cw, ch, SDL_PIXELFORMAT_RGBA32, px.data(), cw * 4);
        bool ok = sf && SDL_SavePNG(sf, p.c_str());
        fprintf(stderr, "hulk-app: photo %s %dx%d%s\n", p.c_str(), cw, ch, ok ? "" : ": not written");
        if (sf)
            SDL_DestroySurface(sf);
    }).detach();
    return 1;
}
