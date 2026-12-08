// Spatial Audio, the runner's half (waudio1, D257c; docs/audio.md): an implementation file (a .h so the app, Linux and
// Android builds compile no TU of it alone), included only by run/app/audio.cpp after the SDL
// layer's mixer (src/platform/sdl/audio/hulk_audio.cpp, which this file reads but never changes: the Wine build's
// mixer stays as it was). The module (gfx/audio.c) gives each positional voice its direction in the listener's frame
// (x right, y up, z forward), its distance and a gain ratio (co-op local views) with `aud_spatial`; the game's own
// volumes stay the voice's mix bins. With the row at Original the mixer renders as before (hulk_audio_render);
// otherwise spatial_render is render_locked's mix with the positional voices rendered here:
//
//   the voice's mono signal (the same cursor arithmetic as mix_voice: the mirror still moves exactly as the model)
//   -> its speaker bins' power (front/back left/right, the game's power pan summed back to one source) as the gain;
//      centre / LFE bins and the I3DL2 send as before
//   -> air absorption (one pole, the cutoff falling with distance) and a darker sound from behind (the same pole)
//   -> Headphones: a spherical-head binaural model (Brown and Duda, "A structural model for binaural sound
//      synthesis", IEEE Trans. Speech and Audio Processing 6(5), 1998): per ear the interaural time delay of a
//      sphere (Woodworth's formula, head radius 8.75 cm), a one-pole / one-zero head shadow whose high-frequency gain
//      follows the angle to the ear, and five pinna echoes whose delays follow azimuth and elevation (the paper's
//      coefficients); plus a few shared early reflections (externalisation). No measured HRTF data: nothing to
//      license, and ~40 operations a sample a voice instead of a 128-tap convolution per ear (docs/audio.md "Why a
//      model").
//   -> Speakers: the game's own power pan from the same direction, with the air and behind filter.
//   -> (wsnd1) mode 3, the row at Original with a co-op local view on another player's Hulk: Speakers' pan with no
//      filter (the game's own pan, from the picture's listener).
// A voice's words with positional = 2 (co-op local views) carry its positional power from the local listener instead
// of a ratio to the game's: its gain is then that power's root times the voice's volume (the game's bins, made from
// the host's camera, may hold nothing: a sound past its max distance from it).
// Parameters glide across each render call from the last words to the new (sub-blocks of 32 frames), so moving
// sources and the listener's turns don't step. Nothing here reaches the module.
#include <math.h>

