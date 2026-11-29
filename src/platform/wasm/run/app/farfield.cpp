// The far-field layer (wr2 prototype, D236 item 4; docs/far-field.md, remaster.md 3.3 (4)): the rooms of the current
// location the game does not draw, drawn by the runner beyond the game's draw distance, straight from the player's
// disc (rooms.rcf, districts.rcf). Never registered with the game: nothing here reads or writes the module's memory,
// the game's streaming and room events are untouched (checkpoint records are the same with it on).
//
// How (one rm pass, "Far Field: Off / On (Experimental)"):
// 1. Index (a worker, once): every room file of rooms.rcf, each prim group keyed by its vertex count and first
//    positions (XXH64) -> (location, room).
// 2. Match: each prim buffer the game writes (rm::Pass::vertices) is looked up; a hit names the location being played
//    and marks that sink buffer as a room's.
// 3. Load (a worker, per location): every room's prim groups (positions, vertex colours, two uv sets, indices) and
//    their textures (the room's own and the location's districts, by shader name -> TEX / TTEX -> Texture -> the
//    ImageData's DDS). wperf3: merged for few draws: every texture of a (format, size) class is a layer of one texture
//    array, the whole location is one vertex buffer (each vertex carrying its two layers) and one 32-bit index buffer,
//    ordered by bucket (the stage 0 / stage 1 arrays a group samples), then by room along a Hilbert curve, so each
//    room's part of a bucket is one index range. Made between frames.
// 4. Draw: at the frame's first room draw of the game, the far rooms are drawn just before it, each bucket's run of
//    consecutive far rooms as one draw: a copy of that draw's packet (its constants: the room draws carry the camera's
//    transforms and fog; its combiner: frag[6..13]) with the far field's program (vs_rm_far / fs_rm_far: the generic
//    combiner sampling the arrays), buffers, range and arrays. A far room is one the game did not draw in the last two
//    frames whose bounds are beyond the draw distance (+ the fade band, x1.3 for downtown's height scaling)
//    horizontally. Downtown night: ~6,700 room groups (before, a buffer pair each: only the biggest ~1,500 fitted
//    bgfx's pools) in 40 buckets; ~85 draws a frame.
// 5. Broken buildings (wbreak3, D258 2c; docs/destructible-buildings.md 10.1): with Breakable Buildings on, the
//    location's vertices and indices stay in host memory; every far triangle a damaged building owns (break_geom.h
//    bk_owns, break_view.h) is made degenerate in a copy of the index buffer and cut by the building's grid into pieces
//    (a vertex buffer of their own), and the pieces the rule keeps are drawn per bucket and room like the rest, so a
//    broken building has the same holes in the distance as near (its inside walls and rubble are breakable.cpp's,
//    drawn at any distance).
// Limits (the prototype): one template per frame (its combiner: a `simple` far group drawn by a `layered` template
// gets white for the detail stage), no fade at the handover, the game's fog hides most of it unless Fog is Reduced or
// Off.
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <bgfx/bgfx.h>

#include "pddi/bgfx_bridge.h"
#include "break_view.h"
#include "interp.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "texpack.h"
#include "../disc.h"

using namespace hulk::pddi;

namespace {

double nowMs()
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// ------------------------------------------------------------------------------------------- RCF (docs/formats/rcf.md)
struct RcfFile {
    int fd = -1;
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> files;    // lowercase name -> offset, size
    std::vector<std::string> names;
};
uint32_t rcfHash(const char* s)
{
    uint32_t h = 0;
    for (; *s; s++) {
        int c = (signed char)*s;
        if (c < 'a')
            c += 0x20;
        h = h * 31 + (uint32_t)c;
    }
    return h;
}
bool rcfOpen(RcfFile& r, const std::string& path)
{
    r.fd = hdisc_open(path.c_str());        // (the disc may be an image: run/disc.h)
    if (r.fd < 0)
        return false;
    uint8_t h[0x3c];
    if (hdisc_pread(r.fd, h, sizeof h, 0) != (ssize_t)sizeof h || memcmp(h, "ATG CORE CEMENT LIBRARY", 23))
        return false;
    uint32_t dirOff, dirSize, namesOff, namesSize, count;
    memcpy(&dirOff, h + 0x24, 4), memcpy(&dirSize, h + 0x28, 4), memcpy(&namesOff, h + 0x2c, 4);
    memcpy(&namesSize, h + 0x30, 4), memcpy(&count, h + 0x38, 4);
    if (dirSize != 12 * count || count > 100000 || namesSize > (64u << 20))
        return false;
    std::vector<uint32_t> dir(3 * (size_t)count);
    std::vector<uint8_t> nt(namesSize);
    if (hdisc_pread(r.fd, dir.data(), dirSize, dirOff) != (ssize_t)dirSize ||
        hdisc_pread(r.fd, nt.data(), namesSize, namesOff) != (ssize_t)namesSize)
        return false;
    std::unordered_map<uint32_t, uint32_t> byHash;
    for (uint32_t i = 0; i < count; i++)
        byHash[dir[3 * i]] = i;
    size_t p = 8;
    for (uint32_t i = 0; i < count && p + 16 <= nt.size(); i++) {
        uint32_t len;
        memcpy(&len, &nt[p + 12], 4);
        p += 16;
        if (!len || p + len > nt.size())
            break;
        std::string name((const char*)&nt[p], len - 1);
        p += len + 3;
        auto it = byHash.find(rcfHash(name.c_str()));
        if (it == byHash.end())
            continue;
        std::string low = name;
        for (auto& ch : low)
            ch = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch == '\\' ? '/' : ch);
        r.files[low] = {dir[3 * it->second + 1], dir[3 * it->second + 2]};
        r.names.push_back(low);
    }
    return true;
}
bool rcfRead(const RcfFile& r, const std::string& name, std::vector<uint8_t>& out)
{
    auto it = r.files.find(name);
    if (it == r.files.end())
        return false;
    out.resize(it->second.second);
    return hdisc_pread(r.fd, out.data(), out.size(), it->second.first) == (ssize_t)out.size();
}

// ------------------------------------------------------------------------------------------- p3d (docs/formats/p3d.md)
struct Chunk {
    uint32_t id, start, dataEnd, end;
};
template <class F> void walk(const std::vector<uint8_t>& b, uint32_t pos, uint32_t end, F&& f)
{
    while (pos + 12 <= end) {
        uint32_t id, doff, size;
        memcpy(&id, &b[pos], 4), memcpy(&doff, &b[pos + 4], 4), memcpy(&size, &b[pos + 8], 4);
        if (size < 12 || doff < 12 || doff > size || pos + size > end)
            return;
        Chunk c{id, pos, pos + doff, pos + size};
        if (f(c))
            walk(b, pos + doff, pos + size, f);
        pos += size;
    }
}
template <class F> void walkFile(const std::vector<uint8_t>& b, F&& f)
{
    if (b.size() < 12 || memcmp(b.data(), "P3D\xff", 4))
        return;
    uint32_t hdr, len;
    memcpy(&hdr, &b[4], 4), memcpy(&len, &b[8], 4);
    walk(b, hdr, len <= b.size() && len >= 12 ? len : (uint32_t)b.size(), f);
}
struct Rd {
    const std::vector<uint8_t>& b;
    uint32_t p, end;
    uint32_t u32()
    {
        uint32_t v = 0;
        if (p + 4 <= end)
            memcpy(&v, &b[p], 4);
        p += 4;
        return v;
    }
    std::string pstr()
    {
        if (p >= end)
            return std::string();
        uint32_t n = b[p];
        std::string s;
        for (uint32_t i = 0; i < n && p + 1 + i < end && b[p + 1 + i]; i++)
            s += (char)b[p + 1 + i];
        p += 1 + n;
        return s;
    }
};
std::string lower(std::string s)
{
    for (auto& c : s)
        c = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return s;
}

