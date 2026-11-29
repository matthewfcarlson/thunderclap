// Sun shadows (wr3a, docs/hdr-shadows.md; Video Options > Shadows: Original / Low / High). A depth atlas the runner
// draws each frame from the sun's direction, before the game's scene (views taken at the frame's first scene pass,
// rm::newView): the world pass's opaque draws are drawn again into it with caster programs (the faithful vertex
// transform, then the sun's view: run/app/shaders/vs_rm_cast_*.sc) as they reach the sink. The atlas has two rows: the
// characters' and objects' depth, and the world's (the rooms: static, unlit, in world space). The lighting pass's
// per-pixel programs sample it (fs_px_stage.sh pxShadow): the baked world takes the characters' and objects' shadows
// (it already holds its own), darkened moderately where it faces the sun; characters and objects take both, on their
// key light. Low: one 1024 cascade to 60 units; High: two 2048 cascades to 30 and 150 units. wperf1: a fixed-function
// caster goes only into the cascades its bounding sphere (its prim buffer's box through its modelview) reaches. The game's own stencil
// shadow (its volumes' darkening quad) is hidden while this is on. Output only: nothing here reads or writes the
// module's memory.
// winterp2 (docs/performance.md 11): at 60/120 fps the casters are drawn at an update's last present and reused by the
// next update's in-between presents (rm::PresentInfo::reuse; HULK_INTERP_REUSE=0 off): the cascades keep that present's
// world-space fit (the receivers' and casters' camera-space rows are rebuilt from it at every present, so the atlas and
// its lookups agree), the world row and the far map stay as drawn, and the objects' row is the objects that did not
// move over the last two updates (drawn into a static layer, blitted into the row) plus, at every present, the rest
// (characters, moving props and cars, new draws) where they are now.
#include "shadows.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <bgfx/bgfx.h>

#include "pddi/bgfx_bridge.h"
#include "break_view.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "rays.h"
#include "reuse.h"
#include "weather.h"

using namespace hulk::pddi;

