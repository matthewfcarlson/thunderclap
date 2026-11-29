// The app's lighting passes (wlight1, docs/lighting.md): per-pixel lighting of the game's lit draws, and dynamic
// lights from glowing pickups (health orbs) that light the draws around them, the baked world included (the fires'
// light is nightlights.cpp's, wfire1).
//
// Both are runner passes (rm_pass.h): a draw keeps its packet, constants, textures and state; only its program is
// swapped for a per-pixel one from run/app/shaders (tools/rm_shaders.py), whose fragment shader evaluates the lights the
// faithful vertex shader would, per pixel, and then runs the faithful texture-stage combiner. Output only: nothing
// here reads or writes the module's memory, and a draw the game counts pixels of (an occlusion query) is never
// changed.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include <bgfx/bgfx.h>

#include "rm_pass.h"
#include "water.h"
#if __has_include("rm_shaders.h")
#include "rm_shaders.h"         // (tools/rm_shaders.py: wasm_app.py build; an Android build passes its profiles)
#else
struct RmEmbeddedShader { const char* name; const char* profile; const unsigned char* data; unsigned size; };
static const RmEmbeddedShader g_rm_shaders[] = {{0, 0, 0, 0}};     // (no shaders: the passes stay off)
#endif
#include "nightlights.h"
#include "shadows.h"
#include "texpack.h"

using namespace hulk::pddi;

namespace {

const uint16_t kInvalid = 0xffff;

const char* profile()
{
    switch (bgfx::getRendererType()) {
    case bgfx::RendererType::Vulkan: return "spirv";
    case bgfx::RendererType::Metal: return "metal";
    case bgfx::RendererType::OpenGLES: return "essl";
    default: return "";
    }
}

// the runner's programs: one per (vertex program, combiner) pair, the shaders made once
class Programs {
  public:
    // vp: 0 fixed function, 1 skin, 2 skin_onebone, 6 fixed function two-sided (generic only); hash 0: the generic
    // combiner; chr (whulk1): the characters' program for a skin draw (fs_px_char: the generic combiner)
    // tint (wskin2): the tinted characters' program (fs_px_chartint), a skin draw's only
    // wind (wsway1, foliage.cpp): the fixed-function vertex shader with Foliage Wind's bend (vs_px_ff_wind)
    uint16_t get(uint32_t vp, uint32_t hash, bool chr = false, bool tint = false, bool wind = false)
    {
        chr = chr && (vp == 1 || vp == 2);
        tint = tint && chr;
        wind = wind && (vp == 0 || vp == 6);
        if (vp == 6 || chr)
            hash = 0;
        uint64_t key = (uint64_t)vp << 32 | hash | (chr ? 1ull << 40 : 0) | (tint ? 1ull << 41 : 0) |
                       (wind ? 1ull << 42 : 0);
        auto it = m_progs.find(key);
        if (it != m_progs.end())
            return it->second;
        uint16_t prog = kInvalid;
        const char* vsName = vp == 1 ? "vs_px_skin" : vp == 2 ? "vs_px_skin_onebone" : wind ? "vs_px_ff_wind" : "vs_px_ff";
        uint16_t vs = shader(vsName);
        char name[32] = "fs_px_stage";
        if (vp == 6)
            snprintf(name, sizeof name, "fs_px_stage2s");
        else if (chr)
            snprintf(name, sizeof name, tint ? "fs_px_chartint" : "fs_px_char");
        else if (hash)
            snprintf(name, sizeof name, "fs_pxcmb_%08x", hash);
        uint16_t fs = shader(name);
        if (vs != kInvalid && fs != kInvalid) {
            bgfx::ProgramHandle h = bgfx::createProgram(bgfx::ShaderHandle{vs}, bgfx::ShaderHandle{fs}, false);
            if (bgfx::isValid(h)) {
                prog = h.idx;
                char both[64];
                snprintf(both, sizeof both, "%s|%s", vsName, name);
                rm::noteProgram(prog, vs, fs, both);
            }
        }
        m_progs[key] = prog;
        if (prog != kInvalid)
            m_mine[prog] = (uint8_t)(vp + 1);
        if (prog != kInvalid && chr)
            m_char[prog] = true;
        if (prog != kInvalid && wind)
            m_wind[prog] = true;
        return prog;
    }
    // the program bends by Foliage Wind (wsway1)
    bool wind(uint32_t pipeline) const { return m_wind.count(pipeline) != 0; }
    // the program is a characters' one (whulk1)
    bool character(uint32_t pipeline) const { return m_char.count(pipeline) != 0; }
    // the vertex program + 1 of a program of ours, else 0
    uint8_t ours(uint32_t pipeline) const
    {
        auto it = m_mine.find(pipeline);
        return it == m_mine.end() ? 0 : it->second;
    }

  private:
    uint16_t shader(const char* name)
    {
        auto it = m_shaders.find(name);
        if (it != m_shaders.end())
            return it->second;
        uint16_t h = kInvalid;
        const char* prof = profile();
        for (const RmEmbeddedShader* s = g_rm_shaders; s->name; s++)
            if (!strcmp(s->name, name) && !strcmp(s->profile, prof)) {
                bgfx::ShaderHandle sh = bgfx::createShader(bgfx::makeRef(s->data, s->size));
                if (bgfx::isValid(sh))
                    h = sh.idx;
                break;
            }
        m_shaders[name] = h;
        return h;
    }
    std::unordered_map<std::string, uint16_t> m_shaders;
    std::unordered_map<uint64_t, uint16_t> m_progs;
    std::unordered_map<uint32_t, uint8_t> m_mine;
    std::unordered_map<uint32_t, bool> m_char;
    std::unordered_map<uint32_t, bool> m_wind;
};

// HULK_LIGHT_LOG=1: what the passes do, every 300 presented frames
int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_LIGHT_LOG") && atoi(getenv("HULK_LIGHT_LOG")) > 0;
    return on;
}

// HULK_LIGHT_TRACE=a:b (development, wpol1): one line a presented frame for presents a..b: the frame's lights
int traceOn(unsigned present)
{
    static long a = -2, b = -1;
    if (a == -2) {
        a = -1;
        if (const char* e = getenv("HULK_LIGHT_TRACE"))
            sscanf(e, "%ld:%ld", &a, &b);
    }
    return a >= 0 && (long)present >= a && (long)present <= b;
}