struct Group {
    std::string shader;
    uint32_t type = 0;
    std::vector<float> pos;          // 3 a vertex
    std::vector<float> uv0, uv1;     // 2 a vertex
    std::vector<uint32_t> col;
    std::vector<uint32_t> idx;
};
// the prim groups of one p3d buffer
void readGroups(const std::vector<uint8_t>& b, std::vector<Group>& out)
{
    walkFile(b, [&](const Chunk& c) {
        if (c.id != 0x10020)
            return true;
        Group g;
        Rd r{b, c.start + 12, c.dataEnd};
        r.u32();
        g.shader = lower(r.pstr());
        g.type = r.u32();
        walk(b, c.dataEnd, c.end, [&](const Chunk& k) {
            Rd q{b, k.start + 12, k.dataEnd};
            uint32_t n = q.u32();
            auto floats = [&](std::vector<float>& v, int per) {
                if (q.p + (size_t)n * per * 4 > k.dataEnd)
                    return;
                v.resize((size_t)n * per);
                memcpy(v.data(), &b[q.p], v.size() * 4);
            };
            if (k.id == 0x10005)
                floats(g.pos, 3);
            else if (k.id == 0x10007) {
                uint32_t ch = q.u32();
                floats(ch == 0 ? g.uv0 : g.uv1, 2);
            } else if (k.id == 0x10008 && q.p + (size_t)n * 4 <= k.dataEnd) {
                g.col.resize(n);
                memcpy(g.col.data(), &b[q.p], (size_t)n * 4);
            } else if (k.id == 0x1000A && q.p + (size_t)n * 4 <= k.dataEnd) {
                g.idx.resize(n);
                memcpy(g.idx.data(), &b[q.p], (size_t)n * 4);
            }
            return false;
        });
        if (!g.pos.empty())
            out.push_back(std::move(g));
        return false;
    });
}
// ------------------------------------------------------------------------------------------- state
struct RoomRef {
    uint16_t loc, room;
};
// a vertex position's key: the position on a quarter-unit grid (the game's room vertices differ from the file's in
// the last bits: (x, 4.8e-06, z) for (x, 0, z))
uint64_t posKey(const float* p)
{
    int32_t q[3];
    for (int k = 0; k < 3; k++)
        q[k] = (int32_t)lrintf(p[k] * 4.0f);
    return texpack_xxh64(q, sizeof q);
}
struct PosRef {
    uint64_t key;                                          // posKey
    RoomRef ref;
    bool operator<(const PosRef& o) const { return key < o.key; }
};
struct Index {
    std::vector<std::string> locs;                         // "art/locations/<loc>"
    std::vector<std::vector<std::string>> rooms;           // per location: its room files
    std::vector<PosRef> positions;                         // sorted by key
    // every (location, room) that has a vertex at `pos`
    template <class F> void find(const float* pos, F&& f) const
    {
        PosRef k{posKey(pos), {}};
        auto it = std::lower_bound(positions.begin(), positions.end(), k);
        for (; it != positions.end() && it->key == k.key; ++it)
            f(it->ref);
    }
};
struct TexData {
    uint32_t format, w, h, mips;
    std::vector<uint32_t> off, size, pitch, lw, lh;
    std::vector<uint8_t> data;
};
struct FarGroup {                 // (the loader's: a room's geometry of one texture pair)
    std::vector<SinkVertex> verts;
    std::vector<uint16_t> idx;
    std::string tex, ttex;
    uint32_t nverts = 0;
};
struct FarRoom {
    float centre[3], radius;
    float lo[3], hi[3];           // the room's bounds
    std::vector<FarGroup> groups; // (until merged)
    bool geometry = false;        // the room has far geometry
    uint8_t drawnRecently;        // frames since the game drew one of its groups (0: this frame)
};
// wperf3: the merged location (docs/far-field.md "Draws")
struct FarVertex {
    float pos[3];
    uint32_t colour;              // D3DCOLOR as in memory (the sink's)
    float uv0[2], uv1[2];
    float layer[2];               // stage 0's / stage 1's layer in its array (-1: no texture, white)
};
struct FarArray {                 // one texture array: the textures of one (format, size, levels) class
    uint32_t format = kSinkBGRA8, w = 4, h = 4, mips = 1;
    std::vector<std::string> names;   // layer -> texture (arrays[0]: a white one, no names: a bucket with no texture)
    uint16_t handle = 0xffff;
};
struct FarRange {
    uint32_t first, count;        // indices
    uint16_t room;
};
struct FarBucket {
    uint16_t arr[2];              // stage 0's and stage 1's array
    std::vector<FarRange> ranges; // in index order (rooms along the Morton curve)
};
struct Location {
    int loc = -1;
    std::vector<FarRoom> rooms;
    std::unordered_map<std::string, TexData> textures;
    std::vector<FarArray> arrays;
    std::vector<FarBucket> buckets;
    std::vector<FarVertex> verts;     // (until made)
    std::vector<uint32_t> idx;
    uint32_t nverts = 0, nidx = 0;
    uint16_t vb = 0xffff, ib = 0xffff;
    bool made = false;
    // wbreak3: kept while Breakable Buildings is on (verts / idx as uploaded), and the broken buildings' cut
    bool kept = false;
    std::vector<FarVertex> keepVerts;
    std::vector<uint32_t> keepIdx;
    struct Piece {
        uint32_t v0;
        uint8_t n, ground;
        uint16_t slot;                // (break_view.h's)
        int16_t cell[4];
        uint16_t bucket, room;
    };
    uint32_t cutSet = 0, cutSerial = 0;
    std::vector<FarVertex> cutVerts;
    std::vector<Piece> pieces;        // by bucket, then in the bucket's room order
    std::vector<std::vector<FarRange>> cutRanges;   // per bucket: the pieces kept, by room
    uint16_t mainIb = 0xffff, cutVb = 0xffff, cutIb = 0xffff;
    uint32_t owned = 0;               // far triangles the damaged buildings own (degenerate in mainIb)
};
const uint16_t kNoBgfx = 0xffff;
const uint32_t kMaxLayers = 256;     // (every renderer's minimum: Vulkan's maxImageArrayLayers, GLES 3)

std::mutex s_mu;
std::atomic<int> s_indexState{0};      // 0 none, 1 building, 2 ready
Index s_index;
std::atomic<int> s_loadState{0};       // 0 none, 1 loading, 2 loaded (s_pending), 3 made (s_cur)
Location* s_pending;
Location* s_cur;
int s_wantLoc = -1;
// sink vertex buffer id -> its room in each location that has the same geometry (downtown day / dusk / night share
// most of it)
std::unordered_map<uint32_t, std::vector<RoomRef>> s_bufferRoom;
RcfFile s_roomsRcf, s_distRcf;
bool s_rcfOpen;

bool openRcfs()
{
    if (s_rcfOpen)
        return s_roomsRcf.fd >= 0;
    s_rcfOpen = true;
    const char* d = getenv("HULK_DATA_DIR");
    std::string dir = d && *d ? d : ".";
    bool ok = rcfOpen(s_roomsRcf, dir + "/rooms.rcf");
    rcfOpen(s_distRcf, dir + "/districts.rcf");
    if (!ok)
        fprintf(stderr, "hulk-app: far field: no rooms.rcf under %s\n", dir.c_str());
    return ok;
}

void buildIndex()
{
    double t0 = nowMs();
    Index ix;
    std::unordered_map<std::string, int> locOf;
    std::vector<uint8_t> buf;
    std::vector<Group> gs;
    size_t files = 0;
    for (const std::string& n : s_roomsRcf.names) {
        if (n.size() < 5 || n.compare(n.size() - 4, 4, ".p3d") || n.compare(0, 14, "art/locations/"))
            continue;
        std::string loc = n.substr(0, n.rfind('/'));
        auto it = locOf.find(loc);
        int li;
        if (it == locOf.end()) {
            li = (int)ix.locs.size();
            locOf[loc] = li;
            ix.locs.push_back(loc);
            ix.rooms.emplace_back();
        } else {
            li = it->second;
        }
        uint16_t ri = (uint16_t)ix.rooms[li].size();
        ix.rooms[li].push_back(n);
        if (!rcfRead(s_roomsRcf, n, buf))
            continue;
        gs.clear();
        readGroups(buf, gs);
        for (auto& g : gs)               // (the game splits prim groups into buffers: match by vertex positions)
            for (size_t i = 0; i + 2 < g.pos.size(); i += 3)
                ix.positions.push_back(PosRef{posKey(&g.pos[i]), RoomRef{(uint16_t)li, ri}});
        files++;
    }
    std::sort(ix.positions.begin(), ix.positions.end());
    {
        std::lock_guard<std::mutex> l(s_mu);
        s_index = std::move(ix);
    }
    s_indexState = 2;
    fprintf(stderr, "hulk-app: far field: indexed %zu room files of %zu locations (%zu vertex positions) in %.0f ms\n",
            files, s_index.locs.size(), s_index.positions.size(), nowMs() - t0);
}

