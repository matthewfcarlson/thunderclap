// Ground Craters, the runner's side (wcrater1; gfx/craters.c, gfx/crater_geom.h, docs/destruction.md "Craters";
// Gameplay Options > Ground Craters).
//
// The module keeps the craters (where, how wide and deep) and hands them over at each present (gfx_quality 0x113: a
// block of words, crater_geom.h); its collision cuts the room faces a crater reaches by the crater's grid and moves
// their corners by crater_geom.h's offset. Here the room draws get the same: a room draw (an unlit fixed-function
// buffer draw of the world, its vertices in world space) whose buffer reaches a crater is drawn from buffers of ours,
// its triangles in the crater's square cut by the same grid and moved by the same offset, so the game's own texture,
// baked light, fog and every later pass (shadows, reflections, TAA) follow the bowl. The bowl is darkened towards its
// centre (scorched, in its own shade) and the rim roughened a little (picture only: within a tenth of a unit of the
// collision). late() swaps the buffers before the other passes' hooks, as breakable.cpp's cut rooms do.
//
// Picture only: nothing here reads or writes the module's memory but that block. With Breakable Buildings on too, a
// room draw a building cuts is left to breakable.cpp (it runs after this pass and keeps its own cut of the original
// buffer); the game's decals are left alone (decals.cpp's).
//
// Knobs: HULK_CRATER_LOG=1 (blocks, cut draws), HULK_CRATER_AB=N (the cut off and on in turns of N presents),
// HULK_CRATER_LOOK=dark,rough (the bowl's darkening 0..1, the rim's roughness in units).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "../../gfx/crater_geom.h"
#include "interp.h"
#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"

using namespace hulk::pddi;