class LightingPass final : public rm::Pass {
  public:
    const char* name() const override { return "lighting"; }
    int order() const override { return 10; }
    void settingsChanged(const rm::Settings& s) override
    {
        if (const char* e = getenv("HULK_LIGHT_ORB"))            // (tuning: strength, radius, day share, colour)
            sscanf(e, "%f,%f,%f,%f,%f,%f", &m_dynStrength, &m_dynRadius, &m_orbDay, &m_orbColour[0], &m_orbColour[1],
                   &m_orbColour[2]);
        if (const char* e = getenv("HULK_LIGHT_ORB_SMALL"))      // (tuning: strength, radius share, largest sprite)
            sscanf(e, "%f,%f,%f", &m_smallStrength, &m_smallRadius, &m_smallSize);
        if (s[rm::kLighting] != m_perPixel || s[rm::kDynLights] != m_dynMode)
            fprintf(stderr, "hulk-app: lighting %s, dynamic lights %s\n", s[rm::kLighting] ? "per-pixel" : "original",
                    s[rm::kDynLights] ? "orbs and fire" : "off");
        m_perPixel = s[rm::kLighting];
        m_dynMode = s[rm::kDynLights];
        if (s[rm::kCharLight] != m_char)
            fprintf(stderr, "hulk-app: character lighting %s\n", s[rm::kCharLight] ? "enhanced" : "original");
        m_char = s[rm::kCharLight];
        if (const char* e = getenv("HULK_CHAR_LOOK"))           // (tuning: key rim, night rim, wrap, detail, sky, knee)
            sscanf(e, "%f,%f,%f,%f,%f,%f", &m_cKeyRim, &m_cCityRim, &m_cWrap, &m_cBump, &m_cSkyRim, &m_cKnee);
    }
    void packet(DrawPacket& p) override
    {
        bool shadows = rm::shadowsOn();                 // (wr3a: every opaque draw receives the sun's shadows)
        bool chr = (m_char || tintOf(p)) && (p.vertexProgram == 1 || p.vertexProgram == 2);   // (whulk1, wskin2)
        if (m_abOff)
            return;
        // wsway1: a swaying tree or bush takes the per-pixel program with the bend whatever the other rows say (the
        // faithful vertex shader cannot bend it)
        if (rm::windSways(p)) {
            ours(p, false, true);
            return;
        }
        if (!m_perPixel && !m_dynMode && !shadows && !chr)
            return;
        if (p.viewMode != 0 || p.query != kSinkNone || (p.vertexProgram > 2 && p.vertexProgram != 6) ||
            p.pipeline == kSinkNone)
            return;
        bool skin = p.vertexProgram == 1 || p.vertexProgram == 2;
        bool lit = skin || p.lighting;
        bool shadowed = shadows && !p.state.blend && p.state.depthWrite;
        if (lit ? !m_perPixel && !shadowed && !chr : !shadowed)
            return;
        ours(p, chr);
    }
    // wpol1: the dynamic lights' part of the choice is made as the presented frame is drawn (with the lights placed
    // in it), never when an interpolated update's draws are recorded: then no frame's lights are known yet
    void late(DrawPacket& p) override
    {
        bool night = rm::nightLightsActive();            // (wlook2: the night lights reach draws like the orbs)
        if ((!m_dynMode && !night) || m_abOff)
            return;
        if (m_dynMode)
            dynamicDraw(p);
        if ((!m_dynCount && !night) || p.viewMode != 0 || p.query != kSinkNone || p.pipeline == kSinkNone || p.state.blend ||
            (p.vertexProgram != 0 && p.vertexProgram != 6) || m_progs.ours(p.pipeline))
            return;
        if (near(p))                                    // (an orb's light reaches the draw)
            ours(p);
    }
    void draw(const DrawPacket& p) override
    {
        uint8_t vp1 = m_progs.ours(p.pipeline);
        if (p.viewMode == 0 && !p.state.blend && p.query == kSinkNone) {
            m_tOpaque++;
            if (!m_haveView)
                m_tEarly++;
            if (vp1)
                m_tOurs++;
            if (vp1 && m_dynCount && rm::currentGamePass() == m_viewPass)
                m_tRecv++;
        }
        m_tFrame = p.frame;
        if (!vp1)
            return;
        // glows and other blended effects take no light, nor draws in another pass than the world's (the HUD's models)
        bool receives = m_dynCount && !p.state.blend && rm::currentGamePass() == m_viewPass;
        bool skin = vp1 == 2 || vp1 == 3;
        float px[4] = {skin ? 2.0f : p.lighting ? 1.0f : 0.0f, receives ? (float)m_dynCount : 0.0f, m_dynStrength,
                       0.0f};
        bgfx::setUniform(m_uPx, px);
        if (m_progs.character(p.pipeline))              // (whulk1: the characters' program, fs_px_char)
            character(p);
        if (m_progs.wind(p.pipeline))                   // (wsway1: the bend's uniforms, zeros when it is not swaying now)
            rm::windBind(p);
        if (receives)
            bgfx::setUniform(m_uLight, m_dynCam, (uint16_t)(2 * m_dynCount));
        // wr3a: the sun's shadows (shadows.cpp); every program of ours declares the sampler, so one is always bound
        static const float kNoShadow[12][4] = {};
        uint16_t atlas = kInvalid;
        bool takesWorld = p.lighting || vp1 != 1 || !rm::shadowWorldDraw(p);   // (wlook1: the shadows' own test)
        const float* sc = p.state.blend ? nullptr : rm::shadowConstants(takesWorld, &atlas);
        bgfx::setUniform(m_uShadow, sc ? sc : &kNoShadow[0][0], 12);
        rm::nightLightsBind(p);                         // (wlook2: every program of ours declares s_rmCity)
        if (atlas == kInvalid)
            atlas = rm::shadowDummy();
        if (atlas != kInvalid)
            rm::bindTexture(4, m_sShadow.idx, atlas,
                             BGFX_SAMPLER_COMPARE_LEQUAL | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
        m_lastAtlas = atlas;
        m_draws++;
    }
    // wlinux2: a copy of a draw this pass bound, submitted again by another pass (the far field's rooms): bgfx resets
    // the texture bindings after each submit (the uniforms stay), so the copy has stages 4 and 5 unbound, which Metal
    // reads as zeros but Vulkan as an unwritten descriptor (garbage, or a GPU page fault). Binds them again as for the
    // last draw of ours.
    void rebind(const DrawPacket& q)
    {
        if (!m_up || !m_progs.ours(q.pipeline))
            return;
        rm::nightLightsBind(q);
        uint16_t atlas = m_lastAtlas != kInvalid ? m_lastAtlas : rm::shadowDummy();
        if (atlas != kInvalid)
            rm::bindTexture(4, m_sShadow.idx, atlas,
                             BGFX_SAMPLER_COMPARE_LEQUAL | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
    }
    // prim buffers' bounding spheres (the draws near a light take the per-pixel program; the rest keep the faithful)
    void vertices(uint32_t sinkBuffer, const SinkVertexData& d) override
    {
        if (!d.count || !d.vertices || !d.owner)
            return;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (uint32_t i = 0; i < d.count; i++)
            for (int k = 0; k < 3; k++)
                lo[k] = fminf(lo[k], d.vertices[i].pos[k]), hi[k] = fmaxf(hi[k], d.vertices[i].pos[k]);
        Bounds b;
        float r2 = 0;
        for (int k = 0; k < 3; k++)
            b.c[k] = 0.5f * (lo[k] + hi[k]);
        for (uint32_t i = 0; i < d.count; i++) {
            float dx = d.vertices[i].pos[0] - b.c[0], dy = d.vertices[i].pos[1] - b.c[1],
                  dz = d.vertices[i].pos[2] - b.c[2];
            r2 = fmaxf(r2, dx * dx + dy * dy + dz * dz);
        }
        b.r = sqrtf(r2);
        m_bounds[d.owner] = b;
        m_ownerOf[sinkBuffer] = d.owner;
    }
    void buffersDropped(uint32_t sinkBuffer) override
    {
        auto it = m_ownerOf.find(sinkBuffer);
        if (it != m_ownerOf.end()) {
            for (size_t i = 0; i < m_orbSigs.size();)
                if ((uint32_t)(m_orbSigs[i] >> 32) == it->second)
                    m_orbSigs[i] = m_orbSigs.back(), m_orbSigs.pop_back();
                else
                    i++;
            m_bounds.erase(it->second);
            m_ownerOf.erase(it);
        }
    }
    void postScene(const rm::Scene&, uint16_t&) override
    {
        // the frame's lights into world space by its view; applied from the next frame's view on
        m_world.clear();
        if (m_haveView)
            for (const Light& l : m_found) {
                Light w = l;
                for (int i = 0; i < 3; i++)
                    w.pos[i] = m_inv[i][0] * (l.pos[0] - m_view[0][3]) + m_inv[i][1] * (l.pos[1] - m_view[1][3]) +
                               m_inv[i][2] * (l.pos[2] - m_view[2][3]);
                m_world.push_back(w);
            }
        m_lightsMade += m_found.size(), m_framesSeen++;
        if (traceOn(m_present)) {
            fprintf(stderr, "LT p=%u f=%u view=%d@%u t=%.2f,%.2f,%.2f opaque=%u early=%u ours=%u recv=%u found=%zu dyn=%d",
                    m_present, m_tFrame, m_haveView ? 1 : 0, m_tViewIdx, m_view[0][3], m_view[1][3], m_view[2][3],
                    m_tOpaque, m_tEarly, m_tOurs, m_tRecv, m_found.size(), m_dynCount);
            for (size_t i = 0; i < m_found.size() && i < 6; i++)
                fprintf(stderr, " F%.2f,%.2f,%.2f", m_found[i].pos[0], m_found[i].pos[1], m_found[i].pos[2]);
            for (int k = 0; k < m_dynCount && k < 6; k++)
                fprintf(stderr, " D%.2f,%.2f,%.2f", m_dynCam[2 * k][0], m_dynCam[2 * k][1], m_dynCam[2 * k][2]);
            fprintf(stderr, "\n");
        }
        m_present++;
        m_tOpaque = m_tEarly = m_tOurs = m_tRecv = m_tViewIdx = 0;
        m_found.clear();
        m_haveView = m_placed = false;
        m_dynCount = 0;
    }
    void frame() override
    {
        abCost();
        m_charAb.turn(m_charAbOff);
        if (logOn() && ++m_frames == 300) {
            fprintf(stderr, "hulk-app: lighting: %.1f per-pixel draws, %.2f dynamic lights a frame\n", m_draws / 300.0,
                    m_framesSeen ? m_lightsMade / m_framesSeen : 0.0);
            m_frames = 0, m_draws = 0, m_lightsMade = 0, m_framesSeen = 0;
        }
    }

  private:
    // HULK_LIGHT_AB=N (cost measurement): the passes off and on in turns of N presented frames, bgfx's GPU and render
    // thread time a frame summed for each, so both see the same load and scenes
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_LIGHT_AB") ? atoi(getenv("HULK_LIGHT_AB")) : 0;
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        if (st && m_abFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {   // (settled turns)
            int k = m_abOff ? 0 : 1;
            m_abGpu[k] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_abCpu[k] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_abN[k]++;
        }
        if (++m_abFrame >= n) {
            m_abFrame = 0;
            m_abOff = !m_abOff;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: lighting cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0],
                        m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1], st ? (unsigned)st->width : 0,
                        st ? (unsigned)st->height : 0);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};
    // the draw takes the runner's per-pixel program for its vertex program and combiner
    void ours(DrawPacket& p, bool chr = false, bool wind = false)
    {
        if (!m_up && !up())
            return;
        uint16_t prog = chr ? m_progs.get(p.vertexProgram, 0, true, tintOf(p) != nullptr) : kInvalid;
        if (prog == kInvalid)
            prog = m_progs.get(p.vertexProgram, p.generic ? 0 : p.combinerHash, false, false, wind);
        if (prog == kInvalid && !p.generic)
            prog = m_progs.get(p.vertexProgram, 0, false, false, wind);
        if (prog != kInvalid)
            p.pipeline = prog;
    }
    bool up()
    {
        if (!*profile())
            return false;
        m_uPx = bgfx::createUniform("u_rmPx", bgfx::UniformType::Vec4);
        m_uLight = bgfx::createUniform("u_rmLight", bgfx::UniformType::Vec4, 16);
        m_uShadow = bgfx::createUniform("u_rmShadow", bgfx::UniformType::Vec4, 12);
        m_uChar = bgfx::createUniform("u_rmChar", bgfx::UniformType::Vec4, 3);
        m_uTint = bgfx::createUniform("u_rmTint", bgfx::UniformType::Vec4);
        m_sShadow = bgfx::createUniform("s_rmShadow", bgfx::UniformType::Sampler);
        return m_up = true;
    }
    struct Light {
        float pos[3];
        float radius;
        float colour[4];
    };
    // the view matrix of the frame: a static world draw's modelview (the camera folded in, the world's own transform
    // the identity), as rows (camera = m_view x (world, 1)); its 3x3 inverse
    bool takeView(const DrawPacket& p)
    {
        if (p.vertexProgram != 0 || !p.vertexConstants || p.vertexConstantCount < 4 || p.transient != kSinkNone ||
            p.lighting || p.state.blend || !p.state.depthWrite || p.shaderKind < 1 || p.shaderKind > 2)
            return false;
        const float* c = p.vertexConstants;
        float m[3][4];                                  // (m_view keeps the last camera until this one is good)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                m[i][j] = c[4 * i + j];
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (fabsf(det) < 1e-12f)
            return false;
        float id = 1.0f / det;
        m_inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id;
        m_inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
        m_inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
        m_inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id;
        m_inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
        m_inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
        m_inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id;
        m_inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
        m_inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
        memcpy(m_view, m, sizeof m_view);
        return true;
    }
    void dynamicDraw(const DrawPacket& p)
    {
        if (p.viewMode != 0)
            return;
        if (!m_haveView && takeView(p)) {
            m_haveView = m_viewKnown = true;
            m_tViewIdx = p.drawIndex;
            m_viewPass = rm::currentGamePass();     // (the game's pass: the runner's views may split it, wr3a)
            place();                                // (the frame's own camera)
        } else if (!m_haveView && !m_placed && m_viewKnown) {
            place();                                // (the draws before the frame's first world draw: the last camera)
        }
        Light l;
        if (m_found.size() < 64 && glow(p, &l)) {
            for (const Light& f : m_found)             // (an orb is drawn twice, in two passes: one light)
                if (fabsf(f.pos[0] - l.pos[0]) + fabsf(f.pos[1] - l.pos[1]) + fabsf(f.pos[2] - l.pos[2]) < 0.5f)
                    return;
            m_found.push_back(l);
        }
    }
    // the last frame's lights into this frame's camera space (m_view), the nearest kMax
    void place()
    {
        m_placed = true;
        m_dynCount = 0;
        struct Near { float d2; const Light* l; };
        Near near[64];
        int n = 0;
        for (const Light& l : m_world) {
            if (n == 64)
                break;
            float c[3];
            for (int i = 0; i < 3; i++)
                c[i] = m_view[i][0] * l.pos[0] + m_view[i][1] * l.pos[1] + m_view[i][2] * l.pos[2] + m_view[i][3];
            near[n].d2 = c[0] * c[0] + c[1] * c[1] + c[2] * c[2];
            near[n].l = &l;
            n++;
        }
        std::sort(near, near + n, [](const Near& a, const Near& b) { return a.d2 < b.d2; });
        // wsweep2: an orb lights the ground fully only at night; by day the sun's baked light already fills it, and
        // the same light read as a lime floodlight on the desert's sand (play3 f10000)
        float day = m_orbDay + (1.0f - m_orbDay) * rm::nightAmount();
        for (int k = 0; k < n && k < kMax; k++) {
            const Light& l = *near[k].l;
            float* o = m_dynCam[2 * k];
            for (int i = 0; i < 3; i++)
                o[i] = m_view[i][0] * l.pos[0] + m_view[i][1] * l.pos[1] + m_view[i][2] * l.pos[2] + m_view[i][3];
            o[3] = l.radius;
            for (int i = 0; i < 3; i++)
                m_dynCam[2 * k + 1][i] = l.colour[i] * day;
            m_dynCam[2 * k + 1][3] = l.colour[3];
            m_dynCount++;
        }
    }
    // a fixed-function buffer draw whose bounding sphere (by its modelview) meets one of this frame's lights
    bool near(const DrawPacket& p) const
    {
        if (p.transient != kSinkNone || !p.vertexConstants || p.vertexConstantCount < 4 ||
            (p.vertexProgram != 0 && p.vertexProgram != 6))
            return false;
        auto it = m_bounds.find(p.bufferOwner);
        if (it == m_bounds.end())
            return false;
        const float* c = p.vertexConstants;
        const Bounds& b = it->second;
        float cc[3], s2 = 0;
        for (int i = 0; i < 3; i++) {
            cc[i] = c[4 * i] * b.c[0] + c[4 * i + 1] * b.c[1] + c[4 * i + 2] * b.c[2] + c[4 * i + 3];
            for (int j = 0; j < 3; j++)
                s2 = fmaxf(s2, c[4 * i + j] * c[4 * i + j]);
        }
        float r = b.r * sqrtf(3.0f * s2);              // (a bound on the modelview's scale)
        if (rm::nightLightsTouch(cc, r))
            return true;
        for (int k = 0; k < m_dynCount; k++) {
            const float* l = m_dynCam[2 * k];
            float dx = l[0] - cc[0], dy = l[1] - cc[1], dz = l[2] - cc[2], rr = r + l[3];
            if (dx * dx + dy * dy + dz * dz < rr * rr)
                return true;
        }
        return false;
    }
    struct Bounds {
        float c[3], r;
    };
    std::unordered_map<uint32_t, Bounds> m_bounds;     // prim buffer owner -> bounding sphere (model space)
    std::unordered_map<uint32_t, uint32_t> m_ownerOf;  // sink vertex buffer -> owner
    // a health orb's draw (docs/lighting.md "Finding them"): its light, camera space
    bool glow(const DrawPacket& p, Light* l);
    enum { kMax = 8 };
    bool m_haveView = false, m_viewKnown = false, m_placed = false;
    uint16_t m_viewPass = 0;
    // orb meshes known by their prim buffer and texture (wpol1): the sprite + mesh pair names them once; the game sorts
    // its blended draws back to front, so the pair is adjacent in some frames only and the mesh alone counts after
    std::vector<uint64_t> m_orbSigs;
    struct PendingMesh {
        bool on;
        uint32_t texture;
        uint64_t sig;
        float pos[3];
    } m_mesh = {};                          // an unknown orb-like mesh drawn just before (its sprite may follow)
    void learn(uint64_t sig, const float col[3]);
    void sized(uint64_t sig, float sprite);
    void orb(const float pos[3], Light* l, uint32_t frame, uint64_t sig);
    static float spriteSize(const DrawPacket& p);
    void tintOfSprite(const DrawPacket& p, float col[3]);
    struct Tint { float c[3]; };
    std::unordered_map<uint64_t, Tint> m_orbTint;      // (an orb mesh whose sprite is tinted: its light's colour)
    float m_spriteCol[3] = {-1.0f, -1.0f, -1.0f};
    // wfire2 (D254): an orb's kind by its sprite's size (half its corner span, world units): play3's pickups come in
    // three, each its own mesh (prim buffer) per location: powerMinor ~0.98 (the small green orbs), powerMedium ~2.05,
    // powerMajor and the yellow pickups ~2.8. The pairs are counted per mesh, small or not (a pair can be one orb's mesh
    // beside another's sprite of the same texture), and the majority names it; a small orb lights less, and nearer
    struct SizeVotes { uint32_t small, other; };
    std::unordered_map<uint64_t, SizeVotes> m_orbSize;
    float m_spriteSize = 0;
    float m_smallStrength = 0.65f, m_smallRadius = 0.8f, m_smallSize = 1.5f;
  public:
    // wfire1: an orb's texture drawn where an orb is (this frame's, or the last frame's in this frame's camera): the
    // glow texture of play3's yellow pickups (1205) is also the fires' halos', which are not orbs
    bool orbAt(uint32_t t, const float cam[3]) const
    {
        if (!m_dynMode || m_abOff)
            return false;
        bool tex = false;
        for (uint64_t s : m_orbSigs)
            tex |= (uint32_t)s == t;
        if (!tex)
            return false;
        auto close = [&](const float* q) {
            float dx = q[0] - cam[0], dy = q[1] - cam[1], dz = q[2] - cam[2];
            return dx * dx + dy * dy + dz * dz < 2.0f * 2.0f;
        };
        for (const Light& f : m_found)
            if (close(f.pos))
                return true;
        if (m_viewKnown)
            for (const Light& w : m_world) {
                float c[3];
                for (int i = 0; i < 3; i++)
                    c[i] = m_view[i][0] * w.pos[0] + m_view[i][1] * w.pos[1] + m_view[i][2] * w.pos[2] + m_view[i][3];
                if (close(c))
                    return true;
            }
        return false;
    }
  private:
    float m_view[3][4], m_inv[3][3];
    std::vector<Light> m_found, m_world;
    float m_dynCam[2 * kMax][4];
    int m_dynCount = 0;
    float m_dynStrength = 1.0f, m_dynRadius = 8.0f;
    // wsweep2: the share of the orbs' light by day; their colour (the faithful sprite's mint green, f19000: it was
    // 0.45, 1, 0.3, a yellow-green that read lime on the sand and on the city's greenish streets)
    float m_orbDay = 0.3f, m_orbColour[3] = {0.4f, 1.0f, 0.5f};
    uint32_t m_sprite = kSinkNone;          // the texture of an orb's sprite drawn just before (glow)
    double m_lightsMade = 0, m_framesSeen = 0;
    Programs m_progs;
    bool m_up = false;
    int m_perPixel = 0, m_dynMode = 0;
    bgfx::UniformHandle m_uPx = BGFX_INVALID_HANDLE, m_uLight = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle m_uShadow = BGFX_INVALID_HANDLE, m_sShadow = BGFX_INVALID_HANDLE;
    // whulk1 (docs/lighting.md "Characters"): the characters' look, Video Options > Character Lighting
    void character(const DrawPacket& p);
    static const float* tintOf(const DrawPacket& p);
    bgfx::UniformHandle m_uChar = BGFX_INVALID_HANDLE, m_uTint = BGFX_INVALID_HANDLE;
    int m_char = 0;
    bool m_charAbOff = false;
    float m_cKeyRim = 0.8f, m_cCityRim = 0.8f, m_cWrap = 0.25f, m_cBump = 0.1f, m_cSkyRim = 1.4f, m_cKnee = 0.4f;
    struct AbTimer {                        // HULK_CHAR_AB=N: the look off and on in turns of N presented frames
        unsigned frame = 0, turns = 0, n[2] = {0, 0};
        double gpu[2] = {0, 0}, cpu[2] = {0, 0};
        void turn(bool& off);
    } m_charAb;
    uint16_t m_lastAtlas = kInvalid;
    unsigned m_frames = 0;
    double m_draws = 0;
    unsigned m_present = 0, m_tFrame = 0, m_tOpaque = 0, m_tEarly = 0, m_tOurs = 0, m_tRecv = 0, m_tViewIdx = 0;
};
HULK_RM_REGISTER_PASS(LightingPass);