namespace {

enum { SP_SUB = 32, SP_DELAY = 64, SP_ER = 2048 };

struct SpatialVoice {
    int on;                         // positional words received
    int init;                       // the current parameters hold a direction
    int absolute;                   // (wsnd1) tratio / ratio is the positional power itself, not a ratio to the bins'
    float tdir[3], tdist, tratio;   // target (the last words)
    float dir[3], dist, ratio;      // current
    float dl[SP_DELAY];             // the filtered mono signal (headphones), for the pinna echoes
    float pl[SP_DELAY];             // the pinna's output, for the ears' delays
    unsigned dpos;
    float air;                      // the one pole's state
    float sx1[2], sy1[2];           // the head shadows' states
    float gain[2];                  // the ears' (or speakers') gains reached at the last sub-block
    float delay[2];                 // the ears' delays (frames)
    float pin[5];                   // the pinna echoes' delays (frames, past the ear's delay)
    int primed;                     // gain / delay / pin hold a sub-block's values
};

struct SpatialKnobs {
    float pinna = 0.5f;             // the pinna echoes' strength (1: the paper's)
    float er = 0.12f;               // the early reflections' send
    float air = 22.0f;              // distance (units) at which the air pole is at 10 kHz
    float rear = 0.6f;              // darkening of a source straight behind (share of the cutoff removed)
    float level = 0.70710678f;      // each ear's share of the voice's power gain (equal power with the original)
    int log = 0;
};

std::unordered_map<HulkVoice*, SpatialVoice*> s_sp;    // by the mirror's voice
int s_sp_mode;                                  // 0 Original, 1 Headphones, 2 Speakers, 3 Original's pan (co-op)
SpatialKnobs s_knob;
bool s_knob_read;
float s_er_ring[SP_ER];
unsigned s_er_pos;
float s_er_lp[2];
float s_er_in[1024];
float s_mono[1024];
struct {
    unsigned long long ns, frames, voice_frames;
} s_sp_stat;

void knobs()
{
    if (s_knob_read)
        return;
    s_knob_read = true;
    // HULK_SPATIAL=pinna,er,air,rear,level (tuning; any prefix)
    if (const char* e = SDL_getenv("HULK_SPATIAL")) {
        float* f[5] = {&s_knob.pinna, &s_knob.er, &s_knob.air, &s_knob.rear, &s_knob.level};
        for (int i = 0; i < 5 && e && *e; i++) {
            char* end;
            double v = SDL_strtod(e, &end);
            if (end != e)
                *f[i] = (float)v;
            e = SDL_strchr(e, ',');
            if (e)
                e++;
        }
    }
    const char* l = SDL_getenv("HULK_SPATIAL_LOG");
    s_knob.log = l && *l ? SDL_atoi(l) : 0;
    if (s_knob.air < 0.1f)
        s_knob.air = 0.1f;
}

void sp_release(HulkVoice* voice)
{
    auto it = s_sp.find(voice);
    if (it != s_sp.end()) {
        delete it->second;
        s_sp.erase(it);
    }
}

// Brown and Duda's pinna echoes: reflection k's gain and its delay A cos(az/2) sin(D (90 deg - el)) + B (samples at
// 44.1 kHz)
const float kPinRho[5] = {0.5f, -1.0f, 0.5f, -0.25f, 0.25f};
const float kPinA[5] = {1, 5, 5, 5, 5};
const float kPinB[5] = {2, 4, 7, 11, 13};
const float kPinD[5] = {1, 0.5f, 0.5f, 0.5f, 0.5f};
const float kHeadA = 0.0875f, kSound = 343.0f;

struct SubParams {
    float gain[2], delay[2], pin[5], alpha[2], air;     // air: the one pole's coefficient
};

void sub_params(const float* dir, float dist, float g, SubParams* p)
{
    float x = dir[0], y = dir[1], z = dir[2];
    float el = asinf(y < -1 ? -1 : y > 1 ? 1 : y), az = atan2f(x, z);
    // air: the cutoff falls with distance (10 kHz at s_knob.air units); behind, darker
    float fc = 20000.0f / (1.0f + dist / s_knob.air);
    float back = -z;
    if (back > 0)
        fc *= 1.0f - s_knob.rear * back;
    if (fc < 300.0f)
        fc = 300.0f;
    p->air = s_sp_mode == 3 ? 0.0f : expf(-2.0f * 3.14159265f * fc / HULK_AUDIO_RATE);
    if (s_sp_mode >= 2) {       // Speakers (and mode 3): the game's power pan (x is its pan)
        float pan = x < -1 ? -1 : x > 1 ? 1 : x;
        p->gain[0] = g * sqrtf(0.5f - 0.5f * pan);
        p->gain[1] = g * sqrtf(0.5f + 0.5f * pan);
        return;
    }
    const float tc = kHeadA / kSound * HULK_AUDIO_RATE;    // 12.2 frames
    for (int e = 0; e < 2; e++) {
        float c = e ? x : -x;                              // the cosine of the angle to the ear's axis
        c = c < -1 ? -1 : c > 1 ? 1 : c;
        float th = acosf(c);                               // 0 .. pi
        p->delay[e] = th < 1.5707963f ? tc * (1.0f - c) : tc * (1.0f + th - 1.5707963f);
        // head shadow: alpha(theta) = (1 + amin/2) + (1 - amin/2) cos(theta / theta_min * 180 deg), amin 0.1,
        // theta_min 150 deg
        p->alpha[e] = 1.05f + 0.95f * cosf(th * (180.0f / 150.0f));
        p->gain[e] = g * s_knob.level;
    }
    float ca = cosf(az * 0.5f);
    for (int k = 0; k < 5; k++)
        p->pin[k] = (kPinA[k] * ca * sinf(kPinD[k] * (1.5707963f - el)) + kPinB[k]) * (HULK_AUDIO_RATE / 44100.0f);
}

inline float dl_read(const float* ring, unsigned head, float d)
{
    // the sample written d frames before the newest (head - 1)
    int i = (int)d;
    float f = d - (float)i;
    float x = ring[(head - 1 - i) & (SP_DELAY - 1)], y = ring[(head - 2 - i) & (SP_DELAY - 1)];
    return x + (y - x) * f;
}


// the head shadow's one-pole / one-zero filter (bilinear, H(s) = (2 w0 + alpha s) / (2 w0 + s), w0 = c / a)
inline void shadow_coef(float alpha, float* b0, float* b1, float* a1)
{
    const float w2 = 2.0f * kSound / kHeadA, K = 2.0f * HULK_AUDIO_RATE;
    float d = 1.0f / (w2 + K);
    *b0 = (w2 + alpha * K) * d;
    *b1 = (w2 - alpha * K) * d;
    *a1 = (w2 - K) * d;
}

// the voice's mono signal into m (mix_voice's arithmetic, so the mirror moves as the model) and its send
void voice_mono(HulkVoice* v, float* m, float* send, unsigned n)
{
    unsigned long long step = ((unsigned long long)v->freq << 32) / HULK_AUDIO_RATE;
    unsigned long long end = v->frames << 32;
    for (unsigned f = 0; f < n; f++) {
        unsigned long long i = v->cursor >> 32;
        float frac = (float)(unsigned)(v->cursor & 0xffffffffu) * (1.0f / 4294967296.0f);
        float a = sample_at(v, i, 0), b = sample_at(v, i + 1, 0);
        float s = a + (b - a) * frac;
        m[f] = s;
        send[f] += s * v->gain_send[0];
        v->cursor += step;
        if (v->cursor >= end) {
            if (v->looping) {
                v->cursor %= end;
            } else {
                v->cursor = 0;
                v->playing = 0;
                return;
            }
        }
    }
}

// a positional voice: power of its speaker bins (the positional part), centre / LFE (both sides, as voice_gains), and
// its volume (headroom included)
void voice_parts(const HulkVoice* v, float* gp, float* gc, float* gv)
{
    float head = hulk_audio_mb_gain(-(int)v->headroom);
    float vol = hulk_audio_mb_gain(v->volume) * head;
    *gv = vol;
    float p2 = 0, c = 0;
    for (unsigned i = 0; i < v->nbins; i++) {
        float g = hulk_audio_mb_gain(v->bins[i].volume) * vol;
        switch (v->bins[i].bin) {
        case HULK_BIN_FRONT_LEFT:
        case HULK_BIN_FRONT_RIGHT:
        case HULK_BIN_BACK_LEFT:
        case HULK_BIN_BACK_RIGHT:
            p2 += g * g;
            break;
        case HULK_BIN_CENTER:
        case HULK_BIN_LFE:
            c += g * 0.70710678f;
            break;
        default:
            break;
        }
    }
    *gp = sqrtf(p2);
    *gc = c;
}

void lerp_dir(const float* a, const float* b, float t, float* out)
{
    for (int i = 0; i < 3; i++)
        out[i] = a[i] + (b[i] - a[i]) * t;
    float l = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    if (l < 1e-4f) {
        out[0] = b[0], out[1] = b[1], out[2] = b[2];
        l = sqrtf(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    }
    if (l < 1e-4f) {
        out[0] = 0, out[1] = 0, out[2] = 1;
        return;
    }
    out[0] /= l, out[1] /= l, out[2] /= l;
}

// renders a positional voice's n frames (its mono signal and send already made) into out (stereo, added) and the
// early reflections' send
void spatial_voice(SpatialVoice* s, const float* m, float gp, float gc, float* out, unsigned n)
{
    if (!s->init) {
        memcpy(s->dir, s->tdir, sizeof s->dir);
        s->dist = s->tdist, s->ratio = s->tratio;
        s->init = 1;
    }
    float d0[3], dist0 = s->dist, ratio0 = s->ratio;
    memcpy(d0, s->dir, sizeof d0);
    unsigned nsub = (n + SP_SUB - 1) / SP_SUB;
    int hp = s_sp_mode == 1;
    for (unsigned k = 0; k < nsub; k++) {
        unsigned f0 = k * SP_SUB, f1 = f0 + SP_SUB > n ? n : f0 + SP_SUB, len = f1 - f0;
        float t = (float)(k + 1) / (float)nsub, dir[3];
        lerp_dir(d0, s->tdir, t, dir);
        float dist = dist0 + (s->tdist - dist0) * t, ratio = ratio0 + (s->tratio - ratio0) * t;
        SubParams p;
        sub_params(dir, dist, gp * sqrtf(ratio), &p);
        if (!s->primed) {
            s->gain[0] = p.gain[0], s->gain[1] = p.gain[1];
            if (hp) {
                s->delay[0] = p.delay[0], s->delay[1] = p.delay[1];
                memcpy(s->pin, p.pin, sizeof s->pin);
            }
            s->primed = 1;
        }
        float inv = 1.0f / (float)len;
        float dg[2] = {(p.gain[0] - s->gain[0]) * inv, (p.gain[1] - s->gain[1]) * inv};
        float g[2] = {s->gain[0], s->gain[1]};
        float ga = 1.0f - p.air, air = s->air;
        if (!hp) {
            for (unsigned f = f0; f < f1; f++) {
                air += ga * (m[f] - air);
                g[0] += dg[0], g[1] += dg[1];
                out[2 * f] += air * g[0] + m[f] * gc;
                out[2 * f + 1] += air * g[1] + m[f] * gc;
            }
        } else {
            float b0[2], b1[2], a1[2], ddl[2], dl[2], dp[5], pn[5];
            for (int e = 0; e < 2; e++) {
                shadow_coef(p.alpha[e], &b0[e], &b1[e], &a1[e]);
                dl[e] = s->delay[e];
                ddl[e] = (p.delay[e] - s->delay[e]) * inv;
            }
            for (int q = 0; q < 5; q++) {
                pn[q] = s->pin[q];
                dp[q] = (p.pin[q] - s->pin[q]) * inv;
            }
            float rho[5];
            for (int q = 0; q < 5; q++)
                rho[q] = kPinRho[q] * s_knob.pinna;
            float er = s_knob.er;
            unsigned head = s->dpos;
            for (unsigned f = f0; f < f1; f++) {
                air += ga * (m[f] - air);
                s->dl[head & (SP_DELAY - 1)] = air;
                g[0] += dg[0], g[1] += dg[1];
                // the pinna (one for both ears: its delays follow the source's azimuth and elevation), then each
                // ear's delay of the result
                float pv = air;
                for (int q = 0; q < 5; q++) {
                    pn[q] += dp[q];
                    pv += rho[q] * dl_read(s->dl, head + 1, pn[q]);
                }
                s->pl[head & (SP_DELAY - 1)] = pv;
                head++;
                for (int e = 0; e < 2; e++) {
                    dl[e] += ddl[e];
                    float u = dl_read(s->pl, head, dl[e]);
                    float y = b0[e] * u + b1[e] * s->sx1[e] - a1[e] * s->sy1[e];
                    s->sx1[e] = u, s->sy1[e] = y;
                    out[2 * f + e] += y * g[e] + m[f] * gc;
                }
                s_er_in[f] += air * (g[0] + g[1]) * er;
            }
            s->dpos = head;
            for (int e = 0; e < 2; e++)
                s->delay[e] = p.delay[e];
            memcpy(s->pin, p.pin, sizeof s->pin);
        }
        s->air = air;
        s->gain[0] = p.gain[0], s->gain[1] = p.gain[1];
    }
    memcpy(s->dir, s->tdir, sizeof s->dir);
    s->dist = s->tdist, s->ratio = s->tratio;
}

// the early reflections (headphones): eight taps, alternate sides, 8-37 ms, lowpassed; the positional voices' send
void early_reflections(float* out, unsigned n)
{
    static const float tl[4] = {8.3f, 15.1f, 23.7f, 31.9f}, tr[4] = {9.7f, 17.3f, 26.1f, 36.8f};
    static const float gt[4] = {0.5f, 0.38f, 0.28f, 0.2f};
    unsigned dl[4], dr[4];
    for (int k = 0; k < 4; k++) {
        dl[k] = (unsigned)(tl[k] * HULK_AUDIO_RATE / 1000.0f);
        dr[k] = (unsigned)(tr[k] * HULK_AUDIO_RATE / 1000.0f);
    }
    const float lp = 0.55f;
    for (unsigned f = 0; f < n; f++) {
        s_er_ring[s_er_pos & (SP_ER - 1)] = s_er_in[f];
        float l = 0, r = 0;
        for (int k = 0; k < 4; k++) {
            l += gt[k] * s_er_ring[(s_er_pos - dl[k]) & (SP_ER - 1)];
            r += gt[k] * s_er_ring[(s_er_pos - dr[k]) & (SP_ER - 1)];
        }
        s_er_pos++;
        s_er_lp[0] += lp * (l - s_er_lp[0]);
        s_er_lp[1] += lp * (r - s_er_lp[1]);
        out[2 * f] += s_er_lp[0];
        out[2 * f + 1] += s_er_lp[1];
    }
}

// render_locked's mix (no NOMIX: the app always mixes) with the positional voices rendered here
void spatial_render(float* out, unsigned frames)
{
    static int soft = -1;
    if (soft < 0) {
        const char* e = SDL_getenv("HULK_AUDIO_LIMIT");
        soft = !(e && *e == '0');
    }
    lock();
    unsigned done = 0;
    while (done < frames) {
        unsigned n = frames - done;
        if (n > 1024)
            n = 1024;
        float* send = g_audio.sendbuf;
        float* o = out + 2 * done;
        SDL_memset(o, 0, n * 2 * sizeof(float));
        SDL_memset(send, 0, n * sizeof(float));
        SDL_memset(s_er_in, 0, n * sizeof(float));
        for (HulkVoice* v = g_audio.voices; v; v = v->next) {
            SpatialVoice* s = nullptr;
            if (!v->stream && v->fmt.channels == 1 && v->playing && v->data && v->frames) {
                auto it = s_sp.find(v);
                if (it != s_sp.end() && it->second->on)
                    s = it->second;
            }
            if (!s) {
                mix_voice(v, o, send, n);
                continue;
            }
            float gp, gc, gv;
            voice_parts(v, &gp, &gc, &gv);
            SDL_memset(s_mono, 0, n * sizeof(float));
            voice_mono(v, s_mono, send, n);
            spatial_voice(s, s_mono, s->absolute ? gv : gp, gc, o, n);
            s_sp_stat.voice_frames += n;
        }
        if (s_sp_mode == 1 && s_knob.er > 0)
            early_reflections(o, n);
        hulk_reverb_process(&g_audio.reverb, send, o, n);
        for (unsigned i = 0; i < 2 * n; i++)
            o[i] = limit_sample(o[i], soft);
        done += n;
    }
    g_audio.rendered += frames;
    if (g_audio.cap)
        capture_write(out, frames);
    unlock();
}

} // namespace
