// Breakable Buildings, the runner's side (wbreak1, D258 stage 1; gfx/breakable.c, gfx/break_geom.h,
// docs/destructible-buildings.md; developer mode > Gameplay Options > Breakable Buildings).
//
// The module keeps each breakable building's cell grid, which cells are solid and which are broken, the collapse and the
// rubble's heights, and hands them over at each present (gfx_quality 0x110: a block of words, break_geom.h). Everything
// here is picture only and follows those masks; nothing reads or writes the module's memory but that block.
//
// - The building's rooms: a room draw (an unlit fixed-function buffer draw of the world, its vertices in world space)
//   whose vertex buffer reaches a building's box is drawn from buffers of ours: its triangles in the box are cut by the
//   grid (the module's collision cut, break_geom.h), and the pieces the rule drops (a broken cell on either side) leave
//   the index buffer, which is made again when the masks change. late() swaps the buffers (before every other pass's
//   hooks, so the shadows' casters, reflections and TAA see the cut room too), as meshpack.cpp's model packs do.
// - The inside: the walls of each broken cell towards the cells still standing, drawn dark (concrete in shade) with the
//   debris program (identity instance), the floors a little lighter.
// - Chunks: a cell that breaks (the masks' difference) throws a big lump and a few small ones of the building's
//   colour, which fall onto the rubble or the street and fade after a few seconds, with dust; a collapse throws them
//   from every cell, floor by floor.
// - The rubble: the module's heightfield (the same corners its collision faces take), concrete coloured, strewn with
//   resting lumps.
// Drawn as Extra Debris draws (debris.cpp's placement: after the world's characters, before its translucents), with
// the room draw's constants, the key light, shadows and city lights.
//
// - wbreak3: break_view.h hands the buildings to the passes that draw what a building holds (farfield.cpp's far rooms,
//   decals.cpp, nightlights.cpp's lamps and shop fronts, shadows.cpp's kept far map); the chunks and dust follow Extra
//   Debris (fewer with it off, as on Handheld Battery).
//
// Knobs: HULK_BREAK_LOG=1 (blocks, cut rooms, chunks), HULK_BREAK_AB=N (our drawing and the cut off and on in turns).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <tuple>
#include <map>
#include <unordered_map>
#include <vector>

#include <bgfx/bgfx.h>

#include "../../gfx/break_geom.h"
#include "break_view.h"
#include "interp.h"
#include "nightlights.h"
#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "shadows.h"

using namespace hulk::pddi;

namespace {

int logLevel()
{
    static int l = -1;
    if (l < 0)
        l = getenv("HULK_BREAK_LOG") ? atoi(getenv("HULK_BREAK_LOG")) : 0;
    return l;
}
uint32_t hash32(uint32_t x)
{
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}
struct Rng {
    uint32_t s;
    float unit() { return (s = hash32(s + 0x9e3779b9u)) * (1.0f / 4294967296.0f); }
    float range(float a, float b) { return a + (b - a) * unit(); }
};

constexpr int kMaxB = BK_MAX_RECORDS;

struct Building {
    bool present = false, show = false;   // show: a HULK_BREAK_SHOW record (coloured by its number, never cut)
    uint32_t key = 0;
    uint32_t tint = 0;                     // (wbreak4) a show record's mission flags: 0x40000000 protected, 0x20000000 never collapses
    int state = 0;
    bk_foot foot = {};
    std::vector<uint32_t> fbits;
    uint32_t hash = 0, gridHash = 0;
    bk_grid g = {};
    uint32_t solid[BK_MASKW] = {}, removed[BK_MASKW] = {};
    uint8_t rub[BK_NX * BK_NZ] = {};
    float lo[3] = {}, hi[3] = {};
    uint32_t version = 0;          // the masks' (our buffers are made again when it moves)
    float rgb[3] = {0.55f, 0.53f, 0.50f};
};

struct Chunk {
    float p[3], v[3], w[3], q[4];
    float size, ground, life, age, rgb[3];
    uint8_t rest;
};
struct Puff {
    float p[3], v[3];
    float r0, r1, alpha, life, age, rgb[3], seed, turn;
};

// a room buffer as the sink got it (kept while a building may cut it)
struct VB {
    std::vector<SinkVertex> v;
    uint32_t flags = 0;
    float lo[3], hi[3];
};
// our buffers for one room draw (vertex buffer, index buffer, first index, count)
struct Cut {
    uint32_t gridHash = 0, version = ~0u;
    std::vector<SinkVertex> v;             // the room's vertices, then the pieces'
    std::vector<uint32_t> keep;            // the room's own triangles left whole (3 indices each)
    struct Piece {
        uint32_t v0;
        uint8_t n, ground, b;
        int16_t cell[4];
    };
    std::vector<Piece> pieces;
    uint32_t rvb = kSinkNone, rib = kSinkNone, count = 0;
    uint32_t lastUse = 0;
};

class BreakPass final : public rm::Pass {
  public:
    const char* name() const override { return "breakable"; }
    int order() const override { return 6; }
    // wbreak3 (2f): the chunks and dust a broken cell throws follow Extra Debris (off on Handheld Battery: fewer)
    void settingsChanged(const rm::Settings& s) override { m_rich = s[rm::kDebris] != 0; }