// A health orb is drawn as a pair: a camera-facing sprite (6 transient vertices, its corners already in camera space)
// then a small mesh (14 vertices, no vertex colours) with the same texture, both additive (one, one), unlit and fixed
// function; the mesh's modelview puts it at the orb. (Found in play3's tutorial and city draws; the mesh's content key
// differs between locations, the pair's shape does not.) The orb's colour is the health orbs' green: the textures
// are grey and the draws carry no colour of their own (docs/lighting.md "Finding them"). The game sorts its blended
// draws back to front, so the two are adjacent only in some frames, in either order (wpol1): an adjacent pair names
// the mesh (its prim buffer and texture), and a named mesh is an orb by itself from then on.
bool LightingPass::glow(const DrawPacket& p, Light* l)
{
    bool additive = p.state.blend && p.state.srcBlend == kBlendOne && p.state.dstBlend == kBlendOne &&
                    p.state.blendOp == kBlendAdd && p.vertexProgram == 0 && !p.lighting && p.viewMode == 0;
    uint32_t sprite = m_sprite;
    m_sprite = kSinkNone;
    float spriteCol[3];
    memcpy(spriteCol, m_spriteCol, sizeof spriteCol);
    PendingMesh mesh = m_mesh;
    m_mesh.on = false;
    if (!additive)
        return false;
    if (p.transient != kSinkNone) {
        if (p.vertexCount != 6)
            return false;
        m_sprite = p.stage[0].texture;
        tintOfSprite(p, m_spriteCol);
        m_spriteSize = spriteSize(p);
        if (mesh.on && mesh.texture == p.stage[0].texture) {      // (the pair the other way round: mesh, sprite)
            learn(mesh.sig, m_spriteCol);
            sized(mesh.sig, m_spriteSize);
            orb(mesh.pos, l, p.frame, mesh.sig);
            return true;
        }
        return false;
    }
    if (p.vertexCount != 14 || !p.vertexConstants || p.vertexConstantCount < 4)
        return false;
    const float* c = p.vertexConstants;
    float pos[3] = {c[3], c[7], c[11]};
    uint64_t sig = (uint64_t)p.bufferOwner << 32 | p.stage[0].texture;
    bool known = std::find(m_orbSigs.begin(), m_orbSigs.end(), sig) != m_orbSigs.end();
    if (!known) {
        if (sprite == kSinkNone || sprite != p.stage[0].texture) {  // (perhaps a pair's first: its sprite next)
            m_mesh.on = true, m_mesh.texture = p.stage[0].texture, m_mesh.sig = sig;
            memcpy(m_mesh.pos, pos, sizeof pos);
            return false;
        }
        learn(sig, spriteCol);
    }
    if (sprite != kSinkNone && sprite == p.stage[0].texture)    // (an adjacent pair: a vote on the mesh's size)
        sized(sig, m_spriteSize);
    orb(pos, l, p.frame, sig);
    return true;
}

