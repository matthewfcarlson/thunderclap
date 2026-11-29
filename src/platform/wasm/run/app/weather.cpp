// Weather (wrain1, D255 item 8, docs/weather.md; Video Options > Weather: Off (Original) / Occasional / Always Rain).
//
// The game has no weather: rain, wet streets and puddles are the runner's, picture only. Nothing here reads or writes
// the module's memory, and nothing of it is game state: a restore (rollback) or a display rate changes nothing.
//
// The model (frame(), once a presented frame, on the display clock interp_display_time()):
// - Where: the location's name, which gfx/weather.c reads in the module and sends at each present (gfx_quality what
//   0x10e: a 24-bit hash and a class). Open-sky locations (the city in every light, the outskirts, the church, the
//   crossroads, the dam, Banner's cabin) may rain; the desert, the proving ground and every interior or facility never
//   do, nor does the front end (no world).
// - When: Occasional splits the clock into 4-minute slots; a slot rains when a hash of (the session's seed, the
//   location, the slot) says so (about one in three), at its own strength. The seed is host-local, drawn at launch
//   (HULK_WEATHER_SEED pins it): two sessions see different weather, which is fine since none of it is game state.
//   Always Rain keeps every slot raining, its strength varying. The clouds come in before the rain (overcast ramps
//   over ~40 s), the rain ramps in and out over ~25 s.
// - Wetness builds while it rains (about 90 s of heavy rain to soak) and dries over ~4 minutes; the puddles follow,
//   slower to spread and slower to go. A new location starts in its slot's weather, already wet if it is raining.
// - Lightning: in heavy rain a rare, subtle flash (two pulses), from hashed one-second slots.
// HULK_WEATHER=RAIN:WET[:PUDDLES] forces the state (tests: `1:1` raining and soaked, `0:0.7` drying) wherever it may
// rain; HULK_WEATHER_ANY=1 lets it rain anywhere (the desert too); HULK_WEATHER_LOG=1 logs the location and state.
//
// The look (three runner passes' work):
// - ssr.cpp's G-buffer (built while it is wet, with Reflections Off too): wet rooms' ground reflects (more as it
//   soaks; puddles at full strength, smooth, rippled by the rain: shaders/rm_weather.sh), lit props and cars get a wet
//   sheen; a wet room's surfaces are marked for the wet look (class + 4).
// - The wet look (fs_rm_wet.sc), once the world pass's opaque draws are done (its first translucent, stencil or 2D
//   draw, or else the frame's first effect): the ground darker as it soaks, the puddles and their damp rims darker
//   still (their light is the reflection), walls a little; the overcast dims the picture and adds a grey cloud light,
//   most on the sky (its blue goes grey by day).
// - The rain (fs_rm_rain.sc), at the frame's first effect (after the reflections' composite, before HDR's tone map):
//   streaks on four cylinders around the camera, splashes on the ground near it, a faint mist, the lightning.
// - The sun goes behind the clouds: rm::weatherSun() scales the sun shadows' darkening (shadows.cpp) and the light
//   shafts (rays.cpp).
// HULK_WEATHER_AB=N: the passes off and on in turns of N presented frames, timed (the cost line).
#include "weather.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <bgfx/bgfx.h>

#include "interp.h"
#include "nightlights.h"
#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "ssr.h"

using namespace hulk::pddi;

extern "C" void hulk_gfx_sink_scene_handles(uint32_t* fb, uint32_t* colour, uint32_t* depth, uint32_t* samples);
extern "C" uint32_t hulk_gfx_sink_scene_hdr();

