// winterp2 (HULK_INTERP_REUSE; docs/performance.md 11): what a pass drew again of each game draw at an update's last
// present, by the draw's index in its update's stream (rm::drawIndex), so that the next update's in-between presents
// (rm::PresentInfo::reuse) find a draw by its match (rm::drawMatch) and know whether it is the same geometry in the same
// place in the world as then. Used by the shadows' casters and the reflections' G-buffer. Output only.
#pragma once
#include <math.h>
#include <stdint.h>

#include <vector>

#include "pddi/draw_sink.h"

namespace rm {

// a fixed-function buffer draw's placement in the world: inv (3x4 rows: camera space -> world, the room view's
// inverse) times its modelview (c0..c2); false: not a fixed-function buffer draw (skinned, transient, ...)
inline bool worldOf(const hulk::pddi::DrawPacket& p, const float inv[3][4], float w[12])
{
    if (!(p.vertexProgram == 0 || p.vertexProgram == 6) || !p.vertexConstants || p.vertexConstantCount < 4 ||
        p.transient != hulk::pddi::kSinkNone)
        return false;
    const float* m = p.vertexConstants;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            w[4 * i + j] = inv[i][0] * m[j] + inv[i][1] * m[4 + j] + inv[i][2] * m[8 + j] + (j == 3 ? inv[i][3] : 0.0f);
    return true;
}

class DrawCache {
  public:
    struct Rec {
        uint32_t vb, ib, first, count;
        float w[12];
        uint8_t flags;
    };
    // a new record for update `serial` (its last present)
    void begin(uint32_t serial)
    {
        m_serial = serial;
        m_recs.clear();
    }
    uint32_t serial() const { return m_serial; }
    void drop() { m_serial = 0, m_recs.clear(); }
    void put(int32_t index, const hulk::pddi::DrawPacket& p, const float w[12], uint8_t flags)
    {
        if (index < 0 || index > (1 << 20))
            return;
        if ((size_t)index >= m_recs.size())
            m_recs.resize((size_t)index + 1, Rec{0, 0, 0, 0, {}, 0});
        Rec& r = m_recs[(size_t)index];
        r.vb = p.vertexBuffer, r.ib = p.indexBuffer, r.first = p.firstIndex, r.count = p.count;
        for (int i = 0; i < 12; i++)
            r.w[i] = w[i];
        r.flags = flags;
    }
    // the flags recorded for draw `match` of update `serial` when p is that geometry in the same place (w: worldOf);
    // 0 when it is not recorded, another update's, other geometry, or it moved
    uint8_t get(uint32_t serial, int32_t match, const hulk::pddi::DrawPacket& p, const float w[12]) const
    {
        if (!serial || serial != m_serial || match < 0 || (size_t)match >= m_recs.size())
            return 0;
        const Rec& r = m_recs[(size_t)match];
        if (!r.flags || r.vb != p.vertexBuffer || r.ib != p.indexBuffer || r.first != p.firstIndex || r.count != p.count)
            return 0;
        for (int i = 0; i < 12; i++) {
            float d = fabsf(r.w[i] - w[i]);
            if ((i & 3) == 3 ? d > 5e-3f + 1e-5f * fabsf(w[i]) : d > 1e-3f)
                return 0;
        }
        return r.flags;
    }

  private:
    uint32_t m_serial = 0;
    std::vector<Rec> m_recs;
};

} // namespace rm