// wfire1: a pickup's sprite with a tint of its own (its vertex colours: play3's yellow pickups, the grey glow texture
// 1205 that the fires' halos also use, vertex colour 0.67 / 0.55 / 0.09) lights in that hue; an untinted sprite (the
// health orbs: a green texture, white vertices) in the orbs' colour (rgb < 0: none of its own)
void LightingPass::tintOfSprite(const DrawPacket& p, float col[3])
{
    col[0] = col[1] = col[2] = -1.0f;
    uint32_t n = 0;
    const SinkVertex* v = rm::transientVertices(p, &n);
    if (!v || n < p.vertexCount || !p.vertexCount)
        return;
    double c[3] = {0, 0, 0};
    for (uint32_t i = 0; i < p.vertexCount; i++)
        c[0] += (v[i].colour0 >> 16 & 255) / 255.0, c[1] += (v[i].colour0 >> 8 & 255) / 255.0,
        c[2] += (v[i].colour0 & 255) / 255.0;
    float mx = (float)fmax(c[0], fmax(c[1], c[2])), mn = (float)fmin(c[0], fmin(c[1], c[2]));
    if (mx <= 0 || 1.0f - mn / mx < 0.35f)
        return;
    for (int k = 0; k < 3; k++)
        col[k] = (float)c[k] / mx;
}