    // ---- the module's block (app.cpp)
    void block(const uint32_t* w, uint32_t n)
    {
        if (n < 2)
            return;
        m_armed = true;
        m_rowOn = (w[1] & 0x80000000u) != 0;
        uint32_t nb = w[1] & 0xffffu;
        bool seen[kMaxB] = {};
        const uint32_t* r = w + 2;
        for (uint32_t b = 0; b < nb && (uint32_t)(r - w) + BK_REC_FIXED <= n && r[0] >= BK_REC_FIXED &&
                             (uint32_t)(r - w) + r[0] <= n;
             b++, r += r[0]) {
            uint32_t key = r[1] & 0x8000ffffu;
            int slot = -1;
            for (int i = 0; i < kMaxB && slot < 0; i++)
                if (m_b[i].present && m_b[i].key == key && !seen[i])
                    slot = i;
            for (int i = 0; i < kMaxB && slot < 0; i++)
                if (!m_b[i].present && !seen[i])
                    slot = i;
            if (slot < 0)
                continue;
            seen[slot] = true;
            Building& B = m_b[slot];
            if (B.present && B.hash == r[2])
                continue;
            bk_grid g;
            for (int k = 0; k < 3; k++)
                memcpy(&g.o[k], &r[3 + k], 4), memcpy(&g.c[k], &r[6 + k], 4);
            g.n[0] = r[9] & 0xff, g.n[1] = r[9] >> 8 & 0xff, g.n[2] = r[9] >> 16 & 0xff;
            uint32_t gh = 2166136261u ^ key;
            for (int i = 3; i <= 15; i++)
                if (i != 10)
                    gh = (gh ^ r[i]) * 16777619u;
            bool fresh = !B.present || B.gridHash != gh;
            uint32_t oldRemoved[BK_MASKW];
            memcpy(oldRemoved, B.removed, sizeof oldRemoved);
            if (fresh)
                memset(oldRemoved, 0, sizeof oldRemoved);
            B.present = true;
            B.key = key;
            B.tint = r[1] & 0x60000000u;
            B.show = (r[1] & 0x80000000u) != 0;
            B.hash = r[2];
            B.gridHash = gh;
            B.g = g;
            int oldState = B.state;
            B.state = r[1] >> 16 & 0xff;
            memcpy(B.solid, &r[BK_REC_SOLID], sizeof B.solid);
            memcpy(B.removed, &r[BK_REC_SOLID + BK_MASKW], sizeof B.removed);
            memcpy(B.rub, &r[BK_REC_SOLID + 2 * BK_MASKW], sizeof B.rub);
            B.foot.x0 = (int32_t)r[11], B.foot.z0 = (int32_t)r[12];
            B.foot.w = (int32_t)(r[13] & 0xffff), B.foot.h = (int32_t)(r[13] >> 16);
            memcpy(&B.foot.ground, &r[14], 4), memcpy(&B.foot.roof, &r[15], 4);
            B.fbits.assign(r + BK_REC_FIXED, r + r[0]);
            B.foot.bits = B.fbits.data();
            for (int k = 0; k < 3; k++)
                B.lo[k] = g.o[k], B.hi[k] = g.o[k] + g.c[k] * (float)g.n[k];
            B.version++;
            if (fresh && !B.show)
                buildingColour(B);
            int broke = 0;
            int nc = g.n[0] * g.n[1] * g.n[2];
            for (int c = 0; c < nc; c++)
                if (!B.show && bk_bit(B.solid, c) && bk_bit(B.removed, c) && !bk_bit(oldRemoved, c)) {
                    breakCell(B, slot, c);
                    broke++;
                }
            if (logLevel() && (broke || fresh))
                fprintf(stderr, "hulk-app: break: building %d (key %08x): state %d, %dx%dx%d cells, %d broke now%s\n",
                        slot, key, B.state, g.n[0], g.n[1], g.n[2], broke, fresh ? " (new)" : "");
            m_meshDirty = true;
            // (break_view.h: the masks or the state, not the collapse's progress, which moves every update)
            if (fresh || oldState != B.state || memcmp(oldRemoved, B.removed, sizeof oldRemoved))
                m_serial++;
            if (fresh)
                m_setSerial++;
        }
        for (int s = 0; s < kMaxB; s++)
            if (!seen[s] && m_b[s].present) {
                m_b[s] = Building();
                m_meshDirty = true;
                m_serial++, m_setSerial++;
                if (logLevel())
                    fprintf(stderr, "hulk-app: break: building %d gone\n", s);
            }
        m_any = false;
        m_live.clear();
        for (int i = 0; i < kMaxB; i++) {
            const Building& B = m_b[i];
            m_any |= B.present;
            if (!B.present || B.show)
                continue;
            m_live.push_back(i);
            rm::BreakBuilding& v = m_view[i];
            v.state = B.state, v.g = B.g, v.foot = B.foot, v.solid = B.solid, v.removed = B.removed;
            memcpy(v.lo, B.lo, sizeof v.lo), memcpy(v.hi, B.hi, sizeof v.hi);
            v.gridHash = B.gridHash;
        }
    }

    // ---- break_view.h (the other passes' view of the buildings)
    bool armed() const { return m_armed && m_rowOn; }
    bool any() const { return m_any; }
    uint32_t serial() const { return m_serial; }
    uint32_t setSerial() const { return m_setSerial; }
    const rm::BreakBuilding* slot(int i) const
    {
        return i >= 0 && i < kMaxB && m_b[i].present && !m_b[i].show ? &m_view[i] : nullptr;
    }
    const std::vector<int>& live() const { return m_live; }

    // ---- the rooms' buffers (kept once the module said the row is on)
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
        if (!m_any || m_abOff || p.viewMode != 0 || p.vertexProgram != 0 || p.lighting || p.transient != kSinkNone ||
            p.query != kSinkNone || p.state.prim > 1)
            return;
        // wbreak3: the game's decals (66-vertex copies of the collision around a hit, blended, no depth writes) are
        // decals.cpp's to hide; cutting one swapped its buffer under the Lasting Decals fit, which then never bound its
        // depth copy for it (an unbound s_rmDecalDepth)
        if (p.count == 66 && p.indexBuffer == kSinkNone && p.state.blend && !p.state.depthWrite)
            return;
        auto vi = m_vb.find(p.vertexBuffer);
        if (vi == m_vb.end())
            return;
        const VB& vb = vi->second;
        bool meets = false;
        for (const Building& B : m_b)
            if (B.present && boxMeets(vb.lo, vb.hi, B.lo, B.hi))
                meets = true;
        if (!meets)
            return;
        CutKey key = {p.vertexBuffer, p.indexBuffer, p.firstIndex, p.count, p.state.prim};
        Cut& c = m_cuts[key];
        c.lastUse = m_present;
        if (!prepare(c, vb, p))
            return;
        p.vertexBuffer = c.rvb;
        p.indexBuffer = c.rib;
        p.firstIndex = 0;
        p.count = c.count;
        p.vertexCount = (uint32_t)c.v.size();
        p.state.prim = 0;
        m_cutDraws++;
    }

    // ---- our drawing (debris.cpp's placement)
    void draw(const DrawPacket& p) override
    {
        if (!m_any || m_done)
            return;
        if (!m_haveView) {
            if (p.viewMode == 0 && rm::passIsScene(p.pass) && p.vertexProgram == 0 && p.vertexConstants &&
                p.vertexConstantCount >= 56 && p.transient == kSinkNone && !p.lighting && !p.state.blend &&
                p.state.depthWrite && (p.shaderKind == 1 || p.shaderKind == 2)) {
                const float* c = p.vertexConstants;
                const float* q = c + 16;
                if (fabsf(q[14]) > 0.5f && fabsf(q[15]) < 1e-3f && fabsf(q[12]) < 1e-6f && fabsf(q[13]) < 1e-6f) {
                    memcpy(m_vc, c, sizeof m_vc);
                    memcpy(m_frag, p.frag, sizeof m_frag);
                    m_haveView = true;
                    m_worldPass = rm::currentGamePass();
                }
            }
            return;
        }
        if (rm::currentGamePass() != m_worldPass) {
            run(rm::sinkView(m_worldPass));
            return;
        }
        if (p.lighting && p.lights)
            sunFrom(p);
        if (p.viewMode == 0 && !p.state.blend && p.state.depthWrite) {
            m_scene = true;
            if (m_quad && (p.vertexProgram == 1 || p.vertexProgram == 2))
                m_skin = true;
            return;
        }
        if (p.state.stencil && (p.viewMode != 0 || p.state.blend))
            m_quad = true;
        if (m_scene && !p.state.stencil && ((m_skin && p.state.blend && !p.state.depthWrite) || p.viewMode != 0)) {
            run(p.pass);
            rm::lightingRebind(p);
        }
    }
    void copy(uint16_t, const SinkTarget&) override
    {
        if (m_any && m_haveView && !m_done)
            run(rm::sinkView(m_worldPass));
    }
    void fx(const FxPacket&) override
    {
        if (m_any && m_haveView && !m_done)
            run(rm::sinkView(m_worldPass));
    }
    void frame() override
    {
        m_present++;
        abCost();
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
        if (logLevel() && m_present % 300 == 0 && m_any)
            fprintf(stderr, "hulk-app: break: %.1f cut draws a frame, %zu cuts, %zu chunks, %zu puffs, %u inside faces\n",
                    m_cutDraws / 300.0, m_cuts.size(), m_chunks.size(), m_puffs.size(), m_insideFaces);
        if (m_present % 300 == 0)
            m_cutDraws = 0;
        m_done = m_haveView = m_scene = m_skin = m_quad = false;
    }

