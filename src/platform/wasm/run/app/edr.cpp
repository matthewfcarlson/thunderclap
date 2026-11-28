// HDR output (wedr1, D255; docs/hdr-shadows.md "HDR output"; Video Options > HDR Output: Off (SDR), On (EDR), Auto).
// On a Mac screen with extended dynamic range (Liquid Retina XDR, Pro Display XDR, HDR external monitors) the window
// shows light above SDR white: the tone map's highlights (explosions, lamps, sun glints, orbs, fire, the lens flare)
// go past paper white up to the screen's headroom, while paper white, the HUD and the menus stay where they are.
//
//  - The back buffer: half floats (bgfx_sink.cpp hulk_gfx_sink_back_buffer_edr). With BGFX_CAPS_HDR10 (the main
//    screen had headroom when bgfx started) bgfx's HDR10 swap chain flag makes the CAMetalLayer RGBA16Float with
//    wantsExtendedDynamicRangeContent in extended linear sRGB itself; without it bgfx drops the flag and its Metal
//    renderer remakes the swap chain only for a new size, so the sink makes it a pixel narrower for one frame and this
//    pass sets the layer's extended range. Either way this pass sets the layer's colour space to extended linear Display
//    P3 at each frame where it holds another (the SDR back buffer is not colour matched, so on the Macs' P3 panels the
//    game's colours showed with P3 primaries: P3 keeps that look; HULK_EDR_SPACE=srgb takes extended linear sRGB).
//    1.0 there is SDR white at the screen's current brightness (paper white). No bgfx patch.
//  - The present: the sink's present quad and its overlays draw with fs_rm_edrout.sc (the sRGB curve into linear light,
//    extended past 1), so 0..1 looks as it did and only values above 1 use the headroom.
//  - The picture: hdr.cpp's tone map writes the SDR picture as before and, beside it, a gain map (fs_rm_edrgain.sc:
//    the EDR curve over the SDR curve, 1 below the knee); hud.cpp keeps the frame's tail (the HUD, menus, subtitles),
//    multiplies the finished frame under it by the gain at the present (fs_rm_edrcomp.sc) and draws the tail over it at
//    SDR values. The game's own effects, bloom, fader and the lens effects all run on the SDR picture as before, so
//    the colour grade's curves never see values above 1: the gain carries the highlights past them, and a fade or a
//    colour pass dims them with the rest.
//  - The headroom: NSScreen's maximumExtendedDynamicRangeColorComponentValue for the window's screen each frame (it
//    follows the brightness; up to HULK_EDR_MAX, 8 by default), Auto turning on where
//    maximumPotentialExtendedDynamicRangeColorComponentValue is above 1 (looked at every 60 frames, so moving the window
//    to an SDR screen turns it off). Needs HDR on (the half-float scene) and Metal; elsewhere the row does nothing.
//
// Knobs: HULK_EDR_HEADROOM=N (a simulated screen: headroom N whatever the screen says, Auto on; the queue's Macs have
// no HDR screen), HULK_EDR_MAX=N, HULK_EDR_TEST=1 (the gain is the peak everywhere: whatever stays at SDR white is the
// tail), HULK_EDR_SPACE=srgb, HULK_EDR_LOG=1. A screenshot of the EDR back buffer (HULK_GFX_SHOT_GAME) writes the float
// frame as <shot>.exr (linear, half floats) beside an SDR .tga of it (clipped at 1), and logs its peak.
// Output only: nothing here reads or writes the module's memory.
#include "edr.h"

#include <initializer_list>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bgfx/bgfx.h>

#include "rm_pass.h"
#include "rm_post.h"

#if defined(__APPLE__)
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

extern "C" uint32_t hulk_gfx_sink_back_buffer_edr(uint32_t on);
extern "C" void hulk_gfx_sink_back_buffer_tick();
extern "C" void hulk_gfx_sink_present_program(uint32_t program);
extern "C" uint32_t hulk_gfx_sink_scene_hdr();
extern "C" void hulk_gfx_set_float_shot(void (*fn)(const char*, uint32_t, uint32_t, uint32_t, const void*, uint32_t));
extern "C" void hulk_app_write_shot(const char* path, uint32_t w, uint32_t h, uint32_t pitch, uint32_t bgra,
                                    const void* data, uint32_t yflip);
extern "C" void* hulk_app_window();
extern "C" int hulk_platform_native_handles(void* window, void** nwh, void** ndt, int* wayland);

