// Motion blur (wblur1, D255 item 7; docs/hdr-shadows.md "Motion blur"; Video Options > Motion Blur). Very subtle, by
// design: a camera shutter of 1/120 s (a quarter of the game's 1/30 s frame), as a share of each presented frame's
// motion on the display clock (interp_display_time: the game's own time, so 60 / 120 fps frames, whose motion is
// shorter, take a larger share of it for the same exposure) but never more than 0.35 of a presented frame; clamped to
// 2.5 pixels at 480 lines (5 at 960) and none below a quarter pixel: a still or slowly turning picture is untouched, a
// fast turn, a wall run or a leap softens the world by a few pixels.
//
// The motion is taa.cpp's (rm::frameMotion, with TAA on or off: rm::motionWanted): the camera's through the scene's
// depth since the last presented frame, and an object's own where TAA's velocity target holds it (the characters'
// skinned meshes, cars, props; per vertex). A skinned draw takes a quarter of its own motion and none of the camera's,
// so the Hulk, whom the camera follows, stays crisp through his moves and turns. Drawn at the frame's first effect,
// after TAA's resolve (20) and before HDR's tone map (30, in the scene's light), so the game's bloom, the HUD, menus
// and subtitles (the frame's tail, after the effects) are never blurred; a frame without effects (the front end) gets
// none; none while the letterbox is up (in-engine cutscenes: gfx/lens.c's word) or a movie plays, and none across a
// cut. Two views: each pixel's blur (fs_rm_mbvec.sc, RGBA16F) and the gather (fs_rm_mblur.sc, 8 taps, a foreground
// tap only where its own blur reaches) into the scene. Works the same under every Anti-Aliasing / Upscaler choice: the
// temporal upscalers and FSR 1 take the blurred scene; HDR Output's gain map is made from it after. Output only:
// nothing here reads or writes the module's memory. Tuning HULK_MBLUR=shutter,max px at 480 lines,skinned share,min px,largest share;
// HULK_MBLUR_AB=N its cost; HULK_MBLUR_LOG=1.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bgfx/bgfx.h>

#include "interp.h"
#include "pddi/bgfx_bridge.h"
#include "rm_pass.h"
#include "rm_post.h"
#include "upscale.h"

using namespace hulk::pddi;

extern "C" void hulk_gfx_sink_scene_handles(uint32_t* fb, uint32_t* colour, uint32_t* depth, uint32_t* samples);
extern "C" uint32_t hulk_gfx_sink_scene_hdr();
extern "C" int hulk_app_movie_playing(void);

namespace {

int logOn()
{
    static int on = -1;
    if (on < 0)
        on = getenv("HULK_MBLUR_LOG") ? atoi(getenv("HULK_MBLUR_LOG")) : 0;
    return on;
}

class MotionBlurPass final : public rm::Pass {
  public:
    const char* name() const override { return "mblur"; }
    int order() const override { return 22; }       // (after TAA's resolve, 20; before AO's, 25, and HDR's, 30)
    void settingsChanged(const rm::Settings& s) override
    {
        bool on = s[rm::kMotionBlur] != 0;
        if (on != m_on)
            fprintf(stderr, "hulk-app: motion blur %s\n", on ? "on" : "off");
        m_on = on;
        rm::motionWanted(m_on && !m_abOff);
        if (const char* e = getenv("HULK_MBLUR"))
            sscanf(e, "%f,%f,%f,%f,%f", &m_shutter, &m_maxPx, &m_skinned, &m_minPx, &m_maxShare);
    }
    bool midFrame() const override { return m_on && !m_abOff; }
    void sceneBegin(SinkPass&) override
    {
        // the presented frame's length on the display clock (the original's fields; interpolated frames' share)
        double t = interp_display_time();
        double dt = t - m_lastTime;
        m_lastTime = t;
        if (dt > 1e-4 && dt < 0.25)
            m_dt = (float)dt;
    }
    void draw(const DrawPacket& p) override
    {
        if (p.viewMode == 0 && rm::passIsScene(p.pass) && !p.state.blend && p.state.depthWrite)
            m_scene = true;
    }
    void copy(uint16_t pass, const SinkTarget& dst) override
    {
        if (!active())
            return;
        SinkTarget refr = {kSinkNone, kSinkNone};
        hulk_gfx_sink_frame_copy(&refr);               // (the refraction copy of the frame: mid-scene, not the effects)
        if (dst.texture != refr.texture)
            run(pass);
    }
    void fx(const FxPacket& p) override
    {
        if (active())
            run(p.pass);
    }
    void frame() override
    {
        abCost();
        if (logOn() && ++m_frames % 300 == 0)
            fprintf(stderr, "hulk-app: mblur: %u of 300 frames blurred (%u skipped: %u cut, %u cutscene or movie, %u no "
                    "motion); shutter %.2f of a %.1f ms frame, at most %.1f px\n", m_runs, m_skips, m_cuts, m_cine,
                    m_noMotion, m_share, m_dt * 1e3f, m_lastMax),
                m_runs = m_skips = m_cuts = m_cine = m_noMotion = 0;
        m_done = m_scene = false;
    }

