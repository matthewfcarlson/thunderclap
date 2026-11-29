// Foliage Wind (wsway1, D255 item 6; docs/foliage.md): the game's trees and bushes sway in the wind.
//
// The trees are fixed-function draws with two-sided lighting (vertex program 6, vs_vp_ff2s: whulk1, docs/lighting.md),
// among fences, wires, poles and signs drawn the same way; bushes are also plain fixed-function props. A model (the
// buffers drawn under one modelview) sways when one of its textures is leafy (alpha-tested holes, green or a red
// crown: `leafy`). With the row on, each such buffer draw of the scene takes the lighting pass's per-pixel program
// with the _wind vertex shader (vs_px_ff_wind: rm_wind.sh), which bends the vertex in the draw's object space before
// the faithful transform: the trunk stays at its foot, the bend grows with the square of the height, the crown's
// branches lag each other in a slow wave and the leaves flutter by their own place. The sway itself is computed here,
// per draw, from the display clock (interp_display_time: a still picture is the same at every display rate) and the
// tree's place in the world: a steady wind from one direction with gusts that run across the city, each tree at its
// own phase and a rate by its height (tall trees sway slower), and, when the camera shakes hard (a heavy landing, a
// throw, an explosion: lens.cpp's impact), a blast that pushes the trees around the Hulk away from him and lets them
// spring back. Passes that draw the same draw again (the shadows' casters, the reflections' G-buffer, TAA's motion
// vectors) take the matching _wind shader and the same uniforms (rm::windBind), so the shadows stay attached; ambient
// occlusion, contact shadows and the reflections' trace read the scene's depth, which is already bent.
//
// Output only: nothing here reads or writes the module's memory (the draw stream, the display clock and lens.cpp's
// copy of the camera shake are host state), so game state is the same with the row on or off.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unordered_map>
#include <vector>

#include <bgfx/bgfx.h>

#include "interp.h"
#include "rm_pass.h"
#include "rm_post.h"

using namespace hulk::pddi;

namespace {

// HULK_WIND_LOG=1: what the pass does, every 300 presented frames; 2: also each blast
int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_WIND_LOG") ? atoi(getenv("HULK_WIND_LOG")) : 0;
    return on;
}

struct Box {
    float lo[3], hi[3];
};


struct Blast {
    float pos[3];
    double t0;
    float strength;
};