namespace {

struct V3 { float x, y, z; };
V3 v3(float x, float y, float z) { return V3{x, y, z}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
V3 norm(V3 a)
{
    float l = sqrtf(dot(a, a));
    return l > 0 ? v3(a.x / l, a.y / l, a.z / l) : v3(0, -1, 0);
}

int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_SHADOW_LOG") && atoi(getenv("HULK_SHADOW_LOG")) > 0;
    return on;
}

class ShadowPass;
ShadowPass* s_pass;

class ShadowPass final : public rm::Pass {
  public:
    ShadowPass() { s_pass = this; }
    const char* name() const override { return "shadows"; }
    int order() const override { return 5; }        // (before lighting: its casters are submitted before the draw's
                                                     // own uniforms are set)
    void settingsChanged(const rm::Settings& s) override
    {
        int level = s[rm::kShadows];
        if (level != m_level)
            fprintf(stderr, "hulk-app: shadows %s\n", level == 0 ? "original" : level == 1 ? "low" : "high");
        m_level = level;
        m_cacheSerial = 0;
        m_size = level >= 2 ? 2048 : 1024;
        m_cascades = level >= 2 ? 2 : 1;
        if (const char* e = getenv("HULK_SHADOW"))       // (tuning: baked darkening, key light, cascade 0 far, far)
            sscanf(e, "%f,%f,%f,%f", &m_baked, &m_key, &m_far0, &m_far1);
        if (const char* e = getenv("HULK_SHADOW_BIAS"))  // (tuning, in texels: normal offset, + x sin, depth, + x tan)
            sscanf(e, "%f,%f,%f,%f", &m_bias[0], &m_bias[1], &m_bias[2], &m_bias[3]);
        if (const char* e = getenv("HULK_SUN")) {        // (a fixed sun: its direction of travel, world space)
            float x, y, z;
            if (sscanf(e, "%f,%f,%f", &x, &y, &z) == 3)
                m_sunFixed = true, m_sun = norm(v3(x, y, z));
        }
    }
    bool midFrame() const override { return m_level > 0; }
    void sceneBegin(SinkPass&) override
    {
        m_haveViews = false;
        m_mode = kFull;
        if (!m_level || m_abOff)
            return;
        // winterp2: this present's kind
        const rm::PresentInfo& pi = rm::presentInfo();
        if (pi.reuse && m_cacheSerial && m_cacheSerial == pi.prev)
            m_mode = kReuse;
        else if (pi.update && pi.last)
            m_mode = kSplit;
        if (m_mode == kSplit)                            // (the static layer's views run before the atlas's)
            for (int c = 0; c < m_cascades; c++)
                if ((m_sviews[c] = rm::newView()) == rm::kNoView) {
                    m_mode = kFull;
                    break;
                }
        int n = 2 * m_cascades;
        for (int i = 0; i < n; i++)
            if ((m_views[i] = rm::newView()) == rm::kNoView)
                return;
        m_haveViews = true;
        m_viewsSet = m_row1Set = false;
        // wrays2: the light shafts' coarse far map (the world's casters only, beyond the cascades' reach)
        m_farSet = m_farViewSet = false;
        if (m_mode == kReuse)
            m_farOn = m_farCached;
        else
            m_farOn = rm::raysWantFar(&m_farEnd) && m_farEnd > 0;
        if (m_farOn && (m_farView = rm::newView()) == rm::kNoView)
            m_farOn = false;
        if (m_mode == kReuse)
            m_farSet = m_farOn;                          // (the far map as drawn: farConstants)
        if (m_mode == kSplit)
            m_next.begin(pi.update);
    }
    // wperf1: each prim buffer's bounding sphere (object space), for culling casters per cascade
    void vertices(uint32_t sinkBuffer, const SinkVertexData& d) override
    {
        if (!d.count || !d.vertices)
            return;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (uint32_t i = 0; i < d.count; i++)
            for (int k = 0; k < 3; k++)
                lo[k] = fminf(lo[k], d.vertices[i].pos[k]), hi[k] = fmaxf(hi[k], d.vertices[i].pos[k]);
        Sphere b;
        float r2 = 0;
        for (int k = 0; k < 3; k++)
            b.c[k] = 0.5f * (lo[k] + hi[k]), r2 += 0.25f * (hi[k] - lo[k]) * (hi[k] - lo[k]);
        b.r = sqrtf(r2);
        m_bounds[sinkBuffer] = b;
        if (m_farDrawn.count(sinkBuffer))               // (wbatt1: a room in the kept far map changed)
            m_farDirty = true;
    }
    void buffersDropped(uint32_t sinkBuffer) override
    {
        m_bounds.erase(sinkBuffer);
        if (m_farDrawn.count(sinkBuffer))               // (wbatt1: a room in the kept far map went)
            m_farDirty = true;
    }
    void packet(DrawPacket& p) override
    {
        // the game's stencil shadow: its darkening quad (a stencil-tested, blended draw) is hidden
        if (m_level && !m_abOff && p.state.stencil && p.state.blend && p.query == kSinkNone)
            p.state.writeMask = 0;
    }
    void draw(const DrawPacket& p) override
    {
        if (!m_level || m_abOff)
            return;
        if (!m_ready) {
            if (takeView(p))
                compute(p);
            return;
        }
        if (rm::currentGamePass() != m_worldPass)      // (the game's pass: views of ours may split it)
            return;
        if (p.lighting && p.lights && !m_sunFixed && m_mode != kReuse)   // (winterp2: the atlas's sun stays)
            sunFrom(p);
        if (m_haveViews && p.viewMode == 0 && !p.state.blend && p.state.depthWrite && p.state.writeMask &&
            !p.state.stencil && p.query == kSinkNone && p.transient == kSinkNone && p.vertexConstants &&
            (p.vertexProgram <= 2 || p.vertexProgram == 6))
            cast(p);
    }
    void frame() override
    {
        abCost();
        farAbCost();
        // wbreak3: a building broke (its room draws are cut: new buffers of breakable.cpp's, while the kept far map still
        // holds the whole room): the far map is drawn anew
        if (rm::breakSerial() != m_breakSeen) {
            m_breakSeen = rm::breakSerial();
            m_farDirty = true;
        }
        if (logOn() && ++m_frames % 300 == 0) {
            fprintf(stderr, "hulk-app: shadows: %.1f casters a frame (%.1f world; %.1f cascade draws culled; far map %.1f, "
                    "%.1f culled), sun %.2f %.2f %.2f (%s)\n", m_casts / 300.0, m_worldCasts / 300.0, m_culled / 300.0,
                    m_farCasts / 300.0, m_farCulled / 300.0, m_sun.x, m_sun.y, m_sun.z,
                    m_sunFixed ? "fixed" : m_sunSeen ? "key light" : "default");
            fprintf(stderr, "hulk-app: shadows: reuse: %u presents reused, %u drew the static layer; %.1f casters "
                    "a reused present (%.1f skipped)\n", m_nReuse, m_nSplit, m_nReuse ? m_reuseCasts / m_nReuse : 0.0,
                    m_nReuse ? m_reuseSkips / m_nReuse : 0.0);
            fprintf(stderr, "hulk-app: shadows: far map drawn anew %u times in 300 frames (%u not covering, %u sun, %u "
                    "rooms gone, %u age), %.1f rooms kept a frame\n", m_farRedraws, m_farWhy[0], m_farWhy[1], m_farWhy[2],
                    m_farWhy[3], m_farKept / 300.0);
            m_casts = m_worldCasts = m_culled = m_farCasts = m_farCulled = 0;
            m_nReuse = m_nSplit = 0, m_reuseCasts = m_reuseSkips = 0;
            m_farRedraws = m_farWhy[0] = m_farWhy[1] = m_farWhy[2] = m_farWhy[3] = 0, m_farKept = 0;
        }
        // winterp2: the record of what this update's last present drew stands for the next update's in-between presents
        if (m_mode == kSplit && m_ready && m_haveViews && m_atlas.fb != rm::kNoHandle && m_static.fb != rm::kNoHandle) {
            std::swap(m_rec, m_next);
            m_cacheSerial = m_rec.serial();
            m_farCached = m_farOn && m_farHas;          // (wbatt1: the kept map, whether drawn into this time or not)
            m_nSplit++;
        } else if (m_mode == kReuse && m_ready) {
            m_nReuse++;
        } else if (m_mode != kReuse) {
            m_cacheSerial = 0;
        }
        m_mode = kFull;
        m_ready = false;
    }

    const float* constants(bool takesWorld)
    {
        if (!m_level || m_abOff || !m_ready || !m_haveViews || rm::currentGamePass() != m_worldPass ||
            m_atlas.tex == rm::kNoHandle)
            return nullptr;
        m_consts[10][1] = takesWorld ? 1.0f : 0.0f;
        return &m_consts[0][0];
    }
    uint16_t atlas() const { return m_atlas.tex; }
    uint16_t dummy()
    {
        if (m_dummy == rm::kNoHandle) {
            bgfx::TextureHandle t = bgfx::createTexture2D(1, 1, false, 1, bgfx::TextureFormat::D16, BGFX_TEXTURE_RT);
            m_dummy = bgfx::isValid(t) ? t.idx : rm::kNoHandle;
        }
        return m_dummy;
    }