// a DDS (DXT1/3/5) as the sink's levels
bool readDds(const uint8_t* p, size_t n, TexData& t)
{
    if (n < 128 || memcmp(p, "DDS ", 4))
        return false;
    uint32_t h, w, mips, fourcc;
    memcpy(&h, p + 12, 4), memcpy(&w, p + 16, 4), memcpy(&mips, p + 28, 4), memcpy(&fourcc, p + 84, 4);
    uint32_t bs;
    if (fourcc == 0x31545844u)
        t.format = kSinkBC1, bs = 8;
    else if (fourcc == 0x33545844u)
        t.format = kSinkBC2, bs = 16;
    else if (fourcc == 0x35545844u)
        t.format = kSinkBC3, bs = 16;
    else
        return false;
    mips = mips ? mips : 1;
    size_t off = 128;
    t.w = w, t.h = h;
    for (uint32_t l = 0; l < mips && w && h; l++) {
        uint32_t pitch = ((w + 3) / 4) * bs, sz = pitch * ((h + 3) / 4);
        if (off + sz > n)
            break;
        t.off.push_back((uint32_t)t.data.size()), t.size.push_back(sz), t.pitch.push_back(pitch);
        t.lw.push_back(w), t.lh.push_back(h);
        t.data.insert(t.data.end(), p + off, p + off + sz);
        off += sz;
        w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1;
    }
    t.mips = (uint32_t)t.off.size();
    return t.mips > 0;
}
// shaders (name -> TEX, TTEX) and textures (name -> DDS levels) of one p3d
using ShaderMap = std::unordered_map<std::string, std::pair<std::string, std::string>>;   // name -> TEX, TTEX
void readMaterials(const std::vector<uint8_t>& b, ShaderMap& sh,
                   std::unordered_map<std::string, TexData>& tex, const std::unordered_set<std::string>* want)
{
    walkFile(b, [&](const Chunk& c) {
        if (c.id == 0x11000) {
            Rd r{b, c.start + 12, c.dataEnd};
            std::string name = lower(r.pstr());
            auto& e = sh[name];
            walk(b, c.dataEnd, c.end, [&](const Chunk& k) {
                if (k.id == 0x11002 && k.start + 16 <= k.dataEnd) {
                    char key[4];
                    memcpy(key, &b[k.start + 12], 4);
                    Rd q{b, k.start + 16, k.dataEnd};
                    if (!memcmp(key, "TEX\0", 4))
                        e.first = lower(q.pstr());
                    else if (!memcmp(key, "TTEX", 4))
                        e.second = lower(q.pstr());
                }
                return false;
            });
            return false;
        }
        if (c.id == 0x19000) {
            Rd r{b, c.start + 12, c.dataEnd};
            std::string name = lower(r.pstr());
            if ((want && !want->count(name)) || tex.count(name))
                return false;
            bool done = false;
            walk(b, c.dataEnd, c.end, [&](const Chunk& img) {          // the first Image's ImageData
                if (done || img.id != 0x19001)
                    return false;
                walk(b, img.dataEnd, img.end, [&](const Chunk& d) {
                    if (done || d.id != 0x19002 || d.start + 16 > d.dataEnd)
                        return false;
                    uint32_t sz;
                    memcpy(&sz, &b[d.start + 12], 4);
                    TexData t;
                    if (d.start + 16 + (size_t)sz <= d.end && readDds(&b[d.start + 16], sz, t))
                        tex[name] = std::move(t);
                    done = true;
                    return false;
                });
                return false;
            });
            return false;
        }
        return true;
    });
}