namespace {

bool s_active = false;
bool s_test = false;
float s_peak = 1.0f, s_headroom = 1.0f;
uint16_t s_gain = rm::kNoHandle;
bool s_p3 = true;

float envf(const char* n, float d)
{
    const char* e = getenv(n);
    return e && *e ? (float)atof(e) : d;
}
int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_EDR_LOG") && atoi(getenv("HULK_EDR_LOG")) > 0;
    return on;
}

// linear light -> the sRGB curve, extended past 1 (fs_rm_edrout.sc's inverse)
float encode(float l)
{
    if (l <= 0.0f)
        return 0.0f;
    return l <= 0.0031308f ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
}

float halfToFloat(uint16_t h)
{
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, f;
    if (e == 0) {
        if (!m)
            f = s;
        else {
            e = 127 - 15 + 1;
            while (!(m & 1024))
                m <<= 1, e--;
            f = s | (e << 23) | ((m & 1023) << 13);
        }
    } else if (e == 31)
        f = s | 0x7f800000u | (m << 13);
    else
        f = s | ((e + 127 - 15) << 23) | (m << 13);
    float r;
    memcpy(&r, &f, 4);
    return r;
}

// ---- the screen (macOS: NSWindow -> NSScreen, contentView -> CAMetalLayer)
#if defined(__APPLE__)
typedef void* objp;
objp msg(objp o, const char* s) { return ((objp(*)(objp, SEL))objc_msgSend)(o, sel_registerName(s)); }
bool responds(objp o, const char* s)
{
    return o && ((signed char (*)(objp, SEL, SEL))objc_msgSend)(o, sel_registerName("respondsToSelector:"),
                                                                 sel_registerName(s)) != 0;
}
objp nsWindow()
{
    void* w = hulk_app_window();
    void *nwh = nullptr, *ndt = nullptr;
    int wl = 0;
    return w && hulk_platform_native_handles(w, &nwh, &ndt, &wl) ? (objp)nwh : nullptr;
}
double screenValue(const char* sel)
{
    objp win = nsWindow();
    objp scr = win && responds(win, "screen") ? msg(win, "screen") : nullptr;
    if (!scr)
        scr = msg((objp)objc_getClass("NSScreen"), "mainScreen");
    if (!responds(scr, sel))
        return 1.0;
    return ((double (*)(objp, SEL))objc_msgSend)(scr, sel_registerName(sel));
}
objp metalLayer()
{
    objp win = nsWindow();
    objp view = win ? msg(win, "contentView") : nullptr;
    objp layer = view ? msg(view, "layer") : nullptr;
    Class mc = objc_getClass("CAMetalLayer");
    if (!layer || !mc ||
        !((signed char (*)(objp, SEL, Class))objc_msgSend)(layer, sel_registerName("isKindOfClass:"), mc))
        return nullptr;
    return layer;
}
void layerSetBool(objp layer, const char* sel, bool v)
{
    ((void (*)(objp, SEL, signed char))objc_msgSend)(layer, sel_registerName(sel), v ? 1 : 0);
}
// EDR off: the layer as bgfx makes it without HDR10 (no colour space, no extended range)
void layerSdr()
{
    objp layer = metalLayer();
    if (!layer)
        return;
    if (responds(layer, "setWantsExtendedDynamicRangeContent:"))
        layerSetBool(layer, "setWantsExtendedDynamicRangeContent:", false);
    ((void (*)(objp, SEL, void*))objc_msgSend)(layer, sel_registerName("setColorspace:"), nullptr);
}
// the layer EDR (wantsExtendedDynamicRangeContent: bgfx sets it only with BGFX_CAPS_HDR10) in extended linear Display
// P3, or sRGB (bgfx sets extended linear sRGB at each swap chain resize when it has the cap)
void layerColourSpace(bool p3)
{
    typedef void* (*Create)(const void*);
    typedef unsigned char (*Equal)(const void*, const void*);
    static void* want;
    static Equal equal;
    static bool tried;
    if (!tried) {
        tried = true;
        Create create = (Create)dlsym(RTLD_DEFAULT, "CGColorSpaceCreateWithName");
        void** name = (void**)dlsym(RTLD_DEFAULT, p3 ? "kCGColorSpaceExtendedLinearDisplayP3"
                                                     : "kCGColorSpaceExtendedLinearSRGB");
        equal = (Equal)dlsym(RTLD_DEFAULT, "CFEqual");
        if (create && name && *name && equal)
            want = create(*name);
        if (!want)
            fprintf(stderr, "hulk-app: EDR: no extended linear colour space\n");
    }
    objp layer = metalLayer();
    if (!want || !layer || !responds(layer, "colorspace"))
        return;
    if (responds(layer, "wantsExtendedDynamicRangeContent") &&
        !((signed char (*)(objp, SEL))objc_msgSend)(layer, sel_registerName("wantsExtendedDynamicRangeContent")))
        layerSetBool(layer, "setWantsExtendedDynamicRangeContent:", true);
    objp cur = msg(layer, "colorspace");
    if (cur && equal(cur, want))
        return;
    ((void (*)(objp, SEL, void*))objc_msgSend)(layer, sel_registerName("setColorspace:"), want);
    if (logOn())
        fprintf(stderr, "hulk-app: EDR: layer colour space set (extended linear %s)\n", p3 ? "Display P3" : "sRGB");
}
#else
double screenValue(const char*) { return 1.0; }
void layerColourSpace(bool) {}
void layerSdr() {}
#endif