  private:
    struct CutKey {
        uint32_t vb, ib, first, count, prim;
        bool operator<(const CutKey& o) const
        {
            return std::tie(vb, ib, first, count, prim) < std::tie(o.vb, o.ib, o.first, o.count, o.prim);
        }
    };
    static bool triNormal(const SinkVertex* t, float* n)
    {
        float e1[3], e2[3];
        for (int k = 0; k < 3; k++)
            e1[k] = t[0].pos[k] - t[1].pos[k], e2[k] = t[0].pos[k] - t[2].pos[k];
        n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (!(l > 1e-12f))
            return false;
        for (int k = 0; k < 3; k++)
            n[k] /= l;
        return true;
    }
    static uint32_t showColour(uint32_t id)
    {
        uint32_t h = hash32(id * 2654435761u + 17u);
        uint32_t r = 70 + (h & 0xff) * 185 / 255, g = 70 + (h >> 8 & 0xff) * 185 / 255, b = 70 + (h >> 16 & 0xff) * 185 / 255;
        return b | g << 8 | r << 16;     // (SinkVertex colour0 is ARGB)
    }
    static bool boxMeets(const float* alo, const float* ahi, const float* blo, const float* bhi)
    {
        for (int k = 0; k < 3; k++)
            if (alo[k] > bhi[k] + 0.5f || blo[k] > ahi[k] + 0.5f)
                return false;
        return true;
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
    // the building's colour: the room vertices' baked light times a concrete grey (the inside and the rubble)
    void buildingColour(Building& B)
    {
        double s = 0;
        uint32_t n = 0;
        for (auto& e : m_vb) {
            if (!boxMeets(e.second.lo, e.second.hi, B.lo, B.hi))
                continue;
            for (size_t i = 0; i < e.second.v.size(); i += 7) {
                const SinkVertex& v = e.second.v[i];
                if (v.pos[0] < B.lo[0] || v.pos[0] > B.hi[0] || v.pos[2] < B.lo[2] || v.pos[2] > B.hi[2])
                    continue;
                uint32_t c = v.colour0;
                s += (0.11 * (c & 0xff) + 0.59 * (c >> 8 & 0xff) + 0.3 * (c >> 16 & 0xff)) / 255.0, n++;
            }
        }
        float l = n ? (float)(s / n) * 1.5f : 0.8f;
        l = l < 0.35f ? 0.35f : l > 1.0f ? 1.0f : l;
        // (lit again by the key light and ambient here, where the room's own light is baked: a third of it)
        B.rgb[0] = 0.33f * l, B.rgb[1] = 0.32f * l, B.rgb[2] = 0.30f * l;
    }

    // ------------------------------------------------------------------------------------ cutting a room draw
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
                SinkVertex p = lerpV(a, b, da / (da - db));
                p.pos[axis] = at;
                lo.push_back(p), hi.push_back(p);
            }
        }
    }
    // a triangle of the room cut by building B's box planes and grid planes into pieces
    void cutTri(Cut& c, int bi, const Building& B, const SinkVertex* t)
    {
        std::vector<std::vector<SinkVertex>> cur(1), nxt;
        cur[0].assign(t, t + 3);
        std::vector<SinkVertex> lo, hi;
        for (int axis = 0; axis < 3; axis++) {
            nxt.clear();
            for (auto& poly : cur) {
                std::vector<SinkVertex> rest = poly;
                for (int k = 0; k <= B.g.n[axis] && rest.size() >= 3; k++) {
                    float at = B.g.o[axis] + B.g.c[axis] * (float)k;
                    split(rest, axis, at, lo, hi);
                    if (lo.size() >= 3)
                        nxt.push_back(lo);
                    rest = hi;
                }
                if (rest.size() >= 3)
                    nxt.push_back(rest);
            }
            cur.swap(nxt);
            if (cur.size() > 4096)
                break;
        }
        float e1[3], e2[3], n[3];
        for (int k = 0; k < 3; k++)
            e1[k] = t[0].pos[k] - t[1].pos[k], e2[k] = t[0].pos[k] - t[2].pos[k];
        n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (l < 1e-12f)
            return;
        for (int k = 0; k < 3; k++)
            n[k] /= l;
        for (auto& poly : cur) {
            float ctr[3] = {0, 0, 0};
            for (auto& v : poly)
                for (int k = 0; k < 3; k++)
                    ctr[k] += v.pos[k] / (float)poly.size();
            Cut::Piece P;
            P.v0 = (uint32_t)c.v.size();
            P.n = (uint8_t)std::min<size_t>(poly.size(), 255);
            P.b = (uint8_t)bi;
            int s[4];
            bool inside = ctr[0] >= B.lo[0] && ctr[0] <= B.hi[0] && ctr[1] >= B.lo[1] && ctr[1] <= B.hi[1] + 0.01f &&
                          ctr[2] >= B.lo[2] && ctr[2] <= B.hi[2];
            if (inside) {
                bk_samples(&B.g, ctr, n, s);
                P.ground = (uint8_t)bk_ground_piece(&B.g, ctr, n);
            } else {
                s[0] = s[1] = s[2] = s[3] = -1;
                P.ground = 1;                    // (outside the box: always kept)
            }
            for (int k = 0; k < 4; k++)
                P.cell[k] = (int16_t)s[k];
            c.v.insert(c.v.end(), poly.begin(), poly.begin() + P.n);
            c.pieces.push_back(P);
        }
    }
    bool prepare(Cut& c, const VB& vb, const DrawPacket& p)
    {
        uint32_t gh = 0, ver = 0;
        for (int i = 0; i < kMaxB; i++)
            if (m_b[i].present && boxMeets(vb.lo, vb.hi, m_b[i].lo, m_b[i].hi))
                gh = gh * 31u + m_b[i].gridHash + (uint32_t)i, ver = ver * 131u + m_b[i].version;
        if (c.gridHash != gh) {
            // the pieces: every triangle that reaches a building's box (the rest kept whole)
            c.v = vb.v;
            c.keep.clear(), c.pieces.clear();
            c.version = ~0u;
            std::vector<uint32_t> tri;
            if (p.indexBuffer != kSinkNone) {
                auto ii = m_ib.find(p.indexBuffer);
                if (ii == m_ib.end())
                    return false;
                const std::vector<uint16_t>& ix = ii->second;
                uint32_t a = p.firstIndex, e = std::min<uint32_t>(p.firstIndex + p.count, (uint32_t)ix.size());
                if (p.state.prim == 0)
                    for (uint32_t i = a; i + 2 < e + 0 && i + 2 < (uint32_t)ix.size(); i += 3)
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
                        if ((i & 1))
                            std::swap(y, z);
                        tri.push_back(x), tri.push_back(y), tri.push_back(z);
                    }
            }
            for (size_t i = 0; i + 2 < tri.size(); i += 3) {
                if (tri[i] >= vb.v.size() || tri[i + 1] >= vb.v.size() || tri[i + 2] >= vb.v.size())
                    continue;
                SinkVertex t[3] = {vb.v[tri[i]], vb.v[tri[i + 1]], vb.v[tri[i + 2]]};
                // the building owning it (break_geom.h bk_owns: the module decides collision faces the same way)
                int hit = -1;
                float lo[3], hi[3], ctr[3], nrm[3];
                for (int k = 0; k < 3; k++) {
                    lo[k] = std::min(t[0].pos[k], std::min(t[1].pos[k], t[2].pos[k]));
                    hi[k] = std::max(t[0].pos[k], std::max(t[1].pos[k], t[2].pos[k]));
                    ctr[k] = (t[0].pos[k] + t[1].pos[k] + t[2].pos[k]) / 3.0f;
                }
                bool hasN = triNormal(t, nrm);
                for (int b = 0; b < kMaxB && hit < 0 && hasN; b++)
                    if (m_b[b].present && boxMeets(lo, hi, m_b[b].lo, m_b[b].hi) && bk_owns(&m_b[b].foot, ctr, nrm))
                        hit = b;
                if (hit >= 0 && m_b[hit].show && c.v.size() + 3 <= 60000) {
                    // (HULK_BREAK_SHOW: the triangle in its building's colour, its baked light kept)
                    // (wbreak4: the mission's protected buildings red, those that never collapse orange)
                    uint32_t col = (m_b[hit].tint & 0x40000000u) ? 0xff2020u : (m_b[hit].tint & 0x20000000u) ? 0xffa000u
                                                                                                    : showColour(m_b[hit].key & 0xffff);
                    for (int k = 0; k < 3; k++) {
                        SinkVertex v = t[k];
                        uint32_t a = v.colour0, o = a & 0xff000000u;
                        float l = (0.3f * (a >> 16 & 0xff) + 0.59f * (a >> 8 & 0xff) + 0.11f * (a & 0xff)) / 255.0f;
                        l = 0.35f + 0.65f * std::min(1.0f, l * 1.6f);
                        for (int ch = 0; ch < 24; ch += 8)
                            o |= (uint32_t)std::min(255.0f, (float)(col >> ch & 0xff) * l) << ch;
                        v.colour0 = o;
                        c.keep.push_back((uint32_t)c.v.size());
                        c.v.push_back(v);
                    }
                    continue;
                }
                if (hit < 0 || m_b[hit].show || c.v.size() > 60000) {
                    c.keep.push_back(tri[i]), c.keep.push_back(tri[i + 1]), c.keep.push_back(tri[i + 2]);
                    continue;
                }
                cutTri(c, hit, m_b[hit], t);
            }
            if (c.v.size() > 65535) {
                c.v.resize(vb.v.size());
                c.pieces.clear();
                return false;
            }
            if (c.rvb != kSinkNone || c.rib != kSinkNone)
                interp_destroy(2, c.rvb, c.rib);
            c.rvb = c.rib = kSinkNone;
            SinkVertexData d = {};
            d.vertices = c.v.data();
            d.count = (uint32_t)c.v.size();
            d.vertexFlags = vb.flags;
            d.primKind = 0;
            c.rvb = hulk_gfx_sink_update_vertex_buffer(kSinkNone, &d);
            c.gridHash = gh;
            if (logLevel())
                fprintf(stderr, "hulk-app: break: room draw vb %u: %zu whole triangles, %zu pieces, %zu vertices\n",
                        p.vertexBuffer, c.keep.size() / 3, c.pieces.size(), c.v.size());
        }
        if (c.rvb == kSinkNone)
            return false;
        if (c.version != ver || c.rib == kSinkNone) {
            std::vector<uint16_t> ix;
            ix.reserve(c.keep.size() + c.pieces.size() * 6);
            for (uint32_t k : c.keep)
                ix.push_back((uint16_t)k);
            for (const Cut::Piece& P : c.pieces) {
                const Building& B = m_b[P.b];
                int s[4] = {P.cell[0], P.cell[1], P.cell[2], P.cell[3]};
                bool outside = P.ground && s[0] < 0 && s[1] < 0 && s[2] < 0 && s[3] < 0;
                if (!outside && bk_piece_dropped(B.state, s, P.ground, B.solid, B.removed))
                    continue;
                for (int k = 1; k + 1 < P.n; k++)
                    ix.push_back((uint16_t)P.v0), ix.push_back((uint16_t)(P.v0 + k)), ix.push_back((uint16_t)(P.v0 + k + 1));
            }
            if (ix.empty())
                ix.push_back(0), ix.push_back(0), ix.push_back(0);
            if (c.rib != kSinkNone)
                interp_destroy(2, kSinkNone, c.rib);
            c.rib = hulk_gfx_sink_update_index_buffer(kSinkNone, ix.data(), (uint32_t)ix.size(), 0);
            c.count = (uint32_t)ix.size();
            c.version = ver;
        }
        return c.rib != kSinkNone;
    }

    // ------------------------------------------------------------------------------------- chunks and dust
    void breakCell(const Building& B, int slot, int cell)
    {
        int x, y, z;
        bk_cell_xyz(&B.g, cell, &x, &y, &z);
        float ctr[3] = {B.g.o[0] + B.g.c[0] * (x + 0.5f), B.g.o[1] + B.g.c[1] * (y + 0.5f),
                        B.g.o[2] + B.g.c[2] * (z + 0.5f)};
        float cmin = std::min(B.g.c[0], std::min(B.g.c[1], B.g.c[2]));
        float ground = B.g.o[1] + B.rub[z * B.g.n[0] + x] * 0.05f;
        Rng r = {hash32((uint32_t)cell * 0x9e3779b1u ^ B.gridHash ^ (uint32_t)slot)};
        int n = B.state == BK_STANDING ? (m_rich ? 5 : 2) : (m_rich ? 3 : 1);
        for (int i = 0; i < n; i++) {
            Chunk c;
            float big = i == 0 ? r.range(0.22f, 0.32f) : r.range(0.06f, 0.14f);
            c.size = std::min(cmin * big, i == 0 ? 0.9f : 0.4f);
            for (int k = 0; k < 3; k++)
                c.p[k] = ctr[k] + B.g.c[k] * r.range(-0.3f, 0.3f);
            // (out of the building's side nearest it, and down)
            float out[3] = {0, 0, 0};
            float dx = x + 0.5f - B.g.n[0] * 0.5f, dz = z + 0.5f - B.g.n[2] * 0.5f;
            float dl = sqrtf(dx * dx + dz * dz);
            if (dl > 1e-3f)
                out[0] = dx / dl, out[2] = dz / dl;
            float sp = B.state == BK_STANDING ? r.range(2.0f, 6.0f) : r.range(0.5f, 2.5f);
            c.v[0] = out[0] * sp + r.range(-1, 1), c.v[1] = r.range(-1.0f, 2.0f), c.v[2] = out[2] * sp + r.range(-1, 1);
            float ax[3] = {r.range(-1, 1), r.range(-1, 1), r.range(-1, 1)};
            for (int k = 0; k < 3; k++)
                c.w[k] = ax[k] * r.range(1.0f, 5.0f);
            float a = r.range(0, 6.2831853f);
            c.q[0] = sinf(a) * 0.577f, c.q[1] = sinf(a) * 0.577f, c.q[2] = sinf(a) * 0.577f, c.q[3] = cosf(a);
            c.ground = ground;
            c.life = i == 0 ? r.range(4.0f, 6.0f) : r.range(2.5f, 4.5f);
            c.age = 0;
            c.rest = 0;
            float vb = r.range(0.75f, 1.05f);
            for (int k = 0; k < 3; k++)
                c.rgb[k] = B.rgb[k] * vb;
            if (m_chunks.size() >= (m_rich ? 600u : 200u))
                m_chunks.erase(m_chunks.begin());
            m_chunks.push_back(c);
        }
        for (int i = 0; i < (B.state == BK_STANDING ? (m_rich ? 3 : 1) : (m_rich ? 2 : 1)); i++) {
            Puff f;
            for (int k = 0; k < 3; k++)
                f.p[k] = ctr[k] + B.g.c[k] * r.range(-0.4f, 0.4f);
            f.v[0] = r.range(-1.5f, 1.5f), f.v[1] = r.range(-0.5f, 1.0f), f.v[2] = r.range(-1.5f, 1.5f);
            f.r0 = r.range(0.9f, 1.6f);
            f.r1 = f.r0 * r.range(2.0f, 3.0f);
            f.alpha = r.range(0.3f, 0.45f);
            f.life = r.range(2.5f, 5.0f);
            f.age = 0;
            for (int k = 0; k < 3; k++)
                f.rgb[k] = 0.4f * B.rgb[k] + 0.6f * (k == 0 ? 0.74f : k == 1 ? 0.71f : 0.66f);
            f.seed = r.unit(), f.turn = r.range(0, 6.28f);
            if (m_puffs.size() >= (m_rich ? 240u : 80u))
                m_puffs.erase(m_puffs.begin());
            m_puffs.push_back(f);
        }
    }
    static void qmul(float* q, const float* w, float dt)
    {
        float wl = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        if (wl < 1e-4f)
            return;
        float a = 0.5f * wl * dt, s = sinf(a) / wl;
        float dq[4] = {w[0] * s, w[1] * s, w[2] * s, cosf(a)};
        float nq[4] = {dq[3] * q[0] + dq[0] * q[3] + dq[1] * q[2] - dq[2] * q[1],
                       dq[3] * q[1] - dq[0] * q[2] + dq[1] * q[3] + dq[2] * q[0],
                       dq[3] * q[2] + dq[0] * q[1] - dq[1] * q[0] + dq[2] * q[3],
                       dq[3] * q[3] - dq[0] * q[0] - dq[1] * q[1] - dq[2] * q[2]};
        float l = sqrtf(nq[0] * nq[0] + nq[1] * nq[1] + nq[2] * nq[2] + nq[3] * nq[3]);
        for (int k = 0; k < 4; k++)
            q[k] = nq[k] / (l > 0 ? l : 1);
    }
    void step(float dt)
    {
        for (size_t i = 0; i < m_chunks.size();) {
            Chunk& c = m_chunks[i];
            c.age += dt;
            if (c.age >= c.life) {
                m_chunks[i] = m_chunks.back();
                m_chunks.pop_back();
                continue;
            }
            if (!c.rest) {
                c.v[1] -= 28.0f * dt;
                for (int k = 0; k < 3; k++)
                    c.p[k] += c.v[k] * dt;
                float bottom = c.ground + c.size * 0.35f;
                if (c.p[1] < bottom) {
                    c.p[1] = bottom;
                    if (c.v[1] < 0)
                        c.v[1] = -c.v[1] * 0.25f;
                    c.v[0] *= 0.5f, c.v[2] *= 0.5f;
                    for (int k = 0; k < 3; k++)
                        c.w[k] *= 0.5f;
                    if (c.v[0] * c.v[0] + c.v[1] * c.v[1] + c.v[2] * c.v[2] < 1.0f)
                        c.rest = 1;
                }
                qmul(c.q, c.w, dt);
            }
            i++;
        }
        for (size_t i = 0; i < m_puffs.size();) {
            Puff& f = m_puffs[i];
            f.age += dt;
            if (f.age >= f.life) {
                m_puffs[i] = m_puffs.back();
                m_puffs.pop_back();
                continue;
            }
            for (int k = 0; k < 3; k++)
                f.v[k] *= 1.0f - 1.2f * dt, f.p[k] += f.v[k] * dt;
            f.v[1] += 0.4f * dt;
            i++;
        }
    }

    // --------------------------------------------------------------------------- the inside and the rubble
    struct MV {
        float pos[3], n[3];
    };
    static void quad(std::vector<MV>& out, const float q[4][3], const float* n)
    {
        int ord[6] = {0, 1, 2, 0, 2, 3};
        for (int i : ord)
            out.push_back({{q[i][0], q[i][1], q[i][2]}, {n[0], n[1], n[2]}});
    }
    void buildMeshes()
    {
        m_meshDirty = false;
        std::vector<MV> inside, floors, rubble;
        m_rocks.clear();
        for (int bi = 0; bi < kMaxB; bi++) {
            const Building& B = m_b[bi];
            if (!B.present || B.show)
                continue;
            const bk_grid& g = B.g;
            int nc = g.n[0] * g.n[1] * g.n[2];
            if (B.state != BK_RUBBLE)
                for (int c = 0; c < nc; c++) {
                    if (!bk_bit(B.solid, c) || !bk_bit(B.removed, c))
                        continue;
                    int x, y, z;
                    bk_cell_xyz(&g, c, &x, &y, &z);
                    static const int d6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                    for (int d = 0; d < 6; d++) {
                        int e = bk_cell_at(&g, x + d6[d][0], y + d6[d][1], z + d6[d][2]);
                        if (e < 0 || !bk_bit(B.solid, e) || bk_bit(B.removed, e))
                            continue;
                        int ax = d6[d][0] ? 0 : d6[d][1] ? 1 : 2, u = (ax + 1) % 3, v = (ax + 2) % 3;
                        int i3[3] = {x, y, z};
                        float plane = g.o[ax] + g.c[ax] * (float)(i3[ax] + (d6[d][ax] > 0 ? 1 : 0));
                        static const int uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                        float q[4][3];
                        for (int k = 0; k < 4; k++) {
                            q[k][ax] = plane;
                            q[k][u] = g.o[u] + g.c[u] * (float)(i3[u] + uv[k][0]);
                            q[k][v] = g.o[v] + g.c[v] * (float)(i3[v] + uv[k][1]);
                        }
                        float n[3] = {0, 0, 0};
                        n[ax] = -(float)d6[d][ax];
                        quad(ax == 1 && n[1] > 0 ? floors : inside, q, n);
                    }
                }
            for (int z = 0; z < g.n[2]; z++)
                for (int x = 0; x < g.n[0]; x++) {
                    float h[4] = {bk_rubble_corner(&g, B.rub, x, z), bk_rubble_corner(&g, B.rub, x + 1, z),
                                  bk_rubble_corner(&g, B.rub, x + 1, z + 1), bk_rubble_corner(&g, B.rub, x, z + 1)};
                    if (std::max(std::max(h[0], h[1]), std::max(h[2], h[3])) < 0.05f)
                        continue;
                    static const int cx[4] = {0, 1, 1, 0}, cz[4] = {0, 0, 1, 1};
                    float q[4][3];
                    for (int k = 0; k < 4; k++) {
                        q[k][0] = g.o[0] + g.c[0] * (float)(x + cx[k]);
                        q[k][1] = g.o[1] + h[k] + 0.03f;
                        q[k][2] = g.o[2] + g.c[2] * (float)(z + cz[k]);
                    }
                    float e1[3], e2[3], n[3];
                    for (int k = 0; k < 3; k++)
                        e1[k] = q[2][k] - q[0][k], e2[k] = q[1][k] - q[3][k];
                    n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2],
                    n[2] = e1[0] * e2[1] - e1[1] * e2[0];
                    if (n[1] < 0)
                        for (float& v : n)
                            v = -v;
                    float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    for (float& v : n)
                        v /= l > 0 ? l : 1;
                    quad(rubble, q, n);
                    // (lumps strewn on it, the same every time)
                    float hm = (h[0] + h[1] + h[2] + h[3]) * 0.25f;
                    if (hm < 0.3f)
                        continue;
                    Rng r = {hash32((uint32_t)(x * 977 + z * 131) ^ B.gridHash)};
                    int nr = 3 + (int)(r.unit() * 4);
                    for (int i = 0; i < nr; i++) {
                        float u = r.unit(), v = r.unit();
                        float hy = h[0] * (1 - u) * (1 - v) + h[1] * u * (1 - v) + h[2] * u * v + h[3] * (1 - u) * v;
                        Rock k;
                        k.p[0] = g.o[0] + g.c[0] * (x + u), k.p[2] = g.o[2] + g.c[2] * (z + v);
                        k.size = r.range(0.3f, 0.9f) * std::min(1.0f, 0.4f + hm * 0.3f);
                        k.p[1] = g.o[1] + hy + k.size * 0.15f;
                        float a = r.range(0, 6.28f);
                        float axn[3] = {r.range(-1, 1), r.range(-1, 1), r.range(-1, 1)};
                        float al = sqrtf(axn[0] * axn[0] + axn[1] * axn[1] + axn[2] * axn[2]) + 1e-6f;
                        for (int c = 0; c < 3; c++)
                            k.q[c] = axn[c] / al * sinf(a);
                        k.q[3] = cosf(a);
                        float vb = r.range(0.7f, 1.05f);
                        for (int c = 0; c < 3; c++)
                            k.rgb[c] = B.rgb[c] * vb;
                        m_rocks.push_back(k);
                    }
                }
        }
        auto upload = [&](uint16_t& vb, uint32_t& n, std::vector<MV>& v) {
            if (vb != rm::kNoHandle)
                bgfx::destroy(bgfx::VertexBufferHandle{vb});
            vb = rm::kNoHandle, n = 0;
            if (v.empty())
                return;
            bgfx::VertexLayout layout;
            layout.begin()
                .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
                .add(bgfx::Attrib::Normal, 3, bgfx::AttribType::Float)
                .end();
            bgfx::VertexBufferHandle h = bgfx::createVertexBuffer(bgfx::copy(v.data(), (uint32_t)(v.size() * sizeof(MV))),
                                                                  layout);
            if (bgfx::isValid(h))
                vb = h.idx, n = (uint32_t)v.size();
        };
        m_insideFaces = (uint32_t)((inside.size() + floors.size()) / 3);
        upload(m_insideVb, m_insideN, inside);
        upload(m_floorVb, m_floorN, floors);
        upload(m_rubbleVb, m_rubbleN, rubble);
    }

    // ------------------------------------------------------------------------------------------- the light
    void sunFrom(const DrawPacket& p)
    {
        int best = -1;
        float lum = 0.02f;
        for (int i = 0; i < 8; i++) {
            const SinkLight& l = p.lights[i];
            float y = 0.3f * l.diffuse[0] + 0.6f * l.diffuse[1] + 0.1f * l.diffuse[2];
            if (l.on && l.type == 3 && y > lum)
                lum = y, best = i;
        }
        if (best < 0)
            return;
        const SinkLight& l = p.lights[best];
        const float* d = l.direction;
        float w[3] = {-(m_vc[0][0] * d[0] + m_vc[1][0] * d[1] + m_vc[2][0] * d[2]),
                      -(m_vc[0][1] * d[0] + m_vc[1][1] * d[1] + m_vc[2][1] * d[2]),
                      -(m_vc[0][2] * d[0] + m_vc[1][2] * d[1] + m_vc[2][2] * d[2])};
        float ln = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        if (ln < 1e-6f)
            return;
        for (int k = 0; k < 3; k++)
            m_sun[k] = w[k] / ln, m_sunRgb[k] = l.diffuse[k] < 0 ? 0 : l.diffuse[k] > 1.5f ? 1.5f : l.diffuse[k];
        uint32_t a = p.ambient;
        m_amb[0] = (a >> 16 & 0xff) / 255.0f, m_amb[1] = (a >> 8 & 0xff) / 255.0f, m_amb[2] = (a & 0xff) / 255.0f;
        m_sunSeen = true;
    }

    // --------------------------------------------------------------------------------------------- drawing
    bool chunkMesh()
    {
        if (m_rockVb != rm::kNoHandle)
            return true;
        std::vector<MV> vs;
        Rng r = {0x51ab1eu};
        float c[8][3];
        for (int i = 0; i < 8; i++)
            for (int k = 0; k < 3; k++)
                c[i][k] = ((i >> k) & 1 ? 0.5f : -0.5f) * r.range(0.7f, 1.15f);
        static const int f[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
        for (auto& q : f)
            for (int t = 0; t < 2; t++) {
                int a = q[0], b = q[1 + t], d = q[2 + t];
                float e1[3], e2[3], n[3], m[3];
                for (int k = 0; k < 3; k++)
                    e1[k] = c[b][k] - c[a][k], e2[k] = c[d][k] - c[a][k], m[k] = c[a][k] + c[b][k] + c[d][k];
                n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
                float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                float s = (n[0] * m[0] + n[1] * m[1] + n[2] * m[2]) < 0 ? -1.0f : 1.0f;
                for (int v : {a, b, d})
                    vs.push_back({{c[v][0], c[v][1], c[v][2]}, {s * n[0] / l, s * n[1] / l, s * n[2] / l}});
            }
        bgfx::VertexLayout layout;
        layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Normal, 3, bgfx::AttribType::Float)
            .end();
        bgfx::VertexBufferHandle v = bgfx::createVertexBuffer(bgfx::copy(vs.data(), (uint32_t)(vs.size() * sizeof(MV))),
                                                              layout);
        float quadv[4][3] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
        static const uint16_t qi[6] = {0, 1, 2, 0, 2, 3};
        bgfx::VertexLayout ql;
        ql.begin().add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float).end();
        bgfx::VertexBufferHandle qv = bgfx::createVertexBuffer(bgfx::copy(quadv, sizeof quadv), ql);
        bgfx::IndexBufferHandle qib = bgfx::createIndexBuffer(bgfx::copy(qi, sizeof qi));
        if (!bgfx::isValid(v) || !bgfx::isValid(qv) || !bgfx::isValid(qib))
            return false;
        m_rockVb = v.idx, m_rockN = (uint32_t)vs.size(), m_quadVb = qv.idx, m_quadIb = qib.idx;
        return true;
    }
    void run(uint16_t view)
    {
        m_done = true;
        double t = interp_display_time();
        float dt = m_lastT > 0 ? (float)(t - m_lastT) : 0.0f;
        m_lastT = t;
        dt = dt < 0 ? 0 : dt > 0.1f ? 0.1f : dt;
        step(dt);
        if (m_meshDirty)
            buildMeshes();
        if (m_abOff || view == rm::kNoView || !chunkMesh())
            return;
        uint16_t pc = rm::program("vs_rm_debris", "fs_rm_debris"), pd = rm::program("vs_rm_dust", "fs_rm_dust");
        if (pc == rm::kNoHandle || pd == rm::kNoHandle)
            return;
        if (!bgfx::isValid(m_sShadow))
            m_sShadow = bgfx::createUniform("s_rmShadow", bgfx::UniformType::Sampler);
        float u[4][4];
        memset(u, 0, sizeof u);
        float s[3] = {m_sun[0], m_sun[1], m_sun[2]};
        if (!m_sunSeen)
            s[0] = 0.3f, s[1] = 0.85f, s[2] = 0.4f;
        for (int i = 0; i < 3; i++)
            u[0][i] = m_vc[i][0] * s[0] + m_vc[i][1] * s[1] + m_vc[i][2] * s[2];
        u[0][3] = 1;
        float night = rm::nightAmount();
        for (int k = 0; k < 3; k++) {
            u[1][k] = (m_sunSeen ? m_sunRgb[k] : 0.75f * (1 - night) + 0.15f) * (1.0f - 0.6f * night);
            u[2][k] = (m_sunSeen ? m_amb[k] : 0.35f * (1 - night) + 0.12f) * (1.0f - 0.45f * night);
        }
        u[2][3] = night;
        u[3][0] = 0.8f, u[3][1] = 1.0f, u[3][2] = 0.6f, u[3][3] = 1.4f;
        uint16_t atlas = rm::kNoHandle;
        const float* sc = rm::shadowConstants(true, &atlas);
        static const float kNoShadow[12][4] = {};
        if (atlas == rm::kNoHandle)
            atlas = rm::shadowDummy();
        auto common = [&]() {
            rm::uniform("u_vc", &m_vc[0][0], 56);
            rm::uniform("u_pddiFrag", &m_frag[0][0], 16);
            rm::uniform("u_rmDebris", &u[0][0], 4);
            rm::uniform("u_rmShadow", sc ? sc : &kNoShadow[0][0], 12);
            if (atlas != rm::kNoHandle)
                rm::bindTexture(4, m_sShadow.idx, atlas,
                                 BGFX_SAMPLER_COMPARE_LEQUAL | BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP);
            if (!rm::nightLightsBindPost(5)) {
                DrawPacket none;
                memset(&none, 0, sizeof none);
                none.state.blend = 1;
                rm::nightLightsBind(none);
            }
        };
        const uint16_t stride = 48;
        const uint64_t opaque = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS;
        // a static mesh in world space: one identity instance
        auto mesh = [&](uint16_t vb, uint32_t n, const float* rgb, const char* who) {
            if (vb == rm::kNoHandle || !n || bgfx::getAvailInstanceDataBuffer(1, stride) < 1)
                return;
            bgfx::InstanceDataBuffer idb;
            bgfx::allocInstanceDataBuffer(&idb, 1, stride);
            float row[12] = {0, 0, 0, 1, 0, 0, 0, 1, rgb[0], rgb[1], rgb[2], 0};
            memcpy(idb.data, row, sizeof row);
            common();
            bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{vb}, 0, n);
            bgfx::setInstanceDataBuffer(&idb);
            bgfx::setState(opaque);
            rm::submit(view, pc, who);
        };
        float base[3] = {0.55f, 0.53f, 0.5f};
        for (auto& b : m_b)
            if (b.present && !b.show)
                memcpy(base, b.rgb, sizeof base);
        float dark[3] = {base[0] * 0.38f, base[1] * 0.37f, base[2] * 0.36f};
        float flr[3] = {base[0] * 0.55f, base[1] * 0.54f, base[2] * 0.52f};
        float rub[3] = {base[0] * 0.85f, base[1] * 0.83f, base[2] * 0.8f};
        mesh(m_insideVb, m_insideN, dark, "breakable inside");
        mesh(m_floorVb, m_floorN, flr, "breakable floors");
        mesh(m_rubbleVb, m_rubbleN, rub, "breakable rubble");
        // chunks and rocks: one instanced draw
        uint32_t n = (uint32_t)(m_chunks.size() + m_rocks.size());
        if (n && bgfx::getAvailInstanceDataBuffer(n, stride) >= n) {
            bgfx::InstanceDataBuffer idb;
            bgfx::allocInstanceDataBuffer(&idb, n, stride);
            float* o = (float*)idb.data;
            for (const Chunk& c : m_chunks) {
                float shrink = c.life - c.age < 1.0f ? (c.life - c.age) : 1.0f;
                float row[12] = {c.p[0], c.p[1], c.p[2], c.size * shrink, c.q[0], c.q[1], c.q[2], c.q[3],
                                 c.rgb[0], c.rgb[1], c.rgb[2], 0};
                memcpy(o, row, sizeof row);
                o += 12;
            }
            for (const Rock& k : m_rocks) {
                float row[12] = {k.p[0], k.p[1], k.p[2], k.size, k.q[0], k.q[1], k.q[2], k.q[3],
                                 k.rgb[0], k.rgb[1], k.rgb[2], 0};
                memcpy(o, row, sizeof row);
                o += 12;
            }
            common();
            bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{m_rockVb}, 0, m_rockN);
            bgfx::setInstanceDataBuffer(&idb);
            bgfx::setState(opaque);
            rm::submit(view, pc, "breakable chunks");
        }
        if (!m_puffs.empty()) {
            uint32_t np = (uint32_t)m_puffs.size();
            if (bgfx::getAvailInstanceDataBuffer(np, stride) >= np) {
                std::vector<std::pair<float, uint32_t>> order;
                for (uint32_t i = 0; i < np; i++) {
                    const Puff& f = m_puffs[i];
                    float z = m_vc[2][0] * f.p[0] + m_vc[2][1] * f.p[1] + m_vc[2][2] * f.p[2] + m_vc[2][3];
                    order.push_back({-z, i});
                }
                std::sort(order.begin(), order.end());
                bgfx::InstanceDataBuffer idb;
                bgfx::allocInstanceDataBuffer(&idb, np, stride);
                float* o = (float*)idb.data;
                for (auto& e : order) {
                    const Puff& f = m_puffs[e.second];
                    float k = f.age / f.life;
                    float r = f.r0 + (f.r1 - f.r0) * (1 - (1 - k) * (1 - k));
                    float a = f.alpha * (k < 0.08f ? k / 0.08f : 1.0f) * (1 - k) * (1 - k);
                    float row[12] = {f.p[0], f.p[1], f.p[2], r, f.rgb[0], f.rgb[1], f.rgb[2], a, f.seed, f.turn, k, 0};
                    memcpy(o, row, sizeof row);
                    o += 12;
                }
                common();
                bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{m_quadVb});
                bgfx::setIndexBuffer(bgfx::IndexBufferHandle{m_quadIb});
                bgfx::setInstanceDataBuffer(&idb);
                bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_DEPTH_TEST_LESS | BGFX_STATE_BLEND_ALPHA);
                rm::submit(view, pd, "breakable dust");
            }
        }
    }

    // HULK_BREAK_AB=N: our drawing and the cut off and on in turns (GPU and render-thread time)
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_BREAK_AB") ? atoi(getenv("HULK_BREAK_AB")) : 0;
        if (n <= 0 || !m_any)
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
                fprintf(stderr, "hulk-app: break cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms (%u / %u "
                        "frames; %zu chunks, %zu rocks, %u inside faces)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1],
                        m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1], m_chunks.size(), m_rocks.size(),
                        m_insideFaces);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};

    struct Rock {
        float p[3], q[4], size, rgb[3];
    };
    bool m_rich = true;                  // (Extra Debris on)
    bool m_armed = false, m_rowOn = false, m_any = false, m_meshDirty = false;
    uint32_t m_serial = 0, m_setSerial = 0;
    Building m_b[kMaxB];
    rm::BreakBuilding m_view[kMaxB];
    std::vector<int> m_live;             // (the slots holding a damaged building, not a show record)
    std::unordered_map<uint32_t, VB> m_vb;
    std::unordered_map<uint32_t, std::vector<uint16_t>> m_ib;
    std::map<CutKey, Cut> m_cuts;
    std::vector<Chunk> m_chunks;
    std::vector<Puff> m_puffs;
    std::vector<Rock> m_rocks;
    bool m_done = false, m_haveView = false, m_scene = false, m_skin = false, m_quad = false, m_sunSeen = false;
    uint16_t m_worldPass = 0xffff;
    float m_vc[56][4] = {}, m_frag[16][4] = {};
    float m_sun[3] = {0, 1, 0}, m_sunRgb[3] = {0.7f, 0.7f, 0.7f}, m_amb[3] = {0.35f, 0.35f, 0.35f};
    double m_lastT = 0;
    uint32_t m_present = 0, m_insideFaces = 0;
    double m_cutDraws = 0;
    uint16_t m_insideVb = rm::kNoHandle, m_floorVb = rm::kNoHandle, m_rubbleVb = rm::kNoHandle;
    uint32_t m_insideN = 0, m_floorN = 0, m_rubbleN = 0;
    uint16_t m_rockVb = rm::kNoHandle, m_quadVb = rm::kNoHandle, m_quadIb = rm::kNoHandle;
    uint32_t m_rockN = 0;
    bgfx::UniformHandle m_sShadow = BGFX_INVALID_HANDLE;
};
HULK_RM_REGISTER_PASS(BreakPass);

} // namespace