  private:
    bool active() const { return midFrame() && !m_done && m_scene; }
    void run(uint16_t pass)
    {
        m_done = true;
        if ((rm::cameraState() & 1) || hulk_app_movie_playing()) {
            m_skips++, m_cine++;
            return;
        }
        const rm::FrameMotion* mo = rm::frameMotion();
        if (!mo) {
            m_skips++, m_noMotion++;
            return;
        }
        if (mo->reset) {
            m_skips++, m_cuts++;
            return;
        }
        uint32_t fb = kSinkNone, colour = kSinkNone, depth = kSinkNone, samples = 1;
        hulk_gfx_sink_scene_handles(&fb, &colour, &depth, &samples);
        uint32_t w = hulk_gfx_sink_target_width(), h = hulk_gfx_sink_target_height();
        if (fb == kSinkNone || colour == kSinkNone || !w || !h || w != mo->w || h != mo->h)
            return;
        uint16_t vec = rm::program("vs_rm_quad", "fs_rm_mbvec"), blur = rm::program("vs_rm_quad", "fs_rm_mblur");
        uint32_t fmt = hulk_gfx_sink_scene_hdr() ? bgfx::TextureFormat::RGBA16F : bgfx::TextureFormat::BGRA8;
        if (vec == rm::kNoHandle || blur == rm::kNoHandle || !m_copy.ensure(w, h, fmt, true) ||
            !m_vec.ensure(w, h, bgfx::TextureFormat::RGBA16F, false, false))
            return;
        // a frame buffer of the scene's colour alone (the depth is read in the views)
        if (m_colourOf != colour || m_fb == rm::kNoHandle) {
            if (m_fb != rm::kNoHandle)
                bgfx::destroy(bgfx::FrameBufferHandle{m_fb});
            bgfx::TextureHandle t{(uint16_t)colour};
            bgfx::FrameBufferHandle f = bgfx::createFrameBuffer(1, &t, false);
            m_fb = bgfx::isValid(f) ? f.idx : rm::kNoHandle;
            m_colourOf = colour;
            if (m_fb == rm::kNoHandle)
                return;
        }
        uint16_t v[2];
        if (!rm::viewsBefore(pass, 2, v))
            return;
        // the shutter as a share of this presented frame's motion: a fixed exposure (m_shutter of 1/30 s), at most
    // m_maxShare of the frame
        m_share = fminf(m_shutter * (1.0f / 30.0f) / fmaxf(m_dt, 1e-3f), m_maxShare);
        m_lastMax = m_maxPx * (float)h / 480.0f;
        const uint32_t point = BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_POINT;
        const uint32_t lin = BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP;
        const uint64_t write = BGFX_STATE_WRITE_RGB | BGFX_STATE_WRITE_A;
        bgfx::TextureRegion dst, src;
        dst.init(bgfx::TextureHandle{m_copy.tex});
        src.init(bgfx::TextureHandle{(uint16_t)colour});
        bgfx::blit(v[0], dst, src);                      // (a view's blits run before its draws)
        float u3[4] = {mo->u3[0], mo->u3[1], mo->u3[2], mo->u3[3]};
        if (mo->velocity == rm::kNoHandle && u3[0] > 1.5f)
            u3[0] -= 2.0f;
        float mb[4] = {m_share, m_lastMax, m_skinned, m_minPx * (float)h / 480.0f};
        rm::viewInto(v[0], m_vec.fb, w, h);
        rm::texture(1, mo->depth, point);
        rm::texture(3, mo->velocity != rm::kNoHandle ? mo->velocity : mo->depth, point);
        rm::uniform("u_rmTaa0", mo->u0);
        rm::uniform("u_rmTaa1", mo->u1);
        rm::uniform("u_rmTaa2", mo->u2);
        rm::uniform("u_rmTaa3", u3);
        rm::uniform("u_rmTaaM", mo->m, 4);
        rm::uniform("u_rmMb", mb);
        rm::quad(v[0], vec, write);
        float mb2[4] = {1.0f / w, 1.0f / h, 8.0f, 0};
        rm::viewInto(v[1], m_fb, w, h);
        rm::texture(0, m_copy.tex, lin);
        rm::texture(1, m_vec.tex, point);
        rm::uniform("u_rmMb2", mb2);
        rm::quad(v[1], blur, write);
        m_runs++;
    }

