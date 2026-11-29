// The rain's cover (wpol2, docs/weather.md "Cover"; part of Video Options > Weather): rain stops under overhangs,
// bridges and awnings. A top-down depth map of the world's rooms around the camera (kSize^2 D16 over kExtent units,
// orthographic from straight above: each texel holds the highest room surface over it) tells the weather's shaders
// whether a point has anything above it (shaders/rm_cover.sh rmRainOpen): the streaks, the splashes, the ground's
// darkening and the puddles (fs_rm_rain.sc, fs_rm_wet.sc, fs_rm_ssrmask.sc) stop where it has, so ground under cover
// stays dry. The sun's shadow atlas is no stand-in: play3's sun is ~54 degrees up, so an overpass's shadow lies a
// bridge's height x 0.73 away from what it covers.
// - The rooms are static and in world space, so the map persists: each room draw (an unlit opaque fixed-function draw
//   of the world pass whose modelview is the view, as shadows.cpp's isWorld) is drawn into it once, the first time it
//   is seen, with its own constants (vs_rm_cast_ff: its modelview, then u_rmCast rows from its own inverse). Every room
//   draw seen is kept (its packet and constants) while its buffers live, so when the camera moves far enough that the
//   map is centred again (cleared), the rooms already loaded are drawn back in, kPerFrame a frame, seen on screen or
//   not. Steady state: no draws at all.
// - Drawn without textures (a railing's holes are cover), only while the weather shows (rm::weather(): rain or wet).
// Output only: nothing here reads or writes the module's memory.
#include "raincover.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <unordered_map>
#include <vector>

#include <bgfx/bgfx.h>

#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "shadows.h"
#include "weather.h"

using namespace hulk::pddi;

namespace {

const uint32_t kSize = 512;
const float kExtent = 256.0f;       // (units across: half a unit a texel)
const float kRecentre = 64.0f;      // (the camera this far from the centre: the map is centred again)
const float kUp = 200.0f, kRange = 400.0f;   // (the map's top above its centre, its depth range)
const float kBias = 0.7f;           // (cover is a surface more than this above the point: kerbs and slopes are not)
const int kPerFrame = 256;          // (kept rooms drawn back in a frame after a recentre)

int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_COVER_LOG") ? atoi(getenv("HULK_COVER_LOG")) : 0;
    return on;
}

struct Room {
    DrawPacket p;                    // (vertexConstants -> c below; the other pointers cleared)
    std::vector<float> c;
    uint32_t gen = 0;                // the map generation it was drawn into (0: not yet)
};

uint64_t keyOf(const DrawPacket& p)
{
    uint64_t k = (uint64_t)p.vertexBuffer * 0x9e3779b97f4a7c15ull ^ (uint64_t)p.indexBuffer * 0xc2b2ae3d27d4eb4full;
    return k ^ ((uint64_t)p.firstIndex << 32 | p.count) * 0x165667b19e3779f9ull;
}

class CoverPass;
CoverPass* s_pass;

