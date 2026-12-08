// The app's co-op runner side (src/platform/wasm/run/app/netplay.cpp) without the game: a toy game in its place that
// calls the same imports the module's netplay.c does. Most frames mix the pads in effect into its state; at frame
// ends it hands over its pad, takes the next frame's set and the runner's commands (a host writes its state for a joining guest, a guest restores the host's). Run one process per
// peer against a lobby server (net/worker/test/local_server.mjs); every peer prints its state hash at the last frame,
// and the hashes must agree (tests/net/coop_loop.sh).
//
//   build: tests/net/coop_loop.sh builds it (clang++, the runner's sources, libjuice)
//   run:   HULK_NET_WORKER=http://127.0.0.1:PORT HULK_COOP_HOST=1 ... coop_loop PEER FRAMES [MS_PER_FRAME]
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <vector>

#include "game.h"

static uint8_t g_mem[1 << 20];
extern "C" uint8_t* hulk_run_memory(void) { return g_mem; }
extern "C" void hulk_coop_quit(void);
// run/app/coopmenu.cpp's pad hook, as a toy: HULK_LOOP_LEAVE_AT=N makes the Nth frame end of a guest choose Leave Game
extern "C" int hulk_coopmenu_pad(uint8_t*, int in_game, const char*, int) {
    static int calls = 0, at = getenv("HULK_LOOP_LEAVE_AT") ? atoi(getenv("HULK_LOOP_LEAVE_AT")) : 0;
    return in_game && at && ++calls == at;
}
// run/disc.c's readers, as plain files (the toy has no disc images; wnet2's disc challenge reads a test folder)
extern "C" int hdisc_open(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    return fileno(f);       // (never closed by fclose: hdisc_close closes the descriptor)
}
extern "C" int64_t hdisc_pread(int fd, void* p, size_t n, uint64_t off) { return pread(fd, p, n, (off_t)off); }
extern "C" uint64_t hdisc_size(int) { return 0; }   // (the XBE hash: every peer's identity alike)
extern "C" void hdisc_close(int fd) { close(fd); }
extern "C" const char* hulk_app_default_dir(void) { return ""; }     // (start.cpp's, in the app)
// (the app's status overlay, run/app: notices, the guest's flags and vitals; nothing to draw here)
extern "C" void hulk_status_notice(const char*, int) {}
extern "C" void hulk_status_flags(uint32_t) {}
extern "C" void hulk_status_vitals(uint32_t, float, float) {}
// weather.cpp's seed (wweather2): each peer its own; a guest must take the host's from the join package
static int g_peer;
extern "C" uint32_t hulk_app_weather_seed(void) { return 0x5eed0000u + (uint32_t)g_peer; }
extern "C" void hulk_app_weather_session_seed(uint32_t seed) {
    fprintf(stderr, "coop_loop %d: weather seed %08x from the host\n", g_peer, seed);
}

enum : u32 { A_LOCAL = 0x100, A_SET = 0x200, A_PATH = 0x1000, A_SAVE = 0x2000, A_SETTINGS = 0x3000, A_PAD = 0x4000 };

