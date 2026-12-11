// Clip Menu Bars (wbars1, docs/wasm-port.md "Menu bars across the whole screen"): the front end's row bars, highlight
// bar and title / Back frames are models authored wider than 4:3 and never clipped, so at a wide aspect they run to the
// picture's edges (the game's own look, wamenu1). With the row on (remastered) they stop at the 4:3 frame: rm scissors
// those draws (rm::Pass::clipX) wherever they go, the scene, the kept HUD tail at the present size and its copy.
//
// Which draws: while a front-end screen is up (fe_options.c hulk_wasm_fe_screen, gfx_quality 0x112, read at each
// present: the front end, the church, the pause menu and the game's pop-ups over play), the prim-buffer draws blended by
// their source alpha. Text, button glyphs and the background's bubbles are transient draws; the backdrop is opaque; the
// title logo additive. Over play the world's own blended draws (decals, glass, 66-vertex marks) come before the frame's
// effect passes and the menus after them, so in a frame with a world (the last frame had a copy or an effect) only draws
// after this frame's first copy / effect are clipped. The game's HUD draws while no screen is up: never clipped.
// Nothing at 4:3 (the frame is the whole picture) or with the row off; picture only, nothing reads the module's memory.
// HULK_MENUCLIP=0 turns it off (A/B).
#include <stdint.h>
#include <stdlib.h>

#include "rm_pass.h"

using namespace hulk::pddi;

namespace {

uint32_t s_screen;          // fe_options.c's word (gfx_quality 0x112): the front end's screen while one is up, else 0

bool knobOn()
{
    static int k = -1;
    if (k < 0)
        k = !getenv("HULK_MENUCLIP") || atoi(getenv("HULK_MENUCLIP")) != 0;
    return k != 0;
}

class MenuClipPass final : public rm::Pass {
  public:
    const char* name() const override { return "menu clip"; }
    int order() const override { return 50; }
    void settingsChanged(const rm::Settings& s) override { m_on = s[rm::kMenuClip] != 0; }
    bool clipping() const override { return m_on && s_screen && knobOn(); }
    bool clipX(const DrawPacket& p, float vw, float vh, float& x0, float& x1) override
    {
        if (p.transient != kSinkNone || !p.state.blend || p.state.srcBlend != kBlendSrcAlpha ||
            p.state.dstBlend != kBlendInvSrcAlpha)
            return false;
        if (m_prevFx && !m_fx)          // (a frame with a world: its blended draws before the effects)
            return false;
        float keep = vh * (4.0f / 3.0f) / vw;     // (the 4:3 frame's share of the viewport's width)
        if (keep >= 0.999f)
            return false;
        x0 = 0.5f * (1.0f - keep), x1 = 1.0f - x0;
        return true;
    }
    void copy(uint16_t, const SinkTarget&) override { m_fx = true; }
    void fx(const FxPacket&) override { m_fx = true; }
    void frame() override { m_prevFx = m_fx, m_fx = false; }

  private:
    bool m_on = false, m_fx = false, m_prevFx = false;
};
HULK_RM_REGISTER_PASS(MenuClipPass);

}  // namespace

extern "C" void hulk_app_menu_screen(uint32_t screen) { s_screen = screen; }