// an orb sprite's size: half the largest distance between its corners (camera space, so world units)
float LightingPass::spriteSize(const DrawPacket& p)
{
    uint32_t n = 0;
    const SinkVertex* v = rm::transientVertices(p, &n);
    if (!v || n < p.vertexCount)
        return 0;
    float d2 = 0;
    for (uint32_t i = 0; i < p.vertexCount; i++)
        for (uint32_t j = i + 1; j < p.vertexCount; j++) {
            float dx = v[i].pos[0] - v[j].pos[0], dy = v[i].pos[1] - v[j].pos[1], dz = v[i].pos[2] - v[j].pos[2];
            d2 = fmaxf(d2, dx * dx + dy * dy + dz * dz);
        }
    return 0.5f * sqrtf(d2);
}

void LightingPass::sized(uint64_t sig, float sprite)
{
    if (sprite <= 0)
        return;
    SizeVotes& v = m_orbSize[sig];
    if (v.small + v.other < 1000)
        (sprite < m_smallSize ? v.small : v.other)++;
}

void LightingPass::learn(uint64_t sig, const float col[3])
{
    if (m_orbSigs.size() < 64 && std::find(m_orbSigs.begin(), m_orbSigs.end(), sig) == m_orbSigs.end())
        m_orbSigs.push_back(sig);
    if (col[0] >= 0.0f)
        memcpy(m_orbTint[sig].c, col, sizeof(float) * 3);
}

