// The runner's render passes (wr2, D236; docs/remaster.md 5.3, docs/wasm-port.md "Renderer options").
//
// The app's picture options are passes around the game's draw stream: each sees the runner's settings, the game's
// draw packets as they go to the sink, and two points of each presented frame: the scene target's first pass (before
// the game draws) and the end of the game's frame (before the present: the post-processing point, drawn into the
// scene target in views of the runner's own). Every sink call of the runner's (app.cpp directly, interp.cpp's replays
// of a recorded update) goes through here, so a pass works the same at every display rate. Output only: nothing here
// reads or writes the module's memory.
//
// It is the R2 form of remaster.md 5.3's interface (one structure the later RHI passes keep): a pass registers itself
// (HULK_RM_REGISTER_PASS, no central list), runs in `order()`, and draws with bgfx today; under R1 the same hooks get
// the RHI's command context instead.
#pragma once
#include <stdint.h>

#include "pddi/draw_sink.h"

namespace rm {

// The Video Options rows of the runner's passes (port_settings.c; gfx_quality what = the index below)
enum Quality : uint32_t {
    kMipmaps = 1, kAniso, kMsaa, kFarField, kDrawDistance, kLighting, kDynLights,
    kHdr, kAo, kShadows,                  // wr3a (docs/hdr-shadows.md): 0 off; shadows 1 low, 2 high
    kWindows,                             // wlook0 (docs/look.md): 0 the game's glass, 1 interiors
    kReflections,                         // wssr1 (docs/reflections.md): 0 off, 1 low, 2 high
    kNightLights,                         // wlook2 (docs/night.md): 0 off, 1 the city's lamps and glows light the world
    kAtmosphere,                          // wlook2 (docs/night.md): 0 the game's sky and fog, 1 enhanced
    kGrade,                               // wlook1 (docs/look.md "Colour grade"): 0 original, 1 natural, 2 cinematic
    kGrass,                               // wgrass1 (docs/grass.md): 0 the game's flat ground, 1 blades low, 2 high
    kUpscaler = 17,                       // wperf1 (docs/performance.md): 0 off, 1 auto, 2 FSR 1; wperf2: 3 temporal
                                          // (ours), 4 MetalFX (macOS; elsewhere ours)
    kRenderScale,                         // wperf1: the scene target's share of the render resolution, percent
    kPerfOverlay,                         // wperf1 (perfov.cpp): 0 off, 1 the FPS readout, 2 with the graph
    kHudRes,                              // whud1 (hud.cpp): 0 the HUD at the render size, 1 at the present size
    kParticles,                           // wfx1 (particles.cpp, docs/particles.md): 0 the game's, 1 soft and lit
    kCharLight,                           // whulk1 (lighting.cpp): 0 the characters as lit, 1 rim, wrap, detail normals
    kContact,                             // wshadow1 (contact.cpp): 0 off, 1 screen-space contact shadows
    kBounce,                              // wshadow1 (contact.cpp): 0 off, 1 one bounce of the lit surfaces' colour
    kDecals,                              // wdecal1 (decals.cpp): 0 the game's, 1 lasting (kept past the game's 85) and fitted
    kDof,                                 // wlens1 (lens.cpp): 0 off, 1 depth of field in in-engine cutscenes
    kLensFlare,                           // wlens1: 0 off, 1 the sun's and strong lights' ghosts and glare
    kVignette,                            // wlens1: 0 off, 1 the corners darkened
    kAberration,                          // wlens1: 0 off, 1 colour fringes at the edges on big impacts
    kGrain,                               // wlens1: 0 off, 1 film grain
    kWater,                               // wwater1 (water.cpp, docs/water.md): 0 the game's flat water, 1 enhanced
    kLightShafts,                         // wrays1 (rays.cpp, docs/light-shafts.md): 0 off, 1 the sun's shafts, lamp cones
    kHdrOutput,                           // wedr1 (edr.cpp, docs/hdr-shadows.md "HDR output"): 0 SDR, 1 EDR, 2 auto
    kMotionBlur,                          // wblur1 (mblur.cpp, docs/hdr-shadows.md "Motion blur"): 0 off, 1 subtle
    kDebris,                              // wdebris1 (debris.cpp, docs/destruction.md): 0 off, 1 chunks and dust at smashes
    kFoliageWind,                         // wsway1 (foliage.cpp, docs/foliage.md): 0 still, 1 trees and bushes sway
    kWeather,                             // wrain1 (weather.cpp, docs/weather.md): 0 off, 1 occasional rain, 2 always
    kMenuClip,                            // wbars1 (menuclip.cpp): 0 the menus' bars as drawn, 1 clipped to the 4:3 frame
    kQualityCount
};
struct Settings {
    int value[kQualityCount];
    int operator[](Quality q) const { return value[q]; }
};
const Settings& settings();            // (the effective values: upscalerTemporal sets the msaa row to TAA)
// wperf2: the Upscaler row's choice in `menu` is a temporal upscaler (it implies TAA: the passes then see kMsaa 1)
bool upscalerTemporal(const Settings& menu);

// The scene target as the runner's passes draw into it (sink ids; width/height in pixels at the render size)
struct Scene {
    uint32_t frameBuffer, colour, depth, samples, width, height;
};
// bgfx views the runner's passes may use, in this order after every game pass and before the present (the game uses
// views 0..250, the present 254/255; draw_sink.h SinkCaps::lastPass)
enum : uint16_t { kFirstView = 251, kViewCount = 3 };

class Pass {
  public:
    virtual ~Pass() {}
    virtual const char* name() const = 0;
    virtual int order() const { return 0; }
    virtual void settingsChanged(const Settings&) {}
    // a game draw as the runner hands it on (both prepare_pipeline and submit see the same packet)
    virtual void packet(hulk::pddi::DrawPacket&) {}
    // a game draw about to reach the sink (direct or replayed), before any pass's draw: a pass may still change it
    // (wpol1: a choice that depends on what the presented frame has drawn so far; `packet` sees an interpolated
    // update's draws when they are recorded, before any of its frames is drawn)
    virtual void late(hulk::pddi::DrawPacket&) {}
    // a game draw about to reach the sink (direct or replayed): a pass may submit draws of its own before it
    virtual void draw(const hulk::pddi::DrawPacket&) {}
    // a prim buffer the game wrote (the sink's id after the write) / the sink buffers of one it dropped
    virtual void vertices(uint32_t, const hulk::pddi::SinkVertexData&) {}
    virtual void buffersDropped(uint32_t) {}
    // wgrass1: a prim buffer's indices written (the sink's index buffer id after the write) / an index buffer dropped
    virtual void indices(uint32_t, const uint16_t*, uint32_t) {}
    virtual void indicesDropped(uint32_t) {}
    // wgrass1: a texture made (`vid` the module's id), a level of it written (the game's own bytes, before any texture
    // pack replaces them), dropped
    virtual void textureCreated(uint32_t, const hulk::pddi::SinkTextureDesc&) {}
    virtual void textureLevel(uint32_t, uint32_t, uint32_t, uint32_t, const void*, uint32_t) {}
    virtual void textureDropped(uint32_t) {}
    // wtex1: the sink texture drawn for a vid changed (texpack.cpp: a pack's replacement or a generated mip chain shown,
    // or the original back), `from` destroyed now or once no kept draw names it: a pass that keeps sink texture ids
    // across frames (decals' copies) names `to` from now on
    virtual void textureRetarget(uint32_t from, uint32_t to) { (void)from, (void)to; }
    // the frame's first pass into the scene target (`pass` may be changed: the clear, the viewport)
    virtual void sceneBegin(hulk::pddi::SinkPass&) {}
    // the game's frame is drawn; the present follows. `view` is the next free runner view (kFirstView..); a pass that
    // draws advances it
    virtual void postScene(const Scene&, uint16_t& view) {}
    virtual void frame() {}               // between presented frames
    // wr3a: every pass the game sets (its own id, and the pass as the sink gets it), after sceneBegin
    virtual void passSet(uint16_t gamePass, const hulk::pddi::SinkPass&) {}
    // wr3a: the game's frame copies and effect quads as they reach the sink (before), `pass` the game's pass id
    virtual void copy(uint16_t pass, const hulk::pddi::SinkTarget& dst) {}
    virtual void fx(const hulk::pddi::FxPacket&) {}
    // a pass that draws between the game's passes this frame (rm::newView, rm::splitPass): asked at the frame's
    // first pass; while any pass says yes the game's pass ids are renumbered in submission order with the runner's
    // views among them (off: the game's ids reach the sink unchanged)
    virtual bool midFrame() const { return false; }
    // whud1: keep the frame's tail (the scene draws after its last effect: the HUD) for this pass's postScene
    // (rm::drawTail) and draw it into the scene target only after the post views; asked at the frame's first sink call,
    // honoured only with renumbering (midFrame)
    virtual bool holdTail() const { return false; }
    // wbars1: a game draw's horizontal clip (picture only): true, with the part of its pass's viewport (vw x vh
    // pixels) to keep as fractions of the viewport's width (0..1). rm scissors the draw's sink submit to it wherever
    // the draw goes: the scene (after the draw hooks), the kept tail at the present size (drawTail) and its copy into
    // the scene. Asked only while clipping() is true; a pure question of the packet and the pass's own state, since the
    // kept tail asks again with no draw hook (the packet's `pass` is then a runner view)
    virtual bool clipping() const { return false; }
    virtual bool clipX(const hulk::pddi::DrawPacket&, float vw, float vh, float& x0, float& x1)
    {
        (void)vw, (void)vh, (void)x0, (void)x1;
        return false;
    }
};

struct Registrar {
    explicit Registrar(Pass* p);
};
#define HULK_RM_REGISTER_PASS(T) \
    static T s_rmPass_##T;        \
    static rm::Registrar s_rmReg_##T(&s_rmPass_##T)

// ---- the runner's side (app.cpp, interp.cpp)
void setQuality(uint32_t what, int32_t value);     // a Video Options row changed (gfx_quality)
void packet(hulk::pddi::DrawPacket& p);
void submitDraw(const hulk::pddi::DrawPacket& p);  // instead of hulk_gfx_sink_submit_draw
void vertices(uint32_t sinkBuffer, const hulk::pddi::SinkVertexData& d);
void buffersDropped(uint32_t sinkBuffer);
void indices(uint32_t sinkIndexBuffer, const uint16_t* idx, uint32_t n);    // (wgrass1)
void indicesDropped(uint32_t sinkIndexBuffer);
void textureCreated(uint32_t vid, const hulk::pddi::SinkTextureDesc& d);
void textureLevel(uint32_t vid, uint32_t level, uint32_t w, uint32_t h, const void* data, uint32_t size);
void textureDropped(uint32_t vid);
void textureRetarget(uint32_t from, uint32_t to);   // (wtex1, texpack.cpp)
void setPass(const hulk::pddi::SinkPass& p);       // instead of hulk_gfx_sink_set_pass
void present(const hulk::pddi::SinkPresent& p);    // instead of hulk_gfx_sink_present
void frame();                                      // after the sink's frame
// HULK_RM_PROF (winterp1, development): interp.cpp's in-between presents (alpha < 1 of a recorded update) are timed
// apart; profPresent: a present's whole time and its bgfx frame's
extern bool g_rmInBetween;
// winterp2 (HULK_INTERP_REUSE, on unless 0; docs/performance.md 11): at 60/120 fps a pass may draw per-update work (the
// shadows' casters, the reflections' G-buffer) once, at an update's last present, and reuse it in the next update's
// in-between presents. interp.cpp says which present this is: `update` the serial of the update it draws (0: not an
// interpolated update's present, or reuse off: draw everything), `prev` the serial of the update it blends from (0:
// none), `last` the update's last present, `reuse` an in-between present whose previous present was the last of
// update `prev` (no cut, restore or direct present since): what that present drew may stand
struct PresentInfo { uint32_t update, prev; bool last, reuse; };
void setPresentInfo(const PresentInfo& i);         // (interp.cpp, around each present; zeros after it)
const PresentInfo& presentInfo();
// the game draw being handed to the hooks: its index in its update's stream and its match's in the previous one
// (-1: unknown / none, or it jumped); interp.cpp sets them around each replayed draw
void setDrawOrigin(int32_t index, int32_t match);
int32_t drawIndex();
int32_t drawMatch();
// winterp2: the hud pass drew this present's tail at the present size and presents that (rm then draws the tail into
// the scene target only when the next frame reads the scene as presented: SinkPresent::keepFrontBuffer)
void tailPresented();
void profPresent(uint64_t allNs, uint64_t frameNs);
void profDraw(const char* who);                    // (a sink draw or submit: counted by the hook's pass)
void traceShot();                                  // (HULK_RM_TRACE: a screenshot was requested)

// wr3a: mid-frame views (Pass::midFrame). newView: a bgfx view that runs after everything submitted so far and
// before the game's next pass (kNoView: none left this frame, or no pass asked for them); splitPass: the game's
// current pass goes on in a new view (same target and viewport, no clear) so views can run between its draws so far
// and the rest; returns the old view (the draws so far), kNoView when it could not. sinkView: the view a game pass id
// draws in now. Draw packets reach the passes' hooks with their sink view in `pass`.
enum : uint16_t { kNoView = 0xffff };
uint16_t newView();
uint16_t splitPass();
uint16_t sinkView(uint16_t gamePass);
// n views (out[0..n-1], in order) that run before the game pass `gamePass`'s next work: after what it drew so far when
// it is the current pass (it goes on in a new view), before it when it has not started; false: none to be had
bool viewsBefore(uint16_t gamePass, int n, uint16_t* out);
// n views before the rest of the game's current pass (the draw being handed to the passes' draw hooks goes after them)
bool viewsHere(int n, uint16_t* out);
// the game's id of the pass being drawn now (stable when a pass is split; 0xffff before the frame's first pass)
uint16_t currentGamePass();
void copyFrame(uint16_t pass, const hulk::pddi::SinkTarget& dst);   // instead of hulk_gfx_sink_copy_frame
void fxDraw(const hulk::pddi::FxPacket& p);                         // instead of hulk_gfx_sink_fx_draw

// wlook2: a draw's transient vertices as the sink holds them (app.cpp / interp.cpp hand them over before the draw
// reaches the passes); null when the draw is a buffer draw or they are unknown
void setTransient(const hulk::pddi::SinkVertex* v, uint32_t count);
const hulk::pddi::SinkVertex* transientVertices(const hulk::pddi::DrawPacket& p, uint32_t* count);

// whud1 (Pass::holdTail): draws are being kept (destroys wait for the frame's end: interp.cpp); drawTail: the frame's
// tail into frame buffer fb (w x h pixels), its passes' viewports scaled by sx, sy, in views from `view` (advanced; the
// post views' range); valid in postScene
bool holdingDraws();
void drawTail(uint16_t& view, uint16_t fb, uint32_t w, uint32_t h, float sx, float sy);

// the Fog row (port_settings.c fog): 0 the game's, 1 reduced, 2 off
int fogSetting();
// lens.cpp: gfx/lens.c's word at the last present (bit 0 the letterbox, 1 a scripted camera, 2 no controller slot,
// 8..15 / 16..23 the camera's shake)
uint32_t cameraState();

// the first of the four clip-space rows in vertex program vp's constants (bgfx_draw.cpp kPrograms; pddi shaders/vp);
// -1: none known
int clipRow(uint32_t vp);
// wfix1: the front end's half-pixel offset (bgfx_context.cpp sky2) is half a pixel of the game's 640x480 frame; drawn
// at k x the frame (render resolution, render scale; the HUD tail at the present size) it is k/2 target pixels, and a
// full-screen 2D quad left the first floor(k/2) rows and columns uncovered. halfPixelRescale moves q's clip rows by
// (1 - kx) / vw (x) and -(1 - ky) / vh (y) in NDC, vw x vh the target pixels its offset was half a pixel of before:
// half a pixel of the target it is drawn into. The constants are copied into buf (kHalfPixelMaxConst vec4s; valid
// until the next call with it); false: nothing changed. HULK_GFX_HALFPIXEL=0 (no offset in the front end): none.
enum { kHalfPixelMaxConst = 256 };
bool halfPixelRescale(hulk::pddi::DrawPacket& q, float* buf, float kx, float ky, float vw, float vh);

// a runner shader (run/app/shaders, tools/rm_shaders.py) by name for the renderer's profile; kNoView (0xffff): none
uint16_t loadShader(const char* name);
// wvk1 (rm_bind.cpp): sampler bindings. bgfx drops every texture binding at each submit and touch, and a sampler a
// program declares that a submit leaves unbound reads zeros on Metal but an unwritten descriptor on Vulkan (garbage, or
// VK_ERROR_DEVICE_LOST on RADV). Every runner texture binding, submit and sink draw goes through these, never bgfx's or
// the sink's own (tests/test_rm_bind.py): a runner program's declared samplers the submit left unbound get dummies (not
// on Metal), and HULK_RM_BIND_CHECK=1 reports each (site, program, sampler) left unbound, on any renderer.
void bindTexture(uint8_t stage, uint16_t sampler, uint16_t texture, uint32_t flags = 0xffffffffu);  // bgfx::setTexture
void sinkDraw(const hulk::pddi::DrawPacket& q, const char* who);  // instead of hulk_gfx_sink_submit_draw
void submit(uint16_t view, uint16_t program, const char* who);    // instead of bgfx::submit
void touch(uint16_t view);                                        // instead of bgfx::touch
void bindingsDropped(const char* why);                            // a sink call that submits or touches (set_pass...)
void noteProgram(uint16_t program, uint16_t vs, uint16_t fs, const char* name);  // a runner program made (its samplers)
void bindCheckFrame();
// rm_pass.cpp submitNow: the draw hooks run between hooksBegin and hooksEnd, which says whether one of them dropped the
// bindings (a split, a pass set, a submit of its own); then lightingRebind binds the handed-over draw's samplers again
// as the lighting, particles and water passes bound them
void hooksBegin();
bool hooksEnd();
// whud1's kept tail goes to the sink with no draw hooks (rm::drawTail, and into the scene): tailBind (lighting.cpp)
// gives each of its draws the lighting pass's uniforms and samplers (the HUD's lit models take the per-pixel programs)
void tailBind(const hulk::pddi::DrawPacket& q);                                            // (rm_pass.cpp, at each present)
extern const char* g_hookPass;                                    // the pass whose hook runs (the check's report)
// wlinux2 (lighting.cpp): a copy of a draw already submitted, before another pass submits it again: the per-pixel
// program's samplers (stages 4 and 5) bound again, as bgfx drops texture bindings at each submit (every renderer)
void lightingRebind(const hulk::pddi::DrawPacket& q);
// wsweep2: a sink texture of a health orb's sprite and mesh (lighting.cpp's dynamic lights): the orbs are its lights,
// the night lights leave them alone. wfire1: and drawn within 2 units of an orb (cam: camera space), since a pickup's
// glow texture can be a fire's too
bool orbAt(uint32_t sinkTexture, const float cam[3]);
// wfx1 (particles.cpp): the same for a copy of a soft particle draw (its stages 4, 5 and 6); lightingRebind calls it
void particlesRebind(const hulk::pddi::DrawPacket& q);
// wlook3: the grass blades are drawn after ambient occlusion is applied (thin blades in the depth read as occluders:
// the lawns turned to dark stubble). aoPending (ao.cpp): the occlusion is on and still to come this frame (a ground
// draw's blades then wait); grassWaiting (grass.cpp): blades are waiting; grassAfterAo: the occlusion ran, `view` an
// empty view of the world pass after its apply for them (kNoView: none, they go into their ground draws' views)
bool aoPending();
bool grassWaiting();
void grassAfterAo(uint16_t view);

// wsway1 (foliage.cpp, docs/foliage.md): Foliage Wind. windSways: the draw is a tree or bush that sways now (vertex
// program 6, a buffer draw of the scene with its bounds known); a pass drawing it again (the shadows' casters, the
// reflections' G-buffer, TAA's motion) takes its program's _wind vertex shader (vs_px_ff_wind, vs_rm_cast_ff_wind,
// vs_rm_vel_ff_wind) and calls windBind before its submit: u_rmWind (rm_wind.sh) for this presented frame, prev: also
// u_rmWindPrev for the last one (TAA). windBind sets zeros (no bend) for a draw that does not sway.
bool windSways(const hulk::pddi::DrawPacket& p);
void windBind(const hulk::pddi::DrawPacket& p, bool prev = false);
// lens.cpp's: the camera's heavy shake (0..1; foliage.cpp's blasts around the Hulk)
float lensImpact();
// wcam1 (photo.cpp, docs/photo-mode.md): photo mode is on (the game paused on a free camera); photoLens: its lens for
// lens.cpp (focus distance in world units, 0 the frame's nearest subject, aperture 0 = no blur, the exposure's gain, filter 0..6, vignette and grain
// strengths); false while photo mode is off
struct PhotoLens {
    float focus, aperture, exposure, vignette, grain;
    int filter;
};
bool photoActive();
bool photoLens(PhotoLens& out);

// app.cpp's (render resolution): the scene target and the frame-sized copies are made again between frames
void appTargetsChanged();
// app.cpp's (wperf1, the Render Scale row): the scene target at pct percent of the render resolution (between frames)
void setRenderScale(int pct);
// the present being drawn (valid in postScene; null elsewhere): its rectangle in the window is the upscalers' output
const hulk::pddi::SinkPresent* currentPresent();
// the scene target's samples (an occlusion query's count is per sample)
uint32_t sceneSamples();
// the pass (SinkPass id) draws into the scene target (this frame's last setPass of that id)
bool passIsScene(uint16_t pass);

} // namespace rm