// ---- the float frame of a screenshot (bgfx_bridge.cpp hands it here while the back buffer is half floats)
void putU32(FILE* f, uint32_t v) { fwrite(&v, 4, 1, f); }
void putAttr(FILE* f, const char* name, const char* type, const void* data, uint32_t size)
{
    fwrite(name, strlen(name) + 1, 1, f);
    fwrite(type, strlen(type) + 1, 1, f);
    putU32(f, size);
    fwrite(data, size, 1, f);
}
// an OpenEXR scanline file, no compression, half B, G, R (linear light; the chromaticities of the layer's space)
bool writeExr(const char* path, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t* px, bool yflip)
{
    FILE* f = fopen(path, "wb");
    if (!f)
        return false;
    putU32(f, 20000630u);
    putU32(f, 2u);
    uint8_t ch[64], *c = ch;
    for (const char n : {'B', 'G', 'R'}) {
        *c++ = (uint8_t)n, *c++ = 0;
        int32_t v[4] = {1, 0, 1, 1};              // HALF; pLinear + 3 reserved (0); x, y sampling
        memcpy(c, &v[0], 4), c += 4;
        memset(c, 0, 4), c += 4;
        memcpy(c, &v[2], 8), c += 8;
    }
    *c++ = 0;
    putAttr(f, "channels", "chlist", ch, (uint32_t)(c - ch));
    if (s_p3) {
        const float chroma[8] = {0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f, 0.3127f, 0.3290f};
        putAttr(f, "chromaticities", "chromaticities", chroma, sizeof chroma);
    }
    uint8_t comp = 0;
    putAttr(f, "compression", "compression", &comp, 1);
    int32_t box[4] = {0, 0, (int32_t)w - 1, (int32_t)h - 1};
    putAttr(f, "dataWindow", "box2i", box, 16);
    putAttr(f, "displayWindow", "box2i", box, 16);
    uint8_t order = 0;
    putAttr(f, "lineOrder", "lineOrder", &order, 1);
    float one = 1.0f, centre[2] = {0, 0};
    putAttr(f, "pixelAspectRatio", "float", &one, 4);
    putAttr(f, "screenWindowCenter", "v2f", centre, 8);
    putAttr(f, "screenWindowWidth", "float", &one, 4);
    fputc(0, f);
    uint32_t line = w * 2 * 3;
    uint64_t at = (uint64_t)ftell(f) + 8ull * h;
    for (uint32_t y = 0; y < h; y++, at += 8 + line)
        fwrite(&at, 8, 1, f);
    uint16_t* row = (uint16_t*)malloc(line);
    for (uint32_t y = 0; y < h; y++) {
        const uint16_t* p = (const uint16_t*)(px + (size_t)(yflip ? h - 1 - y : y) * pitch);
        for (uint32_t x = 0; x < w; x++) {
            row[x] = p[x * 4 + 2];                  // (channels alphabetically: B, G, R)
            row[w + x] = p[x * 4 + 1];
            row[2 * w + x] = p[x * 4 + 0];
        }
        int32_t yy = (int32_t)y;
        fwrite(&yy, 4, 1, f);
        putU32(f, line);
        fwrite(row, line, 1, f);
    }
    free(row);
    fclose(f);
    return true;
}