// the orb's light: at the mesh's translation (camera space), the health orbs' green (a tinted pickup: its own hue)
void LightingPass::orb(const float pos[3], Light* l, uint32_t frame, uint64_t sig)
{
    memcpy(l->pos, pos, sizeof l->pos);
    l->radius = m_dynRadius;
    static int logged;
    if (logOn() && logged < 40 && (frame % 50) == 0)
        logged++, fprintf(stderr, "hulk-app: lighting: orb f%u at %.2f %.2f %.2f\n", frame, pos[0], pos[1], pos[2]);
    l->colour[0] = m_orbColour[0], l->colour[1] = m_orbColour[1], l->colour[2] = m_orbColour[2], l->colour[3] = 1.0f;
    auto it = m_orbTint.find(sig);
    if (it != m_orbTint.end())
        memcpy(l->colour, it->second.c, sizeof(float) * 3);
    auto sz = m_orbSize.find(sig);                     // (D254: a small orb's light is dimmer, and shorter)
    bool small = sz != m_orbSize.end() && sz->second.small > sz->second.other;
    if (small) {
        for (int k = 0; k < 3; k++)
            l->colour[k] *= m_smallStrength;
        l->radius = m_dynRadius * m_smallRadius;
    }
    static int every = -1;                              // HULK_ORB_LOG=N: each orb light every N frames, with its kind
    if (every < 0)
        every = getenv("HULK_ORB_LOG") ? atoi(getenv("HULK_ORB_LOG")) : 0;
    if (every > 0 && frame % (unsigned)every == 0)
        fprintf(stderr, "hulk-app: orb f%u mesh%u sprite %.2f votes %u/%u %s at %.1f %.1f %.1f night %.2f\n", frame,
                (unsigned)(sig >> 32), m_spriteSize, sz != m_orbSize.end() ? sz->second.small : 0,
                sz != m_orbSize.end() ? sz->second.other : 0, small ? "small" : "full", pos[0], pos[1], pos[2],
                rm::nightAmount());
}