  private:
    // the frame's view: a static room draw's modelview (rooms are in world space)
    bool takeView(const DrawPacket& p)
    {
        if (p.vertexProgram != 0 || !p.vertexConstants || p.vertexConstantCount < 8 || p.transient != kSinkNone ||
            p.lighting || p.state.blend || !p.state.depthWrite || p.shaderKind < 1 || p.shaderKind > 2 || p.viewMode)
            return false;
        const float* c = p.vertexConstants;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                m_view[i][j] = c[4 * i + j];
        float(*m)[4] = m_view;
        float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (fabsf(det) < 1e-12f || fabsf(c[16]) < 1e-6f || fabsf(c[21]) < 1e-6f)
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
        for (int i = 0; i < 3; i++) {       // (winterp2: camera space -> world, for rm::worldOf)
            for (int j = 0; j < 3; j++)
                m_invRows[i][j] = m_inv[i][j];
            m_invRows[i][3] = -(m_inv[i][0] * m_view[0][3] + m_inv[i][1] * m_view[1][3] + m_inv[i][2] * m_view[2][3]);
        }
        m_tanX = 1.0f / fabsf(c[16]);       // (c4.x, c5.y: the projection's scales)
        m_tanY = 1.0f / fabsf(c[21]);
        m_worldPass = rm::currentGamePass();
        return true;
    }
    V3 toWorldDir(const float* d) const
    {
        return v3(m_inv[0][0] * d[0] + m_inv[0][1] * d[1] + m_inv[0][2] * d[2],
                  m_inv[1][0] * d[0] + m_inv[1][1] * d[1] + m_inv[1][2] * d[2],
                  m_inv[2][0] * d[0] + m_inv[2][1] * d[1] + m_inv[2][2] * d[2]);
    }
    // the sun: the key light (the strongest directional light) of the frame's lit draws, in world space, smoothed
    void sunFrom(const DrawPacket& p)
    {
        int best = -1;
        float lum = 0.05f;
        for (int i = 0; i < 8; i++) {
            const SinkLight& l = p.lights[i];
            float y = 0.3f * l.diffuse[0] + 0.6f * l.diffuse[1] + 0.1f * l.diffuse[2];
            if (l.on && l.type == 3 && y > lum)
                lum = y, best = i;
        }
        if (best < 0)
            return;
        V3 w = norm(toWorldDir(p.lights[best].direction));
        if (w.y > -0.2f)                  // (a light from below or the horizon casts no useful shadow: keep the last)
            return;
        if (!m_sunSeen)
            m_sun = w, m_sunSeen = true;
        else
            m_sun = norm(v3(m_sun.x * 0.97f + w.x * 0.03f, m_sun.y * 0.97f + w.y * 0.03f, m_sun.z * 0.97f + w.z * 0.03f));
    }
    // a world row (world point -> value, a.P + o) as a camera-space row
    void camRow(V3 a, float o, float* out) const
    {
        // P_w = inv (P_c - t): a.P_w + o = (a.inv).P_c + o - (a.inv).t
        float r[3];
        for (int j = 0; j < 3; j++)
            r[j] = a.x * m_inv[0][j] + a.y * m_inv[1][j] + a.z * m_inv[2][j];
        out[0] = r[0], out[1] = r[1], out[2] = r[2];
        out[3] = o - (r[0] * m_view[0][3] + r[1] * m_view[1][3] + r[2] * m_view[2][3]);
    }
    // winterp2: a world row (a.P + o) of the cascades' fit, kept from the present that drew the atlas
    struct Row { V3 a; float o; };
    void compute(const DrawPacket&)
    {
        m_ready = true;
        uint32_t aw = (uint32_t)(m_size * m_cascades), ah = (uint32_t)(2 * m_size);
        if (!ensureAtlas(aw, ah)) {
            m_cacheSerial = 0;
            return;
        }
        if (m_mode != kFull && !m_static.ensure(aw, (uint32_t)m_size, bgfx::TextureFormat::D16)) {
            m_mode = kFull, m_cacheSerial = 0;
        }
        if (m_mode != kReuse)
            fit();
        place();
        if (m_mode != kFull && m_haveViews)
            setViews();
    }
    // the cascades' fit around the camera and the sun (world space), and the camera-independent constants
    void fit()
    {
        const bgfx::Caps* caps = bgfx::getCaps();
        bool homog = caps && caps->homogeneousDepth, bottom = caps && caps->originBottomLeft;
        (void)homog;
        float t3[3] = {m_view[0][3], m_view[1][3], m_view[2][3]};
        float zero[3] = {0, 0, 1};
        V3 cam = toWorldDir(t3);
        cam = v3(-cam.x, -cam.y, -cam.z);
        V3 fwd = norm(toWorldDir(zero));
        V3 s = m_sun;
        m_fitSun = s;
        V3 up = fabsf(s.y) > 0.99f ? v3(1, 0, 0) : v3(0, 1, 0);
        V3 right = norm(cross(up, s)), up2 = cross(s, right);
        float splits[3] = {0.0f, m_cascades > 1 ? m_far0 : 60.0f, m_far1};      // (Low: one cascade to 60)
        memset(m_consts, 0, sizeof m_consts);
        for (int c = 0; c < m_cascades; c++) {
            float n = splits[c], f = splits[c + 1], mid = 0.5f * (n + f);
            V3 centre = v3(cam.x + fwd.x * mid, cam.y + fwd.y * mid, cam.z + fwd.z * mid);
            float hx = f * m_tanX, hy = f * m_tanY, R = sqrtf(0.25f * (f - n) * (f - n) + hx * hx + hy * hy);
            R = ceilf(R);                                   // (a radius that changes only with the field of view)
            float texel = 2.0f * R / m_size;
            m_R[c] = R;
            float cx = floorf(dot(centre, right) / texel) * texel, cy = floorf(dot(centre, up2) / texel) * texel;
            float zr = R + 250.0f, cz = dot(centre, s);
            m_wr[c][0] = Row{v3(right.x / R, right.y / R, right.z / R), -cx / R};
            m_wr[c][1] = Row{v3(up2.x / R, up2.y / R, up2.z / R), -cy / R};
            m_wr[c][2] = Row{v3(s.x / (2 * zr), s.y / (2 * zr), s.z / (2 * zr)), (zr - cz) / (2 * zr)};
            // wlook1: the receiver's bias for this cascade, from its own texel (a texel of the far cascade is ~5x
            // the near one's) and the surface's slope to the sun (fs_px_stage.sh pxShadow): the normal offset
            // texel x (n0 + n1 sin), the depth bias texel x (b0 + b1 tan) in the cascade's depth units
            float* b = m_consts[4 * c + 3];
            b[0] = m_bias[0] * texel;
            b[1] = m_bias[1] * texel;
            b[2] = m_bias[2] * texel / (2.0f * zr);
            b[3] = m_bias[3] * texel / (2.0f * zr);
        }
        // wrays2: the far map, one coarse square from the cascades' reach to the shafts' far end (rows u, v, depth and
        // the depth bias, camera space)
        // wbatt1: the map is kept in world space from frame to frame (only rooms new to it are drawn into it) while its
        // square still holds the far slice of the view, the sun has not turned and none of its rooms changed or went;
        // it is drawn anew otherwise. The square is kFarDraw / kFarSize of the slice's (the same texel as a square of
        // kFarSize just holding it), which leaves the slice room to move and turn (HULK_RAYS_FARCACHE=0: drawn anew
        // at every fit, as before)
        if (m_farOn && m_farEnd > splits[m_cascades] + 1.0f && m_farMap.ensure(kFarDraw, kFarDraw, bgfx::TextureFormat::D16)) {
            float n = splits[m_cascades], f = m_farEnd, mid = 0.5f * (n + f);
            V3 centre = v3(cam.x + fwd.x * mid, cam.y + fwd.y * mid, cam.z + fwd.z * mid);
            float hx = f * m_tanX, hy = f * m_tanY, R = ceilf(sqrtf(0.25f * (f - n) * (f - n) + hx * hx + hy * hy));
            int why = -1;
            if (!farCache() || !m_farValid || m_farN != n || m_farF != f || m_farTex != m_farMap.tex)
                why = 4;
            else if (m_farDirty)
                why = 2;
            else if (m_farAge >= kFarMaxAge)
                why = 3;
            else if (dot(s, m_farSun) < kFarSunCos)
                why = 1;
            else {
                // (the slice's sphere inside the kept square, across it and along the sun)
                float x = dot(centre, m_farRight) - m_farC[0], y = dot(centre, m_farUp) - m_farC[1];
                float z = dot(centre, m_farSun) - m_farC[2];
                if (fabsf(x) + R > m_farR || fabsf(y) + R > m_farR || fabsf(z) + R > m_farR)
                    why = 0;
            }
            if (why >= 0) {
                float texel = 2.0f * R / kFarSize, Rd = 0.5f * texel * kFarDraw, zr = Rd + 250.0f;
                m_farC[0] = floorf(dot(centre, right) / texel) * texel;
                m_farC[1] = floorf(dot(centre, up2) / texel) * texel;
                m_farC[2] = dot(centre, s);
                m_farR = Rd;
                m_farSun = s, m_farRight = right, m_farUp = up2;
                m_farN = n, m_farF = f, m_farTex = m_farMap.tex;
                m_farWr[0] = Row{v3(right.x / Rd, right.y / Rd, right.z / Rd), -m_farC[0] / Rd};
                m_farWr[1] = Row{v3(up2.x / Rd, up2.y / Rd, up2.z / Rd), -m_farC[1] / Rd};
                m_farWr[2] = Row{v3(s.x / (2 * zr), s.y / (2 * zr), s.z / (2 * zr)), (zr - m_farC[2]) / (2 * zr)};
                m_farConsts[3][0] = n;                                    // (where the far map takes over)
                m_farConsts[3][1] = f;
                m_farConsts[3][2] = 1.5f * texel / (2.0f * zr);          // (the depth bias: a texel and a half)
                m_farConsts[3][3] = 0.0f;
                m_farValid = true, m_farDirty = false, m_farHas = false, m_farClear = true, m_farAge = 0;
                m_farDrawn.clear();
                m_farRedraws++;
                if (why < 4)
                    m_farWhy[why]++;
            } else {
                m_farAge++;
            }
        } else {
            m_farOn = false;
        }
        m_consts[8][0] = (float)m_cascades;
        m_consts[8][1] = splits[1];
        m_consts[10][0] = bottom ? -0.5f : 0.5f;                     // (the world's row)
        m_consts[10][3] = 1.0f / (m_size * m_cascades);
        m_consts[11][0] = splits[m_cascades];
    }
    // this present's camera-space rows of the fit: the casters' sun clip space and the receivers' lookups
    void place()
    {
        const bgfx::Caps* caps = bgfx::getCaps();
        bool homog = caps && caps->homogeneousDepth, bottom = caps && caps->originBottomLeft;
        for (int c = 0; c < m_cascades; c++) {
            float rx[4], ry[4], rz[4];
            camRow(m_wr[c][0].a, m_wr[c][0].o, rx);
            camRow(m_wr[c][1].a, m_wr[c][1].o, ry);
            camRow(m_wr[c][2].a, m_wr[c][2].o, rz);
            // the casters: the sun's clip space in this cascade's square of the atlas (the view's rectangle)
            for (int j = 0; j < 4; j++) {
                m_cast[c][0][j] = rx[j];
                m_cast[c][1][j] = ry[j];
                m_cast[c][2][j] = homog ? 2.0f * rz[j] - (j == 3 ? 1.0f : 0.0f) : rz[j];
                m_cast[c][3][j] = j == 3 ? 1.0f : 0.0f;
            }
            // the receivers: the atlas's u, v (first row) and the depth
            float* u = m_consts[4 * c];
            float* v = m_consts[4 * c + 1];
            float* d = m_consts[4 * c + 2];
            float su = 0.5f / m_cascades, ou = (c + 0.5f) / m_cascades;
            float sv = bottom ? 0.25f : -0.25f;
            for (int j = 0; j < 4; j++) {
                u[j] = rx[j] * su + (j == 3 ? ou : 0.0f);
                v[j] = ry[j] * sv + (j == 3 ? (bottom ? 0.75f : 0.25f) : 0.0f);
                d[j] = rz[j];
            }
        }
        if (m_farOn) {
            float rx[4], ry[4], rz[4];
            camRow(m_farWr[0].a, m_farWr[0].o, rx);
            camRow(m_farWr[1].a, m_farWr[1].o, ry);
            camRow(m_farWr[2].a, m_farWr[2].o, rz);
            float sv = bottom ? 0.5f : -0.5f;
            for (int j = 0; j < 4; j++) {
                m_castFar[0][j] = rx[j];
                m_castFar[1][j] = ry[j];
                m_castFar[2][j] = homog ? 2.0f * rz[j] - (j == 3 ? 1.0f : 0.0f) : rz[j];
                m_castFar[3][j] = j == 3 ? 1.0f : 0.0f;
                m_farConsts[0][j] = rx[j] * 0.5f + (j == 3 ? 0.5f : 0.0f);
                m_farConsts[1][j] = ry[j] * sv + (j == 3 ? 0.5f : 0.0f);
                m_farConsts[2][j] = rz[j];
            }
        }
        V3 s = m_fitSun;
        float sunCam[3];
        for (int i = 0; i < 3; i++)
            sunCam[i] = -(m_view[i][0] * s.x + m_view[i][1] * s.y + m_view[i][2] * s.z);
        float l = sqrtf(sunCam[0] * sunCam[0] + sunCam[1] * sunCam[1] + sunCam[2] * sunCam[2]);
        m_consts[8][2] = m_baked * rm::weatherSun();           // (wrain1: the sun behind the rain's clouds)
        m_consts[8][3] = m_key * rm::weatherSun();
        for (int i = 0; i < 3; i++)
            m_consts[9][i] = l > 0 ? sunCam[i] / l : 0.0f;
    }
    // the atlas: a depth target that is also a blit destination (winterp2: the static layer is blitted into it)
    bool ensureAtlas(uint32_t w, uint32_t h)
    {
        if (m_atlas.tex != rm::kNoHandle && m_atlas.w == w && m_atlas.h == h)
            return m_atlas.fb != rm::kNoHandle;
        m_atlas.drop();
        m_cacheSerial = 0;
        bgfx::TextureHandle t = bgfx::createTexture2D((uint16_t)w, (uint16_t)h, false, 1, bgfx::TextureFormat::D16,
                                                      BGFX_TEXTURE_RT | BGFX_TEXTURE_BLIT_DST | BGFX_SAMPLER_U_CLAMP |
                                                          BGFX_SAMPLER_V_CLAMP);
        if (!bgfx::isValid(t))
            return false;
        bgfx::FrameBufferHandle f = bgfx::createFrameBuffer(1, &t, true);
        if (!bgfx::isValid(f)) {
            bgfx::destroy(t);
            return false;
        }
        m_atlas.tex = t.idx, m_atlas.fb = f.idx, m_atlas.w = w, m_atlas.h = h;
        m_atlas.format = bgfx::TextureFormat::D16;
        return true;
    }
    void viewOf(uint16_t v, uint16_t fb, int x, int y, bool clear)
    {
        bgfx::setViewFrameBuffer(v, bgfx::FrameBufferHandle{fb});
        bgfx::setViewMode(v, bgfx::ViewMode::Sequential);
        bgfx::setViewRect(v, (uint16_t)(x * m_size), (uint16_t)(y * m_size), (uint16_t)m_size, (uint16_t)m_size);
        bgfx::setViewClear(v, clear ? BGFX_CLEAR_DEPTH : BGFX_CLEAR_NONE, 0, 1.0f, 0);
        bgfx::setViewTransform(v, nullptr, nullptr);
        rm::touch(v);
    }
    // winterp2: the views of a present that keeps a static layer (kSplit: it is drawn; kReuse: as drawn): the objects'
    // row starts as the static layer (a view's blits run before its draws), the world's row is cleared only when drawn
    void setViews()
    {
        if (m_mode == kSplit)
            for (int c = 0; c < m_cascades; c++)
                viewOf(m_sviews[c], m_static.fb, c, 0, true);
        for (int c = 0; c < m_cascades; c++)
            viewOf(m_views[c], m_atlas.fb, c, 0, false);
        bgfx::TextureRegion dst, src;
        dst.init(bgfx::TextureHandle{m_atlas.tex}, 0, 0, (uint16_t)(m_size * m_cascades), (uint16_t)m_size);
        src.init(bgfx::TextureHandle{m_static.tex}, 0, 0, (uint16_t)(m_size * m_cascades), (uint16_t)m_size);
        bgfx::blit(m_views[0], dst, src);
        m_viewsSet = true;
        if (m_mode == kSplit)
            row1Views();
    }
    void row1Views()
    {
        if (m_row1Set)
            return;
        m_row1Set = true;
        for (int c = 0; c < m_cascades; c++)
            viewOf(m_views[m_cascades + c], m_atlas.fb, c, 1, m_mode != kReuse);
    }
    // a caster: the draw again into the atlas (its row by class), once per cascade
    void cast(const DrawPacket& p)
    {
        if (m_atlas.fb == rm::kNoHandle)
            return;
        static const char* const kVs[3] = {"vs_rm_cast_ff", "vs_rm_cast_skin", "vs_rm_cast_skin_onebone"};
        bool wind = rm::windSways(p);                    // (wsway1: bent as the scene's draw is)
        uint16_t prog = rm::program(wind ? "vs_rm_cast_ff_wind" : kVs[p.vertexProgram == 6 ? 0 : p.vertexProgram],
                                    "fs_rm_cast");
        if (prog == rm::kNoHandle)
            return;
        bool world = isWorld(p);
        // winterp2: what of this draw the atlas already holds (kReuse), or where it goes (kSplit: an object that has
        // not moved since the last update's last present into the static layer)
        bool toStatic = false;
        if (m_mode != kFull) {
            float w[12];
            bool placed = rm::worldOf(p, m_invRows, w);
            uint8_t got = placed ? m_rec.get(rm::presentInfo().prev, rm::drawMatch(), p, w) : 0;
            if (m_mode == kReuse) {
                if (got & (world ? kRecWorld : kRecStatic)) {
                    m_reuseSkips++;
                    return;
                }
                m_reuseCasts++;
                if (world)
                    row1Views();
            } else {
                toStatic = !world && (got & kRecObject);
                if (placed)
                    m_next.put(rm::drawIndex(), p, w,
                               world ? kRecWorld : (uint8_t)(kRecObject | (toStatic ? kRecStatic : 0)));
            }
        } else if (!m_viewsSet) {
            m_viewsSet = true;
            for (int r = 0; r < 2; r++)
                for (int c = 0; c < m_cascades; c++)
                    viewOf(m_views[r * m_cascades + c], m_atlas.fb, c, r, true);
        }
        DrawPacket q = p;
        q.pipeline = prog;
        q.query = kSinkNone;
        q.fog = 0;
        q.state.depthTest = 1;
        q.state.depthFunc = 3;                                       // (lequal)
        q.state.depthWrite = 1;
        q.state.blend = 0;
        q.state.cull = 0;
        q.state.stencil = 0;
        q.state.writeMask = 0;
        // the cascades the draw's bounding sphere reaches (fixed function: the modelview takes object space to the
        // camera's; skinned draws, whose bones place them, go into every cascade)
        bool reach[2] = {true, true};
        if (p.vertexProgram == 0 || p.vertexProgram == 6) {
            auto it = m_bounds.find(p.vertexBuffer);
            if (it != m_bounds.end() && p.vertexConstantCount >= 4) {
                const float* m = p.vertexConstants;
                const Sphere& b = it->second;
                float cc[4] = {0, 0, 0, 1}, sc = 0;
                for (int i = 0; i < 3; i++) {
                    cc[i] = m[4 * i] * b.c[0] + m[4 * i + 1] * b.c[1] + m[4 * i + 2] * b.c[2] + m[4 * i + 3];
                    sc = fmaxf(sc, sqrtf(m[i] * m[i] + m[4 + i] * m[4 + i] + m[8 + i] * m[8 + i]));
                }
                for (int c = 0; c < m_cascades; c++) {
                    const float* rx = m_cast[c][0];
                    const float* ry = m_cast[c][1];
                    float x = rx[0] * cc[0] + rx[1] * cc[1] + rx[2] * cc[2] + rx[3];
                    float y = ry[0] * cc[0] + ry[1] * cc[1] + ry[2] * cc[2] + ry[3];
                    float rr = 1.0f + b.r * sc / m_R[c];
                    reach[c] = fabsf(x) <= rr && fabsf(y) <= rr;
                }
            }
        }
        if (world && m_farOn && m_farMap.fb != rm::kNoHandle)
            castFar(p, q);
        if (wind)
            rm::windBind(p);
        for (int c = 0; c < m_cascades; c++) {
            if (!reach[c]) {
                m_culled++;
                continue;
            }
            q.pass = toStatic ? m_sviews[c] : m_views[(world ? 1 : 0) * m_cascades + c];
            rm::uniform("u_rmCast", &m_cast[c][0][0], 4);
            rm::sinkDraw(q, "shadow casters");
        }
        m_casts++;
        m_worldCasts += world;
    }
    // wrays2: a room into the far map (its bounding sphere in the far square, else culled)
    void castFar(const DrawPacket& p, DrawPacket& q)
    {
        auto it = m_bounds.find(p.vertexBuffer);
        if (it != m_bounds.end() && p.vertexConstantCount >= 4) {
            const float* m = p.vertexConstants;
            const Sphere& b = it->second;
            float cc[3], sc = 0;
            for (int i = 0; i < 3; i++) {
                cc[i] = m[4 * i] * b.c[0] + m[4 * i + 1] * b.c[1] + m[4 * i + 2] * b.c[2] + m[4 * i + 3];
                sc = fmaxf(sc, sqrtf(m[i] * m[i] + m[4 + i] * m[4 + i] + m[8 + i] * m[8 + i]));
            }
            // (nearer than the far map's start by more than its radius: the cascades hold it)
            float d = sqrtf(cc[0] * cc[0] + cc[1] * cc[1] + cc[2] * cc[2]);
            if (d + b.r * sc < m_farConsts[3][0] * 0.5f) {
                m_farCulled++;
                return;
            }
            const float* rx = m_castFar[0];
            const float* ry = m_castFar[1];
            float x = rx[0] * cc[0] + rx[1] * cc[1] + rx[2] * cc[2] + rx[3];
            float y = ry[0] * cc[0] + ry[1] * cc[1] + ry[2] * cc[2] + ry[3];
            float rr = 1.0f + b.r * sc / m_farR;
            if (fabsf(x) > rr || fabsf(y) > rr) {
                m_farCulled++;
                return;
            }
        }
        if (farCache() && !m_farDrawn.insert(p.vertexBuffer).second) {  // (wbatt1: already in the kept map)
            m_farKept++;
            return;
        }
        if (!m_farViewSet) {
            m_farSet = m_farViewSet = true;
            bgfx::setViewFrameBuffer(m_farView, bgfx::FrameBufferHandle{m_farMap.fb});
            bgfx::setViewMode(m_farView, bgfx::ViewMode::Sequential);
            bgfx::setViewRect(m_farView, 0, 0, (uint16_t)kFarDraw, (uint16_t)kFarDraw);
            // (wbatt1: cleared once a map, when its first room is drawn; HULK_RAYS_FARCACHE=0: at every fit)
            bgfx::setViewClear(m_farView, m_farClear ? BGFX_CLEAR_DEPTH : BGFX_CLEAR_NONE, 0, 1.0f, 0);
            m_farClear = false;
            bgfx::setViewTransform(m_farView, nullptr, nullptr);
            rm::touch(m_farView);
        }
        q.pass = m_farView;
        rm::uniform("u_rmCast", &m_castFar[0][0], 4);
        rm::sinkDraw(q, "shadow casters");
        m_farCasts++;
        m_farAbFrameCasts++;
        m_farHas = true;
    }