namespace {

int envInt(const char* name)
{
    const char* e = getenv(name);
    return e ? atoi(e) : 0;
}

uint32_t mix32(uint32_t x)
{
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
float unit(uint32_t x) { return (float)(mix32(x) >> 8) / 16777216.0f; }
float approach(float v, float target, float rate) { return v < target ? fminf(target, v + rate) : fmaxf(target, v - rate); }

class WeatherPass;
WeatherPass* s_pass;

class WeatherPass final : public rm::Pass {
  public:
    WeatherPass() { s_pass = this; }
    const char* name() const override { return "weather"; }
    // (the draw hook after the reflections' (7) G-buffer draws and before the light shafts (32); the effect hook after
    // the reflections' composite and before HDR's tone map (30))
    int order() const override { return 25; }
    void settingsChanged(const rm::Settings& s) override
    {
        int m = s[rm::kWeather];
        if (m != m_mode)
            fprintf(stderr, "hulk-app: weather %s\n", m == 0 ? "off" : m == 1 ? "occasional" : "always rain");
        m_mode = m;
        // HULK_WEATHER_LOOK=ground,walls,puddles,streaks,splashes,mist,cityShare,overcast (development tuning)
        if (const char* e = getenv("HULK_WEATHER_LOOK"))
            sscanf(e, "%f,%f,%f,%f,%f,%f,%f,%f", &m_kGround, &m_kWalls, &m_kPuddle, &m_kStreak, &m_kSplash, &m_kMist,
                   &m_kCity, &m_kOvercast);
    }
    bool midFrame() const override { return visible() && !m_abOff; }
    void draw(const DrawPacket& p) override
    {
        if (!midFrame() || m_wetDone || (p.viewMode != 0 && !m_opaque))
            return;
        if (!m_worldKnown) {
            float v[3][4], inv[3][3], P[16];
            if (!rm::frameCamera(v, inv, P))
                return;
            m_worldPass = rm::currentGamePass();
            m_worldKnown = true;
        }
        if (rm::currentGamePass() != m_worldPass)
            return;
        if (!p.state.blend && p.state.depthWrite && p.viewMode == 0 && !p.state.stencil) {
            m_opaque = true;
            return;
        }
        if (m_opaque && (p.viewMode != 0 || p.state.stencil || (p.state.blend && !p.state.depthWrite))) {
            runWet(-1);
            rm::lightingRebind(p);                       // (our submits took the per-pixel program's samplers)
        }
    }
    void copy(uint16_t pass, const SinkTarget&) override { effect(pass); }
    void fx(const FxPacket& p) override { effect(p.pass); }
    void frame() override
    {
        abCost();
        step();
        m_wetDone = m_rainDone = m_opaque = m_worldKnown = false;
    }

    // ---- the model
    const rm::Weather& state() const { return m_w; }
    bool wantsGbuffer() const { return visible() && !m_abOff; }        // (also the overcast's sky test)
    void location(uint32_t word)
    {
        if (word == m_loc)
            return;
        m_loc = word;
        m_newLocation = true;
        if (envInt("HULK_WEATHER_LOG") > 0)
            fprintf(stderr, "hulk-app: weather: location %06x class %u\n", word >> 8, word & 3);
    }

  private:
    bool eligible() const { return (m_loc & 3) == 2 || ((m_loc & 3) != 0 && envInt("HULK_WEATHER_ANY") > 0); }
    bool visible() const
    {
        return (m_mode || m_forced) && (m_w.rain > 0.001f || m_w.wet > 0.002f || m_w.overcast > 0.002f ||
                                        m_w.flash > 0.001f);
    }
    // the slot's rain (0: dry) for Occasional / Always Rain
    float slotRain(int64_t slot) const
    {
        uint32_t k = (uint32_t)slot * 0x9e3779b9u ^ m_seed ^ (m_loc >> 8) * 0x85ebca6bu;
        if (m_mode == 2)
            return 0.55f + 0.45f * unit(k + 1);
        return unit(k) < 0.34f ? 0.4f + 0.6f * unit(k + 1) : 0.0f;
    }
    void step()
    {
        if (!m_seeded) {
            const char* e = getenv("HULK_WEATHER_SEED");
            m_seed = e ? (uint32_t)strtoul(e, nullptr, 0) : mix32((uint32_t)time(nullptr) ^ 0x5eedu);
            if (const char* f = getenv("HULK_WEATHER")) {
                float r = 0, w = 0, pd = -1;
                if (sscanf(f, "%f:%f:%f", &r, &w, &pd) >= 1) {
                    m_forced = true;
                    m_fRain = fminf(fmaxf(r, 0.0f), 1.0f);
                    m_fWet = fminf(fmaxf(w, 0.0f), 1.0f);
                    m_fPuddles = pd < 0 ? m_fWet : fminf(pd, 1.0f);
                }
            }
            m_seeded = true;
        }
        double t = interp_display_time();
        double dtd = m_lastT < 0 ? 0.0 : t - m_lastT;
        m_lastT = t;
        float dt = (float)(dtd > 0.0 && dtd < 0.25 ? dtd : 0.0);   // (a restore or a pause: no time passes)
        m_w.time = fmod(t, 3600.0);
        m_clock += dt;
        bool on = (m_mode || m_forced) && eligible();
        if (!on) {
            m_w.rain = m_w.wet = m_w.puddles = m_w.overcast = m_w.flash = 0;
            m_newLocation = false;
            return;
        }
        if (m_forced) {
            m_w.rain = m_fRain, m_w.wet = m_fWet, m_w.puddles = m_fPuddles;
            m_w.overcast = fmaxf(m_fRain > 0 ? 1.0f : 0.0f, m_fWet * 0.5f);
        } else {
            int64_t slot = (int64_t)floor(m_clock / 240.0);
            float target = slotRain(slot), next = slotRain(slot + 1);
            double into = m_clock - slot * 240.0;
            // the clouds gather ahead of a rainy slot and break up after it
            float cloud = target > 0 ? 1.0f : (into > 190.0 && next > 0) ? 1.0f : 0.0f;
            if (m_newLocation) {
                m_w.rain = target;
                m_w.overcast = cloud;
                m_w.wet = target > 0 ? 0.8f : 0.0f;
                m_w.puddles = m_w.wet * 0.8f;
            }
            m_w.overcast = approach(m_w.overcast, cloud, dt / 40.0f);
            float rt = m_w.overcast > 0.7f ? target : 0.0f;
            m_w.rain = approach(m_w.rain, rt, dt / 25.0f);
            if (m_w.rain > 0.05f)
                m_w.wet = fminf(1.0f, m_w.wet + dt * m_w.rain / 90.0f);
            else
                m_w.wet = fmaxf(0.0f, m_w.wet - dt / 240.0f);
            float pt = m_w.rain > 0.3f ? m_w.wet : fminf(m_w.puddles, m_w.wet);
            m_w.puddles = m_w.puddles < pt ? fminf(pt, m_w.puddles + dt / 150.0f) : fmaxf(pt, m_w.puddles - dt / 400.0f);
        }
        m_newLocation = false;
        // lightning: one-second slots in heavy rain, ~1 in 45; two quick pulses
        m_w.flash = 0;
        if (m_w.rain > 0.65f) {
            double sec = floor(m_clock);
            uint32_t k = (uint32_t)(int64_t)sec * 0x27d4eb2du ^ m_seed ^ 0xf1a5u;
            if (unit(k) < 1.0f / 45.0f) {
                float a = (float)(m_clock - sec);
                float f = expf(-powf((a - 0.10f) / 0.04f, 2.0f)) + 0.7f * expf(-powf((a - 0.32f) / 0.07f, 2.0f));
                m_w.flash = fminf(1.0f, f) * (0.6f + 0.4f * unit(k + 7)) * (m_w.rain - 0.6f) * 2.5f;
            }
        }
        if (envInt("HULK_WEATHER_LOG") > 0 && ++m_logFrames >= 300) {
            m_logFrames = 0;
            fprintf(stderr, "hulk-app: weather: rain %.2f wet %.2f puddles %.2f overcast %.2f (clock %.0f s, %u wet / "
                    "%u rain runs)\n", m_w.rain, m_w.wet, m_w.puddles, m_w.overcast, m_clock, m_wetRuns, m_rainRuns);
            m_wetRuns = m_rainRuns = 0;
        }
    }

    // ---- the passes
    void effect(uint16_t pass)
    {
        if (!midFrame())
            return;
        if (!m_wetDone && m_opaque)
            runWet((int)pass);
        if (!m_rainDone && m_opaque)
            runRain(pass);
    }
    // the projection rows and camera -> world rows into u[0..2], u[3..5]; false: no camera this frame
    bool camera(float u[][4])
    {
        float v[3][4], inv[3][3], P[16];
        if (!rm::frameCamera(v, inv, P))
            return false;
        float a[3][4] = {{P[0], P[5], P[2], P[6]}, {P[10], P[11], P[14], P[15]}, {P[3], P[7], 600.0f, 0}};
        memcpy(u, a, sizeof a);
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++)
                u[3 + i][j] = inv[i][j];
            // world = inv (cam - t)
            u[3 + i][3] = -(inv[i][0] * v[0][3] + inv[i][1] * v[1][3] + inv[i][2] * v[2][3]);
        }
        return true;
    }
    void bindDummy(int stage)
    {
        if (m_dummy == rm::kNoHandle) {
            static const uint16_t zero[4] = {0, 0, 0, 0};
            bgfx::TextureHandle t = bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA16F, BGFX_SAMPLER_POINT,
                                                          bgfx::copy(zero, sizeof zero));
            m_dummy = bgfx::isValid(t) ? t.idx : rm::kNoHandle;
        }
        if (m_dummy != rm::kNoHandle)
            rm::texture(stage, m_dummy, BGFX_SAMPLER_POINT);
    }
    // the overcast: the scene's dimming, the sky's share of it, and the grey cloud light added (by day the sky's blue goes
    // grey; at night a little)
    void overcast(float* dim, float* sky, float add[3]) const
    {
        float n = rm::nightAmount(), o = m_w.overcast * m_kOvercast;
        float fog[3] = {0.5f, 0.52f, 0.55f};
        rm::nightFogColour(fog);
        float y = 0.3f * fog[0] + 0.59f * fog[1] + 0.11f * fog[2];
        *dim = 1.0f - o * (0.24f - 0.17f * n);
        *sky = 1.0f - o * (0.45f - 0.35f * n);
        float g = o * (0.07f - 0.06f * n);
        for (int i = 0; i < 3; i++)
            add[i] = g * (0.6f * y + 0.4f * fog[i]) / fmaxf(y, 0.05f) * 0.55f;
    }
    void runWet(int gamePass)
    {
        m_wetDone = true;
        float u[9][4] = {};
        if (!camera(u))
            return;
        uint32_t fb = kSinkNone, colour = kSinkNone, depth = kSinkNone, samples = 1;
        hulk_gfx_sink_scene_handles(&fb, &colour, &depth, &samples);
        uint32_t w = hulk_gfx_sink_target_width(), h = hulk_gfx_sink_target_height();
        if (fb == kSinkNone || !w || !h)
            return;
        uint16_t prog = rm::program("vs_rm_quad", "fs_rm_wet");
        if (prog == rm::kNoHandle)
            return;
        uint16_t gcol = rm::kNoHandle, gdepth = rm::kNoHandle;
        uint32_t gw = 0, gh = 0;
        bool g = rm::ssrGbuffer(&gcol, &gdepth, &gw, &gh) && gw == w && gh == h;
        float dim, sky, add[3];
        overcast(&dim, &sky, add);
        if (!g && dim > 0.998f)
            return;
        uint16_t v;
        if (!(gamePass < 0 ? rm::viewsHere(1, &v) : rm::viewsBefore((uint16_t)gamePass, 1, &v)))
            return;
        u[6][0] = m_w.wet, u[6][1] = m_w.puddles, u[6][2] = g ? 1.0f : 0.0f, u[6][3] = m_kGround;
        u[7][0] = add[0], u[7][1] = add[1], u[7][2] = add[2], u[7][3] = m_kWalls;
        u[8][0] = 160.0f, u[8][1] = m_kPuddle, u[8][2] = dim;
        (void)sky;
        const uint32_t point = BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_POINT;
        rm::viewInto(v, (uint16_t)fb, w, h);
        if (g) {
            rm::texture(0, gdepth, point);
            rm::texture(1, gcol, point);
        } else {
            bindDummy(0);
            bindDummy(1);
        }
        rm::uniform("u_rmWet", &u[0][0], 9);
        rm::quad(v, prog, BGFX_STATE_WRITE_RGB | BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_SRC_ALPHA));
        m_wetRuns++;
    }
    void runRain(uint16_t gamePass)
    {
        m_rainDone = true;
        if (m_w.rain < 0.002f && m_w.flash < 0.001f && m_w.overcast < 0.002f)
            return;
        float u[11][4] = {};
        if (!camera(u))
            return;
        uint32_t fb = kSinkNone, colour = kSinkNone, depth = kSinkNone, samples = 1;
        hulk_gfx_sink_scene_handles(&fb, &colour, &depth, &samples);
        uint32_t w = hulk_gfx_sink_target_width(), h = hulk_gfx_sink_target_height();
        if (fb == kSinkNone || depth == kSinkNone || !w || !h)
            return;
        uint16_t prog = rm::program("vs_rm_quad", "fs_rm_rain");
        if (prog == rm::kNoHandle)
            return;
        if (m_colourOf != colour || m_fb == rm::kNoHandle) {          // (the scene's colour alone: its depth is read)
            if (m_fb != rm::kNoHandle)
                bgfx::destroy(bgfx::FrameBufferHandle{m_fb});
            bgfx::TextureHandle t{(uint16_t)colour};
            bgfx::FrameBufferHandle f = bgfx::createFrameBuffer(1, &t, false);
            m_fb = bgfx::isValid(f) ? f.idx : rm::kNoHandle;
            m_colourOf = colour;
            if (m_fb == rm::kNoHandle)
                return;
        }
        uint16_t gcol = rm::kNoHandle, gdepth = rm::kNoHandle;
        uint32_t gw = 0, gh = 0;
        bool g = rm::ssrGbuffer(&gcol, &gdepth, &gw, &gh) && gw == w && gh == h;
        // the letterbox bars' rows (black across the scene: the game draws the bars before its effects) take no rain:
        // three columns of the scene (a fifth, half and four fifths across) blitted for the shader (wsweep2's test)
        bgfx::TextureFormat::Enum sf = hulk_gfx_sink_scene_hdr() ? bgfx::TextureFormat::RGBA16F : bgfx::TextureFormat::BGRA8;
        if (!m_strip.ensure(3, h, sf, true, false))
            return;
        uint16_t v;
        if (!rm::viewsBefore(gamePass, 1, &v))
            return;
        for (int i = 0; i < 3; i++) {
            bgfx::TextureRegion dst, src;
            dst.init(bgfx::TextureHandle{m_strip.tex}, (uint16_t)i, 0, 1, (uint16_t)h);
            src.init(bgfx::TextureHandle{(uint16_t)colour}, (uint16_t)(w * (2 + 3 * i) / 10), 0, 1, (uint16_t)h);
            bgfx::blit(v, dst, src);
        }
        // the sky's light on the rain: the fog's colour (the location's air), dimmer at night
        float fog[3] = {0.5f, 0.52f, 0.55f};
        rm::nightFogColour(fog);
        float night = rm::nightAmount();
        float k = 0.22f - 0.04f * night;
        u[6][0] = m_w.rain, u[6][1] = (float)m_w.time, u[6][2] = m_w.flash, u[6][3] = g ? 1.0f : 0.0f;
        for (int i = 0; i < 3; i++)
            u[7][i] = (0.25f + 0.75f * fog[i]) * k;
        u[7][3] = m_kStreak;
        u[8][0] = 0.12f, u[8][1] = 9.0f, u[8][2] = m_kSplash, u[8][3] = m_kMist;
        u[9][0] = 0.75f * m_kFlash, u[9][1] = 0.80f * m_kFlash, u[9][2] = 0.95f * m_kFlash;
        float dim, sky, add[3];                                       // (the sky: its share past the wet pass's dimming)
        overcast(&dim, &sky, add);
        float share = dim > 0 ? sky / dim : 1.0f;
        for (int i = 0; i < 3; i++)
            u[10][i] = add[i] / fmaxf(share, 0.05f) - add[i];
        u[10][3] = share;
        bool lamps = rm::nightLightsActive();
        u[9][3] = lamps ? m_kCity : 0.0f;
        const uint32_t point = BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_POINT;
        rm::viewInto(v, m_fb, w, h);
        rm::texture(0, (uint16_t)depth, point);
        if (g) {
            rm::texture(1, gdepth, point);
            rm::texture(2, gcol, point);
        } else {
            bindDummy(1);
            bindDummy(2);
        }
        rm::texture(3, m_strip.tex, point);
        rm::uniform("u_rmRain", &u[0][0], 11);
        if (!lamps || !rm::nightLightsBindPost(5))
            noLights();
        rm::quad(v, prog, BGFX_STATE_WRITE_RGB | BGFX_STATE_BLEND_FUNC(BGFX_STATE_BLEND_ONE, BGFX_STATE_BLEND_SRC_ALPHA));
        m_rainRuns++;
    }
    // the program declares the night lights' texture: an empty list when there are none (as the light shafts')
    void noLights()
    {
        if (m_empty == rm::kNoHandle) {
            static float none[4] = {-1, -1, -1, -1};
            bgfx::TextureHandle t = bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::RGBA32F, BGFX_SAMPLER_POINT,
                                                          bgfx::copy(none, sizeof none));
            m_empty = bgfx::isValid(t) ? t.idx : rm::kNoHandle;
            m_sCity = bgfx::createUniform("s_rmCity", bgfx::UniformType::Sampler).idx;
            m_uCity = bgfx::createUniform("u_rmCity", bgfx::UniformType::Vec4, 3).idx;
        }
        static const float zero[3][4] = {};
        bgfx::setUniform(bgfx::UniformHandle{m_uCity}, zero, 3);
        if (m_empty != rm::kNoHandle)
            rm::bindTexture(5, m_sCity, m_empty, BGFX_SAMPLER_POINT);
    }
    // HULK_WEATHER_AB=N: the passes off and on in turns of N presented frames (GPU and render thread time a frame)
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = envInt("HULK_WEATHER_AB");
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        if (st && m_abFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
            int i = m_abOff ? 0 : 1;
            m_abGpu[i] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_abCpu[i] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_abN[i]++;
        }
        if (++m_abFrame >= (unsigned)n) {
            m_abFrame = 0;
            m_abOff = !m_abOff;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: weather cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0],
                        m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1], st ? (unsigned)st->width : 0,
                        st ? (unsigned)st->height : 0);
        }
    }

    int m_mode = 0;
    bool m_seeded = false, m_forced = false, m_newLocation = false;
    float m_fRain = 0, m_fWet = 0, m_fPuddles = 0;
    uint32_t m_seed = 0, m_loc = 0;
    double m_lastT = -1, m_clock = 0;
    rm::Weather m_w = {};
    rm::Target m_strip;
    float m_kGround = 0.32f, m_kWalls = 0.12f, m_kPuddle = 0.55f, m_kStreak = 1.0f, m_kSplash = 0.8f, m_kMist = 0.06f,
          m_kCity = 0.9f, m_kOvercast = 1.0f, m_kFlash = 0.6f;
    bool m_wetDone = false, m_rainDone = false, m_opaque = false, m_worldKnown = false;
    uint16_t m_worldPass = 0, m_fb = rm::kNoHandle, m_dummy = rm::kNoHandle, m_empty = rm::kNoHandle;
    uint16_t m_sCity = rm::kNoHandle, m_uCity = rm::kNoHandle;
    uint32_t m_colourOf = kSinkNone;
    unsigned m_logFrames = 0, m_wetRuns = 0, m_rainRuns = 0;
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};
};
HULK_RM_REGISTER_PASS(WeatherPass);

} // namespace

const rm::Weather& rm::weather()
{
    static const Weather none = {};
    return s_pass ? s_pass->state() : none;
}
float rm::weatherSun() { return 1.0f - 0.65f * weather().overcast; }
bool rm::weatherWantsGbuffer() { return s_pass && s_pass->wantsGbuffer(); }

// gfx/weather.c's location word (app.cpp: gfx_quality what 0x10e)
extern "C" void hulk_app_weather_location(uint32_t word)
{
    if (s_pass)
        s_pass->location(word);
}