    // HULK_MBLUR_AB=N: the blur (and the motion it asks TAA for) off and on in turns of N presented frames
    void abCost()
    {
        static int n = -1;
        if (n < 0)
            n = getenv("HULK_MBLUR_AB") ? atoi(getenv("HULK_MBLUR_AB")) : 0;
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
            rm::motionWanted(m_on && !m_abOff);
            if (++m_abTurns % 20 == 0 && m_abN[0] && m_abN[1])
                fprintf(stderr, "hulk-app: mblur cost: GPU %.3f ms off, %.3f ms on; render thread %.3f / %.3f ms "
                        "(%u / %u frames, %ux%u)\n", m_abGpu[0] / m_abN[0], m_abGpu[1] / m_abN[1],
                        m_abCpu[0] / m_abN[0], m_abCpu[1] / m_abN[1], m_abN[0], m_abN[1],
                        st ? (unsigned)st->width : 0, st ? (unsigned)st->height : 0);
        }
    }
    bool m_abOff = false;
    unsigned m_abFrame = 0, m_abTurns = 0, m_abN[2] = {0, 0};
    double m_abGpu[2] = {0, 0}, m_abCpu[2] = {0, 0};

    bool m_on = false, m_done = false, m_scene = false;
    double m_lastTime = 0;
    float m_dt = 1.0f / 30.0f, m_share = 0, m_lastMax = 0;
    // tuning (HULK_MBLUR): the exposure (a share of 1/30 s), the longest blur (px at 480 lines), a skinned draw's
    // share of its own motion, the shortest blur (px at 480 lines; below it none), the largest share of a presented
    // frame's motion
    float m_shutter = 0.25f, m_maxPx = 2.5f, m_skinned = 0.25f, m_minPx = 0.125f, m_maxShare = 0.35f;
    rm::Target m_copy, m_vec;
    uint16_t m_fb = rm::kNoHandle;
    uint32_t m_colourOf = kSinkNone;
    unsigned m_frames = 0, m_runs = 0, m_skips = 0, m_cuts = 0, m_cine = 0, m_noMotion = 0;
};
HULK_RM_REGISTER_PASS(MotionBlurPass);

} // namespace