void floatShot(const char* path, uint32_t w, uint32_t h, uint32_t pitch, const void* data, uint32_t yflip)
{
    const uint8_t* px = (const uint8_t*)data;
    // the float frame
    char exr[1100];
    snprintf(exr, sizeof exr, "%s", path);
    char* dot = strrchr(exr, '.');
    if (dot && !strchr(dot, '/'))
        *dot = 0;
    strncat(exr, ".exr", sizeof exr - strlen(exr) - 1);
    writeExr(exr, w, h, pitch, px, yflip != 0);
    // the SDR picture of it (the sRGB curve, clipped at SDR white) for the shot tools, and the frame's peak
    uint8_t* rgba = (uint8_t*)malloc((size_t)w * h * 4);
    float peak = 0.0f;
    uint64_t over = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint16_t* p = (const uint16_t*)(px + (size_t)y * pitch);
        uint8_t* o = rgba + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++, p += 4, o += 4) {
            float m = 0.0f;
            for (int k = 0; k < 3; k++) {
                float l = halfToFloat(p[k]);
                m = l > m ? l : m;
                float e = encode(l < 1.0f ? l : 1.0f);
                o[k] = (uint8_t)(e * 255.0f + 0.5f);
            }
            o[3] = 255;
            peak = m > peak ? m : peak;
            over += m > 1.0f + 1.0f / 512.0f;
        }
    }
    hulk_app_write_shot(path, w, h, w * 4, 0, rgba, yflip);
    free(rgba);
    fprintf(stderr, "hulk-app: edr shot %s: peak %.3f x SDR white (headroom %.2f), %.3f%% of pixels above white\n",
            exr, peak, s_headroom, 100.0 * (double)over / ((double)w * h));
}

class EdrPass final : public rm::Pass {
  public:
    const char* name() const override { return "edr"; }
    int order() const override { return 5; }
    void settingsChanged(const rm::Settings& s) override
    {
        m_mode = s[rm::kHdrOutput];
        m_hdr = s[rm::kHdr] != 0;
        m_look = 0;                                   // (look at the screen again)
    }
    void frame() override
    {
        s_gain = rm::kNoHandle;
        if (!m_init) {
            m_init = true;
            m_sim = envf("HULK_EDR_HEADROOM", 0.0f);
            m_max = envf("HULK_EDR_MAX", 8.0f);
            s_test = envf("HULK_EDR_TEST", 0.0f) > 0.0f;
            const char* sp = getenv("HULK_EDR_SPACE");
            s_p3 = !(sp && !strcmp(sp, "srgb"));
            hulk_gfx_set_float_shot(floatShot);
        }
        bool metal = bgfx::getRendererType() == bgfx::RendererType::Metal;
        if (m_look-- <= 0) {
            m_look = 60;
            m_potential = m_sim > 0.0f ? m_sim : metal ? (float)screenValue(
                "maximumPotentialExtendedDynamicRangeColorComponentValue") : 1.0f;
        }
        bool want = metal && m_hdr && hulk_gfx_sink_scene_hdr() &&
                    (m_mode == 1 || (m_mode == 2 && m_potential > 1.0f));
        uint16_t prog = want ? rm::program("vs_rm_quad", "fs_rm_edrout") : rm::kNoHandle;
        if (want && prog == rm::kNoHandle)
            want = false;
        hulk_gfx_sink_back_buffer_tick();
        if (want != s_active) {
            if (!want || hulk_gfx_sink_back_buffer_edr(1)) {
                if (!want) {
                    hulk_gfx_sink_back_buffer_edr(0);
                    layerSdr();
                }
                hulk_gfx_sink_present_program(want ? prog : 0xffffu);
                s_active = want;
                fprintf(stderr, "hulk-app: HDR output %s (screen headroom %.2f%s)\n", want ? "EDR" : "SDR",
                        m_potential, m_sim > 0.0f ? ", simulated" : "");
            } else if (!m_refused) {
                m_refused = true;
                fprintf(stderr, "hulk-app: HDR output: this renderer has no half-float back buffer (SDR kept)\n");
            }
        }
        if (!s_active) {
            s_peak = s_headroom = 1.0f;
            return;
        }
        float hr = m_sim > 0.0f ? m_sim : (float)screenValue("maximumExtendedDynamicRangeColorComponentValue");
        hr = hr < 1.0f ? 1.0f : hr > m_max ? m_max : hr;
        s_headroom = hr;
        s_peak = encode(hr);
        layerColourSpace(s_p3);
        if (logOn() && ++m_frames % 300 == 0)
            fprintf(stderr, "hulk-app: edr: headroom %.2f (peak %.3f encoded), potential %.2f\n", hr, s_peak,
                    m_potential);
    }

  private:
    int m_mode = 0, m_look = 0;
    bool m_hdr = false, m_init = false, m_refused = false;
    float m_sim = 0.0f, m_max = 8.0f, m_potential = 1.0f;
    unsigned m_frames = 0;
};
HULK_RM_REGISTER_PASS(EdrPass);

} // namespace

bool rm::edrActive() { return s_active; }
float rm::edrPeak() { return s_peak; }
bool rm::edrTest() { return s_test; }
void rm::edrSetGain(uint16_t texture) { s_gain = texture; }
uint16_t rm::edrGain() { return s_gain; }
