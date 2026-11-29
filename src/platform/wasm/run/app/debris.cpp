// Extra Debris (wdebris1, D255 item 5; docs/destruction.md "Extra debris"; Video Options > Extra Debris: Off / On).
//
// Where the Hulk smashes something (a punch or a stomp on a wall or the ground, a shockwave, a thrown car hitting the
// street, a smart prop he breaks or hits), chunks of the broken material fly out, bounce and settle for a few seconds,
// and puffs of dust rise and thin out. The events come from the module (gfx/debris.c: the game's world-hit dispatcher
// FUN_001f6cd0 and its state props' transitions FUN_0027d4f0, read after the original), a few words each through the
// gfx_quality import at a presented frame (app.cpp, what 0x105..0x10d). Everything else lives here: output only,
// nothing here reads or writes the module's memory, and the game's state is the same with the option on or off.
//
// - Materials: a world hit's is the collision face's (Concrete, Brick, Glass, Metal, Ice, Wood, Dirt, Tile, Grass,
//   Energy); a prop's comes from its type (gfx/debris.c's table: cars give metal plates and glass shards, lamp posts
//   metal, trees wood and leaves, boulders and hoodoos rock, shelters and booths glass). Glass and metal take a
//   highlight; dust takes the material's lighter colour (none from glass, little from metal).
// - Rollback (wroll3): the module queues a resimulated frame's events again with their frame and identity; an event
//   whose frame is within kSameFrames of one already thrown, of the same kind and identity or within kSamePlace units
//   of it, is that event again (a frame played twice, a misprediction corrected by a few units, or a cone of rays of
//   one punch) and throws nothing. The history keeps the last kSeen events, so HULK_ROLLTEST's replay of its window
//   (A..B played again after a restore) throws nothing twice either. Randomness is the event's own hash (frame,
//   identity, place): the same event looks the same in every run.
// - Drawing: instanced flat-faced chunks (four meshes: two rocks, a shard, a bent plate) and camera-facing dust quads in
//   the world's pass, with a room draw's constants (view, projection, TAA's jitter, the HUD edge shift) and fog, lit by
//   the frame's key light (the strongest directional light of its lit draws, the light the game gives its characters
//   and props), its ambient, the sun's shadow atlas (when Shadows are on) and the Night Lights' city lights; drawn at
//   the point where contact.cpp draws (the first translucent or 2D draw of the world pass after its characters), else
//   at the world pass's end (another pass's first draw, a copy or an effect). Chunks are opaque and write depth, so
//   the game's smoke and glows after them blend over them; dust is blended without depth writes.
// - Motion: by the display clock (interp_display_time: the same at any display rate), gravity, a bounce on the
//   ground height the module gave (the hit itself on a floor, else the main actor's feet), friction, rest; chunks
//   shrink away over their last second, dust grows and thins. At most kChunks chunks and kPuffs puffs (the oldest go).
//   wpol2: only while the game's time moves (gfx/debris.c's word 0x111: an UpdateSimulation with dt > 0 since the
//   last present): in the pause menu chunks hang in the air and dust stays put.
// - Shadows (wpol2): with Shadows on, the chunks (not the dust) are drawn into the sun's atlas's characters' and
//   objects' row (rm::shadowCasters) at each present that casts, so they shade the ground and each other.
//
// Knobs: HULK_DEBRIS_LOG=1 (events, throws and repeats every 300 frames; 2: every event), HULK_DEBRIS=count,speed,
// size,life,dust (scales, 1 each), HULK_DEBRIS_AB=N (drawing off and on in turns of N presented frames: GPU cost).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <unordered_map>
#include <vector>

#include <bgfx/bgfx.h>

#include "interp.h"
#include "nightlights.h"
#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "shadows.h"

using namespace hulk::pddi;