void loadLocation(int li)
{
    double t0 = nowMs();
    auto* L = new Location;
    L->loc = li;
    std::vector<std::string> rooms;
    std::string locDir;
    {
        std::lock_guard<std::mutex> l(s_mu);
        rooms = s_index.rooms[li];
        locDir = s_index.locs[li];
    }
    ShaderMap shaders;
    std::vector<uint8_t> buf;
    std::vector<std::vector<uint8_t>> roomBufs;
    size_t tris = 0;
    for (const std::string& n : rooms) {
        FarRoom fr = {};
        if (!rcfRead(s_roomsRcf, n, buf)) {
            L->rooms.push_back(std::move(fr));
            continue;
        }
        readMaterials(buf, shaders, L->textures, nullptr);
        std::vector<Group> gs;
        readGroups(buf, gs);
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (auto& g : gs) {
            uint32_t nv = (uint32_t)(g.pos.size() / 3);
            if (nv > 65535)
                continue;
            FarGroup fg;
            fg.nverts = nv;
            fg.verts.resize(nv);
            for (uint32_t i = 0; i < nv; i++) {
                SinkVertex& v = fg.verts[i];
                memset(&v, 0, sizeof v);
                memcpy(v.pos, &g.pos[3 * i], 12);
                for (int k = 0; k < 3; k++)
                    lo[k] = fminf(lo[k], v.pos[k]), hi[k] = fmaxf(hi[k], v.pos[k]);
                v.colour0 = i < g.col.size() ? g.col[i] : 0xffffffffu;
                static const bool debug = getenv("HULK_FARFIELD_DEBUG") && *getenv("HULK_FARFIELD_DEBUG") == '1';
                if (debug)
                    v.colour0 = 0xffff00ffu;           // (magenta: the far field's pixels in a screenshot)
                v.colour1 = 0;
                if (2 * i + 1 < g.uv0.size())
                    v.uv[0][0] = g.uv0[2 * i], v.uv[0][1] = g.uv0[2 * i + 1];
                if (2 * i + 1 < g.uv1.size())
                    v.uv[1][0] = g.uv1[2 * i], v.uv[1][1] = g.uv1[2 * i + 1];
            }
            std::vector<uint32_t> idx = g.idx;
            if (idx.empty())
                for (uint32_t i = 0; i < nv; i++)
                    idx.push_back(i);
            if (g.type == 0) {
                for (size_t i = 0; i + 2 < idx.size(); i += 3)
                    fg.idx.insert(fg.idx.end(), {(uint16_t)idx[i], (uint16_t)idx[i + 1], (uint16_t)idx[i + 2]});
            } else if (g.type == 1) {
                for (size_t i = 0; i + 2 < idx.size(); i++) {
                    uint32_t a = idx[i], b = idx[i + 1], c = idx[i + 2];
                    if (a == b || b == c || a == c)
                        continue;
                    if (i & 1)
                        std::swap(a, b);
                    fg.idx.insert(fg.idx.end(), {(uint16_t)a, (uint16_t)b, (uint16_t)c});
                }
            }
            if (fg.idx.empty())
                continue;
            tris += fg.idx.size() / 3;
            fg.tex = g.shader;                 // (resolved below: shader -> TEX / TTEX)
            fr.groups.push_back(std::move(fg));
        }
        for (int k = 0; k < 3; k++)
            fr.centre[k] = (lo[k] + hi[k]) * 0.5f;
        memcpy(fr.lo, lo, sizeof lo), memcpy(fr.hi, hi, sizeof hi);
        fr.radius = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[2] - lo[2]) * (hi[2] - lo[2])) * 0.5f;
        fr.drawnRecently = 255;
        L->rooms.push_back(std::move(fr));
    }
    // the location's districts: the shaders the rooms name (most are defined there, not in the room files) and the
    // base textures
    std::string prefix = "art/locations/" + locDir.substr(locDir.rfind('/') + 1) + "/";
    for (const std::string& n : s_distRcf.names)
        if (!n.compare(0, prefix.size(), prefix) && rcfRead(s_distRcf, n, buf))
            readMaterials(buf, shaders, L->textures, nullptr);
    std::unordered_set<std::string> want;
    for (auto& r : L->rooms)
        for (auto& g : r.groups) {
            auto it = shaders.find(g.tex);
            g.ttex = it != shaders.end() ? it->second.second : std::string();
            g.tex = it != shaders.end() ? it->second.first : std::string();
            if (!g.tex.empty() && !L->textures.count(g.tex))
                want.insert(g.tex);
        }
    // one group per (texture, detail texture) of a room: its groups merged (split at 64k vertices)
    size_t before = 0, after = 0;
    for (auto& r : L->rooms) {
        std::vector<FarGroup> merged;
        std::unordered_map<std::string, size_t> at;
        for (auto& g : r.groups) {
            before++;
            std::string k = g.tex + "|" + g.ttex;
            auto it = at.find(k);
            if (it == at.end() || merged[it->second].verts.size() + g.verts.size() > 65535) {
                at[k] = merged.size();
                merged.push_back(std::move(g));
                continue;
            }
            FarGroup& m = merged[it->second];
            uint16_t base = (uint16_t)m.verts.size();
            m.verts.insert(m.verts.end(), g.verts.begin(), g.verts.end());
            for (uint16_t i : g.idx)
                m.idx.push_back((uint16_t)(base + i));
            m.nverts = (uint32_t)m.verts.size();
        }
        after += merged.size();
        r.groups.swap(merged);
    }
    size_t texBytes = 0, groups = 0, untextured = 0;
    for (auto& t : L->textures)
        texBytes += t.second.data.size();
    for (auto& r : L->rooms)
        for (auto& g : r.groups)
            groups++, untextured += !L->textures.count(g.tex);
    // wperf3: the texture arrays. Every texture a group names joins its (format, size, levels) class's array, split
    // at kMaxLayers; arrays[0] is a white 4x4 for a bucket's stage without any texture
    L->arrays.emplace_back();
    std::unordered_map<std::string, std::pair<uint16_t, uint16_t>> where;   // texture -> array, layer
    {
        std::vector<std::string> used;
        for (auto& r : L->rooms)
            for (auto& g : r.groups)
                for (const std::string* n : {&g.tex, &g.ttex})
                    if (!n->empty() && L->textures.count(*n))
                        used.push_back(*n);
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, uint16_t> open;   // class -> its open array
        for (const std::string& n : used) {
            const TexData& t = L->textures[n];
            auto key = std::make_tuple(t.format, t.w, t.h, t.mips);
            auto it = open.find(key);
            if (it == open.end() || L->arrays[it->second].names.size() >= kMaxLayers) {
                FarArray a;
                a.format = t.format, a.w = t.w, a.h = t.h, a.mips = t.mips;
                open[key] = (uint16_t)L->arrays.size();
                L->arrays.push_back(a);
                it = open.find(key);
            }
            FarArray& a = L->arrays[it->second];
            where[n] = {it->second, (uint16_t)a.names.size()};
            a.names.push_back(n);
        }
    }
    // the rooms along a space-filling curve over the location (the near rooms a frame leaves out are one compact
    // area, so the far ones make few runs in each bucket)
    std::vector<uint16_t> order;
    float lo2[2] = {1e30f, 1e30f}, hi2[2] = {-1e30f, -1e30f};
    for (size_t i = 0; i < L->rooms.size(); i++) {
        if (L->rooms[i].groups.empty())
            continue;
        order.push_back((uint16_t)i);
        lo2[0] = fminf(lo2[0], L->rooms[i].centre[0]), hi2[0] = fmaxf(hi2[0], L->rooms[i].centre[0]);
        lo2[1] = fminf(lo2[1], L->rooms[i].centre[2]), hi2[1] = fmaxf(hi2[1], L->rooms[i].centre[2]);
    }
    auto curve = [&](uint16_t i) {
        uint32_t q[2];
        for (int k = 0; k < 2; k++) {
            float span = hi2[k] - lo2[k] > 1.0f ? hi2[k] - lo2[k] : 1.0f;
            q[k] = (uint32_t)fminf(fmaxf((L->rooms[i].centre[2 * k] - lo2[k]) / span * 65535.0f, 0.0f), 65535.0f);
        }
        uint64_t m = 0;                                   // (a Hilbert curve: fewer runs than Morton's)
        uint32_t x = q[0], y = q[1];
        for (uint32_t sb = 1u << 15; sb; sb >>= 1) {
            uint32_t rx = (x & sb) ? 1 : 0, ry = (y & sb) ? 1 : 0;
            m += (uint64_t)sb * sb * ((3 * rx) ^ ry);
            if (!ry) {
                if (rx)
                    x = 65535 - x, y = 65535 - y;
                std::swap(x, y);
            }
        }
        return m;
    };
    std::stable_sort(order.begin(), order.end(), [&](uint16_t a, uint16_t b) { return curve(a) < curve(b); });
    // buckets by (stage 0 array, stage 1 array); within each, the rooms in curve order: one index range per room.
    // A stage without a texture samples white whatever its array (layer -1: fs_rm_far.sc), so a group with one stage
    // empty joins the bucket that has the most of its other stage's array
    auto arrayOf = [&](const std::string& n, int* layer) -> uint16_t {
        auto it = n.empty() ? where.end() : where.find(n);
        *layer = it != where.end() ? (int)it->second.second : -1;
        return it != where.end() ? it->second.first : 0;
    };
    std::map<uint32_t, size_t> pairSize;                  // (arr0 << 16 | arr1), both textured -> indices
    for (uint16_t ri : order)
        for (auto& g : L->rooms[ri].groups) {
            int l;
            uint16_t a0 = arrayOf(g.tex, &l), a1 = arrayOf(g.ttex, &l);
            if (a0 && a1)
                pairSize[(uint32_t)a0 << 16 | a1] += g.idx.size();
        }
    std::map<uint16_t, std::pair<size_t, uint16_t>> partner[2];   // an array at stage k -> the other stage's biggest
    for (auto& ps : pairSize) {
        uint16_t a[2] = {(uint16_t)(ps.first >> 16), (uint16_t)ps.first};
        for (int k = 0; k < 2; k++)
            if (ps.second > partner[k][a[k]].first)
                partner[k][a[k]] = {ps.second, a[1 - k]};
    }
    std::map<uint32_t, std::vector<std::pair<uint16_t, FarGroup*>>> byBucket;   // (arr0 << 16 | arr1) -> (room, group)
    for (uint16_t ri : order)
        for (auto& g : L->rooms[ri].groups) {
            int l;
            uint16_t a0 = arrayOf(g.tex, &l), a1 = arrayOf(g.ttex, &l);
            if (a0 && !a1 && partner[0].count(a0))
                a1 = partner[0][a0].second;
            else if (!a0 && a1 && partner[1].count(a1))
                a0 = partner[1][a1].second;
            byBucket[(uint32_t)a0 << 16 | a1].push_back({ri, &g});
        }
    for (auto& b : byBucket) {
        FarBucket fb;
        fb.arr[0] = (uint16_t)(b.first >> 16), fb.arr[1] = (uint16_t)b.first;
        for (auto& rg : b.second) {
            FarGroup& g = *rg.second;
            int l0, l1;
            arrayOf(g.tex, &l0), arrayOf(g.ttex, &l1);
            uint32_t base = (uint32_t)L->verts.size(), first = (uint32_t)L->idx.size();
            for (const SinkVertex& v : g.verts) {
                FarVertex f;
                memcpy(f.pos, v.pos, sizeof f.pos);
                f.colour = v.colour0;
                f.uv0[0] = v.uv[0][0], f.uv0[1] = v.uv[0][1], f.uv1[0] = v.uv[1][0], f.uv1[1] = v.uv[1][1];
                f.layer[0] = (float)l0, f.layer[1] = (float)l1;
                L->verts.push_back(f);
            }
            for (uint16_t i : g.idx)
                L->idx.push_back(base + i);
            if (!fb.ranges.empty() && fb.ranges.back().room == rg.first)
                fb.ranges.back().count += (uint32_t)g.idx.size();
            else
                fb.ranges.push_back(FarRange{first, (uint32_t)g.idx.size(), rg.first});
        }
        L->buckets.push_back(std::move(fb));
    }
    for (auto& r : L->rooms) {
        r.geometry = !r.groups.empty();
        std::vector<FarGroup>().swap(r.groups);
    }
    L->nverts = (uint32_t)L->verts.size(), L->nidx = (uint32_t)L->idx.size();
    fprintf(stderr, "hulk-app: far field: %zu prim groups -> %zu room groups -> %zu buckets over %zu texture arrays "
            "(%u vertices, %u indices)\n", before, after, L->buckets.size(), L->arrays.size(), L->nverts, L->nidx);
    fprintf(stderr, "hulk-app: far field: %zu groups, %zu without a base texture (%zu texture names not found)\n",
            groups, untextured, want.size());
    fprintf(stderr, "hulk-app: far field: %s: %zu rooms, %zu triangles, %zu textures (%.1f MB) in %.0f ms\n",
            locDir.c_str(), L->rooms.size(), tris, L->textures.size(), texBytes / 1048576.0, nowMs() - t0);
    {
        std::lock_guard<std::mutex> l(s_mu);
        s_pending = L;
    }
    s_loadState = 2;
}