  public:
    // wpol2: a runner caster of its own (rm::shadowCasters)
    int casters(uint16_t views[2], const float** rows)
    {
        if (!m_level || m_abOff || !m_ready || !m_haveViews || m_atlas.fb == rm::kNoHandle)
            return 0;
        if (m_mode == kFull && !m_viewsSet) {            // (as cast(); kSplit / kReuse set theirs in compute())
            m_viewsSet = true;
            for (int r = 0; r < 2; r++)
                for (int c = 0; c < m_cascades; c++)
                    viewOf(m_views[r * m_cascades + c], m_atlas.fb, c, r, true);
        }
        // (the objects' row: a moving caster goes in at every present, the in-between ones too: winterp2)
        for (int c = 0; c < m_cascades; c++)
            views[c] = m_views[c];
        *rows = &m_cast[0][0][0];
        return m_cascades;
    }
    // wrays2: the far map's rows (null: none this frame)
    const float* farConstants(uint16_t* map) const
    {
        if (!m_level || m_abOff || !m_ready || !m_farOn || !m_farValid || !m_farHas || m_farMap.tex == rm::kNoHandle)
            return nullptr;
        *map = m_farMap.tex;
        return &m_farConsts[0][0];
    }
    // a room: unlit fixed function, a world shader (simple, layered or layeredReflect: wlook1, the desert's ground and
    // the tutorial's buildings are `simple`), the modelview the view itself
    bool isWorld(const DrawPacket& p) const
    {
        if (!m_ready || p.vertexProgram != 0 || p.lighting || p.shaderKind > 2 || p.vertexConstantCount < 4 ||
            !p.vertexConstants)
            return false;
        const float* c = p.vertexConstants;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                if (fabsf(c[4 * i + j] - m_view[i][j]) > 1e-3f * (1.0f + fabsf(m_view[i][j])))
                    return false;
        return true;
    }