// whulk1: the characters' look (fs_px_stage.sh PX_CHAR, docs/lighting.md "Characters"). Every draw of the skin vertex
// programs (play3: only the Hulk, texture 1209 in every location, and so every co-op Hulk; vertex program 6 draws are
// trees and bushes, but in play3 mostly fences, wire, poles and signs: wsway1) takes the per-pixel program fs_px_char
// (the generic combiner); its u_rmChar is set for each such draw (zero: the faithful per-pixel light).
// The rim's strength follows the night (rm::nightAmount, the rooms' fog): by day only a little of the key light's,
// at night the key (moon) light's, the night lights' near the figure and the night sky's (the fog colour, lifted).
// wskin2 (docs/multiplayer.md 6.5 and 20): a co-op Hulk wearing player 0's skin (a mission's forced skin, or every Hulk
// in the main actor's where the heaps keep only that one) is drawn with a tint of his own, the user's rule for forced
// skins. The module tags his model's draws (gfx/skins.c: DrawPacket::instance "HULK" << 32 | k, k the co-op player);
// they take fs_px_chartint (fs_px_char's program with fs_px_stage.sh PX_TINT), u_rmTint player k's tint. Picture only:
// the game never sees it.
// HULK_SKIN_TINT=r,g,b,s[;r,g,b,s] (tuning) sets players 1 and 2's.
const float* LightingPass::tintOf(const DrawPacket& p)
{
    static float tint[3][4] = {{0, 0, 0, 0}, {1.0f, 0.38f, 0.3f, 0.6f}, {0.42f, 0.55f, 1.0f, 0.6f}};
    static int read;
    if (!read) {
        read = 1;
        if (const char* e = getenv("HULK_SKIN_TINT"))
            sscanf(e, "%f,%f,%f,%f;%f,%f,%f,%f", &tint[1][0], &tint[1][1], &tint[1][2], &tint[1][3], &tint[2][0],
                   &tint[2][1], &tint[2][2], &tint[2][3]);
    }
    if ((p.instance >> 32) != 0x48554c4bu)
        return nullptr;
    uint32_t k = (uint32_t)p.instance & 0xff;
    return k >= 1 && k <= 2 && tint[k][3] > 0.0f ? tint[k] : nullptr;
}

void LightingPass::character(const DrawPacket& p)
{
    float u[3][4] = {};
    if (m_char && !m_charAbOff && p.viewMode == 0) {
        float night = rm::nightAmount();
        u[0][0] = 1.0f;
        u[0][1] = m_cKeyRim * (0.35f + 0.65f * night);
        u[0][2] = m_cCityRim;
        u[0][3] = m_cWrap;
        float fog[3];
        if (night > 0.0f && rm::nightFogColour(fog)) {
            float lum = 0.3f * fog[0] + 0.59f * fog[1] + 0.11f * fog[2];
            float k = m_cSkyRim * night / fmaxf(lum, 0.04f) * 0.25f;   // (the fog's hue at a luminance of 0.25 x)
            for (int i = 0; i < 3; i++)
                u[1][i] = fminf(fog[i] * k, 1.0f);
        }
        u[1][3] = m_cBump;
        u[2][0] = 1.0f, u[2][1] = 0.8f, u[2][2] = 0.65f;              // (the wrapped light a little warm)
        u[2][3] = m_cKnee;
    }
    bgfx::setUniform(m_uChar, u, 3);
    if (const float* t = tintOf(p))
        bgfx::setUniform(m_uTint, t);
}

void LightingPass::AbTimer::turn(bool& off)
{
    static int every = -1;
    if (every < 0)
        every = getenv("HULK_CHAR_AB") ? atoi(getenv("HULK_CHAR_AB")) : 0;
    if (every <= 0)
        return;
    const bgfx::Stats* st = bgfx::getStats();
    if (st && frame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
        int k = off ? 0 : 1;
        gpu[k] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
        cpu[k] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
        n[k]++;
    }
    if (++frame >= (unsigned)every) {
        frame = 0;
        off = !off;
        if (++turns % 20 == 0 && n[0] && n[1])
            fprintf(stderr, "hulk-app: character lighting cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                    "(%u / %u frames, %ux%u)\n", gpu[0] / n[0], gpu[1] / n[1], cpu[0] / n[0], cpu[1] / n[1], n[0], n[1],
                    st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0);
    }
}