void freeLocation(Location* L)
{
    if (!L)
        return;
    // (bgfx's own handles, never the sink's or recorded by interp: the far draws are made at each present; bgfx
    // destroys after the frame being built)
    if (L->vb != kNoBgfx)
        bgfx::destroy(bgfx::VertexBufferHandle{L->vb});
    if (L->ib != kNoBgfx)
        bgfx::destroy(bgfx::IndexBufferHandle{L->ib});
    for (auto& a : L->arrays)
        if (a.handle != kNoBgfx)
            bgfx::destroy(bgfx::TextureHandle{a.handle});
    if (L->mainIb != kNoBgfx)
        bgfx::destroy(bgfx::IndexBufferHandle{L->mainIb});
    if (L->cutVb != kNoBgfx)
        bgfx::destroy(bgfx::VertexBufferHandle{L->cutVb});
    if (L->cutIb != kNoBgfx)
        bgfx::destroy(bgfx::IndexBufferHandle{L->cutIb});
    delete L;
}

// wlinux2: bgfx's handle pools (4,096 vertex buffers, index buffers and textures each) are the game's too. A big
// location's groups (downtown: thousands, one buffer pair each) took the rest of the pools, the game's later buffers
// (a car picked up, the HUD's models, props streamed in) failed to be made and were never drawn, on every renderer.
// The far field keeps a reserve for the game (its peak is ~1,000 of each). wperf3: merged, a location takes one vertex
// buffer, one index buffer and its texture arrays (downtown: ~45), so all of it fits.
const uint32_t kGameReserve = 1536;
size_t poolRoom(uint32_t limit, uint32_t used, size_t mine)
{
    long room = (long)limit - ((long)used - (long)mine) - (long)kGameReserve;
    return room > 0 ? (size_t)room : 0;
}

// make the pending location (between frames)
void makePending()
{
    Location* L;
    {
        std::lock_guard<std::mutex> l(s_mu);
        L = s_pending;
        s_pending = nullptr;
    }
    if (!L)
        return;
    double t0 = nowMs();
    const bgfx::Caps* caps = bgfx::getCaps();
    const bgfx::Stats* st = bgfx::getStats();
    size_t oldTex = 0, oldBuf = 0;
    if (s_cur) {
        oldBuf = s_cur->vb != kNoBgfx;
        for (auto& a : s_cur->arrays)
            oldTex += a.handle != kNoBgfx;
    }
    const char* why = nullptr;
    if (!caps || !(caps->supported & BGFX_CAPS_INDEX32))     // (texture arrays: every renderer bgfx still has)
        why = "this renderer has no 32-bit indices";
    else if (st && (poolRoom(caps->limits.maxTextures, st->numTextures, oldTex) < L->arrays.size() ||
                    poolRoom(std::min(caps->limits.maxVertexBuffers, caps->limits.maxIndexBuffers),
                             std::max(st->numVertexBuffers, st->numIndexBuffers), oldBuf) < 1))
        why = "bgfx's pools are full";
    else if (L->arrays.size() > 1 && caps->limits.maxTextureLayers < kMaxLayers)
        why = "this renderer's texture arrays are too short";
    if (!why) {
        static const bgfx::TextureFormat::Enum kFormat[4] = {bgfx::TextureFormat::BGRA8, bgfx::TextureFormat::BC1,
                                                             bgfx::TextureFormat::BC2, bgfx::TextureFormat::BC3};
        for (size_t ai = 0; ai < L->arrays.size(); ai++) {
            FarArray& a = L->arrays[ai];
            uint16_t layers = (uint16_t)(ai == 0 ? 1 : a.names.size());
            bgfx::TextureHandle h = bgfx::createTexture2D((uint16_t)a.w, (uint16_t)a.h, a.mips > 1, layers,
                                                          kFormat[a.format & 3],
                                                          a.mips > 1 ? BGFX_TEXTURE_MIP_COUNT(a.mips) : BGFX_TEXTURE_NONE);
            if (!bgfx::isValid(h)) {
                why = "a texture array could not be made";
                break;
            }
            a.handle = h.idx;
            if (ai == 0) {                                  // (white: what the sink samples for a stage with none)
                static const uint32_t kWhite[16] = {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
                                                    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
                                                    0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu,
                                                    0xffffffffu};
                bgfx::updateTexture2D(h, 0, 0, 0, 0, 4, 4, bgfx::copy(kWhite, sizeof kWhite), 16);
                continue;
            }
            for (uint16_t layer = 0; layer < layers; layer++) {
                TexData& d = L->textures[a.names[layer]];
                for (uint32_t m = 0; m < d.mips && m < a.mips; m++)
                    bgfx::updateTexture2D(h, layer, (uint8_t)m, 0, 0, (uint16_t)d.lw[m], (uint16_t)d.lh[m],
                                          bgfx::copy(d.data.data() + d.off[m], d.size[m]), (uint16_t)d.pitch[m]);
            }
        }
    }
    if (!why) {
        bgfx::VertexLayout layout;
        layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .add(bgfx::Attrib::TexCoord1, 2, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Weight, 2, bgfx::AttribType::Float)
            .end();
        bgfx::VertexBufferHandle vb =
            bgfx::createVertexBuffer(bgfx::copy(L->verts.data(), (uint32_t)(L->verts.size() * sizeof(FarVertex))), layout);
        bgfx::IndexBufferHandle ib = bgfx::createIndexBuffer(
            bgfx::copy(L->idx.data(), (uint32_t)(L->idx.size() * sizeof(uint32_t))), BGFX_BUFFER_INDEX32);
        L->vb = vb.idx, L->ib = ib.idx;
        if (!bgfx::isValid(vb) || !bgfx::isValid(ib))
            why = "its buffers could not be made";
    }
    if (!why && rm::breakArmed()) {                  // (wbreak3: the cut needs them)
        L->keepVerts.swap(L->verts);
        L->keepIdx.swap(L->idx);
        L->kept = true;
    }
    std::vector<FarVertex>().swap(L->verts);
    std::vector<uint32_t>().swap(L->idx);
    L->textures.clear();
    if (why) {
        fprintf(stderr, "hulk-app: far field: not drawn: %s\n", why);
        L->buckets.clear();
    }
    freeLocation(s_cur);
    s_cur = L;
    L->made = true;
    s_loadState = 3;
    fprintf(stderr, "hulk-app: far field: made in %.0f ms (%zu texture arrays, %u vertices, one vertex and one index "
            "buffer; bgfx's pools keep %u for the game)\n", nowMs() - t0, L->arrays.size(), L->nverts, kGameReserve);
}