  private:
    // HULK_SHADOW_AB=N: shadows off and on in turns of N presented frames (GPU and render thread time a frame)
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_SHADOW_AB") ? atoi(getenv("HULK_SHADOW_AB")) : 0;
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
            m_cacheSerial = 0;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: shadows cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1],
                        m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1],
                        st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};

    int m_level = 0, m_size = 1024, m_cascades = 1;
    float m_baked = 0.45f, m_key = 0.85f, m_far0 = 30.0f, m_far1 = 150.0f;
    float m_bias[4] = {0.6f, 1.4f, 0.35f, 0.6f};
    bool m_sunFixed = false, m_sunSeen = false;
    V3 m_sun = norm(v3(0.35f, -1.0f, 0.25f));
    bool m_ready = false, m_haveViews = false, m_viewsSet = false, m_row1Set = false;
    uint16_t m_views[4];
    // winterp2: the present's kind, the static layer and its views, the fit kept for the in-between presents, and the
    // record of the last update's last present (m_rec; m_next is being made)
    enum Mode { kFull, kSplit, kReuse };
    enum : uint8_t { kRecObject = 1, kRecStatic = 2, kRecWorld = 4 };
    Mode m_mode = kFull;
    rm::Target m_static;
    uint16_t m_sviews[2];
    Row m_wr[2][3], m_farWr[3];
    V3 m_fitSun = norm(v3(0.35f, -1.0f, 0.25f));
    float m_invRows[3][4] = {};
    rm::DrawCache m_rec, m_next;
    uint32_t m_cacheSerial = 0;
    bool m_farCached = false, m_farViewSet = false;
    unsigned m_nReuse = 0, m_nSplit = 0;
    double m_reuseCasts = 0, m_reuseSkips = 0;
    uint16_t m_worldPass = 0;
    float m_view[3][4], m_inv[3][3], m_tanX = 1, m_tanY = 1;
    float m_cast[2][4][4];
    float m_consts[12][4];
    rm::Target m_atlas;
    uint16_t m_dummy = rm::kNoHandle;
    unsigned m_frames = 0;
    double m_casts = 0, m_worldCasts = 0, m_culled = 0;
    struct Sphere { float c[3], r; };
    std::unordered_map<uint32_t, Sphere> m_bounds;
    float m_R[2] = {1, 1};
    // wrays2: the light shafts' far map (wbatt1: kept in world space; kFarSize the texels a square just holding the
    // far slice would have, kFarDraw the map's)
    static const uint32_t kFarSize = 1024, kFarDraw = 1152, kFarMaxAge = 900;
    static constexpr float kFarSunCos = 0.99999f;     // (~0.25 degrees)
    bool farCache() const
    {
        static int on = -1;
        if (on < 0)
            on = !getenv("HULK_RAYS_FARCACHE") || atoi(getenv("HULK_RAYS_FARCACHE")) != 0;
        return on && !m_farAbOff;
    }
    // HULK_FARMAP_AB=N: the kept far map off and on in turns of N presented frames (GPU, render thread, far casts)
    void farAbCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_FARMAP_AB") ? atoi(getenv("HULK_FARMAP_AB")) : 0;
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        int i = m_farAbOff ? 0 : 1;
        if (st && m_farAbFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
            m_farAbGpu[i] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_farAbCpu[i] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_farAbCasts[i] += m_farAbFrameCasts;
            m_farAbN[i]++;
        }
        m_farAbFrameCasts = 0;
        if (++m_farAbFrame >= (unsigned)n) {
            m_farAbFrame = 0;
            m_farAbOff = !m_farAbOff;
            if (++m_farAbTurns % 20 == 0 && m_farAbN[0] && m_farAbN[1])
                fprintf(stderr, "hulk-app: far map cache cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms; "
                        "far casts %.1f / %.1f (%u / %u frames, %ux%u)\n", m_farAbGpu[0] / m_farAbN[0],
                        m_farAbGpu[1] / m_farAbN[1], m_farAbCpu[0] / m_farAbN[0], m_farAbCpu[1] / m_farAbN[1],
                        m_farAbCasts[0] / m_farAbN[0], m_farAbCasts[1] / m_farAbN[1], m_farAbN[0], m_farAbN[1],
                        st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0);
        }
    }
    bool m_farAbOff = false;
    unsigned m_farAbFrame = 0, m_farAbTurns = 0, m_farAbN[2] = {0, 0}, m_farAbFrameCasts = 0;
    double m_farAbGpu[2] = {0, 0}, m_farAbCpu[2] = {0, 0}, m_farAbCasts[2] = {0, 0};
    bool m_farOn = false, m_farSet = false;
    uint16_t m_farView = 0;
    float m_farEnd = 0, m_farR = 1, m_castFar[4][4] = {}, m_farConsts[4][4] = {};
    rm::Target m_farMap;
    double m_farCasts = 0, m_farCulled = 0, m_farKept = 0;
    // wbatt1: the kept map: what its square (world rows m_farWr) was drawn for, its centre in the sun's axes, the rooms
    // in it
    bool m_farValid = false, m_farDirty = false, m_farHas = false, m_farClear = true;
    uint32_t m_breakSeen = 0;                    // (wbreak3: break_view.h's serial)
    V3 m_farSun = v3(0, -1, 0), m_farRight = v3(1, 0, 0), m_farUp = v3(0, 0, 1);
    float m_farC[3] = {0, 0, 0}, m_farN = 0, m_farF = 0;
    uint16_t m_farTex = rm::kNoHandle;
    unsigned m_farAge = 0, m_farRedraws = 0, m_farWhy[4] = {0, 0, 0, 0};
    std::unordered_set<uint32_t> m_farDrawn;
};
HULK_RM_REGISTER_PASS(ShadowPass);

} // namespace

bool rm::shadowsOn() { return s_pass && s_pass->midFrame(); }
const float* rm::shadowConstants(bool takesWorld, uint16_t* atlas)
{
    const float* c = s_pass ? s_pass->constants(takesWorld) : nullptr;
    *atlas = c ? s_pass->atlas() : rm::kNoHandle;
    return c;
}
bool rm::shadowWorldDraw(const DrawPacket& p) { return s_pass && s_pass->isWorld(p); }
const float* rm::shadowFarConstants(uint16_t* map)
{
    *map = rm::kNoHandle;
    return s_pass ? s_pass->farConstants(map) : nullptr;
}
uint16_t rm::shadowDummy() { return s_pass ? s_pass->dummy() : rm::kNoHandle; }
int rm::shadowCasters(uint16_t views[2], const float** rows) { return s_pass ? s_pass->casters(views, rows) : 0; }