class CoverPass final : public rm::Pass {
  public:
    CoverPass() { s_pass = this; }
    const char* name() const override { return "rain cover"; }
    // (submits from the draw hook: before the shadows (5) and the lighting (10))
    int order() const override { return 4; }
    void settingsChanged(const rm::Settings& s) override
    {
        m_enabled = s[rm::kWeather] != 0 || getenv("HULK_WEATHER");
        if (getenv("HULK_COVER") && atoi(getenv("HULK_COVER")) == 0)
            m_enabled = false;
        if (!m_enabled)
            m_rooms.clear(), m_todo.clear(), m_haveMap = false;
    }
    bool midFrame() const override { return m_enabled && showing() && !(m_abOff && m_abAll); }
    void sceneBegin(SinkPass&) override
    {
        m_view = midFrame() ? rm::newView() : rm::kNoView;
        m_viewSet = m_viewReady = false;
        m_frameView = false;
    }
    void vertices(uint32_t buf, const SinkVertexData&) override
    {
        dropBuffer(buf, false);
        // (written in consecutive frames: a dynamic buffer, never kept: it was drawn into the map again every frame)
        auto& w = m_written[buf];
        if (w.count && w.frame + 1 >= m_frameNo && w.frame != m_frameNo)
            w.dynamic = true;
        w.frame = m_frameNo, w.count++;
    }
    void buffersDropped(uint32_t buf) override
    {
        dropBuffer(buf, false);
        m_written.erase(buf);
    }
    void indicesDropped(uint32_t buf) override { dropBuffer(buf, true); }
    void indices(uint32_t buf, const uint16_t*, uint32_t) override { dropBuffer(buf, true); }
    void draw(const DrawPacket& p) override
    {
        if (!m_enabled || p.viewMode != 0 || p.vertexProgram != 0 || p.lighting || p.shaderKind > 2 || p.state.blend ||
            !p.state.depthWrite || p.transient != kSinkNone || p.query != kSinkNone || !p.vertexConstants ||
            p.vertexConstantCount < 8 || p.vertexBuffer == kSinkNone || !rm::passIsScene(p.pass))
            return;
        const float* c = p.vertexConstants;
        if (!m_frameView) {
            if (p.shaderKind < 1 || fabsf(c[16]) < 1e-6f || fabsf(c[21]) < 1e-6f)
                return;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++)
                    m_vw[i][j] = c[4 * i + j];
            m_frameView = true;
            centre();
        }
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                if (fabsf(c[4 * i + j] - m_vw[i][j]) > 1e-3f * (1.0f + fabsf(m_vw[i][j])))
                    return;                              // (not a room: its modelview is not the view)
        auto wr = m_written.find(p.vertexBuffer);
        if (wr != m_written.end() && wr->second.dynamic)
            return;
        uint64_t k = keyOf(p);
        auto it = m_rooms.find(k);
        if (it == m_rooms.end()) {
            Room& r = m_rooms[k];
            r.p = p;
            r.c.assign(c, c + 4 * p.vertexConstantCount);
            r.p.vertexConstants = nullptr;
            r.p.modelview = r.p.projection = r.p.view = nullptr;
            r.p.lights = nullptr;
            r.p.combinerKey = nullptr;
            r.p.programName = "";
            for (int s = 0; s < 4; s++)
                r.p.stage[s].texture = kSinkNone;
            m_byBuffer.emplace(p.vertexBuffer, k);
            if (p.indexBuffer != kSinkNone)
                m_byIndex.emplace(p.indexBuffer, k);
            it = m_rooms.find(k);
            m_seen++;
        }
        if (midFrame() && m_haveMap && it->second.gen != m_gen)
            stamp(it->second);
        // the rooms kept from before a recentre, a few a frame
        if (midFrame() && m_haveMap) {
            int n = 0;
            while (!m_todo.empty() && n < kPerFrame) {
                uint64_t t = m_todo.front();
                m_todo.pop_front();
                auto r = m_rooms.find(t);
                if (r != m_rooms.end() && r->second.gen != m_gen)
                    stamp(r->second), n++;
            }
        }
    }
    void frame() override
    {
        m_frameNo++;
        abCost();
        if (logOn() && ++m_frames % 300 == 0) {
            fprintf(stderr, "hulk-app: rain cover: %zu rooms kept, %.1f drawn into the map a frame (%u new), centre %.0f "
                    "%.0f %.0f, %zu waiting, %s (not drawn: %u no view, %u no program, %u singular)\n", m_rooms.size(),
                    m_stamps / 300.0, m_seen, m_cx, m_cy, m_cz, m_todo.size(), m_haveMap ? "map" : "no map", m_fail[0],
                    m_fail[1], m_fail[2]);
            m_stamps = 0, m_seen = 0, m_fail[0] = m_fail[1] = m_fail[2] = 0;
        }
        m_frameView = false;
    }

    void bind()
    {
        float u[2][4] = {};
        uint16_t tex = rm::kNoHandle;
        if (m_enabled && m_haveMap && m_map.tex != rm::kNoHandle && showing() && !m_abOff) {
            const bgfx::Caps* caps = bgfx::getCaps();
            bool bottom = caps && caps->originBottomLeft;
            u[0][0] = m_cx, u[0][1] = m_cz, u[0][2] = 2.0f / kExtent;
            static const int show = getenv("HULK_COVER_SHOW") ? atoi(getenv("HULK_COVER_SHOW")) : 0;
            u[0][3] = show ? 2.0f : 1.0f;                // (2: fs_rm_wet.sc shows the cover in red)
            u[1][0] = m_cy + kUp, u[1][1] = 1.0f / kRange, u[1][2] = kBias, u[1][3] = bottom ? 1.0f : -1.0f;
            tex = m_map.tex;
        } else {
            tex = rm::shadowDummy();
        }
        if (!bgfx::isValid(m_sCover))
            m_sCover = bgfx::createUniform("s_rmCover", bgfx::UniformType::Sampler);
        rm::uniform("u_rmCover", &u[0][0], 2);
        if (tex != rm::kNoHandle)
            rm::bindTexture(7, m_sCover.idx, tex, BGFX_SAMPLER_COMPARE_LEQUAL | BGFX_SAMPLER_U_CLAMP |
                                                      BGFX_SAMPLER_V_CLAMP);
    }

  private:
    static bool showing()
    {
        const rm::Weather& w = rm::weather();
        return w.rain > 0.001f || w.wet > 0.002f || w.puddles > 0.002f;
    }
    // the camera's world position from the frame's view; a new centre (cleared map) when it moved far from the old one
    void centre()
    {
        float cam[3];
        for (int i = 0; i < 3; i++)
            cam[i] = -(m_vw[0][i] * m_vw[0][3] + m_vw[1][i] * m_vw[1][3] + m_vw[2][i] * m_vw[2][3]);
        if (!midFrame() || m_view == rm::kNoView)
            return;
        if (!m_map.ensure(kSize, kSize, bgfx::TextureFormat::D16))
            return;
        bool far = !m_haveMap || fabsf(cam[0] - m_cx) > kRecentre || fabsf(cam[2] - m_cz) > kRecentre ||
                   fabsf(cam[1] - m_cy) > 60.0f;
        bool clear = far || m_newMap;
        if (far) {
            m_cx = floorf(cam[0] / 16.0f) * 16.0f, m_cz = floorf(cam[2] / 16.0f) * 16.0f;
            m_cy = floorf(cam[1] / 16.0f) * 16.0f;
            m_gen++;
            m_haveMap = true;
            m_todo.clear();
            for (auto& r : m_rooms)
                m_todo.push_back(r.first);
            if (logOn())
                fprintf(stderr, "hulk-app: rain cover: centred at %.0f %.0f %.0f (%zu rooms to draw back)\n", m_cx, m_cy,
                        m_cz, m_todo.size());
        }
        m_newMap = false;
        m_clearPending = m_clearPending || clear;
        m_viewReady = true;
        if (m_clearPending && m_todo.empty())
            setView();                                   // (a clear with nothing to draw back: the view does it)
    }
    // the map's view, set up at the frame's first draw into it (a frame drawing nothing into the map submits nothing:
    // an empty view touched every frame cost ~0.3 ms of GPU on studio)
    void setView()
    {
        if (m_viewSet)
            return;
        bgfx::setViewFrameBuffer(m_view, bgfx::FrameBufferHandle{m_map.fb});
        bgfx::setViewMode(m_view, bgfx::ViewMode::Sequential);
        bgfx::setViewRect(m_view, 0, 0, (uint16_t)kSize, (uint16_t)kSize);
        bgfx::setViewClear(m_view, m_clearPending ? BGFX_CLEAR_DEPTH : 0, 0, 1.0f, 0);
        bgfx::setViewTransform(m_view, nullptr, nullptr);
        rm::touch(m_view);
        m_clearPending = false;
        m_viewSet = true;
    }
    // a room into the map: world (x, z) -> clip x, y; the height below the map's top -> depth; as camera-space rows
    // through the room's own modelview (the view it was drawn with)
    void stamp(Room& r)
    {
        if (!m_viewReady) {
            m_fail[0]++;
            return;
        }
        setView();
        uint16_t prog = rm::program("vs_rm_cast_ff", "fs_rm_covercast");
        if (prog == rm::kNoHandle) {
            m_fail[1]++;
            return;
        }
        const float* c = r.c.data();
        float m[3][3], inv[3][3], t[3];
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++)
                m[i][j] = c[4 * i + j];
            t[i] = c[4 * i + 3];
        }
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (fabsf(det) < 1e-12f) {
            m_fail[2]++;
            return;
        }
        float id = 1.0f / det;
        inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id;
        inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
        inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
        inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id;
        inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
        inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
        inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id;
        inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
        inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
        const bgfx::Caps* caps = bgfx::getCaps();
        bool homog = caps && caps->homogeneousDepth;
        float s = 2.0f / kExtent;
        // world rows (a . P + o): x, z across; (top - y) / range the depth
        float a[3][3] = {{s, 0, 0}, {0, 0, s}, {0, -1.0f / kRange, 0}};
        float o[3] = {-m_cx * s, -m_cz * s, (m_cy + kUp) / kRange};
        float rows[4][4] = {};
        for (int k = 0; k < 3; k++) {
            // P_w = inv (P_c - t): a.P_w + o = (a.inv).P_c + o - (a.inv).t
            float rr[3];
            for (int j = 0; j < 3; j++)
                rr[j] = a[k][0] * inv[0][j] + a[k][1] * inv[1][j] + a[k][2] * inv[2][j];
            float w = o[k] - (rr[0] * t[0] + rr[1] * t[1] + rr[2] * t[2]);
            for (int j = 0; j < 3; j++)
                rows[k][j] = rr[j];
            rows[k][3] = w;
        }
        if (homog)
            for (int j = 0; j < 4; j++)
                rows[2][j] = 2.0f * rows[2][j] - (j == 3 ? 1.0f : 0.0f);
        rows[3][3] = 1.0f;
        DrawPacket q = r.p;
        q.vertexConstants = c;
        q.pipeline = prog;
        q.pass = m_view;
        q.fog = 0;
        q.state.depthTest = 1;
        q.state.depthFunc = 3;                           // (lequal)
        q.state.depthWrite = 1;
        q.state.blend = 0;
        q.state.cull = 0;
        q.state.stencil = 0;
        q.state.writeMask = 0;
        rm::uniform("u_rmCast", &rows[0][0], 4);
        rm::sinkDraw(q, "rain cover");
        r.gen = m_gen;
        m_stamps++, m_frameStamps++;
    }
    void dropBuffer(uint32_t buf, bool index)
    {
        auto& by = index ? m_byIndex : m_byBuffer;
        auto range = by.equal_range(buf);
        for (auto i = range.first; i != range.second; ++i)
            m_rooms.erase(i->second);
        by.erase(buf);
    }

    // HULK_COVER_AB=N: the lookups off and on in turns of N presented frames (GPU and render thread time a frame; the
    // map is kept up in both turns); HULK_COVER_AB=-N: the whole pass off and on (an on turn starts by drawing the
    // rooms the off turn missed, so it is an upper bound)
    void abCost()
    {
        static int n = -1;
        if (n < 0) {
            n = getenv("HULK_COVER_AB") ? atoi(getenv("HULK_COVER_AB")) : 0;
            m_abAll = n < 0;
            n = n < 0 ? -n : n;
        }
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        if (st && m_abFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin && showing()) {
            int i = m_abOff ? 0 : 1;
            m_abGpu[i] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_abCpu[i] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_abN[i]++;
            m_abStamps[i] += m_frameStamps;
        }
        m_frameStamps = 0;
        if (++m_abFrame >= (unsigned)n) {
            m_abFrame = 0;
            m_abOff = !m_abOff;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: rain cover cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u; %s; rooms drawn into the map %.2f / %.2f a frame)\n", m_abGpu[0] / m_abN[0],
                        m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1],
                        st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0, m_abAll ? "the whole pass" : "lookups",
                        m_abStamps[0] / m_abN[0], m_abStamps[1] / m_abN[1]);
        }
    }
    bool m_abOff = false, m_abAll = false;
    double m_abStamps[2] = {0, 0}, m_frameStamps = 0;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};

    bool m_viewReady = false, m_clearPending = false;
    struct Written {
        uint32_t frame = 0, count = 0;
        bool dynamic = false;
    };
    std::unordered_map<uint32_t, Written> m_written;
    uint32_t m_frameNo = 0;
    bool m_enabled = false, m_haveMap = false, m_newMap = true, m_viewSet = false, m_frameView = false;
    uint16_t m_view = rm::kNoView;
    float m_vw[3][4] = {}, m_cx = 0, m_cy = 0, m_cz = 0;
    uint32_t m_gen = 0, m_seen = 0;
    rm::Target m_map;
    std::unordered_map<uint64_t, Room> m_rooms;
    std::unordered_multimap<uint32_t, uint64_t> m_byBuffer, m_byIndex;
    std::deque<uint64_t> m_todo;
    bgfx::UniformHandle m_sCover = BGFX_INVALID_HANDLE;
    unsigned m_frames = 0, m_fail[3] = {0, 0, 0};
    double m_stamps = 0;
};
HULK_RM_REGISTER_PASS(CoverPass);

} // namespace

void rm::rainCoverBind()
{
    if (s_pass)
        s_pass->bind();
}