class FoliagePass final : public rm::Pass {
  public:
    const char* name() const override { return "foliage wind"; }
    int order() const override { return 5; }
    void settingsChanged(const rm::Settings& s) override
    {
        bool on = s[rm::kFoliageWind] != 0;
        if (on != m_on)
            fprintf(stderr, "hulk-app: foliage wind %s\n", on ? "on" : "off");
        m_on = on;
        // (tuning: the bend at the top as a share of the height, the leaves' flutter (world units), the wind's
        // direction (degrees from +x towards +z), the blasts' strength)
        if (const char* e = getenv("HULK_WIND"))
            sscanf(e, "%f,%f,%f,%f,%f", &m_bendShare, &m_flutter, &m_dirDeg, &m_blastShare, &m_leafSat);
    }
    void vertices(uint32_t sinkBuffer, const SinkVertexData& d) override
    {
        if (!d.count || !d.vertices)
            return;
        Box b = {{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
        for (uint32_t i = 0; i < d.count; i++)
            for (int k = 0; k < 3; k++)
                b.lo[k] = fminf(b.lo[k], d.vertices[i].pos[k]), b.hi[k] = fmaxf(b.hi[k], d.vertices[i].pos[k]);
        m_bounds[sinkBuffer] = b;
    }
    void buffersDropped(uint32_t sinkBuffer) override
    {
        m_bounds.erase(sinkBuffer);
        m_model.erase(sinkBuffer);
        m_foliage.erase(sinkBuffer);
        m_logged.erase(sinkBuffer);
        m_worldBuf.erase(sinkBuffer);
    }
    // the textures' colour (the leaves' test): each level 0 as the game writes it, sampled
    void textureCreated(uint32_t vid, const SinkTextureDesc& d) override
    {
        m_texOf[vid] = {d.ordinal, d.format};
    }
    void textureLevel(uint32_t vid, uint32_t level, uint32_t w, uint32_t h, const void* data, uint32_t size) override
    {
        auto it = m_texOf.find(vid);
        if (level != 0 || it == m_texOf.end() || !data || !w || !h)
            return;
        TexStat st;
        if (texStat(it->second.format, w, h, (const uint8_t*)data, size, &st))
            m_stats[it->second.ordinal] = st;
        else
            m_stats.erase(it->second.ordinal);
    }
    void textureDropped(uint32_t vid) override { m_texOf.erase(vid); }
    // the frame's view (a room draw) and the Hulk's place (his skin draw), as the presented frame is drawn
    void late(DrawPacket& p) override
    {
        if (!m_on || p.viewMode != 0 || !p.vertexConstants)
            return;
        if (!m_frameView)
            takeView(p);
        if (candidate(p))
            member(p);
        if (!m_frameHulk && m_haveView && (p.vertexProgram == 1 || p.vertexProgram == 2) &&
            p.stage[0].ordinal == kHulkTexture && p.vertexConstantCount >= 20) {
            const float* c = p.vertexConstants;
            float cam[3] = {c[17 * 4 + 3], c[18 * 4 + 3], c[19 * 4 + 3]};   // (the first bone's place, camera space)
            toWorld(cam, m_hulk);
            m_frameHulk = m_haveHulk = true;
        }
    }
    void frame() override
    {
        abCost();
        double t = interp_display_time();
        m_tPrev = m_haveT ? m_tNow : t;
        m_tNow = t;
        m_haveT = true;
        m_frameView = m_frameHulk = false;
        if (m_on) {
            // a blast: a new heavy shake of the camera (lens.cpp's impact rises) while the Hulk is known
            float imp = rm::lensImpact();
            if (imp > 0.25f && imp > m_lastImpact + 0.15f && m_haveHulk) {
                Blast b;
                memcpy(b.pos, m_hulk, sizeof b.pos);
                b.t0 = t;
                b.strength = imp;
                if (m_blasts.size() >= 4)
                    m_blasts.erase(m_blasts.begin());
                m_blasts.push_back(b);
                m_blastCount++;
                if (logOn() >= 2)
                    fprintf(stderr, "hulk-app: foliage wind: blast %.2f at %.1f %.1f %.1f (t %.2f)\n", imp, b.pos[0],
                            b.pos[1], b.pos[2], t);
            }
            m_lastImpact = imp;
            for (size_t i = 0; i < m_blasts.size();)
                if (t - m_blasts[i].t0 > 5.0 || t < m_blasts[i].t0)
                    m_blasts.erase(m_blasts.begin() + (long)i);
                else
                    i++;
        }
        if (logOn() && ++m_frames == 300) {
            fprintf(stderr, "hulk-app: foliage wind: %.1f swaying binds a frame, %zu tree buffers known, %u blasts\n",
                    m_draws / 300.0, m_model.size(), m_blastCount);
            m_frames = m_draws = m_blastCount = 0;
        }
        m_objN = 0;
    }

    bool sways(const DrawPacket& p) const
    {
        return m_on && !m_abOff && candidate(p) && p.vertexConstantCount >= 8 && m_bounds.count(p.vertexBuffer) != 0 &&
               m_foliage.count(p.vertexBuffer) != 0;
    }
    // a draw that can be foliage: a scene buffer draw of an object (not a room: the rooms' world shaders, kinds 1/2,
    // draw world-space buffers with no foot to bend from), two-sided lit (vertex program 6: the trees) or plain fixed
    // function and opaque (vertex program 0: bushes and plants drawn as props)
    static bool candidate(const DrawPacket& p)
    {
        if (p.viewMode != 0 || p.query != kSinkNone || p.transient != kSinkNone || !p.vertexConstants ||
            p.vertexConstantCount < 4)
            return false;
        if (p.vertexProgram == 6)
            return true;
        return p.vertexProgram == 0 && p.shaderKind != 1 && p.shaderKind != 2 && !p.state.blend && p.state.depthWrite;
    }
    void bind(const DrawPacket& p, bool prev)
    {
        float w[3][4] = {};
        if (sways(p) && values(p, m_haveT ? m_tNow : interp_display_time(), w))
            m_draws++;
        rm::uniform("u_rmWind", &w[0][0], 3);
        if (prev) {
            float q[3][4] = {};
            if (sways(p))
                values(p, m_haveT ? m_tPrev : interp_display_time(), q);
            rm::uniform("u_rmWindPrev", &q[0][0], 3);
        }
    }

  private:
    static const uint32_t kHulkTexture = 1209;      // (whulk1: the Hulk's skin texture ordinal in every location)

    // the frame's view, as rows (camera = m_view x (world, 1)): a room draw's modelview (unlit fixed function, a
    // world shader, opaque, not transient)
    void takeView(const DrawPacket& p)
    {
        if (p.vertexProgram != 0 || p.vertexConstantCount < 4 || p.transient != kSinkNone || p.lighting ||
            p.state.blend || !p.state.depthWrite || p.shaderKind < 1 || p.shaderKind > 2)
            return;
        const float* c = p.vertexConstants;
        float m[3][4];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                m[i][j] = c[4 * i + j];
        float inv[3][3];
        if (!invert(m, inv))
            return;
        memcpy(m_view, m, sizeof m_view);
        memcpy(m_inv, inv, sizeof m_inv);
        m_haveView = m_frameView = true;
    }
    static bool invert(const float m[3][4], float o[3][3])
    {
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (!(fabsf(det) > 1e-12f))
            return false;
        float id = 1.0f / det;
        o[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id;
        o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
        o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
        o[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id;
        o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
        o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
        o[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id;
        o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
        o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
        return true;
    }
    void toWorld(const float cam[3], float w[3]) const
    {
        float d[3] = {cam[0] - m_view[0][3], cam[1] - m_view[1][3], cam[2] - m_view[2][3]};
        for (int i = 0; i < 3; i++)
            w[i] = m_inv[i][0] * d[0] + m_inv[i][1] * d[1] + m_inv[i][2] * d[2];
    }
    // a model's box: a tree is several prim buffers (play3: a trunk, branches and a crown, three draws under one
    // modelview, the same three buffers for every tree of that model), so the buffers drawn under one modelview in a
    // row share one object-space box (their union), and so one foot and one height. Learnt as the frame is drawn; a
    // buffer keeps the union of every group it was drawn in (it only grows)
    void member(const DrawPacket& p)
    {
        if (p.transient != kSinkNone || !p.vertexConstants || p.vertexConstantCount < 4)
            return;
        auto bit = m_bounds.find(p.vertexBuffer);
        if (bit == m_bounds.end())
            return;
        // a buffer in world space (drawn with the frame's view as its modelview, or a box far from its origin or larger
        // than any tree: plants baked into a room, the desert's bushes) has no foot to bend from: its leaves only
        // rustle (rm_wind.sh with the whole buffer at full height: a few centimetres, by each vertex's place)
        if (!m_worldBuf.count(p.vertexBuffer)) {
            const Box& b0 = bit->second;
            float c2 = 0, ext = 0;
            for (int k = 0; k < 3; k++) {
                float c = 0.5f * (b0.lo[k] + b0.hi[k]);
                c2 += c * c;
                ext = fmaxf(ext, b0.hi[k] - b0.lo[k]);
            }
            bool world = c2 > 64.0f * 64.0f || ext > 40.0f;
            if (!world && m_frameView && p.vertexProgram == 0) {
                world = true;
                for (int i = 0; i < 12 && world; i++)
                    world = fabsf(p.vertexConstants[i] - (&m_view[0][0])[i]) <= 1e-3f * (1.0f + fabsf((&m_view[0][0])[i]));
            }
            m_worldBuf[p.vertexBuffer] = world;
        }
        if (m_worldBuf[p.vertexBuffer]) {
            if (leafy(p.stage[0].ordinal))
                m_foliage[p.vertexBuffer] = true;
            return;
        }
        if (m_objN && memcmp(m_objMv, p.vertexConstants, sizeof m_objMv) != 0)
            m_objN = 0;
        if (!m_objN) {
            memcpy(m_objMv, p.vertexConstants, sizeof m_objMv);
            m_objLeafy = false;
        }
        // the leaves' test: a model is foliage when one of its draws has a leafy texture (a trunk takes its crown's)
        bool leafy = this->leafy(p.stage[0].ordinal);
        if (logOn() >= 3 && !m_logged.count(p.vertexBuffer)) {
            m_logged[p.vertexBuffer] = true;
            auto sit = m_stats.find(p.stage[0].ordinal);
            const Box& b0 = bit->second;
            fprintf(stderr, "hulk-app: foliage wind: buffer %u vp%u k%u (frame %u) texture %u rgb %.2f %.2f %.2f holes %.2f box "
                    "%.2f %.2f %.2f..%.2f %.2f %.2f %s\n", p.vertexBuffer, p.vertexProgram, p.shaderKind, p.frame, p.stage[0].ordinal,
                    sit != m_stats.end() ? sit->second.rgb[0] : -1.f, sit != m_stats.end() ? sit->second.rgb[1] : -1.f,
                    sit != m_stats.end() ? sit->second.rgb[2] : -1.f, sit != m_stats.end() ? sit->second.holes : -1.f,
                    b0.lo[0], b0.lo[1], b0.lo[2], b0.hi[0], b0.hi[1], b0.hi[2], leafy ? "leafy" : "not leafy");
        }
        if (leafy && !m_objLeafy) {
            m_objLeafy = true;
            for (int i = 0; i < m_objN; i++)
                m_foliage[m_obj[i]] = true;
        }
        if (m_objLeafy)
            m_foliage[p.vertexBuffer] = true;
        for (int i = 0; i < m_objN; i++)
            if (m_obj[i] == p.vertexBuffer)
                return;
        if (m_objN == kObjMax)
            return;
        m_obj[m_objN++] = p.vertexBuffer;
        Box u = bit->second;
        for (int i = 0; i < m_objN; i++) {
            auto mit = m_model.find(m_obj[i]);
            const Box& b = mit != m_model.end() ? mit->second : m_bounds[m_obj[i]];
            for (int k = 0; k < 3; k++)
                u.lo[k] = fminf(u.lo[k], b.lo[k]), u.hi[k] = fmaxf(u.hi[k], b.hi[k]);
        }
        for (int i = 0; i < m_objN; i++)
            m_model[m_obj[i]] = u;
    }
    struct TexStat {
        float rgb[3];       // the mean colour of the texels with alpha >= 128 (what the alpha test keeps)
        float holes;        // the share of texels with alpha < 128
    };
    static void c565(uint16_t c, float* o)
    {
        o[0] = (float)(c >> 11 & 31) / 31.0f, o[1] = (float)(c >> 5 & 63) / 63.0f, o[2] = (float)(c & 31) / 31.0f;
    }
    // level 0's texels on a grid of at most 32 x 32 samples (BGRA8) or blocks (BC1/2/3, decoded)
    static bool texStat(uint32_t format, uint32_t w, uint32_t h, const uint8_t* d, uint32_t size, TexStat* st)
    {
        double sum[3] = {0, 0, 0};
        unsigned keep = 0, all = 0;
        if (format == kSinkBGRA8) {
            if (size < w * h * 4)
                return false;
            uint32_t sx = w > 32 ? w / 32 : 1, sy = h > 32 ? h / 32 : 1;
            for (uint32_t y = 0; y < h; y += sy)
                for (uint32_t x = 0; x < w; x += sx) {
                    const uint8_t* t = d + 4 * ((size_t)y * w + x);
                    all++;
                    if (t[3] >= 128) {
                        sum[0] += t[2] / 255.0, sum[1] += t[1] / 255.0, sum[2] += t[0] / 255.0;
                        keep++;
                    }
                }
        } else if (format == kSinkBC1 || format == kSinkBC2 || format == kSinkBC3) {
            uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = format == kSinkBC1 ? 8 : 16;
            if (size < bw * bh * bs)
                return false;
            uint32_t sx = bw > 32 ? bw / 32 : 1, sy = bh > 32 ? bh / 32 : 1;
            for (uint32_t by = 0; by < bh; by += sy)
                for (uint32_t bx = 0; bx < bw; bx += sx) {
                    const uint8_t* b = d + ((size_t)by * bw + bx) * bs;
                    const uint8_t* cb = format == kSinkBC1 ? b : b + 8;
                    uint16_t c0 = (uint16_t)(cb[0] | cb[1] << 8), c1 = (uint16_t)(cb[2] | cb[3] << 8);
                    float p[4][3];
                    c565(c0, p[0]), c565(c1, p[1]);
                    bool four = format != kSinkBC1 || c0 > c1;
                    for (int k = 0; k < 3; k++) {
                        p[2][k] = four ? (2 * p[0][k] + p[1][k]) / 3 : (p[0][k] + p[1][k]) / 2;
                        p[3][k] = four ? (p[0][k] + 2 * p[1][k]) / 3 : 0;
                    }
                    uint32_t idx = (uint32_t)cb[4] | (uint32_t)cb[5] << 8 | (uint32_t)cb[6] << 16 | (uint32_t)cb[7] << 24;
                    int a0 = b[0], a1 = b[1];
                    uint64_t ai = 0;
                    for (int k = 0; k < 6; k++)
                        ai |= (uint64_t)b[2 + k] << (8 * k);
                    for (int i = 0; i < 16; i++) {
                        int ci = idx >> (2 * i) & 3;
                        int a = 255;
                        if (format == kSinkBC1)
                            a = !four && ci == 3 ? 0 : 255;
                        else if (format == kSinkBC2)
                            a = (b[i / 2] >> (4 * (i & 1)) & 15) * 17;
                        else {
                            int k = (int)(ai >> (3 * i) & 7);
                            if (k == 0) a = a0;
                            else if (k == 1) a = a1;
                            else if (a0 > a1) a = ((8 - k) * a0 + (k - 1) * a1) / 7;
                            else if (k == 6) a = 0;
                            else if (k == 7) a = 255;
                            else a = ((6 - k) * a0 + (k - 1) * a1) / 5;
                        }
                        all++;
                        if (a >= 128) {
                            for (int k = 0; k < 3; k++)
                                sum[k] += p[ci][k];
                            keep++;
                        }
                    }
                }
        } else {
            return false;
        }
        if (!all || !keep)
            return false;
        for (int k = 0; k < 3; k++)
            st->rgb[k] = (float)(sum[k] / keep);
        st->holes = 1.0f - (float)keep / (float)all;
        return true;
    }
    // a leafy texture: cut out by the alpha test (leaves are cards and fringes: at least 10% holes) and green (green
    // over red and blue: olive and teal leaves too) or a red crown (red well over green and blue); never grey, blue or
    // brown (fences, wires, poles, signs; play3's vertex program 6 draws are mostly those: a green traffic-signal arm
    // and a green dumpster have no holes, a brown lattice has red only 1.4x its green)
    bool leafy(uint32_t ordinal) const
    {
        auto it = m_stats.find(ordinal);
        if (it == m_stats.end() || it->second.holes < 0.1f)
            return false;
        const float* c = it->second.rgb;
        float mx = fmaxf(c[0], fmaxf(c[1], c[2])), mn = fminf(c[0], fminf(c[1], c[2]));
        float sat = mx > 1e-3f ? (mx - mn) / mx : 0.0f;
        bool green = c[1] >= 0.9f * c[0] && c[1] > 1.08f * c[2] && sat > m_leafSat;   // (the desert's dry bushes 0.95)
        bool red = c[0] > 1.6f * c[1] && c[0] > 1.4f * c[2] && sat > 0.35f;
        return green || red;
    }
    static float smooth(float a, float b, float x)
    {
        float t = fminf(fmaxf((x - a) / (b - a), 0.0f), 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    // the draw's u_rmWind (rm_wind.sh) at display time t; false: no bend (unknown extent, too small)
    bool values(const DrawPacket& p, double t, float w[3][4])
    {
        auto mit = m_model.find(p.vertexBuffer);
        const Box* bp = mit != m_model.end() ? &mit->second : nullptr;
        if (!bp) {
            auto bit = m_bounds.find(p.vertexBuffer);
            if (bit == m_bounds.end())
                return false;
            bp = &bit->second;
        }
        const Box& b = *bp;
        const float* c = p.vertexConstants;
        float M[3][4], Mi[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                M[i][j] = c[4 * i + j];
        if (!invert(M, Mi))
            return false;
        // the world's up and the wind's axes in camera space (the view's columns; before any view, the camera's up)
        float upC[3] = {0, 1, 0}, xC[3] = {1, 0, 0}, zC[3] = {0, 0, 1};
        if (m_haveView)
            for (int i = 0; i < 3; i++)
                xC[i] = m_view[i][0], upC[i] = m_view[i][1], zC[i] = m_view[i][2];
        // object space: A = M3^-1 (a camera-space vector into the object's units)
        float up[3];
        for (int i = 0; i < 3; i++)
            up[i] = Mi[i][0] * upC[0] + Mi[i][1] * upC[1] + Mi[i][2] * upC[2];
        float ul = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (!(ul > 1e-8f))
            return false;
        float s = 1.0f / ul;                            // (world units an object unit, along the up)
        for (int i = 0; i < 3; i++)
            up[i] /= ul;
        float foot = 1e30f, top = -1e30f;               // (the box's extent along the up, object units)
        for (int k = 0; k < 8; k++) {
            float v = 0;
            for (int i = 0; i < 3; i++)
                v += up[i] * (k >> i & 1 ? b.hi[i] : b.lo[i]);
            foot = fminf(foot, v), top = fmaxf(top, v);
        }
        // the tree's world place (its modelview's origin)
        float org[3];
        float oc[3] = {M[0][3], M[1][3], M[2][3]};
        if (m_haveView)
            toWorld(oc, org);
        else
            memcpy(org, oc, sizeof org);
        float footW = foot * s, H = (top - foot) * s;   // (world units)
        auto wit = m_worldBuf.find(p.vertexBuffer);
        bool rustle = wit != m_worldBuf.end() && wit->second;   // (world space: no foot, the leaves only rustle)
        if (rustle)
            H = 1.0f;
        if (!(H > 0.25f))
            return false;
        // the wind: a steady direction that wanders a little, gusts that run along it across the city
        float tf = (float)fmod(t, 3600.0);
        float a = (m_dirDeg + 9.0f * sinf((float)fmod(t * 0.031, 6.283185307))) * 0.0174532925f;
        float dW[3] = {cosf(a), 0, sinf(a)}, pW[3] = {-sinf(a), 0, cosf(a)};
        float along = org[0] * dW[0] + org[2] * dW[2], across = org[0] * pW[0] + org[2] * pW[2];
        float g = 0.5f + 0.3f * sinf(0.045f * along - (float)fmod(0.55 * t, 6.283185307)) +
                  0.2f * sinf(0.11f * along + 0.07f * across - (float)fmod(1.3 * t, 6.283185307) + 1.7f);
        g = smooth(0.0f, 1.0f, g);
        // (a smooth function of the place, never a hash of a rounded one: the place moves a little with the frame's view)
        float phase = 0.83f * org[0] + 1.37f * org[2] + 2.1f * sinf(0.21f * org[0] - 0.17f * org[2]);
        float omega = fminf(fmaxf(2.2f / sqrtf(fmaxf(H, 1.0f) / 3.0f), 0.8f), 3.0f);   // (rad/s: tall trees slower)
        float Hb = fminf(fmaxf(H, 2.0f), 14.0f);        // (the bend's scale: bushes sway as a 2-unit plant, the tallest no more than 14)
        float k = m_bendShare * Hb * (0.35f + 0.65f * g);
        float main = k * (0.6f + 0.4f * sinf((float)fmod(omega * t, 6.283185307) + phase));
        float cross = 0.3f * k * sinf((float)fmod(1.31 * omega * t, 6.283185307) + 2.0f * phase);
        float D[3];
        for (int i = 0; i < 3; i++)
            D[i] = dW[i] * main + pW[i] * cross;
        float flutter = m_flutter * (0.5f + g);
        // blasts around the Hulk: pushed away from him, springing back
        for (const Blast& bl : m_blasts) {
            float dx = org[0] - bl.pos[0], dz = org[2] - bl.pos[2];
            float r = sqrtf(dx * dx + dz * dz);
            float age = (float)(t - bl.t0);
            if (age < 0 || r < 1e-3f)
                continue;
            float env = bl.strength * smooth(32.0f, 6.0f, r) * expf(-1.5f * age) * sinf(5.0f * age);
            float push = m_blastShare * fminf(Hb, 8.0f) * env;
            D[0] += dx / r * push, D[2] += dz / r * push;
            flutter += 0.05f * fabsf(env);
        }
        // world -> camera (the view's rotation) -> object
        float Dc[3];
        for (int i = 0; i < 3; i++)
            Dc[i] = xC[i] * D[0] + upC[i] * D[1] + zC[i] * D[2];
        float Do[3];
        for (int i = 0; i < 3; i++)
            Do[i] = Mi[i][0] * Dc[0] + Mi[i][1] * Dc[1] + Mi[i][2] * Dc[2];
        float footO = footW / s, Ho = H / s;
        if (rustle) {                                   // (every vertex at full height: a centimetre or two of sway)
            footO = -1.0e5f, Ho = 1.0e5f;
            for (int i = 0; i < 3; i++)
                Do[i] *= 0.4f;
        }
        w[0][0] = up[0], w[0][1] = up[1], w[0][2] = up[2], w[0][3] = footO;
        w[1][0] = Do[0], w[1][1] = Do[1], w[1][2] = Do[2], w[1][3] = 1.0f / Ho;
        w[2][0] = flutter / s, w[2][1] = tf, w[2][2] = s, w[2][3] = 0.15f + 0.25f * g;
        return true;
    }

    // HULK_WIND_AB=N (cost measurement): the sway off and on in turns of N presented frames, bgfx's GPU and render
    // thread time a frame summed for each
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_WIND_AB") ? atoi(getenv("HULK_WIND_AB")) : 0;
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        if (st && m_abFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
            int k = m_abOff ? 0 : 1;
            m_abGpu[k] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_abCpu[k] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_abN[k]++;
        }
        if (++m_abFrame >= (unsigned)n) {
            m_abFrame = 0;
            m_abOff = !m_abOff;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: foliage wind cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0],
                        m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1], st ? (unsigned)st->width : 0,
                        st ? (unsigned)st->height : 0);
        }
    }

    bool m_on = false;
    float m_bendShare = 0.025f, m_flutter = 0.02f, m_dirDeg = 35.0f, m_blastShare = 0.08f;
    std::unordered_map<uint32_t, Box> m_bounds;
    std::unordered_map<uint32_t, Box> m_model;          // (a buffer's model box: member)
    std::unordered_map<uint32_t, bool> m_foliage, m_logged, m_worldBuf;    // (a buffer of a leafy model; logged)
    struct TexOf { uint32_t ordinal, format; };
    std::unordered_map<uint32_t, TexOf> m_texOf;        // (a vid's ordinal and format)
    std::unordered_map<uint32_t, TexStat> m_stats;      // (an ordinal's colour)
    float m_leafSat = 0.12f;
    bool m_objLeafy = false;
    static const int kObjMax = 8;
    float m_objMv[12];
    uint32_t m_obj[kObjMax];
    int m_objN = 0;
    float m_view[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}, m_inv[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    bool m_haveView = false, m_frameView = false, m_haveHulk = false, m_frameHulk = false, m_haveT = false;
    float m_hulk[3] = {0, 0, 0}, m_lastImpact = 0;
    double m_tNow = 0, m_tPrev = 0;
    std::vector<Blast> m_blasts;
    unsigned m_frames = 0, m_draws = 0, m_blastCount = 0;
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};
};
HULK_RM_REGISTER_PASS(FoliagePass);

} // namespace

bool rm::windSways(const DrawPacket& p) { return s_rmPass_FoliagePass.sways(p); }
void rm::windBind(const DrawPacket& p, bool prev) { s_rmPass_FoliagePass.bind(p, prev); }