namespace {

int logLevel()
{
    static int l = -1;
    if (l < 0)
        l = getenv("HULK_CRATER_LOG") ? atoi(getenv("HULK_CRATER_LOG")) : 0;
    return l;
}
uint32_t hash32(uint32_t x)
{
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
// a smooth value noise of the ground's x, z (the rim's roughness): -1..1
float noise2(float x, float z)
{
    float fx = floorf(x), fz = floorf(z);
    int ix = (int)fx, iz = (int)fz;
    float tx = x - fx, tz = z - fz;
    auto h = [](int a, int b) { return (hash32((uint32_t)a * 0x8da6b343u ^ (uint32_t)b * 0xd8163841u) & 0xffff) / 32767.5f - 1.0f; };
    float sx = tx * tx * (3 - 2 * tx), sz = tz * tz * (3 - 2 * tz);
    float a = h(ix, iz) + (h(ix + 1, iz) - h(ix, iz)) * sx;
    float b = h(ix, iz + 1) + (h(ix + 1, iz + 1) - h(ix, iz + 1)) * sx;
    return a + (b - a) * sz;
}

struct Look {
    float dark = 0.45f, rough = 0.09f;
};
const Look& look()
{
    static Look l;
    static bool done;
    if (!done) {
        done = true;
        if (const char* e = getenv("HULK_CRATER_LOOK"))
            sscanf(e, "%f,%f", &l.dark, &l.rough);
    }
    return l;
}

struct VB {
    std::vector<SinkVertex> v;
    uint32_t flags = 0;
    float lo[3], hi[3];
};
struct Cut {
    uint32_t digest = 0;
    uint32_t rvb = kSinkNone, rib = kSinkNone, count = 0, verts = 0;
    uint32_t lastUse = 0;
};

class CraterPass final : public rm::Pass {
  public:
    const char* name() const override { return "craters"; }
    int order() const override { return 5; }      // (before breakable.cpp's 6: a building's cut keeps its own buffer)

    // ---- the module's block (app.cpp)
    void block(const uint32_t* w, uint32_t n)
    {
        if (n < 3)
            return;
        bool on = (w[1] & 0x80000000u) != 0;
        uint32_t nc = w[1] & 0xffffu;
        if (on != m_armed && logLevel())
            fprintf(stderr, "hulk-app: crater: the row is %s\n", on ? "on" : "off");
        m_armed = on;
        if (!m_armed) {
            m_vb.clear();
            m_ib.clear();
        }
        if (w[2] == m_version && nc == m_c.size())
            return;
        m_version = w[2];
        m_c.clear();
        for (uint32_t i = 0; i < nc && 3 + (i + 1) * CR_REC <= n; i++) {
            cr_crater c;
            memcpy(&c, &w[3 + i * CR_REC + 1], sizeof c);
            m_c.push_back(c);
        }
        if (logLevel())
            fprintf(stderr, "hulk-app: crater: %zu craters (version %u)\n", m_c.size(), m_version);
    }

    // ---- the rooms' buffers (kept while the row is on)
    void vertices(uint32_t buf, const SinkVertexData& d) override
    {
        m_vb.erase(buf);
        dropCuts(buf);
        if (!m_armed || !d.vertices || !d.count || d.primKind > 1 || d.count > 65535)
            return;
        VB& b = m_vb[buf];
        b.v.assign(d.vertices, d.vertices + d.count);
        b.flags = d.vertexFlags;
        for (int k = 0; k < 3; k++)
            b.lo[k] = 1e30f, b.hi[k] = -1e30f;
        for (const SinkVertex& v : b.v)
            for (int k = 0; k < 3; k++)
                b.lo[k] = std::min(b.lo[k], v.pos[k]), b.hi[k] = std::max(b.hi[k], v.pos[k]);
    }
    void buffersDropped(uint32_t buf) override
    {
        m_vb.erase(buf);
        dropCuts(buf);
    }
    void indices(uint32_t ib, const uint16_t* idx, uint32_t n) override
    {
        m_ib.erase(ib);
        if (m_armed && idx && n)
            m_ib[ib].assign(idx, idx + n);
    }
    void indicesDropped(uint32_t ib) override { m_ib.erase(ib); }

    void late(DrawPacket& p) override
    {
        if (m_c.empty() || m_abOff || p.viewMode != 0 || p.vertexProgram != 0 || p.lighting ||
            p.transient != kSinkNone || p.query != kSinkNone || p.state.prim > 1)
            return;
        if (p.count == 66 && p.indexBuffer == kSinkNone && p.state.blend && !p.state.depthWrite)
            return;                                     // (the game's decals: decals.cpp's)
        auto vi = m_vb.find(p.vertexBuffer);
        if (vi == m_vb.end())
            return;
        const VB& vb = vi->second;
        uint32_t dig = digest(vb.lo, vb.hi);
        if (!dig)
            return;
        CutKey key = {p.vertexBuffer, p.indexBuffer, p.firstIndex, p.count, p.state.prim};
        Cut& c = m_cuts[key];
        c.lastUse = m_present;
        if (c.digest != dig && !prepare(c, vb, p, dig))
            return;
        if (c.rvb == kSinkNone || c.rib == kSinkNone)
            return;
        p.vertexBuffer = c.rvb;
        p.indexBuffer = c.rib;
        p.firstIndex = 0;
        p.count = c.count;
        p.vertexCount = c.verts;
        p.state.prim = 0;
        m_cutDraws++;
    }

    void frame() override
    {
        m_present++;
        if (const char* e = getenv("HULK_CRATER_AB")) {
            int n = atoi(e);
            m_abOff = n > 0 && (m_present / (uint32_t)n) % 2 == 1;
        }
        if (m_present % 600 == 0) {
            for (auto it = m_cuts.begin(); it != m_cuts.end();) {     // (cuts of rooms no longer drawn)
                if (m_present - it->second.lastUse > 600) {
                    interp_destroy(2, it->second.rvb, it->second.rib);
                    it = m_cuts.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (logLevel() && m_present % 300 == 0 && !m_c.empty())
            fprintf(stderr, "hulk-app: crater: %zu craters, %.1f cut draws a frame, %zu cuts, %zu room buffers kept\n",
                    m_c.size(), m_cutDraws / 300.0, m_cuts.size(), m_vb.size());
        if (m_present % 300 == 0)
            m_cutDraws = 0;
    }

  private:
    struct CutKey {
        uint32_t vb, ib, first, count, prim;
        bool operator<(const CutKey& o) const
        {
            return std::tie(vb, ib, first, count, prim) < std::tie(o.vb, o.ib, o.first, o.count, o.prim);
        }
    };
    // the craters reaching a box (0: none)
    uint32_t digest(const float* lo, const float* hi) const
    {
        uint32_t h = 0;
        for (const cr_crater& c : m_c)
            if (cr_touches(&c, lo, hi)) {
                uint32_t w[6];
                memcpy(w, &c, sizeof w);
                h = h ? h : 2166136261u;
                for (int k = 0; k < 6; k++)
                    h = (h ^ w[k]) * 16777619u;
            }
        return h;
    }
    void dropCuts(uint32_t vb)
    {
        for (auto it = m_cuts.begin(); it != m_cuts.end();)
            if (it->first.vb == vb) {
                interp_destroy(2, it->second.rvb, it->second.rib);
                it = m_cuts.erase(it);
            } else {
                ++it;
            }
    }
    static SinkVertex lerpV(const SinkVertex& a, const SinkVertex& b, float t)
    {
        SinkVertex r = t < 0.5f ? a : b;
        for (int k = 0; k < 3; k++) {
            r.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * t;
            r.normal[k] = a.normal[k] + (b.normal[k] - a.normal[k]) * t;
            r.weight[k] = a.weight[k] + (b.weight[k] - a.weight[k]) * t;
        }
        for (int s = 0; s < 4; s++)
            for (int k = 0; k < 2; k++)
                r.uv[s][k] = a.uv[s][k] + (b.uv[s][k] - a.uv[s][k]) * t;
        auto mix = [&](uint32_t x, uint32_t y) {
            uint32_t o = 0;
            for (int i = 0; i < 32; i += 8) {
                float u = (float)(x >> i & 0xff), v = (float)(y >> i & 0xff);
                o |= (uint32_t)(u + (v - u) * t + 0.5f) << i;
            }
            return o;
        };
        r.colour0 = mix(a.colour0, b.colour0);
        r.colour1 = mix(a.colour1, b.colour1);
        return r;
    }
    static void split(const std::vector<SinkVertex>& in, int axis, float at, std::vector<SinkVertex>& lo,
                      std::vector<SinkVertex>& hi)
    {
        lo.clear(), hi.clear();
        size_t n = in.size();
        for (size_t i = 0; i < n; i++) {
            const SinkVertex& a = in[i];
            const SinkVertex& b = in[(i + 1) % n];
            float da = a.pos[axis] - at, db = b.pos[axis] - at;
            if (da <= 0)
                lo.push_back(a);
            if (da >= 0)
                hi.push_back(a);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                SinkVertex q = lerpV(a, b, da / (da - db));
                q.pos[axis] = at;
                lo.push_back(q), hi.push_back(q);
            }
        }
    }
    // a corner moved into the bowl: crater_geom.h's offset, a little roughness about the rim, darker inside
    static void move(SinkVertex& v, const std::vector<cr_crater>& cs)
    {
        float p[3] = {v.pos[0], v.pos[1], v.pos[2]};
        float off = cr_offset(cs.data(), (int)cs.size(), p);
        float share = cr_depth_share(cs.data(), (int)cs.size(), p);
        if (off == 0.0f && share == 0.0f)
            return;
        // (roughness: strongest where the rim is, none at the square's edge or the bowl's centre)
        float rim = share > 0 ? 4.0f * share * (1.0f - share) : 0.0f;
        v.pos[1] += off + look().rough * rim * noise2(p[0] * 1.7f, p[2] * 1.7f);
        float k = 1.0f - look().dark * std::min(1.0f, share * 1.6f);
        uint32_t c = v.colour0, o = c & 0xff000000u;
        for (int ch = 0; ch < 24; ch += 8)
            o |= (uint32_t)std::min(255.0f, (float)(c >> ch & 0xff) * k) << ch;
        v.colour0 = o;
    }
    void cutTri(std::vector<SinkVertex>& out, std::vector<uint32_t>& ix, const SinkVertex* t,
                const std::vector<cr_crater>& cs)
    {
        float lo[3], hi[3];
        for (int k = 0; k < 3; k++) {
            lo[k] = std::min(t[0].pos[k], std::min(t[1].pos[k], t[2].pos[k]));
            hi[k] = std::max(t[0].pos[k], std::max(t[1].pos[k], t[2].pos[k]));
        }
        std::vector<std::vector<SinkVertex>> cur(1), nxt;
        cur[0].assign(t, t + 3);
        std::vector<SinkVertex> a, b;
        for (const cr_crater& c : cs) {
            if (!cr_touches(&c, lo, hi))
                continue;
            int n = cr_cells(&c);
            for (int axis = 0; axis < 3; axis += 2) {
                nxt.clear();
                for (auto& poly : cur) {
                    std::vector<SinkVertex> rest = poly;
                    for (int k = 0; k <= n && rest.size() >= 3; k++) {
                        split(rest, axis, cr_line(&c, axis, k), a, b);
                        if (a.size() >= 3)
                            nxt.push_back(a);
                        rest = b;
                    }
                    if (rest.size() >= 3)
                        nxt.push_back(rest);
                }
                cur.swap(nxt);
            }
        }
        for (auto& poly : cur) {
            uint32_t v0 = (uint32_t)out.size();
            for (SinkVertex v : poly) {
                move(v, cs);
                out.push_back(v);
            }
            for (size_t k = 1; k + 1 < poly.size(); k++)
                ix.push_back(v0), ix.push_back(v0 + (uint32_t)k), ix.push_back(v0 + (uint32_t)k + 1);
        }
    }
    bool prepare(Cut& c, const VB& vb, const DrawPacket& p, uint32_t dig)
    {
        if (c.rvb != kSinkNone || c.rib != kSinkNone)
            interp_destroy(2, c.rvb, c.rib);
        c.rvb = c.rib = kSinkNone;
        c.digest = dig;
        std::vector<cr_crater> cs;
        for (const cr_crater& k : m_c)
            if (cr_touches(&k, vb.lo, vb.hi))
                cs.push_back(k);
        // the draw's triangles (indexed or not, a list or a strip)
        std::vector<uint32_t> tri;
        if (p.indexBuffer != kSinkNone) {
            auto ii = m_ib.find(p.indexBuffer);
            if (ii == m_ib.end())
                return false;
            const std::vector<uint16_t>& ix = ii->second;
            uint32_t a = p.firstIndex, e = std::min<uint32_t>(p.firstIndex + p.count, (uint32_t)ix.size());
            if (p.state.prim == 0)
                for (uint32_t i = a; i + 2 < e; i += 3)
                    tri.push_back(ix[i]), tri.push_back(ix[i + 1]), tri.push_back(ix[i + 2]);
            else
                for (uint32_t i = a; i + 2 < e; i++) {
                    uint32_t x = ix[i], y = ix[i + 1], z = ix[i + 2];
                    if (x == y || y == z || x == z)
                        continue;
                    if ((i - a) & 1)
                        std::swap(y, z);
                    tri.push_back(x), tri.push_back(y), tri.push_back(z);
                }
        } else {
            uint32_t e = std::min<uint32_t>(p.count, (uint32_t)vb.v.size());
            if (p.state.prim == 0)
                for (uint32_t i = 0; i + 2 < e; i += 3)
                    tri.push_back(i), tri.push_back(i + 1), tri.push_back(i + 2);
            else
                for (uint32_t i = 0; i + 2 < e; i++) {
                    uint32_t x = i, y = i + 1, z = i + 2;
                    if (i & 1)
                        std::swap(y, z);
                    tri.push_back(x), tri.push_back(y), tri.push_back(z);
                }
        }
        std::vector<SinkVertex> v = vb.v;
        std::vector<uint32_t> ix;
        ix.reserve(tri.size() + 1024);
        size_t pieces = 0;
        for (size_t i = 0; i + 2 < tri.size(); i += 3) {
            if (tri[i] >= vb.v.size() || tri[i + 1] >= vb.v.size() || tri[i + 2] >= vb.v.size())
                continue;
            const SinkVertex t[3] = {vb.v[tri[i]], vb.v[tri[i + 1]], vb.v[tri[i + 2]]};
            float lo[3], hi[3];
            for (int k = 0; k < 3; k++) {
                lo[k] = std::min(t[0].pos[k], std::min(t[1].pos[k], t[2].pos[k]));
                hi[k] = std::max(t[0].pos[k], std::max(t[1].pos[k], t[2].pos[k]));
            }
            bool reach = false;
            for (const cr_crater& k : cs)
                reach |= cr_touches(&k, lo, hi) != 0;
            if (!reach || v.size() > 60000) {
                ix.push_back(tri[i]), ix.push_back(tri[i + 1]), ix.push_back(tri[i + 2]);
                continue;
            }
            size_t before = ix.size();
            cutTri(v, ix, t, cs);
            pieces += (ix.size() - before) / 3;
        }
        if (v.size() > 65535)
            return false;                                // (left uncut: the draw keeps its own buffers)
        SinkVertexData d = {};
        d.vertices = v.data();
        d.count = (uint32_t)v.size();
        d.vertexFlags = vb.flags;
        d.primKind = 0;
        c.rvb = hulk_gfx_sink_update_vertex_buffer(kSinkNone, &d);
        std::vector<uint16_t> i16(ix.begin(), ix.end());
        if (i16.empty())
            i16.assign(3, 0);
        c.rib = hulk_gfx_sink_update_index_buffer(kSinkNone, i16.data(), (uint32_t)i16.size(), 0);
        c.count = (uint32_t)i16.size();
        c.verts = (uint32_t)v.size();
        if (logLevel())
            fprintf(stderr, "hulk-app: crater: room draw vb %u: %zu craters, %zu triangles of ours, %zu vertices\n",
                    p.vertexBuffer, cs.size(), pieces, v.size());
        return c.rvb != kSinkNone && c.rib != kSinkNone;
    }

    bool m_armed = false, m_abOff = false;
    uint32_t m_version = ~0u, m_present = 0;
    double m_cutDraws = 0;
    std::vector<cr_crater> m_c;
    std::unordered_map<uint32_t, VB> m_vb;
    std::unordered_map<uint32_t, std::vector<uint16_t>> m_ib;
    std::map<CutKey, Cut> m_cuts;
};
HULK_RM_REGISTER_PASS(CraterPass);

} // namespace

extern "C" void hulk_app_crater_block(const uint32_t* w, uint32_t n) { s_rmPass_CraterPass.block(w, n); }