extern "C" void hulk_app_break_block(const uint32_t* w, uint32_t n) { s_rmPass_BreakPass.block(w, n); }

// ------------------------------------------------------------------------------------------ break_view.h (wbreak3)
namespace rm {
bool breakArmed() { return s_rmPass_BreakPass.armed(); }
bool breakAny() { return !s_rmPass_BreakPass.live().empty(); }
uint32_t breakSerial() { return s_rmPass_BreakPass.serial(); }
uint32_t breakSetSerial() { return s_rmPass_BreakPass.setSerial(); }
const BreakBuilding* breakSlot(int i) { return s_rmPass_BreakPass.any() ? s_rmPass_BreakPass.slot(i) : nullptr; }
bool breakSurfaceGone(const float* ctr, const float* nrm)
{
    if (!breakAny())
        return false;
    for (int i : s_rmPass_BreakPass.live()) {
        const BreakBuilding* B = breakSlot(i);
        if (!B)
            continue;
        bool inBox = true;
        for (int k = 0; k < 3; k++)
            inBox &= ctr[k] >= B->lo[k] - 1.0f && ctr[k] <= B->hi[k] + 1.0f;
        if (!inBox || !bk_owns(&B->foot, ctr, nrm))
            continue;
        int s[4];
        bk_samples(&B->g, ctr, nrm, s);
        if (bk_piece_dropped(B->state, s, bk_ground_piece(&B->g, ctr, nrm), B->solid, B->removed))
            return true;
    }
    return false;
}
bool breakPointGone(const float* p, float r)
{
    if (!breakAny())
        return false;
    static const float k_off[5][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int i : s_rmPass_BreakPass.live()) {
        const BreakBuilding* B = breakSlot(i);
        if (!B)
            continue;
        if (p[0] < B->lo[0] - r || p[0] > B->hi[0] + r || p[2] < B->lo[2] - r || p[2] > B->hi[2] + r ||
            p[1] < B->lo[1] || p[1] > B->hi[1] + 2.0f)
            continue;
        for (int k = 0; k < (r > 0 ? 5 : 1); k++) {
            float q[3] = {p[0] + k_off[k][0] * r, p[1], p[2] + k_off[k][1] * r};
            if (B->state == BK_RUBBLE) {
                if (bk_foot_has(&B->foot, q[0], q[2]) && q[1] > B->foot.ground + 1.0f)
                    return true;
                continue;
            }
            int c = bk_cell_of(&B->g, q);
            if (c >= 0 && bk_bit(B->solid, c) && bk_bit(B->removed, c))
                return true;
        }
    }
    return false;
}
} // namespace rm