namespace {

enum { kChunks = 320, kPuffs = 160, kSeen = 4096, kSameFrames = 6 };
const float kSamePlace = 1.5f;
enum { K_WORLD = 1, K_PROP_HIT, K_PROP_BREAK, K_PROP_IMPACT };
enum { M_CONCRETE, M_BRICK, M_GLASS, M_METAL, M_ICE, M_WOOD, M_DIRT, M_TILE, M_GRASS, M_ENERGY, M_CAR, M_ROCK, M_PLANT,
       M_COUNT };
enum { MESH_ROCK_A, MESH_ROCK_B, MESH_SHARD, MESH_PLATE, MESH_COUNT };

int logLevel()
{
    static int l = -1;
    if (l < 0)
        l = getenv("HULK_DEBRIS_LOG") ? atoi(getenv("HULK_DEBRIS_LOG")) : 0;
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

struct V3 {
    float x, y, z;
};
V3 v3(float x, float y, float z) { return {x, y, z}; }
V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 mul(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 norm(V3 a)
{
    float l = sqrtf(dot(a, a));
    return l > 1e-6f ? mul(a, 1.0f / l) : v3(0, 1, 0);
}
V3 unpackDir(uint32_t w)
{
    float c[3];
    for (int i = 0; i < 3; i++) {
        int32_t v = (int32_t)((w >> (10 * i)) & 0x3ffu);
        if (v & 0x200)
            v -= 0x400;
        c[i] = v / 511.0f;
    }
    return {c[0], c[1], c[2]};
}
float fromBits(uint32_t b)
{
    float f;
    memcpy(&f, &b, 4);
    return f;
}

// a material's look: chunk colour, its variation, the meshes it breaks into, its finish (0 rough, 1 metal, 2 glass,
// 3 glowing), the dust's colour and how much dust (0..1)
struct Look {
    float rgb[3], vary;
    uint8_t meshes;           // bit per MESH_*
    float finish;
    float dust[3], dustK;
};
const Look kLooks[M_COUNT] = {
    {{0.56f, 0.55f, 0.52f}, 0.12f, 0x3, 0, {0.72f, 0.70f, 0.66f}, 1.0f},     // concrete
    {{0.58f, 0.31f, 0.23f}, 0.15f, 0x3, 0, {0.70f, 0.55f, 0.46f}, 0.9f},     // brick
    {{0.62f, 0.74f, 0.78f}, 0.06f, 0x4, 2, {0.80f, 0.82f, 0.82f}, 0.15f},    // glass
    {{0.42f, 0.43f, 0.45f}, 0.10f, 0x8, 1, {0.45f, 0.44f, 0.42f}, 0.3f},     // metal
    {{0.78f, 0.88f, 0.96f}, 0.05f, 0x5, 2, {0.90f, 0.94f, 0.98f}, 0.6f},     // ice
    {{0.46f, 0.32f, 0.20f}, 0.15f, 0x4, 0, {0.60f, 0.50f, 0.38f}, 0.5f},     // wood
    {{0.44f, 0.34f, 0.24f}, 0.15f, 0x3, 0, {0.64f, 0.53f, 0.40f}, 1.2f},     // dirt
    {{0.62f, 0.60f, 0.57f}, 0.10f, 0x9, 0, {0.74f, 0.72f, 0.68f}, 0.8f},     // tile
    {{0.38f, 0.36f, 0.22f}, 0.15f, 0x3, 0, {0.58f, 0.52f, 0.38f}, 1.0f},     // grass (earth and turf)
    {{0.45f, 0.75f, 1.00f}, 0.10f, 0x4, 3, {0.60f, 0.80f, 1.00f}, 0.3f},     // energy
    {{0.40f, 0.41f, 0.44f}, 0.25f, 0xc, 1, {0.42f, 0.42f, 0.40f}, 0.35f},    // a car: plates and glass
    {{0.62f, 0.44f, 0.32f}, 0.12f, 0x3, 0, {0.72f, 0.58f, 0.46f}, 1.1f},     // rock (the desert's hoodoos, boulders)
    {{0.30f, 0.34f, 0.16f}, 0.20f, 0x4, 0, {0.55f, 0.50f, 0.36f}, 0.5f},     // a tree: wood and leaves
};

struct Chunk {
    V3 p, v, w;               // place, velocity, spin (axis x radians a second)
    float q[4];               // orientation
    float size, ground, life, age, rgb[3], finish;
    uint8_t mesh, rest;
};
struct Puff {
    V3 p, v;
    float r0, r1, alpha, life, age, rgb[3], seed, turn, spin, ground;
};
struct Box {
    float lo[3], hi[3];
    float light = 1;          // the vertices' baked light (their colour's mean luminance)
    uint32_t ordinal = 0, seen = 0;
};
struct Rgb {
    float c[3];
};
// a texture's top level's mean colour (BGRA8, or BC1..3's colour endpoints), from at most ~1,024 texels or blocks
bool meanOf(uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* d, uint32_t size, float out[3])
{
    double s[3] = {0, 0, 0};
    uint32_t n = 0;
    if (fmt == kSinkBGRA8) {
        uint32_t texels = w * h;
        if (size < texels * 4 || !texels)
            return false;
        uint32_t step = texels > 1024 ? texels / 1024 : 1;
        for (uint32_t i = 0; i < texels; i += step, n++)
            s[0] += d[4 * i + 2], s[1] += d[4 * i + 1], s[2] += d[4 * i];
        for (int k = 0; k < 3; k++)
            out[k] = (float)(s[k] / n / 255.0);
        return true;
    }
    if (fmt != kSinkBC1 && fmt != kSinkBC2 && fmt != kSinkBC3)
        return false;
    uint32_t bs = fmt == kSinkBC1 ? 8 : 16, blocks = ((w + 3) / 4) * ((h + 3) / 4);
    if (!blocks || size < blocks * bs)
        return false;
    uint32_t step = blocks > 1024 ? blocks / 1024 : 1;
    for (uint32_t b = 0; b < blocks; b += step) {
        const uint8_t* q = d + b * bs + (bs - 8);
        for (int e = 0; e < 2; e++) {
            uint32_t c = q[2 * e] | q[2 * e + 1] << 8;
            s[0] += ((c >> 11) & 31) / 31.0, s[1] += ((c >> 5) & 63) / 63.0, s[2] += (c & 31) / 31.0;
            n++;
        }
    }
    for (int k = 0; k < 3; k++)
        out[k] = (float)(s[k] / n);
    return true;
}
struct Seen {
    uint32_t frame, id;
    uint8_t kind;
    float p[3];
};

class DebrisPass final : public rm::Pass {
  public:
    const char* name() const override { return "debris"; }
    // (submits its own draws from the draw hook: before the lighting pass's, 10, so it takes none of its pending
    // uniforms or samplers)
    int order() const override { return 8; }
    void settingsChanged(const rm::Settings& s) override
    {
        int on = s[rm::kDebris] != 0;
        if (on != m_on)
            fprintf(stderr, "hulk-app: extra debris %s\n", on ? "on" : "off");
        if (!on)
            m_chunks.clear(), m_puffs.clear();
        m_on = on;
        if (const char* e = getenv("HULK_DEBRIS"))
            sscanf(e, "%f,%f,%f,%f,%f", &m_kCount, &m_kSpeed, &m_kSize, &m_kLife, &m_kDust);
    }

    // ---- events (app.cpp)
    void moving(uint32_t m)
    {
        if (logLevel() && (m != 0) != m_moving)
            fprintf(stderr, "hulk-app: debris: game time %s\n", m ? "moves" : "stands (paused)");
        m_moving = m != 0;
    }
    void word(uint32_t i, uint32_t w)
    {
        if (i < 9)
            m_w[i] = w;
        if (i == 8)
            event();
    }

    // ---- the surfaces' colours: each room buffer's bounds (world space) and the mean colour of the texture its draws
    // last took, so a world hit's chunks and dust take the colour of the wall or ground it hit (the collision faces'
    // material flags are 0, Concretewall, on every face play3 hits)
    void vertices(uint32_t buf, const SinkVertexData& d) override
    {
        if (!d.vertices || !d.count)
            return;
        Box b;
        for (int k = 0; k < 3; k++)
            b.lo[k] = 1e30f, b.hi[k] = -1e30f;
        uint32_t step = d.count > 4096 ? d.count / 4096 : 1, n = 0;
        double lum = 0;
        for (uint32_t i = 0; i < d.count; i += step, n++) {
            uint32_t c = d.vertices[i].colour0;      // (D3DCOLOR: b, g, r, a in memory)
            lum += (0.11 * (c & 0xff) + 0.59 * (c >> 8 & 0xff) + 0.3 * (c >> 16 & 0xff)) / 255.0;
            for (int k = 0; k < 3; k++) {
                float v = d.vertices[i].pos[k];
                b.lo[k] = v < b.lo[k] ? v : b.lo[k];
                b.hi[k] = v > b.hi[k] ? v : b.hi[k];
            }
        }
        b.light = n ? (float)(lum / n) : 1.0f;
        m_boxes[buf] = b;
    }
    void buffersDropped(uint32_t buf) override { m_boxes.erase(buf); }
    void textureCreated(uint32_t vid, const SinkTextureDesc& d) override { m_texDesc[vid] = d; }
    void textureLevel(uint32_t vid, uint32_t level, uint32_t w, uint32_t h, const void* data, uint32_t size) override
    {
        auto it = m_texDesc.find(vid);
        if (level || !data || it == m_texDesc.end())
            return;
        float rgb[3];
        if (meanOf(it->second.format, w, h, (const uint8_t*)data, size, rgb))
            m_texMean[it->second.ordinal] = {rgb[0], rgb[1], rgb[2]};
    }
    void textureDropped(uint32_t vid) override { m_texDesc.erase(vid); }

    void draw(const DrawPacket& p) override
    {
        if (m_on && p.viewMode == 0 && p.vertexProgram == 0 && !p.lighting && !p.state.blend && p.state.depthWrite &&
            p.transient == kSinkNone && (p.shaderKind == 1 || p.shaderKind == 2) && p.stage[0].ordinal) {
            auto it = m_boxes.find(p.vertexBuffer);
            if (it != m_boxes.end())
                it->second.ordinal = p.stage[0].ordinal, it->second.seen = m_present;
        }
        if (!m_on || m_done)
            return;
        if (!m_haveView) {
            // the world's view and projection: a room draw (unlit fixed function, its modelview the view, c4..c7 a
            // perspective: the sky is drawn first, with its own near and far), as contact.cpp finds it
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
            run(rm::sinkView(m_worldPass));             // (the world pass is over: at its end)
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
            rm::lightingRebind(p);                      // (our submits dropped the samplers bound for this draw)
        }
    }
    void copy(uint16_t, const SinkTarget&) override
    {
        if (m_on && m_haveView && !m_done)
            run(rm::sinkView(m_worldPass));
    }
    void fx(const FxPacket&) override
    {
        if (m_on && m_haveView && !m_done)
            run(rm::sinkView(m_worldPass));
    }
    void frame() override
    {
        m_present++;
        abCost();
        if (logLevel() && ++m_frames % 300 == 0) {
            fprintf(stderr, "hulk-app: debris: %u events, %u thrown (%u surface colours), %u repeats; %zu chunks, %zu "
                    "puffs; %.2f draws, %.2f shadow casts a frame; sun %s; time %s\n", m_nEvents, m_nThrown,
                    m_surfaceHits, m_nRepeats, m_chunks.size(), m_puffs.size(), m_draws / 300.0, m_casts / 300.0,
                    m_sunSeen ? "key light" : "default", m_moving ? "moves" : "stands");
            m_nEvents = m_nThrown = m_nRepeats = m_surfaceHits = 0, m_draws = m_casts = 0;
        }
        m_done = m_haveView = m_scene = m_skin = m_quad = false;
    }

  private:
    // ---------------------------------------------------------------------------------------------- events
    void event()
    {
        if (!m_on)
            return;
        m_nEvents++;
        uint32_t head = m_w[0], frame = m_w[1], id = m_w[2];
        int kind = head & 0xf, mat = head >> 4 & 0xf, floor = head >> 8 & 1, type = head >> 12 & 0xf;
        float str = (head >> 16 & 0xff) / 100.0f;
        V3 p = v3(fromBits(m_w[3]), fromBits(m_w[4]), fromBits(m_w[5]));
        V3 n = norm(unpackDir(m_w[6])), d = unpackDir(m_w[7]);
        float ground = fromBits(m_w[8]);
        if (!(fabsf(p.x) < 1e6f && fabsf(p.y) < 1e6f && fabsf(p.z) < 1e6f) || !(fabsf(ground) < 1e6f))
            return;
        if (mat >= M_COUNT)
            mat = M_CONCRETE;
        uint8_t cls = kind == K_WORLD ? 1 : 2;           // (a world hit and a prop's events are told apart)
        for (const Seen& s : m_seen) {
            uint32_t df = s.frame > frame ? s.frame - frame : frame - s.frame;
            if (df > kSameFrames || s.kind != cls)
                continue;
            float dx = s.p[0] - p.x, dy = s.p[1] - p.y, dz = s.p[2] - p.z;
            if (s.id == id || dx * dx + dy * dy + dz * dz < kSamePlace * kSamePlace) {
                m_nRepeats++;
                if (logLevel() > 1)
                    fprintf(stderr, "hulk-app: debris: frame %u kind %d id %08x: a repeat (of frame %u)\n", frame, kind,
                            id, s.frame);
                return;
            }
        }
        Seen s = {frame, id, cls, {p.x, p.y, p.z}};
        if (m_seen.size() < kSeen)
            m_seen.push_back(s);
        else
            m_seen[m_seenAt++ % kSeen] = s;
        m_nThrown++;
        // what a hit throws: a count of chunks, their speed and size, the puffs
        float chunks = 0, speed = 6, size = 0.25f, puffs = 0, puffR = 0.8f;
        // the game's damage types (DAT_004c8070): 0 Fire, 1 Bullet, 2 Crush, 3 Crack, 7 Debris, 8 PropImpact
        if (kind == K_WORLD) {
            float s0 = str < 0.5f ? 0.5f : str > 2.0f ? 2.0f : str;
            switch (type) {
            case 0: chunks = 2, puffs = 3, puffR = 1.0f, speed = 4; break;
            case 1: chunks = 2, puffs = 1, puffR = 0.35f, speed = 5, size = 0.08f; break;
            case 2: chunks = 11 * s0, puffs = 6, puffR = 1.4f, speed = 8, size = 0.3f; break;
            case 3: chunks = 7 * s0, puffs = 4, puffR = 1.0f, speed = 7, size = 0.26f; break;
            case 8: chunks = 5 * s0, puffs = 4, puffR = 1.1f, speed = 7, size = 0.3f; break;
            default: chunks = 4, puffs = 2, puffR = 0.8f, speed = 5, size = 0.22f; break;
            }
        } else if (kind == K_PROP_HIT) {
            chunks = 4, puffs = 1, puffR = 0.6f, speed = 5, size = 0.18f;
        } else if (kind == K_PROP_BREAK) {
            chunks = 18, puffs = 6, puffR = 1.3f, speed = 9, size = 0.3f;
        } else {
            chunks = 11, puffs = 4, puffR = 1.1f, speed = 8, size = 0.28f;
        }
        Look L = kLooks[mat];
        if (kind == K_WORLD)
            surfaceColour(p, L);
        puffs *= L.dustK * m_kDust;
        Rng r = {hash32(frame * 0x9e3779b1u ^ id ^ hash32(m_w[3] ^ m_w[5] * 31u))};
        // the way they fly: off the surface and back towards what hit it (a world hit), up and away from the main
        // actor (a prop)
        V3 out = kind == K_WORLD ? norm(add(n, mul(d, -0.6f))) : norm(add(v3(0, 1.0f, 0), mul(d, 0.8f)));
        if (kind == K_WORLD && floor)
            out = norm(add(v3(0, 1.0f, 0), mul(d, -0.3f)));
        int nc = (int)(chunks * m_kCount + r.unit());
        for (int i = 0; i < nc; i++)
            throwChunk(r, L, mat, p, out, ground, speed * m_kSpeed, size * m_kSize);
        int np = (int)(puffs + r.unit());
        for (int i = 0; i < np; i++)
            throwPuff(r, L, p, out, ground, puffR);
        if (logLevel() > 1)
            fprintf(stderr, "hulk-app: debris: frame %u kind %d type %d material %d id %08x at %.1f %.1f %.1f "
                    "ground %.1f: %d chunks, %d puffs\n", frame, kind, type, mat, id, (double)p.x, (double)p.y,
                    (double)p.z, (double)ground, nc, np);
    }
    // the colour of the room surface at p (the smallest box of a room buffer drawn in the last 4 s that holds it, its
    // last texture's mean), into a look's chunks and dust
    void surfaceColour(V3 p, Look& L)
    {
        const Box* best = nullptr;
        float bestV = 1e30f;
        for (auto& e : m_boxes) {
            const Box& b = e.second;
            if (!b.ordinal || m_present - b.seen > 120)
                continue;
            const float m = 0.4f;
            if (p.x < b.lo[0] - m || p.x > b.hi[0] + m || p.y < b.lo[1] - m || p.y > b.hi[1] + m || p.z < b.lo[2] - m ||
                p.z > b.hi[2] + m)
                continue;
            float v = (b.hi[0] - b.lo[0] + 2 * m) * (b.hi[1] - b.lo[1] + 2 * m) * (b.hi[2] - b.lo[2] + 2 * m);
            if (v < bestV && m_texMean.count(b.ordinal))
                bestV = v, best = &b;
        }
        if (!best)
            return;
        const float* c = m_texMean[best->ordinal].c;
        float l = 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2];
        // (the texture's colour, its brightness kept within what a broken surface shows: never black nor white)
        float k = l > 1e-3f ? (l < 0.18f ? 0.18f / l : l > 0.7f ? 0.7f / l : 1.0f) : 1.0f;
        // (and the room's baked light: a street at night is lit by its vertex colours far below its texture's mean;
        // chunks of it as bright as the texture read as white rubble, play3 f49620)
        float bl = best->light * 1.6f;
        bl = bl < 0.3f ? 0.3f : bl > 1.0f ? 1.0f : bl;
        for (int i = 0; i < 3; i++) {
            float v = c[i] * k;
            L.rgb[i] = (0.25f * L.rgb[i] + 0.75f * v) * bl;
            L.dust[i] = (0.5f * (v * 1.25f) + 0.5f * L.dust[i]) * (0.4f + 0.6f * bl);
        }
        m_surfaceHits++;
    }
    void throwChunk(Rng& r, const Look& L, int mat, V3 p, V3 out, float ground, float speed, float size)
    {
        Chunk c;
        // a direction in a cone of ~60 degrees round `out`
        V3 j = norm(v3(r.range(-1, 1), r.range(-1, 1), r.range(-1, 1)));
        V3 dir = norm(add(out, mul(j, 0.85f)));
        float s = 1.3f * speed * r.range(0.45f, 1.15f);
        c.p = add(p, mul(dir, r.range(0.05f, 0.35f)));
        c.v = mul(dir, s);
        c.v.y += r.range(0.5f, 2.5f);
        V3 ax = norm(v3(r.range(-1, 1), r.range(-1, 1), r.range(-1, 1)));
        c.w = mul(ax, r.range(3.0f, 14.0f));
        float a = r.range(0, 6.2831853f);
        V3 qa = norm(v3(r.range(-1, 1), r.range(-1, 1), r.range(-1, 1)));
        c.q[0] = qa.x * sinf(a), c.q[1] = qa.y * sinf(a), c.q[2] = qa.z * sinf(a), c.q[3] = cosf(a);
        // (a few big pieces, many small)
        float u = r.unit();
        // (sizes in the play3 units the Hulk is ~3 tall in: chunks of ~0.15-0.7; at 1x the first shots were specks, at 2.2x
        // the rubble of a stomp was boulders round his feet)
        c.size = 1.5f * size * (0.35f + 0.9f * u * u * u + 0.3f * r.unit());
        c.ground = ground;
        c.life = r.range(5.0f, 9.0f) * m_kLife;
        c.age = 0;
        c.rest = 0;
        uint8_t m = L.meshes;
        int pick[MESH_COUNT], n = 0;
        for (int k = 0; k < MESH_COUNT; k++)
            if (m & (1u << k))
                pick[n++] = k;
        c.mesh = (uint8_t)pick[(int)(r.unit() * n) % n];
        float vb = 0.9f + 1.6f * L.vary * r.range(-1, 1);       // (broken faces a little darker than the surface)
        for (int k = 0; k < 3; k++)
            c.rgb[k] = L.rgb[k] * vb;
        c.finish = L.finish;
        if (mat == M_CAR && c.mesh == MESH_SHARD) {           // (a car's glass)
            const Look& g = kLooks[M_GLASS];
            for (int k = 0; k < 3; k++)
                c.rgb[k] = g.rgb[k];
            c.finish = g.finish;
        } else if (mat == M_CAR) {                            // (its paint: a muted colour of the car's own)
            static const float paint[6][3] = {{0.55f, 0.08f, 0.07f}, {0.12f, 0.20f, 0.45f}, {0.75f, 0.72f, 0.66f},
                                              {0.10f, 0.10f, 0.11f}, {0.70f, 0.58f, 0.15f}, {0.30f, 0.36f, 0.30f}};
            const float* pc = paint[hash32(r.s) % 6];
            for (int k = 0; k < 3; k++)
                c.rgb[k] = pc[k] * vb;
        } else if (mat == M_PLANT && r.unit() < 0.5f) {       // (a tree's wood)
            const Look& w = kLooks[M_WOOD];
            for (int k = 0; k < 3; k++)
                c.rgb[k] = w.rgb[k] * vb;
        }
        if (m_chunks.size() >= kChunks)
            m_chunks.erase(m_chunks.begin());
        m_chunks.push_back(c);
    }
    void throwPuff(Rng& r, const Look& L, V3 p, V3 out, float ground, float radius)
    {
        Puff f;
        V3 j = norm(v3(r.range(-1, 1), r.range(-0.3f, 1), r.range(-1, 1)));
        f.p = add(p, add(mul(out, r.range(0.2f, 0.7f) * radius), mul(j, 0.4f * radius)));
        if (f.p.y < ground + 0.3f * radius)
            f.p.y = ground + 0.3f * radius;
        f.v = add(mul(out, r.range(0.6f, 2.2f)), mul(j, r.range(0.3f, 1.2f)));
        f.r0 = 1.3f * radius * r.range(0.5f, 0.9f);
        f.r1 = f.r0 * r.range(2.0f, 3.2f);
        f.alpha = r.range(0.3f, 0.5f);
        f.life = r.range(1.6f, 3.4f) * m_kLife;
        f.age = 0;
        float vb = 1.0f + 0.06f * r.range(-1, 1);
        for (int k = 0; k < 3; k++)
            f.rgb[k] = L.dust[k] * vb;
        f.seed = r.unit();
        f.turn = r.range(0, 6.2831853f);
        f.spin = r.range(-0.6f, 0.6f);
        f.ground = ground;
        if (m_puffs.size() >= kPuffs)
            m_puffs.erase(m_puffs.begin());
        m_puffs.push_back(f);
    }

    // ------------------------------------------------------------------------------------------------ motion
    void step(float dt)
    {
        const float g = 28.0f;
        for (size_t i = 0; i < m_chunks.size();) {
            Chunk& c = m_chunks[i];
            c.age += dt;
            if (c.age >= c.life) {
                m_chunks[i] = m_chunks.back();
                m_chunks.pop_back();
                continue;
            }
            if (!c.rest) {
                c.v.y -= g * dt;
                c.v = mul(c.v, 1.0f - 0.15f * dt);
                c.p = add(c.p, mul(c.v, dt));
                float bottom = c.ground + c.size * 0.35f;
                if (c.p.y < bottom) {
                    c.p.y = bottom;
                    if (c.v.y < 0)
                        c.v.y = -c.v.y * 0.32f;
                    c.v.x *= 0.55f, c.v.z *= 0.55f;
                    c.w = mul(c.w, 0.5f);
                    if (dot(c.v, c.v) < 0.8f)
                        c.rest = 1, c.v = v3(0, 0, 0);
                }
                float wl = sqrtf(dot(c.w, c.w));
                if (wl > 1e-4f) {
                    float a = 0.5f * wl * dt, s = sinf(a) / wl;
                    float dq[4] = {c.w.x * s, c.w.y * s, c.w.z * s, cosf(a)};
                    float* q = c.q;
                    float nq[4] = {dq[3] * q[0] + dq[0] * q[3] + dq[1] * q[2] - dq[2] * q[1],
                                   dq[3] * q[1] - dq[0] * q[2] + dq[1] * q[3] + dq[2] * q[0],
                                   dq[3] * q[2] + dq[0] * q[1] - dq[1] * q[0] + dq[2] * q[3],
                                   dq[3] * q[3] - dq[0] * q[0] - dq[1] * q[1] - dq[2] * q[2]};
                    float l = sqrtf(nq[0] * nq[0] + nq[1] * nq[1] + nq[2] * nq[2] + nq[3] * nq[3]);
                    for (int k = 0; k < 4; k++)
                        q[k] = nq[k] / (l > 0 ? l : 1);
                }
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
            f.v = mul(f.v, 1.0f - 1.6f * dt);
            f.v.y += 0.5f * dt;
            f.p = add(f.p, mul(f.v, dt));
            f.turn += f.spin * dt;
            i++;
        }
    }

    // --------------------------------------------------------------------------------------------------- light
    // the key light (the strongest directional light of the frame's lit draws), kept in world space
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
        // camera -> world: the view's rotation transposed (rows c0..c2 of the room draw)
        const float* d = l.direction;
        V3 w = norm(v3(-(m_vc[0][0] * d[0] + m_vc[1][0] * d[1] + m_vc[2][0] * d[2]),
                       -(m_vc[0][1] * d[0] + m_vc[1][1] * d[1] + m_vc[2][1] * d[2]),
                       -(m_vc[0][2] * d[0] + m_vc[1][2] * d[1] + m_vc[2][2] * d[2])));
        m_sun = w;
        for (int k = 0; k < 3; k++)
            m_sunRgb[k] = l.diffuse[k] < 0 ? 0 : l.diffuse[k] > 1.5f ? 1.5f : l.diffuse[k];
        uint32_t a = p.ambient;
        m_amb[0] = (a >> 16 & 0xff) / 255.0f, m_amb[1] = (a >> 8 & 0xff) / 255.0f, m_amb[2] = (a & 0xff) / 255.0f;
        m_sunSeen = true;
    }

    // ---------------------------------------------------------------------------------------------------- draw
    void run(uint16_t view)
    {
        m_done = true;
        double t = interp_display_time();
        float dt = m_lastT > 0 ? (float)(t - m_lastT) : 0.0f;
        m_lastT = t;
        dt = dt < 0 || !m_moving ? 0 : dt > 0.1f ? 0.1f : dt;     // (wpol2: the pause menu: no time passes)
        step(dt);
        if ((m_chunks.empty() && m_puffs.empty()) || m_abOff || view == rm::kNoView)
            return;
        if (!meshes())
            return;
        uint16_t pc = rm::program("vs_rm_debris", "fs_rm_debris"), pd = rm::program("vs_rm_dust", "fs_rm_dust");
        if (pc == rm::kNoHandle || pd == rm::kNoHandle)
            return;
        if (!bgfx::isValid(m_sShadow))
            m_sShadow = bgfx::createUniform("s_rmShadow", bgfx::UniformType::Sampler);
        // the light in this frame's camera space
        float u[4][4];
        memset(u, 0, sizeof u);
        V3 s = m_sunSeen ? m_sun : norm(v3(0.3f, 0.85f, 0.4f));
        for (int i = 0; i < 3; i++)
            u[0][i] = m_vc[i][0] * s.x + m_vc[i][1] * s.y + m_vc[i][2] * s.z;
        u[0][3] = 1;
        float night = rm::nightAmount();
        for (int k = 0; k < 3; k++) {
            u[1][k] = m_sunSeen ? m_sunRgb[k] : 0.75f * (1 - night) + 0.15f;
            u[2][k] = m_sunSeen ? m_amb[k] : 0.35f * (1 - night) + 0.12f;
        }
        // (at night the game lights its characters with a strong street rig, but the city around them is dark baked
        // light: debris lit like the Hulk read as white rubble in a dark street, play3 f49620)
        for (int k = 0; k < 3; k++)
            u[1][k] *= 1.0f - 0.6f * night, u[2][k] *= 1.0f - 0.45f * night;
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
                none.state.blend = 1;                  // (receives nothing: binds the list's texture with no lights)
                rm::nightLightsBind(none);
            }
        };
        // wpol2: the sun's atlas (Shadows on, this present casting): its views and rows
        uint16_t castViews[2] = {rm::kNoView, rm::kNoView};
        const float* castRows = nullptr;
        uint16_t pcast = rm::program("vs_rm_debriscast", "fs_rm_debriscast");
        int nCast = pcast != rm::kNoHandle ? rm::shadowCasters(castViews, &castRows) : 0;
        // the chunks, one instanced draw a mesh
        const uint16_t stride = 48;
        for (int m = 0; m < MESH_COUNT; m++) {
            uint32_t n = 0;
            for (const Chunk& c : m_chunks)
                n += c.mesh == m;
            if (!n || bgfx::getAvailInstanceDataBuffer(n, stride) < n)
                continue;
            bgfx::InstanceDataBuffer idb;
            bgfx::allocInstanceDataBuffer(&idb, n, stride);
            float* o = (float*)idb.data;
            for (const Chunk& c : m_chunks) {
                if (c.mesh != m)
                    continue;
                float shrink = c.life - c.age < 1.0f ? (c.life - c.age) : 1.0f;
                float grow = c.age < 0.05f ? c.age / 0.05f : 1.0f;
                float sz = c.size * shrink * grow;
                // (a resting chunk sinks into the ground as it shrinks)
                float y = c.rest ? c.ground + c.size * 0.35f * shrink - c.size * 0.1f * (1 - shrink) : c.p.y;
                float row[12] = {c.p.x, y, c.p.z, sz, c.q[0], c.q[1], c.q[2], c.q[3],
                                 c.rgb[0], c.rgb[1], c.rgb[2], c.finish};
                memcpy(o, row, sizeof row);
                o += 12;
            }
            // wpol2: into the sun's atlas first (the characters' and objects' row, each cascade)
            for (int k = 0; k < nCast; k++) {
                rm::uniform("u_vc", &m_vc[0][0], 56);
                rm::uniform("u_rmCast", castRows + 16 * k, 4);
                bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{m_vb}, m_meshFirst[m], m_meshCount[m]);
                bgfx::setInstanceDataBuffer(&idb);
                bgfx::setState(BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LEQUAL);
                rm::submit(castViews[k], pcast, "debris casters");
                m_casts++;
            }
            common();
            bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{m_vb}, m_meshFirst[m], m_meshCount[m]);
            bgfx::setInstanceDataBuffer(&idb);
            bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LESS);
            rm::submit(view, pc, "debris chunks");
            m_draws++;
        }
        // the dust, far ones first
        if (!m_puffs.empty()) {
            uint32_t n = (uint32_t)m_puffs.size();
            if (bgfx::getAvailInstanceDataBuffer(n, stride) >= n) {
                std::vector<std::pair<float, uint32_t>> order;
                order.reserve(n);
                for (uint32_t i = 0; i < n; i++) {
                    const Puff& f = m_puffs[i];
                    float z = m_vc[2][0] * f.p.x + m_vc[2][1] * f.p.y + m_vc[2][2] * f.p.z + m_vc[2][3];
                    order.push_back({-z, i});
                }
                std::sort(order.begin(), order.end());
                bgfx::InstanceDataBuffer idb;
                bgfx::allocInstanceDataBuffer(&idb, n, stride);
                float* o = (float*)idb.data;
                for (auto& e : order) {
                    const Puff& f = m_puffs[e.second];
                    float k = f.age / f.life;
                    float r = f.r0 + (f.r1 - f.r0) * (1 - (1 - k) * (1 - k));
                    float a = f.alpha * (k < 0.08f ? k / 0.08f : 1.0f) * (1 - k) * (1 - k);
                    float row[12] = {f.p.x, f.p.y, f.p.z, r, f.rgb[0], f.rgb[1], f.rgb[2], a, f.seed, f.turn, k, 0};
                    memcpy(o, row, sizeof row);
                    o += 12;
                }
                common();
                bgfx::setVertexBuffer(0, bgfx::VertexBufferHandle{m_quadVb});
                bgfx::setIndexBuffer(bgfx::IndexBufferHandle{m_quadIb});
                bgfx::setInstanceDataBuffer(&idb);
                bgfx::setState(BGFX_STATE_WRITE_RGB | BGFX_STATE_DEPTH_TEST_LESS | BGFX_STATE_BLEND_ALPHA);
                rm::submit(view, pd, "debris dust");
                m_draws++;
            }
        }
    }

    // the chunks' meshes (unit size, flat faces) and the dust quad, made once
    bool meshes()
    {
        if (m_vb != rm::kNoHandle)
            return true;
        struct MV {
            float pos[3], n[3];
        };
        std::vector<MV> vs;
        auto tri = [&](V3 a, V3 b, V3 c) {
            V3 e1 = add(b, mul(a, -1)), e2 = add(c, mul(a, -1));
            V3 n = norm(v3(e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x));
            V3 m = mul(add(add(a, b), c), 1.0f / 3);
            if (dot(n, m) < 0)
                n = mul(n, -1);                          // (convex about the origin: outwards)
            for (V3 p : {a, b, c})
                vs.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}});
        };
        auto box = [&](V3 h, uint32_t seed, float jitter) {
            V3 c[8];
            Rng r = {seed};
            for (int i = 0; i < 8; i++)
                c[i] = v3(((i & 1) ? h.x : -h.x) * r.range(1 - jitter, 1 + jitter),
                          ((i & 2) ? h.y : -h.y) * r.range(1 - jitter, 1 + jitter),
                          ((i & 4) ? h.z : -h.z) * r.range(1 - jitter, 1 + jitter));
            static const int f[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
            for (auto& q : f) {
                tri(c[q[0]], c[q[1]], c[q[2]]);
                tri(c[q[0]], c[q[2]], c[q[3]]);
            }
            // (corners cut: a lump, not a brick)
            for (int i = 0; i < 8; i += 3) {
                V3 k = mul(c[i], 1.08f);
                int a = i ^ 1, b = i ^ 2, d = i ^ 4;
                tri(k, c[a], c[b]), tri(k, c[b], c[d]), tri(k, c[d], c[a]);
            }
        };
        m_meshFirst[MESH_ROCK_A] = 0;
        box(v3(0.5f, 0.36f, 0.45f), 0x1234u, 0.4f);
        m_meshFirst[MESH_ROCK_B] = (uint32_t)vs.size();
        box(v3(0.55f, 0.2f, 0.38f), 0xbeefu, 0.45f);
        m_meshFirst[MESH_SHARD] = (uint32_t)vs.size();
        {   // a thin triangular prism
            V3 a = v3(-0.5f, 0, -0.35f), b = v3(0.55f, 0, -0.2f), c = v3(-0.1f, 0, 0.6f);
            V3 t = v3(0, 0.04f, 0), bt = v3(0, -0.04f, 0);
            tri(add(a, t), add(b, t), add(c, t));
            tri(add(a, bt), add(c, bt), add(b, bt));
            V3 e[3] = {a, b, c};
            for (int i = 0; i < 3; i++) {
                V3 p = e[i], q = e[(i + 1) % 3];
                tri(add(p, t), add(q, t), add(q, bt));
                tri(add(p, t), add(q, bt), add(p, bt));
            }
        }
        m_meshFirst[MESH_PLATE] = (uint32_t)vs.size();
        box(v3(0.55f, 0.05f, 0.4f), 0x7777u, 0.15f);
        for (int m = 0; m < MESH_COUNT; m++)
            m_meshCount[m] = (m + 1 < MESH_COUNT ? m_meshFirst[m + 1] : (uint32_t)vs.size()) - m_meshFirst[m];
        bgfx::VertexLayout layout;
        layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Normal, 3, bgfx::AttribType::Float)
            .end();
        bgfx::VertexBufferHandle v = bgfx::createVertexBuffer(bgfx::copy(vs.data(), (uint32_t)(vs.size() * sizeof(MV))),
                                                              layout);
        float quad[4][3] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
        static const uint16_t qi[6] = {0, 1, 2, 0, 2, 3};
        bgfx::VertexLayout ql;
        ql.begin().add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float).end();
        bgfx::VertexBufferHandle qv = bgfx::createVertexBuffer(bgfx::copy(quad, sizeof quad), ql);
        bgfx::IndexBufferHandle qib = bgfx::createIndexBuffer(bgfx::copy(qi, sizeof qi));
        if (!bgfx::isValid(v) || !bgfx::isValid(qv) || !bgfx::isValid(qib))
            return false;
        m_vb = v.idx, m_quadVb = qv.idx, m_quadIb = qib.idx;
        return true;
    }

    // HULK_DEBRIS_AB=N: the drawing off and on in turns of N presented frames (GPU and render thread time a frame)
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_DEBRIS_AB") ? atoi(getenv("HULK_DEBRIS_AB")) : 0;
        if (n <= 0)
            return;
        const bgfx::Stats* st = bgfx::getStats();
        if (st && m_abFrame > 2 && st->gpuTimerFreq > 0 && st->gpuTimeEnd > st->gpuTimeBegin) {
            int i = m_abOff ? 0 : 1;
            m_abGpu[i] += 1e3 * (double)(st->gpuTimeEnd - st->gpuTimeBegin) / (double)st->gpuTimerFreq;
            m_abCpu[i] += 1e3 * (double)(st->cpuTimeEnd - st->cpuTimeBegin) / (double)st->cpuTimerFreq;
            m_abN[i]++;
            if (!m_abOff)
                m_abChunks += (double)m_chunks.size(), m_abPuffs += (double)m_puffs.size();
        }
        if (++m_abFrame >= (unsigned)n) {
            m_abFrame = 0;
            m_abOff = !m_abOff;
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: debris cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %.0f chunks %.0f puffs on average, %ux%u)\n", m_abGpu[0] / m_abN[0],
                        m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1],
                        m_abChunks / m_abN[1], m_abPuffs / m_abN[1], st ? (unsigned)st->width : 0,
                        st ? (unsigned)st->height : 0);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0}, m_abChunks = 0, m_abPuffs = 0;

    int m_on = 0;
    uint32_t m_w[9] = {};
    bool m_done = false, m_haveView = false, m_scene = false, m_skin = false, m_quad = false, m_sunSeen = false;
    uint16_t m_worldPass = 0xffff;
    float m_vc[56][4] = {}, m_frag[16][4] = {};
    V3 m_sun = {0, 1, 0};
    float m_sunRgb[3] = {0.7f, 0.7f, 0.7f}, m_amb[3] = {0.35f, 0.35f, 0.35f};
    std::vector<Chunk> m_chunks;
    std::vector<Puff> m_puffs;
    std::vector<Seen> m_seen;
    std::unordered_map<uint32_t, Box> m_boxes;
    std::unordered_map<uint32_t, SinkTextureDesc> m_texDesc;
    std::unordered_map<uint32_t, Rgb> m_texMean;
    uint32_t m_present = 0;
    size_t m_seenAt = 0;
    double m_lastT = 0;
    uint16_t m_vb = rm::kNoHandle, m_quadVb = rm::kNoHandle, m_quadIb = rm::kNoHandle;
    uint32_t m_meshFirst[MESH_COUNT] = {}, m_meshCount[MESH_COUNT] = {};
    bgfx::UniformHandle m_sShadow = BGFX_INVALID_HANDLE;
    float m_kCount = 1, m_kSpeed = 1, m_kSize = 1, m_kLife = 1, m_kDust = 1;
    unsigned m_frames = 0, m_surfaceHits = 0, m_nEvents = 0, m_nThrown = 0, m_nRepeats = 0;
    double m_draws = 0, m_casts = 0;
    bool m_moving = true;
};
HULK_RM_REGISTER_PASS(DebrisPass);

} // namespace

extern "C" void hulk_app_debris_word(uint32_t i, uint32_t word) { s_rmPass_DebrisPass.word(i, word); }
extern "C" void hulk_app_debris_moving(uint32_t moving) { s_rmPass_DebrisPass.moving(moving); }