// ------------------------------------------------------------------------- wbreak3: broken buildings in the distance
bgfx::VertexLayout farLayout()
{
    bgfx::VertexLayout layout;
    layout.begin()
        .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
        .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
        .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
        .add(bgfx::Attrib::TexCoord1, 2, bgfx::AttribType::Float)
        .add(bgfx::Attrib::Weight, 2, bgfx::AttribType::Float)
        .end();
    return layout;
}
FarVertex farLerp(const FarVertex& a, const FarVertex& b, float t)
{
    FarVertex r = a;
    for (int k = 0; k < 3; k++)
        r.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * t;
    for (int k = 0; k < 2; k++)
        r.uv0[k] = a.uv0[k] + (b.uv0[k] - a.uv0[k]) * t, r.uv1[k] = a.uv1[k] + (b.uv1[k] - a.uv1[k]) * t;
    r.colour = 0;
    for (int i = 0; i < 32; i += 8) {
        float u = (float)(a.colour >> i & 0xff), v = (float)(b.colour >> i & 0xff);
        r.colour |= (uint32_t)(u + (v - u) * t + 0.5f) << i;
    }
    return r;                                     // (the layers: the triangle's, the same at every corner)
}
void farSplit(const std::vector<FarVertex>& in, int axis, float at, std::vector<FarVertex>& lo, std::vector<FarVertex>& hi)
{
    lo.clear(), hi.clear();
    size_t n = in.size();
    for (size_t i = 0; i < n; i++) {
        const FarVertex& a = in[i];
        const FarVertex& b = in[(i + 1) % n];
        float da = a.pos[axis] - at, db = b.pos[axis] - at;
        if (da <= 0)
            lo.push_back(a);
        if (da >= 0)
            hi.push_back(a);
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            FarVertex p = farLerp(a, b, da / (da - db));
            p.pos[axis] = at;
            lo.push_back(p), hi.push_back(p);
        }
    }
}
bool boxesMeet(const float* alo, const float* ahi, const float* blo, const float* bhi)
{
    for (int k = 0; k < 3; k++)
        if (alo[k] > bhi[k] + 0.5f || blo[k] > ahi[k] + 0.5f)
            return false;
    return true;
}
// the set of damaged buildings changed: the far triangles they own leave the index buffer (made degenerate in a copy)
// and are cut by their grids into pieces (breakable.cpp cutTri's cut, the same rule)
void cutTriangles(Location* L)
{
    if (L->mainIb != kNoBgfx)
        bgfx::destroy(bgfx::IndexBufferHandle{L->mainIb});
    if (L->cutVb != kNoBgfx)
        bgfx::destroy(bgfx::VertexBufferHandle{L->cutVb});
    L->mainIb = L->cutVb = kNoBgfx;
    L->pieces.clear(), L->cutVerts.clear(), L->owned = 0;
    std::vector<int> slots;
    for (int i = 0; i < rm::kBreakSlots; i++)
        if (rm::breakSlot(i))
            slots.push_back(i);
    if (slots.empty() || !L->kept)
        return;
    double t0 = nowMs();
    std::vector<uint32_t> idx;
    std::vector<std::vector<FarVertex>> cur, nxt;
    std::vector<FarVertex> lo, hi;
    const std::vector<FarVertex>& V = L->keepVerts;
    for (size_t bi = 0; bi < L->buckets.size(); bi++)
        for (const FarRange& g : L->buckets[bi].ranges) {
            const FarRoom& room = L->rooms[g.room];
            bool meets = false;
            for (int s : slots)
                meets |= boxesMeet(room.lo, room.hi, rm::breakSlot(s)->lo, rm::breakSlot(s)->hi);
            if (!meets)
                continue;
            for (uint32_t t = g.first; t + 2 < g.first + g.count && t + 2 < L->keepIdx.size(); t += 3) {
                const FarVertex* tv[3] = {&V[L->keepIdx[t]], &V[L->keepIdx[t + 1]], &V[L->keepIdx[t + 2]]};
                float tlo[3], thi[3], ctr[3], e1[3], e2[3], n[3];
                for (int k = 0; k < 3; k++) {
                    tlo[k] = std::min(tv[0]->pos[k], std::min(tv[1]->pos[k], tv[2]->pos[k]));
                    thi[k] = std::max(tv[0]->pos[k], std::max(tv[1]->pos[k], tv[2]->pos[k]));
                    ctr[k] = (tv[0]->pos[k] + tv[1]->pos[k] + tv[2]->pos[k]) / 3.0f;
                    e1[k] = tv[0]->pos[k] - tv[1]->pos[k], e2[k] = tv[0]->pos[k] - tv[2]->pos[k];
                }
                n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
                float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (!(l > 1e-12f))
                    continue;
                for (int k = 0; k < 3; k++)
                    n[k] /= l;
                int hit = -1;
                for (int s : slots) {
                    const rm::BreakBuilding* B = rm::breakSlot(s);
                    if (boxesMeet(tlo, thi, B->lo, B->hi) && bk_owns(&B->foot, ctr, n)) {
                        hit = s;
                        break;
                    }
                }
                if (hit < 0)
                    continue;
                if (idx.empty())
                    idx = L->keepIdx;
                idx[t + 1] = idx[t + 2] = idx[t];
                L->owned++;
                const rm::BreakBuilding* B = rm::breakSlot(hit);
                if (B->state == BK_RUBBLE) {
                    // (rubble already: nothing of it stands but the street, kept whole; no pieces to cut)
                    if (bk_ground_piece(&B->g, ctr, n)) {
                        Location::Piece P = {(uint32_t)L->cutVerts.size(), 3, 2, (uint16_t)hit, {-1, -1, -1, -1},
                                             (uint16_t)bi, g.room};
                        L->cutVerts.push_back(*tv[0]), L->cutVerts.push_back(*tv[1]), L->cutVerts.push_back(*tv[2]);
                        L->pieces.push_back(P);
                    }
                    continue;
                }
                cur.assign(1, std::vector<FarVertex>{*tv[0], *tv[1], *tv[2]});
                for (int axis = 0; axis < 3; axis++) {
                    nxt.clear();
                    for (auto& poly : cur) {
                        std::vector<FarVertex> rest = poly;
                        for (int k = 0; k <= B->g.n[axis] && rest.size() >= 3; k++) {
                            farSplit(rest, axis, B->g.o[axis] + B->g.c[axis] * (float)k, lo, hi);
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
                for (auto& poly : cur) {
                    float c[3] = {0, 0, 0};
                    for (auto& v : poly)
                        for (int k = 0; k < 3; k++)
                            c[k] += v.pos[k] / (float)poly.size();
                    Location::Piece P;
                    P.v0 = (uint32_t)L->cutVerts.size();
                    P.n = (uint8_t)std::min<size_t>(poly.size(), 255);
                    P.slot = (uint16_t)hit, P.bucket = (uint16_t)bi, P.room = g.room;
                    int sm[4] = {-1, -1, -1, -1};
                    bool inside = c[0] >= B->lo[0] && c[0] <= B->hi[0] && c[1] >= B->lo[1] && c[1] <= B->hi[1] + 0.01f &&
                                  c[2] >= B->lo[2] && c[2] <= B->hi[2];
                    if (inside) {
                        bk_samples(&B->g, c, n, sm);
                        P.ground = (uint8_t)bk_ground_piece(&B->g, c, n);
                    } else {
                        P.ground = 2;                    // (outside the grid: always kept)
                    }
                    for (int k = 0; k < 4; k++)
                        P.cell[k] = (int16_t)sm[k];
                    L->cutVerts.insert(L->cutVerts.end(), poly.begin(), poly.begin() + P.n);
                    L->pieces.push_back(P);
                }
            }
        }
    if (!idx.empty())
        L->mainIb = bgfx::createIndexBuffer(bgfx::copy(idx.data(), (uint32_t)(idx.size() * sizeof(uint32_t))),
                                            BGFX_BUFFER_INDEX32).idx;
    if (!L->cutVerts.empty())
        L->cutVb = bgfx::createVertexBuffer(
                       bgfx::copy(L->cutVerts.data(), (uint32_t)(L->cutVerts.size() * sizeof(FarVertex))), farLayout())
                       .idx;
    L->cutSerial = ~rm::breakSerial();               // (the pieces' indices follow)
    fprintf(stderr, "hulk-app: far field: %zu damaged buildings own %u far triangles: %zu pieces (%zu vertices) in "
            "%.1f ms\n", slots.size(), L->owned, L->pieces.size(), L->cutVerts.size(), nowMs() - t0);
}
// the buildings' masks changed: the pieces the rule keeps, as index ranges per bucket and room
void cutIndices(Location* L)
{
    if (L->cutIb != kNoBgfx)
        bgfx::destroy(bgfx::IndexBufferHandle{L->cutIb});
    L->cutIb = kNoBgfx;
    L->cutRanges.assign(L->buckets.size(), {});
    std::vector<uint32_t> ix;
    for (const Location::Piece& P : L->pieces) {
        const rm::BreakBuilding* B = rm::breakSlot(P.slot);
        if (!B)
            continue;
        int s[4] = {P.cell[0], P.cell[1], P.cell[2], P.cell[3]};
        if (P.ground != 2 && bk_piece_dropped(B->state, s, P.ground, B->solid, B->removed))
            continue;
        uint32_t first = (uint32_t)ix.size();
        for (int k = 1; k + 1 < P.n; k++)
            ix.push_back(P.v0), ix.push_back(P.v0 + k), ix.push_back(P.v0 + k + 1);
        std::vector<FarRange>& r = L->cutRanges[P.bucket];
        if (!r.empty() && r.back().room == P.room && r.back().first + r.back().count == first)
            r.back().count += (uint32_t)ix.size() - first;
        else
            r.push_back(FarRange{first, (uint32_t)ix.size() - first, P.room});
    }
    if (!ix.empty())
        L->cutIb = bgfx::createIndexBuffer(bgfx::copy(ix.data(), (uint32_t)(ix.size() * sizeof(uint32_t))),
                                           BGFX_BUFFER_INDEX32).idx;
}

// ------------------------------------------------------------------------------------------- the pass
class FarFieldPass final : public rm::Pass {
  public:
    const char* name() const override { return "far field"; }
    int order() const override { return 10; }
    void settingsChanged(const rm::Settings& s) override
    {
        bool on = s[rm::kFarField] != 0;
        m_drawDistance = s[rm::kDrawDistance] > 0 ? (float)s[rm::kDrawDistance] : 270.0f;
        if (on == m_on)
            return;
        m_on = on;
        fprintf(stderr, "hulk-app: far field %s\n", on ? "on (experimental)" : "off");
        if (on && s_indexState == 0 && openRcfs()) {
            s_indexState = 1;
            std::thread(buildIndex).detach();
        }
    }
    void vertices(uint32_t sinkBuffer, const SinkVertexData& d) override
    {
        if (!m_on || s_indexState != 2 || !d.vertices || !d.count)
            return;
        // per location, the room most of up to 8 of its vertices (spread over the buffer) belong to, if half do
        int n = d.count < 8 ? (int)d.count : 8;
        std::unordered_map<uint32_t, int> count;          // (loc << 16 | room) -> samples
        for (int i = 0; i < n; i++) {
            uint32_t seen[16];
            int ns = 0;
            s_index.find(d.vertices[(size_t)i * d.count / n].pos, [&](const RoomRef& r) {
                uint32_t k = (uint32_t)r.loc << 16 | r.room;
                for (int j = 0; j < ns; j++)
                    if (seen[j] == k)
                        return;
                if (ns < 16)
                    seen[ns++] = k;
                count[k]++;
            });
        }
        std::vector<RoomRef> refs;
        for (auto& c : count)
            if (c.second * 2 >= n) {
                bool have = false;
                for (auto& r : refs)
                    have |= r.loc == c.first >> 16;
                if (!have)
                    refs.push_back(RoomRef{(uint16_t)(c.first >> 16), (uint16_t)c.first});
            }
        buffersDropped(sinkBuffer);
        if (refs.empty()) {
            m_unmatchedWrites++;
            if (m_debug && m_unmatchedWrites % 50 == 1)
                fprintf(stderr, "hulk-app: far field: unmatched buffer %u vertices, first (%g %g %g) flags %x %u\n",
                        d.count, d.vertices[0].pos[0], d.vertices[0].pos[1], d.vertices[0].pos[2], d.vertexFlags,
                        d.primKind);
            return;
        }
        for (auto& r : refs)
            m_locVotes[r.loc]++;
        s_bufferRoom[sinkBuffer] = std::move(refs);
        m_matches++;
        // the location: the one most of the game's live room buffers belong to
        int best = s_wantLoc, bestVotes = 0;
        if (auto w = m_locVotes.find(s_wantLoc); w != m_locVotes.end())
            bestVotes = w->second;
        for (auto& v : m_locVotes)
            if (v.second > bestVotes)
                best = v.first, bestVotes = v.second;
        if (best != s_wantLoc) {
            s_wantLoc = best;
            fprintf(stderr, "hulk-app: far field: the game is in %s\n", s_index.locs[s_wantLoc].c_str());
        }
    }
    void buffersDropped(uint32_t sinkBuffer) override
    {
        auto it = s_bufferRoom.find(sinkBuffer);
        if (it == s_bufferRoom.end())
            return;
        for (auto& r : it->second)
            m_locVotes[r.loc]--;
        s_bufferRoom.erase(it);
    }
    void draw(const DrawPacket& p) override
    {
        m_calls++;
        m_transient += p.transient != kSinkNone;
        if (!m_on || !s_cur || p.transient != kSinkNone)
            return;
        auto it = s_bufferRoom.find(p.vertexBuffer);
        m_bufDraws++;
        if (it == s_bufferRoom.end())
            return;
        const RoomRef* ref = nullptr;
        for (auto& r : it->second)
            if (r.loc == s_cur->loc)
                ref = &r;
        if (!ref)
            return;
        m_roomDraws++;
        if (ref->room < s_cur->rooms.size())
            s_cur->rooms[ref->room].drawnRecently = 0;
        // (wvk2) only opaque room draws count and template: the game's decals (66-vertex copies of the collision
        // triangles around a hit, blended, no depth writes) share the rooms' positions, so their buffers match rooms
        // too. A decal taken as the template drew the far rooms through its program (Lasting Decals' fit, whose depth
        // copy was never bound for them) and its blend. The pass is the game's id: a split (decals' depth copy, AO,
        // contact shadows) moves the rest of the world pass to a new view, whose first draws are the decals.
        bool opaque = !p.state.blend && p.state.depthWrite;
        uint16_t game = rm::currentGamePass();
        if (opaque && p.viewMode == 0 && rm::passIsScene(p.pass))
            m_passRooms[game]++;
        // the template: the frame's first opaque room draw in the scene pass that drew the most of them last frame
        // (the world: other scene passes draw rooms too, the map's for one)
        if (m_drewThisFrame || !opaque || !p.modelview || p.viewMode != 0 || !rm::passIsScene(p.pass) ||
            game != m_worldPass || (p.vertexProgram != 0 && p.vertexProgram != 6))   // (vs_rm_far: fixed function's
            return;                                                                     // constants)
        m_drewThisFrame = true;
        // the camera: rooms are in world space, so the room draw's modelview is the view (row vectors)
        const float* m = p.modelview;
        float t[3] = {m[12], m[13], m[14]}, cam[3];
        for (int i = 0; i < 3; i++)
            cam[i] = -(t[0] * m[4 * i + 0] + t[1] * m[4 * i + 1] + t[2] * m[4 * i + 2]);
        float r = (m_drawDistance + 25.0f) * 1.3f;
        unsigned n = 0;
        if (m_abOff)
            return;
        double t0 = abOn() ? nowMs() : 0.0;
        m_rooms = m_resident = m_near = 0;
        m_far.assign(s_cur->rooms.size(), 0);
        for (size_t i = 0; i < s_cur->rooms.size(); i++) {
            const FarRoom& room = s_cur->rooms[i];
            if (!room.geometry)
                continue;
            m_rooms++;
            if (room.drawnRecently < 2) {
                m_resident++;
                continue;
            }
            // (horizontal distance from the camera to the room's bounds: big rooms reach close with a far centre)
            float dx = fmaxf(fmaxf(room.lo[0] - cam[0], cam[0] - room.hi[0]), 0.0f);
            float dz = fmaxf(fmaxf(room.lo[2] - cam[2], cam[2] - room.hi[2]), 0.0f);
            if (dx * dx + dz * dz < r * r) {
                m_near++;
                continue;
            }
            m_far[i] = 1;
        }
        if (m_prog == kNoBgfx && !m_progTried) {
            m_progTried = true;
            m_prog = rm::program("vs_rm_far", "fs_rm_far");
            if (m_prog == kNoBgfx)
                fprintf(stderr, "hulk-app: far field: no vs_rm_far / fs_rm_far for this renderer: not drawn\n");
        }
        if (m_prog == kNoBgfx || s_cur->vb == kNoBgfx)
            return;
        if (s_cur->kept) {                                // (wbreak3: the damaged buildings' cut)
            // (a building that turns to rubble later keeps its pieces until the next cut: the rule drops them all)
            if (s_cur->cutSet != rm::breakSetSerial()) {
                s_cur->cutSet = rm::breakSetSerial();
                cutTriangles(s_cur);
            }
            if (s_cur->cutSerial != rm::breakSerial()) {
                s_cur->cutSerial = rm::breakSerial();
                cutIndices(s_cur);
            }
        }
        // the template: the room draw's packet, the far field's program, buffers and arrays
        DrawPacket q = p;
        q.pipeline = m_prog;
        q.vertexBuffer = s_cur->vb;
        q.indexBuffer = s_cur->mainIb != kNoBgfx ? s_cur->mainIb : s_cur->ib;
        q.vertexCount = s_cur->nverts;
        q.query = kSinkNone;
        q.state.prim = 0;
        q.state.blend = 0;
        q.state.depthTest = 1, q.state.depthWrite = 1;
        // each bucket's runs of consecutive far rooms (their ranges follow each other in the index buffer)
        auto submit = [&](const FarBucket& b, uint32_t first, uint32_t count) {
            q.firstIndex = first;
            q.count = count;
            const FarArray& a0 = s_cur->arrays[m_debug ? 0 : b.arr[0]];
            const FarArray& a1 = s_cur->arrays[m_debug ? 0 : b.arr[1]];   // (debug: white, the colours magenta)
            q.stage[0].texture = a0.handle;
            q.stage[1].texture = a1.handle;
            rm::sinkDraw(q, "far field rooms");
            n++;
        };
        auto runs = [&](const FarBucket& b, const std::vector<FarRange>& ranges) {
            uint32_t first = 0, count = 0;
            for (const FarRange& g : ranges) {
                if (m_far[g.room] && count && first + count == g.first) {
                    count += g.count;
                } else if (m_far[g.room]) {
                    if (count)
                        submit(b, first, count);
                    first = g.first, count = g.count;
                } else if (count) {
                    submit(b, first, count);
                    count = 0;
                }
            }
            if (count)
                submit(b, first, count);
        };
        for (const FarBucket& b : s_cur->buckets)
            runs(b, b.ranges);
        // wbreak3: the pieces of the damaged buildings' far triangles still standing
        if (s_cur->cutIb != kNoBgfx && s_cur->cutVb != kNoBgfx && s_cur->cutRanges.size() == s_cur->buckets.size()) {
            q.vertexBuffer = s_cur->cutVb;
            q.indexBuffer = s_cur->cutIb;
            q.vertexCount = (uint32_t)s_cur->cutVerts.size();
            for (size_t bi = 0; bi < s_cur->buckets.size(); bi++)
                if (!s_cur->cutRanges[bi].empty())
                    runs(s_cur->buckets[bi], s_cur->cutRanges[bi]);
        }
        m_lastDraws = n;
        if (abOn())
            m_abMain += nowMs() - t0, m_abDraws += n;
    }
    void frame() override
    {
        if (!m_on)
            return;
        abCost();
        m_drewThisFrame = false;
        unsigned most = 0;
        for (auto& c : m_passRooms)
            if (c.second > most)
                most = c.second, m_worldPass = c.first;
        m_passRooms.clear();
        if (s_cur)
            for (auto& r : s_cur->rooms)
                if (r.drawnRecently < 255)
                    r.drawnRecently++;
        if (s_loadState == 2)
            makePending();
        // wbreak3: Breakable Buildings came on after the location was made: made again, keeping its geometry
        if (s_cur && s_cur->made && !s_cur->kept && s_loadState == 3 && s_cur->loc == s_wantLoc && rm::breakArmed()) {
            s_loadState = 1;
            int li = s_cur->loc;
            std::thread([li] { loadLocation(li); }).detach();
        }
        if (s_wantLoc >= 0 && (!s_cur || s_cur->loc != s_wantLoc) && s_loadState != 1 && s_loadState != 2) {
            s_loadState = 1;
            int li = s_wantLoc;
            std::thread([li] { loadLocation(li); }).detach();
        }
        if (++m_frames % 600 == 0 && getenv("HULK_RM_LOG")) {
            fprintf(stderr, "hulk-app: far field: %u matched buffers; last frame: %u rooms, %u drawn by the game, "
                    "%u near and not drawn, %u far draws; %u unmatched buffer writes; %u of %u buffer draws (600 "
                    "frames) are rooms'\n", m_matches, m_rooms, m_resident, m_near, m_lastDraws, m_unmatchedWrites,
                    m_roomDraws, m_bufDraws);
            fprintf(stderr, "hulk-app: far field: draw calls %u, transient %u\n", m_calls, m_transient);
            m_roomDraws = m_bufDraws = m_calls = m_transient = 0;
        }
    }

  private:
    // HULK_FARFIELD_AB=N: the far rooms not drawn and drawn in turns of N presented frames (GPU and render thread
    // time a frame; main thread: the draw hook's submits)
    static int abFrames()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_FARFIELD_AB") ? atoi(getenv("HULK_FARFIELD_AB")) : 0;
        return n;
    }
    static bool abOn() { return abFrames() > 0; }
    void abCost()
    {
        int n = abFrames();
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
                fprintf(stderr, "hulk-app: far field cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms; "
                        "main thread %.3f ms on, %.0f far draws a frame (%u / %u frames, %ux%u)\n",
                        m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1], m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1],
                        m_abMain / m_abN[1], m_abDraws / m_abN[1], m_abN[0], m_abN[1],
                        st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0}, m_abMain = 0, m_abDraws = 0;

    bool m_on = false, m_drewThisFrame = false, m_progTried = false;
    uint16_t m_prog = kNoBgfx;               // vs_rm_far | fs_rm_far
    std::vector<uint8_t> m_far;              // this frame's far rooms
    bool m_debug = getenv("HULK_FARFIELD_DEBUG") && *getenv("HULK_FARFIELD_DEBUG") == '1';
    float m_drawDistance = 270.0f;
    unsigned m_unmatchedWrites = 0, m_roomDraws = 0, m_bufDraws = 0, m_calls = 0, m_transient = 0;
    unsigned m_matches = 0, m_lastDraws = 0, m_frames = 0, m_rooms = 0, m_resident = 0, m_near = 0;
    std::unordered_map<int, int> m_locVotes;
    std::unordered_map<uint16_t, unsigned> m_passRooms;   // this frame's opaque room draws by game scene pass
    uint16_t m_worldPass = 0xffff;                        // (the game's pass id)
};
HULK_RM_REGISTER_PASS(FarFieldPass);

} // namespace