// HULK_LIGHT_DUMP=a:b[:path]: every draw of presented frames a..b, one line each (identification of glow draws)
class LightDump final : public rm::Pass {
  public:
    const char* name() const override { return "lightdump"; }
    int order() const override { return 100; }
    void open()
    {
        m_on = 0;
        if (const char* e = getenv("HULK_LIGHT_DUMP")) {
            char path[512] = "light-dump.txt";
            if (sscanf(e, "%u:%u:%511s", &m_a, &m_b, path) >= 2) {
                m_f = fopen(path, "w");
                m_on = m_f != nullptr;
            }
        }
    }
    void draw(const DrawPacket& p) override
    {
        if (m_on < 0)
            open();
        m_inFrame = m_on > 0 && p.frame >= m_a && p.frame <= m_b;
        if (!m_on || p.frame < m_a || p.frame > m_b)
            return;
        const float* c = p.vertexConstants;
        bool ff = p.vertexProgram == 0 && c && p.vertexConstantCount >= 4;
        fprintf(m_f, "f%u d%u pass%u vm%u vp%u k%u buf%u tr%u n%u/%u st%u/%u/%u/%u bl%u:%u:%u:%u dt%u dw%u "
                "cull%u lit%u fog%u mat%08x/%08x/%08x/%08x amb%08x tf%.2f,%.2f,%.2f,%.2f cmb=%s t=(%.2f %.2f %.2f) "
                "q%u pipe%u inst%llx\n",
                p.frame, p.drawIndex, p.pass, p.viewMode, p.vertexProgram, p.shaderKind, p.bufferOwner,
                p.transient != kSinkNone, p.count, p.vertexCount, p.stage[0].ordinal, p.stage[1].ordinal,
                p.stage[2].ordinal, p.stage[3].ordinal, p.state.blend, p.state.srcBlend, p.state.dstBlend,
                p.state.blendOp, p.state.depthTest, p.state.depthWrite, p.state.cull, p.lighting, p.fog, p.material[0],
                p.material[1], p.material[2], p.material[3], p.ambient, p.frag[3][0], p.frag[3][1], p.frag[3][2],
                p.frag[3][3], p.combinerKey, ff ? c[3] : 0.f, ff ? c[7] : 0.f, ff ? c[11] : 0.f, p.query != kSinkNone,
                p.pipeline, (unsigned long long)p.instance);
        if (p.lighting && p.lights)
            for (int i = 0; i < 8; i++)
                if (p.lights[i].on)
                    fprintf(m_f, "   L%d type%d col %.2f %.2f %.2f pos %.1f %.1f %.1f dir %.2f %.2f %.2f r%.1f\n", i,
                            p.lights[i].type, p.lights[i].diffuse[0], p.lights[i].diffuse[1], p.lights[i].diffuse[2],
                            p.lights[i].position[0], p.lights[i].position[1], p.lights[i].position[2],
                            p.lights[i].direction[0], p.lights[i].direction[1], p.lights[i].direction[2],
                            p.lights[i].range);
    }
    // (wr3a) the frame's passes, copies and effect quads between the draws
    void passSet(uint16_t game, const SinkPass& p) override
    {
        if (m_on > 0 && m_inFrame)
            fprintf(m_f, "PASS game%u view%u target%s%x clear%x %u,%u %ux%u\n", game, p.id,
                    p.target == kSinkTargetScene ? "scene" : "", p.target == kSinkTargetScene ? 0 : p.target,
                    p.clearFlags, p.x, p.y, p.w, p.h);
    }
    void copy(uint16_t pass, const SinkTarget& dst) override
    {
        if (m_on > 0 && m_inFrame)
            fprintf(m_f, "COPY pass%u -> tex%u fb%u\n", pass, dst.texture, dst.frameBuffer);
    }
    void fx(const FxPacket& p) override
    {
        if (m_on > 0 && m_inFrame)
            fprintf(m_f, "FX pass%u prog%u quad %.0f,%.0f-%.0f,%.0f tex%u,%u n%u state%x target %ux%u\n", p.pass,
                    p.program, p.x0, p.y0, p.x1, p.y1, p.texture[0], p.texture[1], p.textures, p.state,
                    p.targetWidth, p.targetHeight);
    }
    void vertices(uint32_t, const SinkVertexData& d) override
    {
        if (m_on <= 0 || d.count > 64 || !d.packed)
            return;
        double c[4] = {0, 0, 0, 0};
        for (uint32_t i = 0; i < d.count; i++)
            for (int k = 0; k < 4; k++)
                c[k] += (d.vertices[i].colour0 >> (8 * k) & 255) / 255.0 / d.count;
        fprintf(m_f, "VB owner%u n%u key%016llx flags%x prim%u bgra %.2f %.2f %.2f %.2f\n", d.owner, d.count,
                (unsigned long long)texpack_xxh64(d.packed, (size_t)d.count * d.packedStride), d.vertexFlags, d.primKind,
                c[0], c[1], c[2], c[3]);
    }
    void packet(DrawPacket& p) override
    {
        if (m_on < 0)
            open();
        static int n = -1;
        static unsigned hide[16];
        if (n < 0) {
            n = 0;
            if (const char* e = getenv("HULK_LIGHT_HIDE"))
                while (n < 16 && *e) {
                    hide[n++] = (unsigned)strtoul(e, (char**)&e, 10);
                    if (*e == ',')
                        e++;
                }
        }
        for (int i = 0; i < n; i++)
            if (p.stage[0].ordinal == hide[i])
                p.state.writeMask = 0;
    }
    void frame() override
    {
        if (m_on > 0)
            fflush(m_f);
    }

  private:
    int m_on = -1;
    bool m_inFrame = false;
    unsigned m_a = 0, m_b = 0;
    FILE* m_f = nullptr;
};
HULK_RM_REGISTER_PASS(LightDump);

} // namespace

bool rm::orbAt(uint32_t sinkTexture, const float cam[3])
{
    return sinkTexture != kSinkNone && s_rmPass_LightingPass.orbAt(sinkTexture, cam);
}

// (rm_pass.h) wlinux2: a draw of ours submitted again by another pass: its samplers bound again. wvk1: on every
// renderer (Metal read zeros for them: the far field's rooms took no shadows or city lights on macOS only)
void rm::lightingRebind(const DrawPacket& q)
{
    s_rmPass_LightingPass.rebind(q);
    rm::particlesRebind(q);
    rm::waterRebind(q);
}
// (rm_pass.h) wvk1: a kept HUD-tail draw (whud1) going to the sink outside the draw hooks: the lighting pass's
// uniforms and samplers for it, as its draw hook gives a draw outside the world pass (no shadows, no city lights)
void rm::tailBind(const DrawPacket& q)
{
    s_rmPass_LightingPass.draw(q);
}

// (rm_pass.h) a runner shader by name for this renderer's profile, made once; 0xffff when there is none
uint16_t rm::loadShader(const char* name)
{
    static std::unordered_map<std::string, uint16_t> made;
    auto it = made.find(name);
    if (it != made.end())
        return it->second;
    uint16_t h = kInvalid;
    const char* prof = profile();
    for (const RmEmbeddedShader* s = g_rm_shaders; s->name; s++)
        if (!strcmp(s->name, name) && !strcmp(s->profile, prof)) {
            bgfx::ShaderHandle sh = bgfx::createShader(bgfx::makeRef(s->data, s->size));
            if (bgfx::isValid(sh))
                h = sh.idx;
            break;
        }
    made[name] = h;
    return h;
}