static uint64_t mixh(uint64_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// the toy's state (its "game state": a rollback restores it whole)
struct Toy {
    uint64_t h;
    u32 frame, active, mask;
    uint8_t pads[3][18];        // the pads in effect (a session's set), as the module's G
};
static void apply_set(Toy& st, const uint8_t* set) {
    st.active = 1;
    memcpy(&st.mask, set, 4);
    for (int k = 0; k < 3; k++) memcpy(st.pads[k], set + 16 + 20 * k, 18);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: coop_loop PEER FRAMES [MS_PER_FRAME]\n");
        return 2;
    }
    int peer = atoi(argv[1]);
    g_peer = peer;
    unsigned frames = (unsigned)atoi(argv[2]);
    int ms = argc > 3 ? atoi(argv[3]) : 2;
    Toy st = {0xcbf29ce484222325ull, 0, 0, 0, {}};
    unsigned hashes = 0, set_frames = 0;
    uint8_t* local = g_mem + A_LOCAL;
    // (wroll3) the toy's rollback, as gfx/netplay.c's: keyframes every 5 frames (here whole copies), the frames from
    // the first one played wrong simulated again; a frame's hash is reported once the frame is settled
    Toy kf[64];
    u32 kf_u[64];
    for (int i = 0; i < 64; i++) kf_u[i] = ~0u;
    uint64_t dig[128];
    u32 dig_u[128];
    for (int i = 0; i < 128; i++) dig_u[i] = ~0u;
    u32 resim_to = 0, published = 0, hash_last = 0, every = 0;
    bool resim = false;
    unsigned rollbacks = 0, resim_frames = 0;
    auto save = [&]() { kf[(st.frame / 5) % 64] = st, kf_u[(st.frame / 5) % 64] = st.frame; };
    auto seeded = [&]() {           // a new session's first frame (the set in effect is settled): a keyframe now
        hash_last = st.frame + 1;
        save();
    };
    bool kf_now = false;            // (st.frame's keyframe: the frame end's state with the next set in effect)
    while (st.frame < frames) {
        // a frame of the toy game: its pads mixed into its state (a session's set, or this peer's own pad)
        if (st.frame % 7 != 3) st.h = mixh(st.h, st.active ? &st.pads[0][0] : local, st.active ? 54 : 18);
        st.frame++;
        if (resim) resim_frames++;
        if (resim && st.frame >= resim_to) resim = false;
        // the frame end, as netplay.c's: this peer's pad (a script: peer and frame), the runner's command, the set
        memset(local, 0, 18);
        local[0] = (uint8_t)((st.frame / 40 + peer) & 0x3f);
        local[10] = (uint8_t)(st.frame * (peer + 1));
        if (st.active) dig[st.frame % 128] = st.h, dig_u[st.frame % 128] = st.frame;
        u32 cmd = 0;
        if (!resim && st.frame > published) cmd = w2c_hulk_net_frame(nullptr, A_LOCAL, st.frame), published = st.frame;
        // (menus: every fourth stretch of 400 frames the toy is not predicted)
        u32 how = (st.frame / 400) % 4 != 3 ? 1u : 0u;
        while (cmd != 2) {
            uint8_t* set = g_mem + A_SET;
            u32* info = (u32*)(g_mem + A_SET + 0x100);
            u32 r = w2c_hulk_net_step(nullptr, st.frame, how | (resim ? 2u : 0u), A_SET, A_SET + 0x100);
            if (r == 1) {
                memcpy(&every, set + 8, 4);
                u32 upto = info[0] < st.frame ? info[0] : st.frame;     // (a frame's digest is taken at its end)
                if (!resim)
                    for (u32 x = hash_last + 1; x <= upto; x++)
                        if (every && x % every == 0 && dig_u[x % 128] == x) w2c_hulk_net_hash(nullptr, x, dig[x % 128]),
                                                                            hashes++;
                if (!resim && upto > hash_last) hash_last = upto;
                apply_set(st, set);
                set_frames++;
            } else if (r == 3) {            // back to the newest keyframe at or before the frame before the wrong one
                u32 g = info[1], to = st.frame;
                int best = -1;
                for (int i = 0; i < 64; i++)
                    if (kf_u[i] != ~0u && kf_u[i] <= g - 1 && (best < 0 || kf_u[i] > kf_u[best])) best = i;
                if (best < 0) {
                    fprintf(stderr, "coop_loop %d: no keyframe at or before %u\n", peer, g - 1);
                    return 3;
                }
                st = kf[best];
                for (int i = 0; i < 64; i++)
                    if (kf_u[i] != ~0u && kf_u[i] > st.frame) kf_u[i] = ~0u;
                rollbacks++;
                resim = st.frame < to;
                resim_to = to;
                continue;                    // (the restored frame's end: its next set as known now)
            } else if (st.active) {
                st.active = 0;
            }
            break;
        }
        if (st.active && st.frame % 5 == 0) kf_now = true;
        if (cmd == 1) {
            u32 slot = w2c_hulk_net_host_snap(nullptr, A_PATH, 1024);
            bool first = !st.active && slot;
            if (first) {
                st.active = 1;
                st.mask = 1u | 1u << slot;
                memcpy(st.pads[0], local, 18);
                memset(st.pads[1], 0, 18), memset(st.pads[2], 0, 18);
            }
            FILE* f = fopen((const char*)g_mem + A_PATH, "wb");
            fwrite(&st, sizeof st, 1, f);
            // (a few MB of state, as a game's would be; COOP_LOOP_MB=N for N MB: 28 sends about the game's 10 MB.
            // wjoin3: random bytes in 3 of 16 places, zeros elsewhere, pack like the game's state, 10.1 MB with zstd
            // -3 and 11.2 MB with zlib -1; the old pattern repeated, and zstd's window took 28 MB to 3.4 MB)
            static std::vector<uint8_t> pad((size_t)(getenv("COOP_LOOP_MB") ? atoi(getenv("COOP_LOOP_MB")) : 4) << 20);
            uint64_t x = st.h * 0x9e3779b97f4a7c15ull | 1;
            for (size_t i = 0; i < pad.size(); i++) {
                x ^= x << 13, x ^= x >> 7, x ^= x << 17;
                pad[i] = (x & 255) < 48 ? (uint8_t)(x >> 8) : 0;
            }
            fwrite(pad.data(), pad.size(), 1, f);
            fclose(f);
            strcpy((char*)g_mem + A_SETTINGS, "toy=1");
            memcpy(g_mem + A_PAD, local, 18);
            w2c_hulk_net_host_ready(nullptr, 1, st.frame + 1, A_SETTINGS, A_PAD);
            if (first) seeded();
            fprintf(stderr, "coop_loop %d: snapshot for slot %u at frame %u\n", peer, slot, st.frame);
        } else if (cmd == 2) {
            int ok = (int)w2c_hulk_net_guest_snap(nullptr, A_PATH, 1024, A_SAVE, 1024, A_SETTINGS, 4096) > 0;
            FILE* f = ok ? fopen((const char*)g_mem + A_PATH, "rb") : nullptr;
            ok = f && fread(&st, sizeof st, 1, f) == 1;
            if (f) fclose(f);
            fprintf(stderr, "coop_loop %d: restored frame %u (save dir %s, settings %s)\n", peer, st.frame,
                    (const char*)g_mem + A_SAVE, (const char*)g_mem + A_SETTINGS);
            w2c_hulk_net_guest_ready(nullptr, (u32)ok, st.frame + 1);
            if (ok) {                       // (the restored set: the runner's record of the session's first frame)
                uint8_t* set = g_mem + A_SET;
                memset(set, 0, 76);
                memcpy(set, &st.mask, 4);
                for (int k = 0; k < 3; k++) memcpy(set + 16 + 20 * k, st.pads[k], 18);
                w2c_hulk_net_seed(nullptr, st.frame + 1, A_SET);
                for (int i = 0; i < 64; i++) kf_u[i] = ~0u;
                published = st.frame;
                seeded();
            }
        }
        // (wlife1) HULK_LOOP_FREEZE=FRAME:MS: this game hangs there (its network thread keeps answering pings), as
        // a game stuck in a loop does
        if (const char* fz = getenv("HULK_LOOP_FREEZE")) {
            unsigned ff = (unsigned)atoi(fz);
            const char* c = strchr(fz, ':');
            if (st.frame == ff && !resim && st.active) {
                fprintf(stderr, "coop_loop %d: freezing at frame %u\n", peer, ff);
                usleep((useconds_t)(c ? atoi(c + 1) : 60000) * 1000);
                fprintf(stderr, "coop_loop %d: awake\n", peer);
            }
        }
        if (cmd == 4) {                 // (wlife1) Leave Game: back to this peer's own game; HULK_LOOP_REJOIN=1 joins again at once
            st.active = 0;
            for (int i = 0; i < 64; i++) kf_u[i] = ~0u;
            published = st.frame;
            fprintf(stderr, "coop_loop %d: left the session at frame %u\n", peer, st.frame);
            const char* j = getenv("HULK_COOP_JOIN");
            if (getenv("HULK_LOOP_REJOIN") && j && j[0] == '@') {
                FILE* cf = fopen(j + 1, "r");
                char code[64] = "";
                if (cf) { if (!fgets(code, sizeof code, cf)) code[0] = 0; fclose(cf); }
                code[strcspn(code, "\r\n")] = 0;
                strcpy((char*)g_mem + A_PATH, code);
                w2c_hulk_net_menu(nullptr, 2, A_PATH);
                fprintf(stderr, "coop_loop %d: rejoining %s\n", peer, code);
            }
        }
        if (kf_now) save(), kf_now = false;
        if (ms && !resim) usleep((useconds_t)ms * 1000);
    }
    // (wlife1) the state compared is the digest of a frame 64 before the end, which every confirmed set has settled:
    // the last frames are played with predictions (and a peer may have left), whose state differs between peers
    // by design until the sets arrive
    uint64_t fin = dig_u[(frames - 64) % 128] == frames - 64 ? dig[(frames - 64) % 128] : st.h;
    printf("coop_loop %d: frame %u mask %u state %016llx (%u frames in a session, %u hashes sent)\n", peer, st.frame,
           st.mask, (unsigned long long)fin, set_frames, hashes);
    fprintf(stderr, "coop_loop %d: %u rollbacks, %u frames simulated again\n", peer, rollbacks, resim_frames);
    fflush(stdout);
    hulk_coop_quit();
    return 0;
}
