// Online co-op, the runner's side (wnet1, D246; docs/multiplayer.md section 17): the lobby, the transport and the
// lockstep. The module's side is src/platform/wasm/gfx/netplay.c (the `hulk` imports net_* below are its calls).
//
// - Lobby: the netplay Worker (net/worker/; HULK_NET_WORKER): the host makes a room and shows its code, up to two
//   guests join by the code. A star: each guest has one libjuice agent to the host, the host one per guest; the
//   Worker carries their descriptions and candidates (HTTP polling), and hands out ICE servers (Cloudflare's STUN, and
//   short-lived TURN credentials when the Worker has the TURN key).
// - Transport: libjuice (ICE: a direct UDP path when the NATs allow, else the TURN relay; netplay_juice_*.c). Datagrams
//   of at most ~1.1 KB: the pads and sets are sent redundantly until acknowledged, the join's state by a windowed,
//   acknowledged stream.
// - Sets: at the end of frame F every peer publishes its pad for frame F+1+D; the host gathers its own and each
//   guest's pad for U into the confirmed set for U and sends it to every guest. Rollback (wroll3, docs/multiplayer.md
//   §22): in gameplay D is the local input delay (0, or 1: HULK_COOP_INPUT_DELAY) and a peer plays frame F+1 at once,
//   a remote pad it lacks predicted (that player's last known pad); it keeps the set each frame was played with, and
//   step() tells the module to roll back when the best set it knows for a frame played differs. Never more than
//   HULK_COOP_WINDOW (30) frames past the newest confirmed set; a peer ahead of the slowest remote (the frame
//   advantage, T_SYNC) waits. Outside gameplay (menus, loads) nothing is predicted and D is the session's delay, from the
//   round trip measured at the first join (HULK_COOP_DELAY overrides). HULK_COOP_ROLLBACK=0: the lockstep alone.
// - Join mid-game: a guest that connects says hello; the host writes its state at its next frame end (the module),
//   this side packs it with the host's save folder and settings, compresses it (zstd) and streams it; the guest puts
//   it back at one of its own frame ends, with its saves in a throwaway folder removed when it quits.
// - Desync check: every HULK_COOP_HASH_EVERY updates (60) each guest sends its state hash; the host compares.
//
// - The handshake (wnet2; docs/multiplayer.md 18.1): every lobby request is signed with the app key (HMAC-SHA256 over
//   the method, path, time, a nonce and the body's hash); room create and join answer the Worker's disc challenge
//   from this disc (a spot of a disc file, read through hdisc_*); ICE servers are a room member's; the hello and
//   welcome carry MACs under the guest's peer key (the Worker's, from the room's key), so only the room's peers talk.
//   The Worker's address and the app key are compiled in (app-gen/hulk_netplay_config.h, from the untracked
//   netplay.local.json: tools/wasm_app.py); HULK_NET_WORKER / HULK_NET_KEY and coop.txt (URL, then "key=HEX") override.
//
// Knobs (tests and the launch options; the menu's Co-op row sets the same through net_menu): HULK_NET_WORKER=URL,
// HULK_NET_KEY=HEX (the app key), HULK_NET_SKEW=S (tests: S seconds added to the signed time),
// HULK_NET_TEST=replay|baddisc|badpeer (tests: send the challenge request twice / answer the disc challenge wrongly /
// say hello to the host with a wrong peer key),
// HULK_COOP_HOST=1, HULK_COOP_JOIN=CODE (eight digits or the 7 typed characters; or @FILE: the code in a file, waited for), HULK_COOP_CODE_FILE=F (the host
// writes its code there), HULK_COOP_DELAY=N, HULK_COOP_HASH_EVERY=N, HULK_COOP_POLL_MS=N, HULK_COOP_SHIM=seed=S,delay=MS,jitter=MS,loss=PCT
// [,reorder=PCT[,reorder_ms=MS]][,dup=PCT] (wmatrix1: a share of datagrams held back / sent twice)
// [,rate=KBPS[,queue=MS]] (impairment on every datagram this peer sends; rate: a bottleneck of KB/s, a drop-tail
// queue of MS, 50: wnet3), HULK_COOP_RELAY=PORT (run a local TURN relay in this process:
// tests), HULK_COOP_FREEZE=FRAME:MS (wmatrix1, tests: this game's thread sleeps MS once at that frame; its network
// thread keeps answering pings), HULK_COOP_LOG=1|2, HULK_COOP_TMP=DIR; rollback (wroll3): HULK_COOP_ROLLBACK=0|1, HULK_COOP_INPUT_DELAY=0|1,
// HULK_COOP_WINDOW=N (1..300, wroll4; 30 before), HULK_COOP_PREDICT=last|decay|release[:N]|model[:PARTS] (wroll4:
// how a missing remote pad is guessed; model: wpredict1's learnt guess, coop_predict_model.h, the default since
// wpredict2 with parts 5), HULK_COOP_PREDICT_TABLES=FILE (wpredict2, tests: the model's tables from a file),
// HULK_COOP_PREDICT_LOG=1 (wpredict1: each model plan used past 15 frames), HULK_COOP_THROTTLE_MS=N (34: the longest
// wait a frame), HULK_COOP_MISPREDICT=N
// (every Nth predicted frame wrong on purpose); HULK_COOP_SHIM's blackout=FRAME/MS (wroll4: nothing this peer sends
// gets through for MS from its frame FRAME; repeatable; wpredict2: FRAME/Nf for N frames, up to 32); the module's HULK_COOP_RESIM_MS=N (28 since wroll4, 20 before: ms of playing again a tick);
// HULK_COOP_PARTIAL=0 (wnet3: no partial sets: the host relays none, a guest predicts from complete ones only),
// HULK_COOP_MISPREDICT_APART=1 (wnet3: each remote slot spoilt at frames of its own).
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "game.h"
#include "netplay_net.h"
#include "../net/libjuice/src/juice.h"
#include "../disc.h"
#include "../../host/room_code.h"     // (a room code as players type it: wjoin1)

#if __has_include("hulk_build_id.h")
#include "hulk_build_id.h"           // (the app's build id: start.cpp)
#endif
#ifndef HULK_BUILD_ID
#define HULK_BUILD_ID "unknown"
#endif
#if __has_include("hulk_netplay_config.h")
#include "hulk_netplay_config.h"     // (the lobby's address and the app key, masked: tools/wasm_app.py; wnet2)
#endif
#ifndef HULK_NET_BAKED
static const unsigned char kNetBakedUrl[1] = {0}, kNetBakedKey[1] = {0};
#define HULK_NET_BAKED_LOBBY 0
#endif
#ifndef HULK_NET_BAKED_LOBBY
#define HULK_NET_BAKED_LOBBY 0
#endif
#ifndef HULK_PLAYDATA_DEFAULT
#define HULK_PLAYDATA_DEFAULT 0        // (wplay1: netplay.local.json's play_data_default; Share Play Data's default)
#endif

using namespace coopnet;

extern "C" uint8_t* hulk_run_memory(void);    // run/native.c
extern "C" void (*hulk_stderr_tap)(const char*, unsigned);   // run/native.c fd_write calls it (netplay_util.cpp)
extern "C" uint32_t hulk_app_weather_seed(void);                  // run/app/weather.cpp (wweather2)
extern "C" void hulk_app_weather_session_seed(uint32_t seed);
extern "C" int hulk_coopmenu_pad(uint8_t* pad18, int in_game, const char* code, int players);   // run/app/coopmenu.cpp (wcoopmenu1)
static uint8_t* M(u32 a) { return a ? hulk_run_memory() + a : nullptr; }

namespace {

// ------------------------------------------------------------------------------------------------ constants
void report_auto(const char* kind, const char* why);     // (wlog1) a DESYNC or stall: send the report when the player allows
void report_leave(const char* why);                       // (wlog2) a session's end: the same, while kReportOnLeave
// (wguest2) the status overlay (statusov.cpp): picture only
extern "C" void hulk_status_notice(const char* text, int ms);
extern "C" void hulk_status_flags(uint32_t flags);
extern "C" void hulk_status_vitals(uint32_t w, float hp, float mx);
constexpr u32 kProto = 6;                 // (2: the hello and welcome carry MACs, wnet2; 3: SNAPACK's window, wcoop3b;
                                          //  4: prediction and rollback, T_SYNC's frame advantage, wroll3;
                                          //  5: T_PART, the host relays each pad as it arrives, wnet3;
                                          //  6: the hello carries the guest's boot config, wmatrix1)
constexpr u32 kAckBits = 256;            // chunks a SNAPACK's window reports
constexpr u32 kRing = 8192;               // updates kept (sets, inputs, hashes)
constexpr u32 kPlay = 512;                // (wroll3) the sets this peer played, by frame: the rollback's record
                                          //  (64 until wroll4's longer window)
constexpr u32 kMaxWindow = 300;          // (wroll4) HULK_COOP_WINDOW's ceiling (10 s at 30 updates a second)
constexpr u32 kWindow = 150;             // (wroll4) the default window: docs/multiplayer.md §30
constexpr u32 kGhash = 512;              // host: a guest's digests held until ours (by frame)
constexpr int kMaxGuests = 2;
constexpr u32 kMaxJoinBytes = 1u << 30;      // (waudit1) the largest join state or package a guest allocates (the game's is ~50-100 MB)
constexpr size_t kChunk = 1100;           // one datagram's share of the join's state
constexpr double kJoinGiveUpMs = 150000;    // a guest still "joining" after this long: failed
constexpr double kPeerTimeoutMs = 10000;  // a silent peer is gone
// (wlife1) a peer whose datagrams still come (the pump thread answers pings) but whose game no longer plays frames:
// a frame end that waits this long for a remote pad drops that peer (HULK_COOP_STALL_MS), and a game that plays no
// frame for this long while in a session tells the others goodbye and leaves it (HULK_COOP_FREEZE_MS)
enum : uint8_t { T_HELLO = 1, T_WELCOME, T_SNAP, T_SNAPACK, T_INPUT, T_SET, T_HASH, T_DESYNC, T_PING, T_PONG, T_BYE,
                   T_SYNC,                // (protocol 4: this peer's frame and its frame advantage, every 15 ms)
                   T_PART };              // (protocol 5: the pads of sets not yet complete, a known bit a slot)
constexpr uint8_t kMagic = 'H';

struct Pad {
    uint8_t b[18];
};
static const Pad kNeutral = {};

int env_int(const char* name, int dflt) {
    const char* v = getenv(name);
    return v && *v ? atoi(v) : dflt;
}
int g_log = -1;
void hulk_rl_add(const char* s, size_t n);       // (wlog1) the report's log ring, below
#define LOG(lvl, ...)                                         \
    do {                                                      \
        if (g_log < 0) g_log = env_int("HULK_COOP_LOG", 0);   \
        if (g_log >= (lvl)) {     /* (one write a line) */    \
            char line_[600];                                  \
            int n_ = snprintf(line_, sizeof line_ - 1, "hulk: co-op: " __VA_ARGS__); \
            n_ = n_ < 0 ? 0 : n_ > (int)sizeof line_ - 2 ? (int)sizeof line_ - 2 : n_; \
            line_[n_] = '\n';                                 \
            fwrite(line_, 1, n_ + 1, stderr);                 \
            if ((lvl) == 0) hulk_rl_add(line_, (size_t)n_);   \
        }                                                     \
    } while (0)
#define SAY(...) LOG(0, __VA_ARGS__)

void put32(std::vector<uint8_t>& v, u32 x) {
    for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i)));
}
u32 get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
void put64(std::vector<uint8_t>& v, uint64_t x) {
    put32(v, (u32)x);
    put32(v, (u32)(x >> 32));
}
uint64_t get64(const uint8_t* p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

// ------------------------------------------------------------------------------------------------ the shim
struct Shim {
    bool on = false;
    uint64_t s = 1;
    double delay = 0, jitter = 0, loss = 0;
    double reorder = 0, reorder_ms = 120, dup = 0;      // (wmatrix1) % of datagrams held reorder_ms longer (arrive after later ones), % sent twice
    double rate = 0, queue = 50, busy = 0;  // (wnet3) a bottleneck: bytes a millisecond (0: none), its queue in ms, drop-tail
    uint64_t queued_drops = 0;
    // (wroll4) blackouts: from this peer's frame f[i], nothing it sends gets through for ms[i] (a dead link: a Wi-Fi
    // or relay hiccup, both games still playing)
    // (wpredict2) up to 32, and FRAME/Nf: for N of this peer's frames instead of milliseconds (paired runs black out
    // the same input frames whatever the wall clock does)
    u32 bo_f[32] = {}, bo_n = 0, bo_i = 0, bo_nf[32] = {}, bo_until_f = 0;
    double bo_ms[32] = {}, bo_until = 0;
    uint64_t bo_drops = 0;
    double rnd() {          // xorshift64*: seeded, so a test's impairment is the same run to run
        s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
        return (double)((s * 0x2545f4914f6cdd1dull) >> 11) / 9007199254740992.0;
    }
};

// ------------------------------------------------------------------------------------------------ a connection
enum PeerState { P_CONNECTING, P_CONNECTED, P_WANT_JOIN, P_PREPARING, P_SENDING, P_SESSION, P_GONE };
struct Transfer {             // the join's state, sender's or receiver's side
    std::vector<uint8_t> data;
    u32 id = 0, total = 0, nchunks = 0;
    std::vector<uint8_t> acked;            // per chunk
    std::vector<double> sent_at;           // sender: last send time (0: never)
    std::deque<u32> inflight;              // sender: chunks in send order (acknowledged ones leave lazily)
    std::deque<u32> retx;                  // sender: chunks to send again
    u32 cum = 0, next_new = 0, in_flight = 0;
    double rate = 1000;                    // sender: bytes a millisecond (paced; adapted to the loss each round trip)
    double credit = 0, last_tick = 0, epoch = 0, loss_floor = 0;   // (loss_floor: the path's random loss, wcoop3b)
    u32 epoch_sent = 0, epoch_lost = 0, epoch_acked = 0;
    u32 sends = 0;                         // sender: datagrams sent, resends included (wnet3)
    bool slow = true;                      // sender: in slow start (wnet3): the rate twice what was delivered
    double bw = 0;                         // sender: the delivery rate (acknowledged bytes a ms): slow start's highest,
                                           //  then the recent highest (it decays a fifth an epoch)
    double rate0 = 1000;                   // sender: the first rate
    double sent_prev = 0;                  // sender: the previous epoch's send rate (bytes a ms, resends included)
    int full = 0;                          // sender: slow start's epochs in a row delivering under 70% of what was sent
    u32 got = 0, since_ack = 0, newest = 0; // receiver
    double last_ack = 0, started = 0;
    bool done = false;
};
struct Peer {
    int slot = 0, gen = 0;
    juice_agent_t* agent = nullptr;
    PeerState st = P_CONNECTING;
    bool ice_failed = false;
    bool dead = false;                     // a stopped attempt's: never deleted (queued events point at it), ignored
    // signalling
    std::string desc;                      // our description (ufrag, pwd), to post
    std::vector<std::string> cands_out;    // trickled, to post
    bool desc_posted = false, done_local = false, done_posted = false;
    bool remote_desc = false, remote_done = false;
    size_t remote_cands = 0;
    // liveness
    double last_recv = 0, last_ping = 0, rtt = -1, hello_at = 0;
    std::vector<uint8_t> key;              // the peer key (the guest's, which the host derives from the room key)
    std::string hello_nonce;               // guest: its hello's nonce (the welcome's MAC covers it)
    // host's view of a guest
    u32 start = 0;                         // first update with this guest in the set
    u32 in_next = 0;                       // first of its pads not yet received (from start + D)
    u32 set_next = 0;                      // first set it has not acknowledged
    Pad in[kRing];
    u32 in_u[kRing];
    bool left = false;
    u32 left_at = 0;                       // first update without it
    Transfer xfer;
    double last_set_send = 0;
    double last_set_burst = 0;             // host: (wroll4) the last burst of a backlog of sets
    double last_part_burst = 0;            // host: (wroll4) the same for partial sets
    double last_part_send = 0;             // host: (wnet3) T_PART to this guest
    bool part_dirty = false;               // host: a pad this guest may lack arrived since
    std::string refuse;
    // (wroll3) the frame advantage: this peer's newest frame and its own advantage over us, as it last said (T_SYNC)
    u32 sync_frame = 0;
    double last_sync = 0;
    double sync_at = 0;                    // (wroll4) when that T_SYNC arrived
    int32_t sync_adv = 0;
    bool synced = false;
    uint64_t ghash[kGhash];                // host: this guest's state hashes not yet compared (ours came later)
    u32 ghash_u[kGhash];
};

// ------------------------------------------------------------------------------------------------ the session
enum Role { R_NONE, R_HOST, R_GUEST };
enum { ST_IDLE, ST_WORKING, ST_HOSTING, ST_JOINING, ST_IN, ST_FAILED };
struct SetRec {
    u32 u = ~0u, mask = 0;
    Pad pads[3];
};
struct PartRec {                           // (wnet3) guest: a frame's pads the host relayed before its set was complete
    u32 u = ~0u, mask = 0, known = 0;      // (mask: the host's for the frame then; known: a bit a slot)
    Pad pads[3];
};
struct State {
    std::mutex mu;
    std::condition_variable cv;
    Role role = R_NONE;
    bool started = false, quitting = false;
    std::atomic<bool> stopping{false}, signal_done{true};
    int status = 0;                        // ST_*: what the menu's status line says
    double join_started = 0;               // a guest's join began (wjoin4: the pump gives up on it after kJoinGiveUpMs)
    std::string why;                       // ST_FAILED: why
    std::string worker, code, token, settings_json;
    std::vector<uint8_t> app_key;          // the lobby's app key (empty: unsigned requests)
    std::string room_key, peer_key;        // host: the room's key; guest: its peer key (hex)
    int my_slot = 0, my_gen = 0;
    std::vector<juice_turn_server_t> turn;
    std::vector<std::string> turn_str;     // (the strings turn points into)
    std::string stun_host;
    int stun_port = 0;
    Peer* peers[kMaxGuests + 1] = {};      // host: by guest slot (1, 2); guest: [0] the host
    Shim shim;
    struct Delayed {
        double due;
        Peer* p;
        std::vector<uint8_t> d;
    };
    struct Later {
        bool operator()(const Delayed& a, const Delayed& b) const { return a.due > b.due; }
    };
    std::priority_queue<Delayed, std::vector<Delayed>, Later> delayed;
    // lockstep
    bool session = false;                  // a set is in effect (the host: some guest is in; a guest: restored)
    u32 delay = 0, flags = 0, hash_every = 60;
    SetRec sets[kRing];
    u32 last_final = 0;                    // host: the newest set made
    u32 set_next = 0;                      // guest: the first set not received
    Pad mine[kRing];                       // this peer's published pads
    u32 mine_u[kRing];
    u32 mine_last = 0;                     // the newest published
    u32 mine_acked = 0;                    // guest: the host has all of ours below this
    Pad local = {};                        // the frame end's sample
    uint64_t hashes[kRing];
    u32 hash_u[kRing];
    // the join
    bool join_prepared = false;            // host: a snapshot asked of the module, not yet sent
    int join_slot = 0;
    bool guest_ready_restore = false, guest_restored = false;
    std::string dir;                       // this run's co-op folder
    std::string guest_save, guest_snap, guest_settings;
    u32 guest_start = 0;
    bool guest_weather = false;            // (wweather2) the package carried the host's weather seed
    u32 guest_weather_seed = 0;
    bool desync = false;
    bool relay_only = false;               // HULK_COOP_RELAY_ONLY=1 (tests): only relayed candidates
    int pend_what = 0;                     // (wjoin5) a menu choice (1 host, 2 join pend_code) waiting for the last
    std::string pend_code;                 // attempt's thread to end (w2c_hulk_net_status starts it)
    u32 hashes_ok = 0;
    std::thread signal_thread, pump_thread;
    // (wroll3) prediction and rollback (docs/multiplayer.md §22): every frame is played at once with the remote pads
    // this peer has, a missing one repeating that player's last known pad; the sets played are kept by frame, and when
    // a confirmed set differs from what was played the module rolls back (ring.c) and plays the frames again
    bool rollback = true;                  // HULK_COOP_ROLLBACK=0: the delay-based lockstep of wnet1
    u32 local_delay = 0;                   // HULK_COOP_INPUT_DELAY (0 or 1): this peer's own pad, frames late
    u32 window = 30;                       // HULK_COOP_WINDOW: frames played ahead of the newest confirmed one, at most
    u32 mispredict = 0;                    // HULK_COOP_MISPREDICT=N: every Nth predicted frame is wrong on purpose
    bool mispredict_apart = false;         // HULK_COOP_MISPREDICT_APART=1: each remote slot at its own frames (wnet3)
    SetRec played[kPlay];                  // the set each frame was played with (u: the frame)
    u32 f_now = 0;                         // the newest frame played (the frontier)
    u32 settled = 0;                       // every frame up to this one was played with its confirmed set
    double adv_avg = 0;                    // the frame advantage over the slowest remote (frames, averaged)
    uint64_t n_frames = 0, n_predicted = 0, n_stalls = 0, n_rollbacks = 0, n_throttles = 0, n_mispredict = 0;
    double stall_ms = 0, throttle_ms = 0, last_stats = 0;
    uint64_t depth_hist[10] = {};          // rollbacks by depth: 1, 2, 3-4, 5-8, 9-16, 17-32, 33-64, 65-128, 129+
    u32 deepest = 0;                       // (wroll4) the deepest rollback
    int predict = 3;                       // (wroll4) HULK_COOP_PREDICT: 0 last, 1 decay, 2 release, 3 model
                                           //  (wpredict1; the default since wpredict2, parts 5)
    u32 predict_n = 15;                    // (wroll4) its N (frames)
    struct PmEntry {                       // (wpredict1) the model's plan for one remote player from one known pad
        u32 v = ~0u;                       //  the newest known pad's frame (and the pad: the cache's key)
        Pad base = {};
        uint16_t rel[8] = {};              //  the age each held analog button is let go at (0: never)
        uint16_t rs = 0;                   //  the age the right stick is centred at (0: never)
        bool ls = false;                   //  the left stick in use: its guess by age bucket
        int16_t lsq[16][2] = {};
        bool logged = false;               //  HULK_COOP_PREDICT_LOG=1 printed it
    };
    bool pm_log = false;                   // (wpredict1) HULK_COOP_PREDICT_LOG=1: each plan used past 15 frames
    PmEntry pm[3][4];                      // (wpredict1) by slot and frame & 3 (runner state: never in a snapshot)
    bool sync_extrapolate = true;          // (wroll4) HULK_COOP_SYNC_STALE=0: a stale T_SYNC is taken as it is
    // (wnet3, protocol 5) partial sets: the host relays every pad of a set not yet complete as it has it (T_PART),
    // so a guest predicts only the pads nobody has yet; the confirmed set still settles a frame
    bool partial = true;                   // HULK_COOP_PARTIAL=0: complete sets only (protocol 4's relay)
    PartRec part[kPlay];
    uint64_t n_part_pads = 0;              // guest: pads learnt from partial sets
    bool in_step = false;                  // (wlife1) the module is inside step() (it waits there for remote pads)
    double last_step_at = 0;               // (wlife1) the last frame end's entry or exit
    std::string drop_why;                  // (wlife1) why the stall / freeze watchdog ended the session
    // (wlog1) co-op reports (docs/multiplayer.md 18.3)
    bool share = false;                    // the player's "Share Co-op Reports" row (menu 11 / 12)
    bool reported = false;                 // this session's automatic report went out (or is on its way)
    std::string report_note;               // "report sent: ID", shown outside a session for a minute
    double report_until = 0;
    // (wguest2) a desync is mended, not ended: the host sends the guest a fresh join snapshot (HULK_COOP_RESYNC=0: the
    // guest leaves, as before)
    bool resync = true;
    bool resyncing = false;                // guest: the host asked for a resync; the next frame end ends the old session
    bool resynced_pending = false;         // guest: a resync's snapshot is on its way (a notice when it is restored)
    u32 n_resyncs = 0;
    u32 menu_frames = 0;                   // guest: frame ends in a row outside gameplay (the "Waiting for host" notice)
};
State* S;

// ------------------------------------------------------------------------------------------------ sending
void raw_send(Peer* p, const std::vector<uint8_t>& d) {
    if (p->agent && (juice_get_state(p->agent) == JUICE_STATE_CONNECTED || juice_get_state(p->agent) == JUICE_STATE_COMPLETED))
        juice_send(p->agent, (const char*)d.data(), d.size());
}
// (with S->mu held)
void send_pkt(Peer* p, const std::vector<uint8_t>& d) {
    if (!S->shim.on) return raw_send(p, d);
    double now = now_ms(), at = now;
    if (S->shim.bo_i < S->shim.bo_n && S->f_now >= S->shim.bo_f[S->shim.bo_i]) {     // (wroll4) a blackout begins
        u32 i = S->shim.bo_i++;
        if (S->shim.bo_nf[i]) {
            SAY("impairment: blackout at frame %u for %.0f ms (%u frames)", S->f_now, S->shim.bo_nf[i] * 33.3667, S->shim.bo_nf[i]);
            S->shim.bo_until_f = S->shim.bo_f[i] + S->shim.bo_nf[i];
        } else {
            SAY("impairment: blackout at frame %u for %.0f ms", S->f_now, S->shim.bo_ms[i]);
            S->shim.bo_until = now + S->shim.bo_ms[i];
        }
    }
    if (now < S->shim.bo_until || S->f_now < S->shim.bo_until_f) {
        S->shim.bo_drops++;
        return;
    }
    if (S->shim.rnd() * 100 < S->shim.loss) return;
    if (S->shim.rate > 0) {           // (wnet3) a link of `rate`: datagrams wait their turn; past `queue` ms they drop
        double start = std::max(now, S->shim.busy);
        if (start - now > S->shim.queue) {
            S->shim.queued_drops++;
            return;
        }
        S->shim.busy = at = start + (double)(d.size() + 28) / S->shim.rate;    // (+ IP and UDP headers)
    }
    double due = at + S->shim.delay + S->shim.jitter * S->shim.rnd();
    if (S->shim.reorder > 0 && S->shim.rnd() * 100 < S->shim.reorder) due += S->shim.reorder_ms * (0.5 + S->shim.rnd());
    S->delayed.push({due, p, d});
    if (S->shim.dup > 0 && S->shim.rnd() * 100 < S->shim.dup)
        S->delayed.push({due + S->shim.jitter * S->shim.rnd() + 1, p, d});
}
std::vector<uint8_t> pkt(uint8_t type) { return {kMagic, type}; }

// ------------------------------------------------------------------------------------------------ libjuice callbacks
// libjuice calls these on its own thread with its registry lock held, and its own calls (juice_send, ...) take that
// lock: so a callback never takes S->mu (a thread holding S->mu may be calling libjuice). It only queues the event;
// drain() handles the queue under S->mu (the pump thread every millisecond, and the main thread while it waits).
struct Ev {
    int kind;                  // 0 a datagram, 1 a state, 2 a candidate, 3 gathering done
    Peer* p;
    int st;
    std::string d;
};
std::mutex g_io;
std::vector<Ev> g_in;
void queue_ev(Ev&& e) {
    {
        std::lock_guard<std::mutex> lk(g_io);
        g_in.push_back(std::move(e));
    }
    S->cv.notify_all();
}
void on_state(juice_agent_t*, juice_state_t st, void* user) { queue_ev({1, (Peer*)user, (int)st, {}}); }
void on_candidate(juice_agent_t*, const char* sdp, void* user) { queue_ev({2, (Peer*)user, 0, sdp}); }
void on_gathering_done(juice_agent_t*, void* user) { queue_ev({3, (Peer*)user, 0, {}}); }
void on_recv(juice_agent_t*, const char* data, size_t size, void* user) {
    queue_ev({0, (Peer*)user, 0, std::string(data, size)});
}
void handle(Peer* p, const uint8_t* d, size_t n);
// (S->mu held)
void drain() {
    std::vector<Ev> evs;
    {
        std::lock_guard<std::mutex> lk(g_io);
        evs.swap(g_in);
    }
    for (Ev& e : evs) {
        Peer* p = e.p;
        if (p->dead) continue;
        if (e.kind == 0) {
            handle(p, (const uint8_t*)e.d.data(), e.d.size());
        } else if (e.kind == 1) {
            juice_state_t st = (juice_state_t)e.st;
            LOG(1, "slot %d: ICE %s", p->slot, juice_state_to_string(st));
            if ((st == JUICE_STATE_CONNECTED || st == JUICE_STATE_COMPLETED) && p->st == P_CONNECTING) {
                p->st = P_CONNECTED;
                p->last_recv = now_ms();
                char local[256] = "", remote[256] = "";
                juice_get_selected_candidates(p->agent, local, sizeof local, remote, sizeof remote);
                SAY("connected to %s (%s)", S->role == R_HOST ? ("player " + std::to_string(p->slot + 1)).c_str() : "the host",
                    strstr(local, "relay") || strstr(remote, "relay") ? "through the TURN relay" : "direct");
                LOG(1, "selected %s <-> %s", local, remote);
            }
            if (st == JUICE_STATE_FAILED) p->ice_failed = true;
        } else if (e.kind == 2) {
            if (!S->relay_only || strstr(e.d.c_str(), "typ relay")) p->cands_out.push_back(e.d);
        } else {
            p->done_local = true;
        }
    }
}

Peer* new_peer(int slot, int gen) {
    Peer* p = new Peer();
    p->slot = slot, p->gen = gen;
    for (u32 i = 0; i < kRing; i++) p->in_u[i] = ~0u;
    for (u32 i = 0; i < kGhash; i++) p->ghash_u[i] = ~0u;
    juice_config_t c;
    memset(&c, 0, sizeof c);
    c.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
    if (!S->stun_host.empty()) c.stun_server_host = S->stun_host.c_str(), c.stun_server_port = (uint16_t)S->stun_port;
    c.turn_servers = S->turn.empty() ? nullptr : S->turn.data();
    c.turn_servers_count = (int)S->turn.size();
    c.cb_state_changed = on_state;
    c.cb_candidate = on_candidate;
    c.cb_gathering_done = on_gathering_done;
    c.cb_recv = on_recv;
    c.user_ptr = p;
    p->agent = juice_create(&c);
    char buf[4096];                 // (taken before gathering: later it lists the candidates, which trickle anyway)
    if (p->agent && juice_get_local_description(p->agent, buf, sizeof buf) == 0) p->desc = buf;
    p->last_recv = now_ms();
    if (S->role == R_HOST) {          // (wnet2) the guest's peer key, as the Worker made it: HMAC(room key, peer|slot|gen)
        std::vector<uint8_t> rk = unhex(S->room_key);
        if (!rk.empty()) p->key = unhex(hmac_hex(rk.data(), rk.size(), "peer|" + std::to_string(slot) + "|" + std::to_string(gen)));
    } else {
        p->key = unhex(S->peer_key);
    }
    return p;
}

// ------------------------------------------------------------------------------------------------ the join's state
std::string build_id() {
    static const char* t = getenv("HULK_NET_BUILD");     // (wlife1, tests) pose as another build of the app
    return t && *t ? t : HULK_BUILD_ID;
}
// (wmatrix1) the boot config digest: what a game was started with and cannot change while it runs (gfx/stream.c: "r=1,h=200,
// s=4096": the Remastered Edition switch at boot, the heaps' scale in percent, the string table's entries; the module hands
// it over once, hulk_net_menu what 9). A guest's hello carries it; the host refuses a guest whose boot differs where the
// host's snapshot cannot be played on it (cfg_refusal), saying what to change, instead of letting it desync. Settings
// that can change in a running game (tutorial skip, traversal moves, every setting row) travel with the host's settings
// line and are the guest's for the session, so they are not part of it.
std::string g_cfg_s;
std::mutex g_cfg_mu;
std::string cfg_get() {
    std::lock_guard<std::mutex> lk(g_cfg_mu);
    return g_cfg_s;
}
int cfg_field(const std::string& c, char k) {
    for (size_t i = 0; i + 2 < c.size(); i++)
        if (c[i] == k && c[i + 1] == '=' && (i == 0 || c[i - 1] == ',')) return atoi(c.c_str() + i + 2);
    return -1;
}
// the status row's text for a guest that must not join this host, or empty. wmatrix1's matrix (tools/coop_matrix.py) joins
// every pairing of Remastered On/Off, a different heap scale and a different string table and the peers agree to the end
// (the settings line carries the host's switches, the heap flag is game state: stream.c g_roomy), so by default a differing
// boot is only logged and the guest plays the host's game. HULK_COOP_CFG=strict (kCfgStrict: flip it if a pairing is found
// to desync) refuses it with the text that says what to change, before any state is sent.
constexpr bool kCfgStrict = false;
std::string cfg_refusal(const std::string& host, const std::string& guest) {
    if (guest.empty() || host.empty() || host == guest) return "";
    static const char* e = getenv("HULK_COOP_CFG");
    bool strict = e && *e ? !strcmp(e, "strict") : kCfgStrict;
    if (!strict) return "";
    int hr = cfg_field(host, 'r'), gr = cfg_field(guest, 'r');
    if (hr != gr && hr >= 0 && gr >= 0)
        return hr ? "Host runs Remastered Edition: turn it On and restart" :
                    "Host runs the original game: turn Remastered Edition Off and restart";
    if (cfg_field(host, 'h') != cfg_field(guest, 'h'))
        return "Host's game memory is set up differently (heap scale): restart both games the same way";
    if (cfg_field(host, 's') != cfg_field(guest, 's'))
        return "Host's text capacity differs (string table): restart both games the same way";
    return "";
}
uint64_t g_xbe_hash;
std::string xbe_path() {
    const char* p = getenv("HULK_XBE");
    return p && *p ? p : std::string(getenv("HULK_DATA_DIR") ? getenv("HULK_DATA_DIR") : ".") + "/default.xbe";
}
uint64_t xbe_hash() {           // the game's data identity: the XBE (the snapshot's ranges check the build itself)
    if (g_xbe_hash) return g_xbe_hash;
    std::string path = xbe_path();
    uint64_t h = 0xcbf29ce484222325ull;
    int fd = hdisc_open(path.c_str());          // (run/disc.c: a folder, an .iso, a disc pack, Android's fd:N)
    if (fd >= 0) {
        std::vector<uint8_t> x(hdisc_size(fd));
        if (hdisc_pread(fd, x.data(), x.size(), 0) == (int64_t)x.size())
            for (uint8_t b : x) h = (h ^ b) * 0x100000001b3ull;
        hdisc_close(fd);
    } else {
        SAY("cannot read %s: the game's identity is unknown (joins will be refused)", path.c_str());
    }
    return g_xbe_hash = h | 1;
}
// the renderer class: frames are counted by presents, which the pddi front end (every real renderer) and the game's
// own d3d layer (HULK_GFX_RENDERER=null) make at different points of a load
uint8_t renderer_class() {
    const char* r = getenv("HULK_GFX_RENDERER");
    return r && !strcmp(r, "null") ? 0 : 1;
}
std::string save_dir() {
    const char* d = getenv("HULK_SAVE_DIR");
    return d && *d ? d : "build/wasm/save";
}

// host: the guest's package (under S->mu: no; it reads files, the caller holds nothing)
bool make_package(const std::string& snap_path, u32 start, const std::string& settings, std::vector<uint8_t>& out) {
    std::vector<uint8_t> raw, snap;
    raw.insert(raw.end(), {'H', 'K', 'J', '1'});
    put32(raw, 1);
    put32(raw, start);
    put32(raw, S->delay);
    put32(raw, S->flags);
    put32(raw, S->hash_every);
    put32(raw, (u32)settings.size());
    raw.insert(raw.end(), settings.begin(), settings.end());
    std::vector<std::string> files;
    list_files(save_dir(), files);
    std::vector<std::pair<std::string, std::vector<uint8_t>>> keep;
    size_t total = 0;
    for (auto& f : files) {
        if (f == "port_settings.txt") continue;
        std::vector<uint8_t> b;
        if (!read_file(save_dir() + "/" + f, b)) continue;
        total += b.size();
        if (total > (64u << 20)) break;
        keep.emplace_back(f, std::move(b));
    }
    put32(raw, (u32)keep.size());
    for (auto& kv : keep) {
        raw.push_back((uint8_t)kv.first.size());
        raw.push_back((uint8_t)(kv.first.size() >> 8));
        raw.insert(raw.end(), kv.first.begin(), kv.first.end());
        put32(raw, (u32)kv.second.size());
        raw.insert(raw.end(), kv.second.begin(), kv.second.end());
    }
    if (!read_file(snap_path, snap)) return false;
    put32(raw, (u32)snap.size());
    raw.insert(raw.end(), snap.begin(), snap.end());
    // (wweather2) the weather's seed: the guest's picture rains when the host's does (weather.cpp; picture only, never
    // game state). After the snapshot, so a package without it still opens (the guest keeps its own seed)
    raw.insert(raw.end(), {'H', 'K', 'W', '1'});
    put32(raw, hulk_app_weather_seed());
    if (const char* d = getenv("HULK_SNAPSTAT")) {      // (wjoin3, measurements: the package and the module's map)
        std::string b = std::string(d) + "/join-" + std::to_string(start);
        std::vector<uint8_t> m;
        write_file(b + ".pkg", raw.data(), raw.size());
        write_file(b + ".snap", snap.data(), snap.size());
        if (read_file(snap_path + ".map", m)) write_file(b + ".snap.map", m.data(), m.size());
    }
    // (wjoin3, docs/multiplayer.md 18.2) zstd -3: 9% fewer bytes than zlib -1 in a sixth of its time on a 35-53 MB
    // state; a long window, higher levels and skipping zero pages gain little more (HULK_COOP_ZSTD=LEVEL[:WINDOW_LOG]:
    // measurements)
    int level = 3, wlog = 0;
    if (const char* e = getenv("HULK_COOP_ZSTD")) sscanf(e, "%d:%d", &level, &wlog);
    double t0 = now_ms();
    std::vector<uint8_t> z;
    out.clear();
    if (zstd_pack(raw.data(), raw.size(), z, level, wlog)) {
        out.insert(out.end(), {'H', 'K', 'S', '1'});
        put32(out, (u32)raw.size());
        out.insert(out.end(), z.begin(), z.end());
    } else {
        out.insert(out.end(), {'H', 'K', 'R', '1'});
        put32(out, (u32)raw.size());
        out.insert(out.end(), raw.begin(), raw.end());
    }
    SAY("join state: %.1f MB (snapshot %.1f MB, %zu save files), %.1f MB to send (%s, %.0f ms)", raw.size() / 1048576.0,
        snap.size() / 1048576.0, keep.size(), out.size() / 1048576.0, out[2] == 'S' ? "zstd" : "uncompressed",
        now_ms() - t0);
    return true;
}
// guest: unpack into this run's folder
bool open_package(const std::vector<uint8_t>& in) {
    if (in.size() < 8 || get32(in.data() + 4) > kMaxJoinBytes) return false;     // (waudit1: the host's size is not trusted)
    std::vector<uint8_t> raw(get32(in.data() + 4));
    if (!memcmp(in.data(), "HKS1", 4)) {
        double t0 = now_ms();
        if (!zstd_unpack(in.data() + 8, in.size() - 8, raw.data(), raw.size())) return false;
        SAY("the host's game unpacked: %.1f MB in %.0f ms", raw.size() / 1048576.0, now_ms() - t0);
    } else if (!memcmp(in.data(), "HKR1", 4) && in.size() - 8 == raw.size()) {
        memcpy(raw.data(), in.data() + 8, raw.size());
    } else return false;
    const uint8_t* p = raw.data();
    const uint8_t* e = p + raw.size();
    auto need = [&](size_t k) { return (size_t)(e - p) >= k; };
    if (!need(28) || memcmp(p, "HKJ1", 4) || get32(p + 4) != 1) return false;
    S->guest_start = get32(p + 8);
    S->delay = get32(p + 12);
    S->flags = get32(p + 16);
    S->hash_every = get32(p + 20);
    u32 sl = get32(p + 24);
    p += 28;
    if (!need(sl)) return false;
    S->guest_settings.assign((const char*)p, sl);
    p += sl;
    if (!need(4)) return false;
    u32 nf = get32(p);
    p += 4;
    S->guest_save = S->dir + "/save";
    remove_tree(S->guest_save);
    make_dirs(S->guest_save);
    for (u32 i = 0; i < nf; i++) {
        if (!need(2)) return false;
        size_t ln = p[0] | p[1] << 8;
        p += 2;
        if (!need(ln + 4)) return false;
        std::string name((const char*)p, ln);
        p += ln;
        u32 sz = get32(p);
        p += 4;
        if (!need(sz) || name.find("..") != std::string::npos || name[0] == '/') return false;
        write_file(S->guest_save + "/" + name, p, sz);
        p += sz;
    }
    if (!need(4)) return false;
    u32 ss = get32(p);
    p += 4;
    if (!need(ss)) return false;
    S->guest_snap = S->dir + "/join.snap";
    if (!write_file(S->guest_snap, p, ss)) return false;
    p += ss;
    S->guest_weather = need(8) && !memcmp(p, "HKW1", 4);          // (wweather2: the host's weather seed)
    if (S->guest_weather) S->guest_weather_seed = get32(p + 4);
    return true;
}

// ------------------------------------------------------------------------------------------------ the protocol
void send_set_packets(Peer* g, bool force);
void send_inputs(Peer* h, bool force);
void fail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void leave_room_async();

// (wnet2) the hello's and the welcome's MACs under the guest's peer key (hex; the first 32 characters travel)
std::string hello_mac(Peer* p, const std::string& nonce, u32 proto, const char* bid) {
    if (p->key.empty()) return std::string(64, '-');
    return hmac_hex(p->key.data(), p->key.size(), "hello|" + std::to_string(S->role == R_HOST ? p->slot : S->my_slot) +
                    "|" + std::to_string(p->gen) + "|" + nonce + "|" + std::to_string(proto) + "|" + bid);
}
std::string welcome_mac(Peer* p, const std::string& nonce, bool ok) {
    if (p->key.empty()) return std::string(64, '-');
    return hmac_hex(p->key.data(), p->key.size(), "welcome|" + nonce + "|" + (ok ? "1" : "0"));
}

// guest: acknowledge the join's chunks (protocol 3): cum, then kAckBits chunks from base, base just below the newest;
// (wnet3) or from AT when that chunk (a resend) lies below that window: else a resend far behind the newest chunk was
// acknowledged only once every hole below it had filled, was sent again and again, counted lost, and after a burst of
// losses spread over more than the window the "loss" went to 100% and the rate to its floor
void send_snapack(Peer* p, u32 at = ~0u) {
    Transfer& x = p->xfer;
    u32 base = x.newest >= kAckBits - 1 ? x.newest - (kAckBits - 1) : 0;
    if (at < base) base = at;
    base = std::max(base, x.cum);
    auto r = pkt(T_SNAPACK);
    put32(r, x.id);
    put32(r, x.cum);
    put32(r, base);
    uint8_t bits[kAckBits / 8] = {};
    for (u32 b = 0; b < kAckBits && base + b < x.nchunks; b++)
        if (x.acked[base + b]) bits[b / 8] |= 1 << (b % 8);
    r.insert(r.end(), bits, bits + sizeof bits);
    send_pkt(p, r);
    x.since_ack = 0;
    x.last_ack = now_ms();
}

void host_confirm(u32 limit);
u32 confirm_limit();
// host: a guest's state hash for frame U against ours (false: a DESYNC, the guest leaves)
void compare_hash(Peer* p, u32 u, uint64_t h) {
    // (wexit1, tests) HULK_COOP_FORCE_DESYNC=F: the first check at or after frame F fails whatever the hashes say
    static const u32 force = (u32)std::max(env_int("HULK_COOP_FORCE_DESYNC", 0), 0);
    static bool forced = false;
    bool force_now = force && u >= force && !forced && p->slot == 1;     // (wguest2: guest 1's check only)
    if (force_now) forced = true;
    {
        char b[120];
        int n = snprintf(b, sizeof b, "hulk: co-op: frame %u slot %d guest hash %016llx host %016llx", u, p->slot,
                         (unsigned long long)h, (unsigned long long)S->hashes[u % kRing]);
        hulk_rl_add(b, (size_t)n);
    }
    if (!force_now && S->hashes[u % kRing] == h) {
        S->hashes_ok++;
        LOG(1, "frame %u: slot %d's state hash agrees", u, p->slot);
        if (S->hashes_ok % 50 == 1) SAY("state hashes agree (%u checks; frame %u)", S->hashes_ok, u);
        return;
    }
    if (S->resync && p->st == P_SESSION && !p->left) {
        // (wguest2) a fresh game for that guest, over its connection: it is out of the set from the next frame (its
        // Hulk goes, as when a player leaves) and joins again like a later guest, from a new snapshot
        SAY("DESYNC with slot %d at frame %u (host %016llx, guest %016llx): sending that guest a fresh game", p->slot, u,
            (unsigned long long)S->hashes[u % kRing], (unsigned long long)h);
        auto r = pkt(T_DESYNC);
        put32(r, u);
        r.push_back(1);
        send_pkt(p, r);
        report_auto("desync", "the state hashes of the host and a guest differ");
        p->left = false, p->left_at = 0, p->start = 0, p->in_next = 0, p->set_next = 0;
        p->st = P_WANT_JOIN;
        p->hello_at = now_ms();
        p->xfer = Transfer();
        for (u32 i = 0; i < kRing; i++) p->in_u[i] = ~0u;
        for (u32 i = 0; i < kGhash; i++) p->ghash_u[i] = ~0u;
        S->n_resyncs++;
        hulk_status_notice("Partner out of sync - resyncing", 6000);
        return;
    }
    SAY("DESYNC with slot %d at frame %u (host %016llx, guest %016llx): the guest leaves the session", p->slot, u,
        (unsigned long long)S->hashes[u % kRing], (unsigned long long)h);
    auto r = pkt(T_DESYNC);
    put32(r, u);
    send_pkt(p, r);
    S->desync = true;
    report_auto("desync", "the state hashes of the host and a guest differ");     // (before the guest counts as gone)
    if (!p->left) p->left = true, p->left_at = S->last_final + 1;
}

void handle(Peer* p, const uint8_t* d, size_t n) {
    if (n < 2 || d[0] != kMagic) return;
    p->last_recv = now_ms();
    const uint8_t t = d[1];
    const uint8_t* q = d + 2;
    n -= 2;
    if (t == T_SYNC && n >= 8) {           // (protocol 4) the peer's newest frame and its advantage over us
        p->sync_frame = get32(q);
        p->sync_adv = (int32_t)get32(q + 4);
        p->sync_at = now_ms();
        p->synced = true;
        return;
    }
    if (t == T_PING && n >= 8) {
        auto r = pkt(T_PONG);
        r.insert(r.end(), q, q + 8);
        send_pkt(p, r);
        return;
    }
    if (t == T_PONG && n >= 8) {
        double t0;
        memcpy(&t0, q, 8);
        double r = now_ms() - t0;
        p->rtt = p->rtt < 0 ? r : p->rtt * 0.8 + r * 0.2;
        return;
    }
    if (t == T_BYE) {
        LOG(0 + (S->role == R_HOST ? 0 : 0), "slot %d said goodbye", p->slot);
        p->st = P_GONE;
        return;
    }
    if (S->role == R_HOST) {
        if (t == T_HELLO && n >= 4 + 8 + 48 + 1 && p->st == P_CONNECTED) {
            u32 proto = get32(q);
            uint64_t xh = get64(q + 4);
            char bid[49];
            memcpy(bid, q + 12, 48);
            bid[48] = 0;
            std::string why, gnonce;
            if (proto != kProto || n < 61 + 16 + 32 + 1) why = "another co-op protocol";
            else {
                // (wnet2) the guest proves it holds the peer key the Worker gave the guest of this slot and generation
                gnonce.assign((const char*)q + 61, 16);
                std::string mac = hello_mac(p, gnonce, proto, bid);
                if (p->key.empty() || mac.compare(0, 32, std::string((const char*)q + 77, 32)) != 0)
                    why = "not a player of this room";
            }
            if (!why.empty()) {
            } else if (build_id() != bid) why = std::string("another build of the app (host ") + build_id() + ", guest " + bid + ")";
            else if (xh != xbe_hash()) why = "another copy of the game (the XBE differs)";
            else if (q[60] != renderer_class()) why = "a headless game and one with a renderer cannot play together";
            else if (n >= 61 + 16 + 32 + 1 + q[109]) {
                std::string gc((const char*)q + 110, q[109]), hc = cfg_get();
                if (!gc.empty() && gc != hc) SAY("slot %d: boot config differs (host %s, guest %s)", p->slot + 1, hc.c_str(), gc.c_str());
                why = cfg_refusal(hc, gc);
            }
            auto r = pkt(T_WELCOME);
            r.push_back(why.empty() ? 1 : 0);
            {
                std::string m = welcome_mac(p, gnonce, why.empty());
                r.insert(r.end(), m.begin(), m.begin() + 32);
            }
            r.insert(r.end(), why.begin(), why.end());
            send_pkt(p, r);
            if (!why.empty()) {
                SAY("slot %d refused: %s", p->slot, why.c_str());
                p->st = P_GONE;
                return;
            }
            SAY("player %d says hello: joining", p->slot + 1);
            p->st = P_WANT_JOIN;
            p->hello_at = now_ms();
            return;
        }
        if (t == T_SNAPACK && n >= 12 + kAckBits / 8 && p->st == P_SENDING) {
            // (protocol 3, wcoop3b) id, every chunk below cum, and a window of kAckBits chunks from base, which the
            // guest sets just below the newest chunk it got: every chunk it has is reported in many acknowledgements,
            // however far past a hole. (Protocol 2's window followed cum: past a hole more than 256 chunks in flight
            // could never be acknowledged, were sent again and again, counted as lost, and the rate fell to its floor.)
            Transfer& x = p->xfer;
            if (get32(q) != x.id) return;
            u32 cum = std::min(get32(q + 4), x.nchunks), base = get32(q + 8);
            auto ack = [&](u32 c) {
                if (x.acked[c]) return;
                x.acked[c] = 1, x.epoch_acked++;
                if (x.sent_at[c] != 0 && x.in_flight) x.in_flight--;
            };
            for (u32 c = x.cum; c < cum; c++) ack(c);
            x.cum = std::max(x.cum, cum);
            for (u32 b = 0; b < kAckBits; b++)
                if (q[12 + b / 8] >> (b % 8) & 1) {
                    u32 c = base + b;
                    if (c < x.nchunks) ack(c);
                }
            while (x.cum < x.nchunks && x.acked[x.cum]) x.cum++;
            if (x.cum >= x.nchunks && !x.done) {
                x.done = true;
                double ms = now_ms() - x.started;
                SAY("join state sent to slot %d: %.1f MB in %.2f s (%.2f MB/s, rtt %.0f ms; %u datagrams for %u chunks, "
                    "%llu dropped by the shim's queue)", p->slot, x.total / 1048576.0, ms / 1000,
                    x.total / 1048576.0 / (ms / 1000), p->rtt, x.sends, x.nchunks,
                    (unsigned long long)S->shim.queued_drops);
                p->st = P_SESSION;
                x.data.clear();
                x.data.shrink_to_fit();
            }
            return;
        }
        if (t == T_INPUT && n >= 9 && (p->st == P_SESSION || p->st == P_SENDING)) {
            u32 set_next = get32(q), first = get32(q + 4), k = q[8];
            if (n < 9 + 18 * k) return;
            if (set_next > p->set_next) p->set_next = set_next;
            for (u32 i = 0; i < k; i++) {
                u32 u = first + i;
                if (u < p->start + S->delay) continue;
                memcpy(p->in[u % kRing].b, q + 9 + 18 * i, 18);
                p->in_u[u % kRing] = u;
            }
            while (p->in_u[p->in_next % kRing] == p->in_next) p->in_next++;
            for (int j = 1; j <= kMaxGuests; j++)
                if (S->peers[j] && S->peers[j] != p) S->peers[j]->part_dirty = true;   // (wnet3: relay them at once)
            host_confirm(confirm_limit());  // (wroll3: the sets the guests can have at once)
            return;
        }
        if (t == T_HASH && n >= 12) {
            u32 u = get32(q);
            uint64_t h = get64(q + 4);
            if (S->hash_u[u % kRing] != u) {            // (ours not taken yet: with rollback the host settles a
                p->ghash[u % kGhash] = h;                // frame when it has played it with its confirmed set,
                p->ghash_u[u % kGhash] = u;              // which can be after the guest did)
                return;
            }
            compare_hash(p, u, h);
            return;
        }
        return;
    }
    // a guest
    if (t == T_WELCOME && n >= 1 + 32) {
        // (wnet2) an acceptance must prove the host holds this room's key: a MAC over our hello's nonce (a refusal
        // needs none: anyone on the path could stop us anyway)
        if (!q[0]) {
            fail("the host refused: %.*s", std::min((int)n - 33, 80), (const char*)q + 33);
            p->st = P_GONE;
            leave_room_async();
        } else if (p->st == P_CONNECTED &&
                   welcome_mac(p, p->hello_nonce, true).compare(0, 32, std::string((const char*)q + 1, 32))) {
            fail("the host could not prove it is this room's host");
            p->st = P_GONE;
            leave_room_async();
        } else if (p->st == P_CONNECTED) {
            p->st = P_WANT_JOIN;
            SAY("the host accepted: its game is on the way");
        }
        return;
    }
    if (t == T_SNAP && n >= 12) {
        Transfer& x = p->xfer;
        u32 id = get32(q), total = get32(q + 4), off = get32(q + 8);
        if (x.id != id) {
            if (x.done || total > kMaxJoinBytes) return;     // (waudit1: a transfer is allocated as the packet says)
            x = Transfer();
            x.id = id, x.total = total, x.nchunks = (u32)((total + kChunk - 1) / kChunk);
            x.data.resize(total);
            x.acked.assign(x.nchunks, 0);
            x.started = now_ms();
            p->st = P_SENDING;
        }
        if (x.done || off % kChunk || off >= x.total) return;
        u32 c = off / kChunk;
        size_t len = std::min<size_t>(n - 12, x.total - off);
        // (a chunk behind the newest, a resend or a reordered one, is acknowledged at once: it may fill the hole the
        // sender's window waits on; in order, every 4th; the pump thread flushes a quiet tail)
        bool behind = c < x.newest || x.acked[c];
        if (!x.acked[c]) {
            memcpy(x.data.data() + off, q + 12, len);
            x.acked[c] = 1;
            x.got++;
            while (x.cum < x.nchunks && x.acked[x.cum]) x.cum++;
        }
        x.newest = std::max(x.newest, c);
        if (++x.since_ack >= 4 || behind || x.cum == x.nchunks) send_snapack(p, behind ? c : ~0u);
        if (x.cum == x.nchunks && !x.done) {
            x.done = true;
            double ms = now_ms() - x.started;
            SAY("the host's game arrived: %.1f MB in %.1f s (%.2f MB/s)", x.total / 1048576.0, ms / 1000,
                x.total / 1048576.0 / (ms / 1000));
            if (open_package(x.data)) S->guest_ready_restore = true;
            else SAY("the host's game could not be unpacked");
            x.data.clear();
            x.data.shrink_to_fit();
        }
        return;
    }
    if (t == T_SET && n >= 9) {
        u32 in_next = get32(q), first = get32(q + 4), k = q[8];
        if (n < 9 + 55 * k) return;
        if (in_next > S->mine_acked) S->mine_acked = in_next;
        for (u32 i = 0; i < k; i++) {
            const uint8_t* r = q + 9 + 55 * i;
            SetRec& s = S->sets[(first + i) % kRing];
            s.u = first + i;
            s.mask = r[0];
            for (int j = 0; j < 3; j++) memcpy(s.pads[j].b, r + 1 + 18 * j, 18);
        }
        if (S->session)
            while (S->sets[S->set_next % kRing].u == S->set_next) S->set_next++;
        return;
    }
    if (t == T_PART && n >= 5) {           // (protocol 5) first, k, then a frame: mask, known, a pad a known slot
        u32 first = get32(q), k = q[4];
        size_t o = 5;
        for (u32 i = 0; i < k && o + 2 <= n; i++) {
            u32 u = first + i, mask = q[o], known = q[o + 1];
            o += 2;
            size_t need = 18 * (size_t)__builtin_popcount(known & 7);
            if (o + need > n) break;
            PartRec& r = S->part[u % kPlay];
            if (r.u != u) r = PartRec(), r.u = u;
            r.mask = mask;
            for (int j = 0; j < 3; j++)
                if (known >> j & 1) {
                    if (!(r.known >> j & 1)) S->n_part_pads++;
                    memcpy(r.pads[j].b, q + o, 18);
                    r.known |= 1u << j;
                    o += 18;
                }
        }
        return;
    }
    if (t == T_DESYNC && n >= 4) {
        if (n >= 5 && q[4] == 1 && S->resync && S->session && !S->resyncing) {
            // (wguest2) the host sends a fresh game: this one stops following the session at its next frame end (step)
            // and the host's snapshot comes as a join's does, over this connection
            SAY("DESYNC reported by the host at frame %u: asking for a fresh game", get32(q));
            report_auto("desync", "the host reported a state hash mismatch");
            S->resyncing = true;
            p->xfer = Transfer();
            p->st = P_WANT_JOIN;
            S->guest_ready_restore = S->guest_restored = false;
            hulk_status_notice("Out of sync - getting a fresh game from the host", 8000);
            return;
        }
        if (S->resyncing) return;
        SAY("DESYNC reported by the host at frame %u: this game leaves the session", get32(q));
        S->desync = true;
        p->st = P_GONE;
        hulk_status_notice("Out of sync - rejoin to resync", 12000);
        report_auto("desync", "the host reported a state hash mismatch");
        return;
    }
}

// host: the sets a guest lacks, from its acknowledgement on (at most 18 a datagram)
void send_set_packets(Peer* g, bool force) {
    if (g->st != P_SESSION && g->st != P_SENDING) return;
    u32 from = std::max(g->set_next, g->start);
    if (from > S->last_final || !S->session) {
        if (!force) return;
    }
    double now = now_ms();
    if (!force && now - g->last_set_send < 15) return;
    g->last_set_send = now;
    // (wroll4) a backlog past one datagram (after a dead link: up to the window's worth) goes as a burst of datagrams,
    // at most once a round trip (100 ms at least), so the guest's window opens in one round trip, not one per 18 sets
    int bursts = 1;
    if (S->session && S->last_final >= from + 18 && now - g->last_set_burst >= std::max(100.0, g->rtt)) {
        bursts = (int)(kMaxWindow / 18) + 1;
        g->last_set_burst = now;
    }
    for (int b = 0; b < bursts; b++) {
        auto r = pkt(T_SET);
        put32(r, g->in_next);
        put32(r, from);
        u32 k = 0;
        std::vector<uint8_t> body;
        for (u32 u = from; S->session && u <= S->last_final && k < 18; u++, k++) {
            const SetRec& s = S->sets[u % kRing];
            if (s.u != u) break;
            body.push_back((uint8_t)s.mask);
            for (int j = 0; j < 3; j++) body.insert(body.end(), s.pads[j].b, s.pads[j].b + 18);
        }
        if (b && !k) break;
        r.push_back((uint8_t)k);
        r.insert(r.end(), body.begin(), body.end());
        send_pkt(g, r);
        if (k < 18) break;
        from += k;
    }
}
// host (wnet3, protocol 5): the pads of the sets after the newest complete one, each as soon as the host has it, so a
// guest learns the other players' pads one hop after they arrive here instead of when the set is complete (with three
// players a set waits for both guests). A frame: the host's mask for it now, a known bit a slot (the guest's own
// slot left out), then those slots' pads. Sent when a pad arrived or the host published its own, else every 15 ms;
// at most 16 frames. Nothing while a guest is joining (the set's mask is not settled then). The complete set still
// confirms the frame: a partial one only replaces a prediction.
bool host_joining();
u32 host_mask(u32 u);
void send_partials(Peer* g) {
    if (!S->partial || !S->rollback || !S->session || g->st != P_SESSION || host_joining()) return;
    double now = now_ms();
    if (!g->part_dirty && now - g->last_part_send < 15) return;
    u32 from = std::max(S->last_final + 1, g->set_next), to = S->mine_last;
    for (int k = 1; k <= kMaxGuests; k++) {
        Peer* p = S->peers[k];
        if (!p || p == g || !p->start) continue;
        if (p->in_next > 0) to = std::max(to, p->in_next - 1);
    }
    if (to < from) return;
    // (wroll4) a backlog past 16 frames goes as a burst of datagrams, at most once a round trip (100 ms at least)
    u32 last = std::min(to, from + 15);
    if (to > from + 15 && now - g->last_part_burst >= std::max(100.0, g->rtt))
        last = std::min(to, from + kMaxWindow), g->last_part_burst = now;
    for (; from <= last; from += 16) {
        to = std::min(last, from + 15);
        auto r = pkt(T_PART);
        put32(r, from);
        r.push_back((uint8_t)(to - from + 1));
        for (u32 u = from; u <= to; u++) {
            u32 mask = host_mask(u), known = 0;
            Pad pads[3];
            if (S->mine_u[u % kRing] == u) known |= 1, pads[0] = S->mine[u % kRing];
            for (int k = 1; k <= kMaxGuests; k++) {
                Peer* p = S->peers[k];
                if (k == g->slot || !(mask >> k & 1)) continue;
                if (u < p->start + S->delay) known |= 1u << k, pads[k] = kNeutral;
                else if (p->in_u[u % kRing] == u) known |= 1u << k, pads[k] = p->in[u % kRing];
            }
            r.push_back((uint8_t)mask);
            r.push_back((uint8_t)known);
            for (int k = 0; k < 3; k++)
                if (known >> k & 1) r.insert(r.end(), pads[k].b, pads[k].b + 18);
        }
        send_pkt(g, r);
    }
    g->part_dirty = false;
    g->last_part_send = now;
}
// guest: our pads the host lacks (at most 32 a datagram), with the acknowledgement of its sets
void send_inputs(Peer* h, bool force) {
    static double last;
    double now = now_ms();
    if (!force && now - last < 15) return;
    last = now;
    if (S->set_next < S->guest_start) S->set_next = S->guest_start;   // (a later guest's first set)
    while (S->sets[S->set_next % kRing].u == S->set_next) S->set_next++;
    u32 set_next = S->set_next;
    u32 from = std::max(S->mine_acked, S->guest_start + S->delay);
    // (wroll4) a backlog past one datagram (after a dead link) goes as a burst, at most once a round trip (100 ms at
    // least): the host has every pad one round trip after the link is back, not one round trip per 32 pads
    static double last_burst;
    int bursts = 1;
    if (S->mine_last >= from + 32 && now - last_burst >= std::max(100.0, h->rtt)) {
        bursts = (int)(kMaxWindow / 32) + 1;
        last_burst = now;
    }
    for (int b = 0; b < bursts; b++) {
        auto r = pkt(T_INPUT);
        put32(r, set_next);
        put32(r, from);
        u32 k = 0;
        std::vector<uint8_t> body;
        for (u32 u = from; u <= S->mine_last && k < 32; u++, k++) {
            if (S->mine_u[u % kRing] != u) break;
            body.insert(body.end(), S->mine[u % kRing].b, S->mine[u % kRing].b + 18);
        }
        if (b && !k) break;
        r.push_back((uint8_t)k);
        r.insert(r.end(), body.begin(), body.end());
        send_pkt(h, r);
        if (k < 32) break;
        from += k;
    }
}

// host: the join's state, paced (with S->mu). A rate, not a window: datagrams leave at `rate` bytes a millisecond,
// at most two round trips' worth unacknowledged; after a slow start (wnet3, below) each epoch the rate rises 25% while
// the loss is within 3% of the path's own and falls 25% past 10% above it (random loss on a relay is not congestion:
// halving on every loss crawled at 0.1 MB/s through 3% loss). A chunk unacknowledged after max(2.5 round trips,
// 150 ms) is sent again.
void pump_transfer(Peer* p) {
    Transfer& x = p->xfer;
    if (p->st != P_SENDING || x.done) return;
    double now = now_ms(), rtt = p->rtt > 0 ? p->rtt : 100.0, rto = std::max(150.0, 2.5 * rtt);
    if (!x.last_tick) x.last_tick = x.epoch = now;
    while (!x.inflight.empty()) {
        u32 c = x.inflight.front();
        if (x.acked[c] || x.sent_at[c] == 0) { x.inflight.pop_front(); continue; }
        if (now - x.sent_at[c] <= rto) break;
        x.inflight.pop_front();
        x.sent_at[c] = 0;
        x.retx.push_back(c);
        if (x.in_flight) x.in_flight--;
        x.epoch_lost++;
    }
    // (wcoop3b) the loss is the share of the chunks settled in the epoch (acknowledged, or timed out) that timed out:
    // never above 100%, whatever was sent when. An epoch lasts a round trip, longer until 48 chunks settled (at a low
    // rate protocol 2's test, 16 sent, never held again and the rate stayed at its floor), at most 8 round trips.
    // Random loss (a relay's, the shim's) is not congestion: the path's own loss is learnt (loss_floor, mostly from
    // epochs that did not look congested) and the rate rises while the loss is within 3% of it, falls past 10% above it.
    //
    // (wnet3) Slow start, then that rule. The first rate is 16 chunks a round trip (1-8 MB/s: net_host_ready); each
    // epoch of a round trip (at least 50 ms) the rate becomes twice what was sent in it. The path is full when for two
    // epochs in a row the delivery rate (the chunks acknowledged in the epoch) stays under 70% of the lower of this
    // and the previous epoch's send rates (the acknowledgements come up to a round trip later); that, or congestion
    // (as below), ends slow start, the rate then the highest delivery rate seen. After it the rate stays under twice
    // the recent delivery rate (or the first rate), so that it means something when the sender cannot keep it.
    double ep = x.slow ? std::max(rtt, 50.0) : std::max(rtt, 100.0);
    u32 settled = x.epoch_acked + x.epoch_lost;
    if (now - x.epoch >= ep && (settled >= 48 || now - x.epoch >= 8 * ep)) {
        double loss = settled ? (double)x.epoch_lost / settled : 0;
        double delivered = x.epoch_acked * (double)kChunk / (now - x.epoch);
        double sent = x.epoch_sent * (double)kChunk / (now - x.epoch);
        bool more = x.next_new < x.nchunks || !x.retx.empty();      // (not out of data)
        const char* why = "";
        bool congested = settled >= 8 && loss > x.loss_floor + 0.10;
        if (x.slow) {
            x.bw = std::max(x.bw, delivered);
            if (more && x.sent_prev > 0 && delivered < 0.7 * std::min(sent, x.sent_prev)) x.full++;
            else x.full = 0;
            if (congested || x.full >= 2) {
                x.slow = false;
                why = congested ? " (slow start ends: loss)" : " (slow start ends: the path is full)";
                x.rate = std::max(x.bw, 50.0);
            } else if (more) {
                x.rate = std::max(2 * sent, x.rate0);
            }
        } else {
            x.bw = std::max(delivered, 0.8 * x.bw);
            if (settled < 8) x.rate *= 1.25;                  // (too slow to tell)
            else if (congested) x.rate *= 0.75;
            else if (loss < x.loss_floor + 0.03) x.rate *= 1.25;
            x.rate = std::min(x.rate, std::max(2 * x.bw, x.rate0));
        }
        if (settled >= 8) {
            x.loss_floor += (congested ? 0.05 : 0.25) * (loss - x.loss_floor);
            x.loss_floor = std::min(x.loss_floor, 0.20);
        }
        x.rate = std::min(std::max(x.rate, 50.0), 40000.0);
        x.sent_prev = sent;
        LOG(2, "transfer to slot %d: %.2f MB/s%s, loss %.1f%% of %u (path %.1f%%), %u sent, delivered %.2f MB/s, "
            "%u/%u acknowledged", p->slot, x.rate / 1000, why, 100 * loss, settled, 100 * x.loss_floor, x.epoch_sent,
            delivered / 1000, x.cum, x.nchunks);
        x.epoch = now, x.epoch_sent = x.epoch_lost = x.epoch_acked = 0;
    }
    // (a burst of at most 25 ms of the rate: wnet3, 4 ms before; the pump thread sleeps far longer than its 1 ms on a
    // loaded machine, and a 4 ms cap held the send rate at half to two thirds of the rate there)
    x.credit = std::min(x.credit + x.rate * (now - x.last_tick), x.rate * 25 + kChunk);
    x.last_tick = now;
    double cap = std::max(64.0, 2 * x.rate * rtt / kChunk);
    // (wnet3) in slow start at most 3 round trips of the delivery rate seen (the first rate's before any) unacknowledged:
    // the acknowledgements trail the rate by a round trip, and past a full path the doubling rate would otherwise put
    // seconds of chunks in flight before the first loss is known
    if (x.slow) cap = std::min(cap, std::max(64.0, 3 * std::max(x.bw, x.rate0) * rtt / kChunk));
    auto send_chunk = [&](u32 c) {
        auto r = pkt(T_SNAP);
        put32(r, x.id);
        put32(r, x.total);
        put32(r, c * (u32)kChunk);
        size_t len = std::min<size_t>(kChunk, x.total - c * kChunk);
        r.insert(r.end(), x.data.begin() + c * kChunk, x.data.begin() + c * kChunk + len);
        send_pkt(p, r);
        x.sent_at[c] = now;
        x.inflight.push_back(c);
        x.in_flight++, x.epoch_sent++, x.sends++;
        x.credit -= (double)len;
    };
    while (x.credit >= kChunk && x.in_flight < cap) {
        if (!x.retx.empty()) {
            u32 c = x.retx.front();
            x.retx.pop_front();
            if (!x.acked[c] && x.sent_at[c] == 0) send_chunk(c);
        } else if (x.next_new < x.nchunks) {
            send_chunk(x.next_new++);
        } else break;
    }
}

// the pump thread: delayed datagrams (the shim), pings, resends, transfers, timeouts
void pump_main() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::microseconds(1000));
        std::lock_guard<std::mutex> lk(S->mu);
        if (S->quitting) break;
        drain();
        double now = now_ms();
        if (S->role == R_GUEST && S->status == ST_JOINING && !S->session && now - S->join_started > kJoinGiveUpMs) {
            fail("the join took too long: no answer from the host");     // (wjoin4: never "Joining..." for ever)
            for (int k = 0; k <= kMaxGuests; k++)
                if (S->peers[k]) S->peers[k]->st = P_GONE;
            leave_room_async();
        }
        while (!S->delayed.empty() && S->delayed.top().due <= now) {    // (jitter reorders them)
            raw_send(S->delayed.top().p, S->delayed.top().d);
            S->delayed.pop();
        }
        static const double freeze_ms = (double)env_int("HULK_COOP_FREEZE_MS", 20000);
        if (S->session && !S->in_step && S->last_step_at > 0 && now - S->last_step_at > freeze_ms) {
            // (wlife1) this game plays no frames while it is in a session (frozen, or backgrounded): the others must
            // not wait for it for ever. Goodbye now; the session ends here and the module plays on alone if it wakes
            SAY("no frame played for %.0f ms: this game left the session", now - S->last_step_at);
            for (int k = 0; k <= kMaxGuests; k++)
                if (S->peers[k] && S->peers[k]->st != P_GONE && S->peers[k]->st != P_CONNECTING)
                    raw_send(S->peers[k], pkt(T_BYE));
            for (int k = 0; k <= kMaxGuests; k++)
                if (S->peers[k]) S->peers[k]->st = P_GONE;
            if (S->role == R_GUEST) S->drop_why = "this game stopped responding: left the room";
            report_auto("stall", "freeze watchdog: this game played no frames");
            S->last_step_at = now;
            S->cv.notify_all();
            continue;
        }
        for (int k = 0; k <= kMaxGuests; k++) {
            Peer* p = S->peers[k];
            if (!p || p->st == P_GONE || p->st == P_CONNECTING) continue;
            if (now - p->last_ping > 250) {
                auto r = pkt(T_PING);
                r.resize(10);
                memcpy(r.data() + 2, &now, 8);
                send_pkt(p, r);
                p->last_ping = now;
            }
            if (now - p->last_recv > kPeerTimeoutMs) {
                SAY("slot %d is silent: gone", S->role == R_HOST ? p->slot : 0);
                if (S->role == R_GUEST && !S->session && S->status != ST_FAILED) fail("the host stopped answering");
                p->st = P_GONE;
                S->cv.notify_all();
                continue;
            }
            if (S->session && (p->st == P_SESSION || p->st == P_SENDING) && now - p->last_sync > 15) {   // (wroll3: the frame advantage)
                auto r = pkt(T_SYNC);
                put32(r, S->f_now);
                put32(r, (u32)(p->synced ? (int32_t)(S->f_now - p->sync_frame) : 0));
                send_pkt(p, r);
                p->last_sync = now;
            }
            if (S->role == R_HOST) {
                if (p->st == P_SENDING) pump_transfer(p);
                send_set_packets(p, false);
                send_partials(p);
            } else {
                if (p->st == P_CONNECTED) {              // hello until the host answers
                    static double last_hello;
                    if (now - last_hello > 300) {
                        auto r = pkt(T_HELLO);
                        put32(r, kProto);
                        put64(r, xbe_hash());
                        char bid[48] = {};
                        snprintf(bid, sizeof bid, "%s", build_id().c_str());
                        r.insert(r.end(), bid, bid + 48);
                        r.push_back(renderer_class());
                        if (p->hello_nonce.empty()) p->hello_nonce = random_hex(8);   // (16 characters)
                        r.insert(r.end(), p->hello_nonce.begin(), p->hello_nonce.end());
                        std::string mac = hello_mac(p, p->hello_nonce, kProto, bid);
                        r.insert(r.end(), mac.begin(), mac.begin() + 32);
                        std::string cfg = cfg_get();
                        r.push_back((uint8_t)std::min<size_t>(cfg.size(), 60));       // (protocol 6) the boot config
                        r.insert(r.end(), cfg.begin(), cfg.begin() + std::min<size_t>(cfg.size(), 60));
                        send_pkt(p, r);
                        last_hello = now;
                    }
                }
                if (S->session) send_inputs(p, false);
                if (p->st == P_SENDING && !p->xfer.done && p->xfer.since_ack && now - p->xfer.last_ack > 20)
                    send_snapack(p);                       // (a quiet tail: the last few chunks)
            }
        }
        S->cv.notify_all();
    }
}

// ------------------------------------------------------------------------------------------------ signalling
std::string room_path(const char* tail = "") { return "/rooms/" + S->code + tail; }

// (wnet2) a request to the lobby, signed with the app key: X-Hulk-Time / X-Hulk-Nonce / X-Hulk-Sig = HMAC-SHA256(key,
// "hulk-v1\n" METHOD "\n" PATH "\n" TIME "\n" NONCE "\n" hex SHA-256(body)); PATH is the URL's path as sent
HttpReply signed_http(const std::string& worker, std::vector<uint8_t> key, const char* method, const std::string& path,
                      const std::string& body, const std::string& bearer, int timeout_ms = 10000) {
    std::string url = worker + path;
    if (key.empty()) return http(method, url, body, bearer, timeout_ms);
    size_t sch = worker.find("://"), slash = sch == std::string::npos ? std::string::npos : worker.find('/', sch + 3);
    std::string spath = (slash == std::string::npos ? "" : worker.substr(slash)) + path;
    long t = (long)time(nullptr) + env_int("HULK_NET_SKEW", 0);
    std::string nonce = random_hex(16);
    std::string sig = hmac_hex(key.data(), key.size(), std::string("hulk-v1\n") + method + "\n" + spath + "\n" +
                                                        std::to_string(t) + "\n" + nonce + "\n" + sha256_hex(body.data(), body.size()));
    std::vector<std::string> h = {"X-Hulk-Time: " + std::to_string(t), "X-Hulk-Nonce: " + nonce, "X-Hulk-Sig: " + sig};
    HttpReply r = http(method, url, body, bearer, timeout_ms, h);
    static const char* test = getenv("HULK_NET_TEST");
    if (test && !strcmp(test, "replay") && path == "/challenge") {
        SAY("test: sending the same signed request again (HULK_NET_TEST=replay)");
        r = http(method, url, body, bearer, timeout_ms, h);
    }
    return r;
}
HttpReply api(const char* method, const std::string& path, const std::string& body, const std::string& bearer = "",
              int timeout_ms = 10000) {
    return signed_http(S->worker, S->app_key, method, path, body, bearer, timeout_ms);
}
// why the lobby refused, for the Online Co-op row's status (short: "Co-op: " goes before it)
std::string refusal(const HttpReply& r) {
    if (!r.status) return "the lobby server did not answer (" + r.err + ")";
    Json j;
    std::string code, err;
    if (json_parse(r.body, j)) code = j["code"].s, err = j["error"].s;
    if (code == "signature") return "the lobby refused this app (app key)";
    if (code == "stale") return "this device's clock is wrong: set the time";
    if (code == "replay") return "the lobby refused a repeated request";
    if (code == "disc") return "the lobby could not confirm the game disc";
    if (code == "rate") return "too many tries from this network: wait a while";
    if (code == "nokey") return "the lobby server is not set up yet";
    if (code == "daily") return "the lobby is full for today";
    if (r.status == 404) return "no such room";
    if (r.status == 409) return "the room is full";
    return err.empty() ? "the lobby answered " + std::to_string(r.status) : err.substr(0, 60);
}

// the game's data folder (the disc: a folder, an .iso, a disc pack, Android's fd:N; run/disc.c names its files as a
// folder's)
std::string data_dir() {
    std::string x = xbe_path();
    size_t s = x.find_last_of('/');
    return s == std::string::npos ? "." : x.substr(0, s);
}
// (wnet2) the disc challenge: the Worker names a spot of a disc file; the answer is HMAC-SHA256(SHA-256 of those bytes,
// "hulk-disc-v1|" + challenge). PROOF: the "proof" member for create/join ("" when the Worker asks for none); false
// with WHY on a refusal
bool disc_proof(std::string& proof, std::string& why) {
    proof.clear();
    HttpReply r = api("POST", "/challenge", "{}");
    Json j;
    if (r.status != 200 || !json_parse(r.body, j)) {
        why = refusal(r);
        return false;
    }
    if (!j["disc"].b) return true;
    std::string file = j["file"].s, ch = j["challenge"].s;
    uint64_t off = (uint64_t)j["offset"].n;
    size_t len = (size_t)j["length"].n;
    std::vector<uint8_t> b(std::min<size_t>(len, 1u << 20));
    std::string path = data_dir() + "/" + file;
    int fd = hdisc_open(path.c_str());
    int64_t got = fd >= 0 ? hdisc_pread(fd, b.data(), b.size(), off) : -1;
    if (fd >= 0) hdisc_close(fd);
    if (got != (int64_t)b.size()) SAY("the disc challenge's %s @%llu: cannot read it", file.c_str(), (unsigned long long)off);
    uint8_t h[32];
    {
        std::vector<uint8_t> hh = unhex(sha256_hex(b.data(), b.size()));
        memcpy(h, hh.data(), 32);
    }
    std::string ans = hmac_hex(h, 32, "hulk-disc-v1|" + ch);
    const char* test = getenv("HULK_NET_TEST");
    if (test && !strcmp(test, "baddisc")) {
        SAY("test: answering the disc challenge wrongly (HULK_NET_TEST=baddisc)");
        ans[0] = ans[0] == '0' ? '1' : '0';
    }
    LOG(1, "disc challenge: %s @%llu (%zu bytes)", file.c_str(), (unsigned long long)off, len);
    proof = "\"proof\":{\"challenge\":" + json_quote(ch) + ",\"answer\":" + json_quote(ans) + "}";
    return true;
}

// ICE servers for this room's member (S->token); false with WHY when the lobby refused us
bool fetch_ice(std::string& why) {
    HttpReply r = api("POST", room_path("/ice"), "{}", S->token);
    Json j;
    if (r.status == 401 || r.status == 403 || r.status == 503) {
        why = refusal(r);
        return false;
    }
    if (r.status != 200 && r.status != 429 && r.status != 502) {
        SAY("the lobby server did not give ICE servers (%d %s%s): host candidates only", r.status, r.err.c_str(),
            r.body.c_str());
        return true;
    }
    if (!json_parse(r.body, j)) return true;
    const Json& list = j["iceServers"];
    for (size_t i = 0; i < list.a.size(); i++) {
        const Json& s = list[i];
        const Json& urls = s["urls"];
        std::vector<std::string> us;
        if (urls.kind == Json::STR) us.push_back(urls.s);
        for (auto& u : urls.a) us.push_back(u.s);
        for (auto& u : us) {
            bool turn = !u.compare(0, 5, "turn:");
            if (!turn && u.compare(0, 5, "stun:")) continue;
            std::string hp = u.substr(5);
            hp = hp.substr(0, hp.find('?'));
            size_t c = hp.rfind(':');
            std::string host = c == std::string::npos ? hp : hp.substr(0, c);
            int port = c == std::string::npos ? 3478 : atoi(hp.c_str() + c + 1);
            if (turn) {
                if (S->turn.size() >= 4) continue;
                S->turn_str.push_back(host);
                S->turn_str.push_back(s["username"].s);
                S->turn_str.push_back(s["credential"].s);
            } else if (S->stun_host.empty()) {
                S->stun_host = host, S->stun_port = port;
            }
            if (turn) {
                juice_turn_server_t t;
                t.port = (uint16_t)port;
                S->turn.push_back(t);
            }
        }
    }
    // (turn_str can reallocate while it grows: point into it once it is complete)
    for (size_t i = 0; i < S->turn.size(); i++) {
        S->turn[i].host = S->turn_str[3 * i].c_str();
        S->turn[i].username = S->turn_str[3 * i + 1].c_str();
        S->turn[i].password = S->turn_str[3 * i + 2].c_str();
    }
    SAY("ICE: %s STUN, %zu TURN relay%s%s", S->stun_host.empty() ? "no" : S->stun_host.c_str(), S->turn.size(),
        S->turn.size() == 1 ? "" : "s", j["turn"].b ? "" : " (the server has no TURN key)");
    return true;
}
// post what this side of PEER has that the Worker lacks (S->mu not held)
void post_side(Peer* p) {
    std::string desc;
    std::vector<std::string> cands;
    bool done = false;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        if (!p->desc_posted) desc = p->desc;
        size_t take = std::min<size_t>(p->cands_out.size(), 8);
        cands.assign(p->cands_out.begin(), p->cands_out.begin() + take);
        done = p->done_local && !p->done_posted && take == p->cands_out.size();
    }
    if (desc.empty() && cands.empty() && !done) return;
    std::string b = "{";
    if (S->role == R_HOST) b += "\"to\":" + std::to_string(p->slot) + ",\"gen\":" + std::to_string(p->gen) + ",";
    if (!desc.empty()) b += "\"description\":" + json_quote(desc) + ",";
    if (!cands.empty()) {
        b += "\"candidates\":[";
        for (size_t i = 0; i < cands.size(); i++) b += (i ? "," : "") + json_quote(cands[i]);
        b += "],";
    }
    if (done) b += "\"gatheringDone\":true,";
    b.back() = '}';
    HttpReply r = api("POST", room_path("/signal"), b, S->token);
    std::lock_guard<std::mutex> lk(S->mu);
    if (r.status == 200) {
        if (!desc.empty()) p->desc_posted = true;
        p->cands_out.erase(p->cands_out.begin(), p->cands_out.begin() + (long)cands.size());
        if (done) p->done_posted = true;
    } else {
        LOG(1, "signal post: %d %s %s", r.status, r.err.c_str(), r.body.c_str());
        if (r.status == 409 && S->role == R_HOST) p->st = P_GONE;   // (that guest has left)
    }
}
// apply the other side's description and candidates (S->mu held)
void apply_remote(Peer* p, const Json& side) {
    if (!p->remote_desc && side["description"].kind == Json::STR) {
        juice_set_remote_description(p->agent, side["description"].s.c_str());
        p->remote_desc = true;
        juice_gather_candidates(p->agent);
    }
    if (!p->remote_desc) return;
    const Json& c = side["candidates"];
    for (; p->remote_cands < c.a.size(); p->remote_cands++)
        if (!S->relay_only || strstr(c.a[p->remote_cands].s.c_str(), "typ relay"))
            juice_add_remote_candidate(p->agent, c.a[p->remote_cands].s.c_str());
    if (side["gatheringDone"].b && !p->remote_done) {
        juice_set_remote_gathering_done(p->agent);
        p->remote_done = true;
    }
}

void signal_host() {
    std::string proof, why;
    if (!disc_proof(proof, why)) {
        fail("%s", why.c_str());
        return;
    }
    std::string body = "{\"settings\":{\"build\":" + json_quote(build_id()) + ",\"proto\":" + std::to_string(kProto) + "}" +
                       (proof.empty() ? "" : "," + proof) + "}";
    HttpReply r = api("POST", "/rooms", body);
    Json j;
    if (r.status != 201 || !json_parse(r.body, j)) {
        fail("%s", refusal(r).c_str());
        return;
    }
    {
        std::lock_guard<std::mutex> lk(S->mu);
        if (S->stopping) return;
        S->code = j["code"].s, S->token = j["token"].s, S->room_key = j["roomKey"].s;
    }
    if (!fetch_ice(why)) {
        fail("%s", why.c_str());
        api("DELETE", room_path(), "", S->token, 3000);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(S->mu);
        if (S->stopping) return;
        S->status = ST_HOSTING;
    }
    SAY("hosting room %s (up to %d players)", S->code.c_str(), j["maxPlayers"].i());
    const char* cf = getenv("HULK_COOP_CODE_FILE");
    if (cf && *cf) {
        std::string tmp = std::string(cf) + ".tmp";
        write_file(tmp, (const uint8_t*)S->code.data(), S->code.size());
        rename(tmp.c_str(), cf);
    }
    double next_poll = 0;
    while (true) {
        bool connecting = false;
        {
            std::lock_guard<std::mutex> lk(S->mu);
            if (S->quitting || S->stopping) break;
            for (int k = 1; k <= kMaxGuests; k++)
                if (S->peers[k] && S->peers[k]->st == P_CONNECTING) connecting = true;
        }
        for (int k = 1; k <= kMaxGuests; k++)
            if (S->peers[k] && S->peers[k]->st != P_GONE) post_side(S->peers[k]);
        if (now_ms() >= next_poll) {
            HttpReply pr = api("GET", room_path(), "", S->token);
            static const int idle_ms = env_int("HULK_COOP_POLL_MS", 6000);   // (tests: an unpaced null run plays
            next_poll = now_ms() + (connecting ? 700 : idle_ms);               // ~7,500 frames in 6 s; wcoop3b)
            Json pj;
            if (pr.status == 200 && json_parse(pr.body, pj)) {
                std::lock_guard<std::mutex> lk(S->mu);
                for (auto& g : pj["guests"].a) {
                    int slot = g["slot"].i(), gen = g["gen"].i();
                    if (slot < 1 || slot > kMaxGuests) continue;
                    Peer*& p = S->peers[slot];
                    if (!p || (p->gen != gen && (p->st == P_GONE || p->st == P_CONNECTING))) {
                        if (p && p->agent) juice_destroy(p->agent);   // (a stale slot: the guest left before)
                        delete p;
                        p = new_peer(slot, gen);
                        SAY("a guest is joining (slot %d)", slot);
                        next_poll = now_ms() + 300;
                    }
                    if (p->gen == gen) apply_remote(p, g);
                }
            } else if (pr.status == 404) {
                fail("the room has expired");
                break;
            } else if (pr.status == 401 || pr.status == 403) {
                fail("%s", refusal(pr).c_str());
                break;
            } else if (pr.status) {
                LOG(1, "poll: %d %s", pr.status, pr.body.c_str());
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

void signal_guest(std::string code) {
    if (!code.empty() && code[0] == '@') {               // tests: the code from the host's file, once it is there
        std::vector<uint8_t> c;
        for (int i = 0; i < 1200 && !read_file(code.substr(1), c); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        code.assign(c.begin(), c.end());
    }
    std::string c;
    for (char ch : code)
        if (isalnum((unsigned char)ch)) c += (char)toupper((unsigned char)ch);   // ("1234 5678")
    char digits[ROOM_DIGITS_LEN + 1];
    if (c.size() == ROOM_TYPED_LEN && room_code_digits(c.c_str(), digits)) c = digits;   // (as the menus show it, wjoin1)
    S->code = code = c;
    HttpReply r;
    Json j;
    std::string why;
    for (int tries = 0; tries < 3; tries++) {       // (a lost answer or a busy server: try again, briefly)
        std::string proof;                          // (a challenge answers one request: a new one each try)
        if (!disc_proof(proof, why)) {
            fail("could not join: %s", why.c_str());
            return;
        }
        r = api("POST", room_path("/join"), "{" + proof + "}");
        if ((r.status && r.status < 500) || S->stopping) break;
        LOG(0, "join %s: %d %s%s", code.c_str(), r.status, r.body.c_str(), r.err.c_str());
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    if (r.status != 200 || !json_parse(r.body, j)) {
        fail("could not join %s: %s", code.c_str(), refusal(r).c_str());
        return;
    }
    if (S->stopping) {          // (wjoin5) turned off (or replaced by another join) while the lobby answered: give the slot back
        api("POST", "/rooms/" + code + "/leave", "{}", j["token"].s, 3000);
        return;
    }
    S->token = j["token"].s, S->peer_key = j["peerKey"].s;
    if (getenv("HULK_NET_TEST") && !strcmp(getenv("HULK_NET_TEST"), "badpeer")) {
        SAY("test: a wrong peer key (HULK_NET_TEST=badpeer)");
        S->peer_key = std::string(64, 'a');
    }
    S->my_slot = j["slot"].i(), S->my_gen = j["gen"].i();
    SAY("joined room %s as player %d", code.c_str(), S->my_slot + 1);
    if (!fetch_ice(why)) {
        fail("%s", why.c_str());
        api("POST", room_path("/leave"), "{}", S->token, 3000);
        return;
    }
    Peer* p;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        p = S->peers[0] = new_peer(0, S->my_gen);
        p->slot = S->my_slot;
    }
    double give_up = now_ms() + 60000;
    while (true) {
        {
            std::lock_guard<std::mutex> lk(S->mu);
            if (S->quitting || S->stopping || p->st == P_GONE) break;
            if (p->st != P_CONNECTING && p->done_posted) break;   // (connected: the Worker's part is done)
            if (now_ms() > give_up || p->ice_failed) {
                fail(p->ice_failed ? "no network path to the host (firewall?)" : "the host did not answer in time");
                p->st = P_GONE;
                break;
            }
        }
        post_side(p);
        HttpReply pr = api("GET", room_path(), "", S->token);
        Json pj;
        if (pr.status == 200 && json_parse(pr.body, pj)) {
            std::lock_guard<std::mutex> lk(S->mu);
            apply_remote(p, pj["peer"]);
        } else if (pr.status == 404 || pr.status == 403 || pr.status == 401) {
            if (S->status != ST_FAILED) fail("%s", pr.status == 401 ? refusal(pr).c_str() : "the room is gone");
            std::lock_guard<std::mutex> lk(S->mu);
            p->st = P_GONE;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

// ------------------------------------------------------------------------------------------------ start-up
juice_server_t* g_relay;
void start_relay() {               // tests: a local TURN relay (libjuice's server), credentials hulk/hulk
    int port = env_int("HULK_COOP_RELAY", 0);
    if (!port) return;
    static juice_server_credentials_t cred = {"hulk", "hulk", 0};
    juice_server_config_t c;
    memset(&c, 0, sizeof c);
    c.credentials = &cred;
    c.credentials_count = 1;
    c.max_allocations = 16;
    c.port = (uint16_t)port;
    c.bind_address = "127.0.0.1";
    c.realm = "hulk";
    g_relay = juice_server_create(&c);
    SAY("a local TURN relay on port %d%s", port, g_relay ? "" : ": FAILED");
}

void parse_shim() {
    const char* s = getenv("HULK_COOP_SHIM");
    if (!s || !*s) return;
    S->shim.on = true;
    for (const char* p = s; p && *p;) {
        if (!strncmp(p, "seed=", 5)) S->shim.s = strtoull(p + 5, nullptr, 10) * 2654435761ull + 1;
        else if (!strncmp(p, "delay=", 6)) S->shim.delay = atof(p + 6);
        else if (!strncmp(p, "jitter=", 7)) S->shim.jitter = atof(p + 7);
        else if (!strncmp(p, "loss=", 5)) S->shim.loss = atof(p + 5);
        else if (!strncmp(p, "rate=", 5)) S->shim.rate = atof(p + 5);      // (KB/s: bytes a millisecond)
        else if (!strncmp(p, "queue=", 6)) S->shim.queue = atof(p + 6);
        else if (!strncmp(p, "reorder=", 8)) S->shim.reorder = atof(p + 8);
        else if (!strncmp(p, "reorder_ms=", 11)) S->shim.reorder_ms = atof(p + 11);
        else if (!strncmp(p, "dup=", 4)) S->shim.dup = atof(p + 4);
        else if (!strncmp(p, "blackout=", 9) && S->shim.bo_n < 32) {     // (wroll4) FRAME/MS (wpredict2: or FRAME/Nf)
            const char* m = strchr(p + 9, '/');
            S->shim.bo_f[S->shim.bo_n] = (u32)atoi(p + 9);
            S->shim.bo_ms[S->shim.bo_n] = m ? atof(m + 1) : 2000;
            char* e = nullptr;
            if (m) {
                double n = strtod(m + 1, &e);
                if (e && *e == 'f') S->shim.bo_nf[S->shim.bo_n] = (u32)n, S->shim.bo_ms[S->shim.bo_n] = n * 33.3667;
            }
            S->shim.bo_n++;
        }
        p = strchr(p, ',');
        if (p) p++;
    }
    SAY("impairment: %.0f ms + up to %.0f ms jitter, %.1f%% loss (seeded)", S->shim.delay, S->shim.jitter, S->shim.loss);
    if (S->shim.reorder > 0 || S->shim.dup > 0)
        SAY("impairment: %.1f%% reordered (+%.0f ms), %.1f%% duplicated", S->shim.reorder, S->shim.reorder_ms, S->shim.dup);
    if (S->shim.rate > 0) SAY("impairment: a %.0f KB/s link, %.0f ms of queue", S->shim.rate, S->shim.queue);
    for (u32 i = 0; i < S->shim.bo_n; i++)
        SAY("impairment: a blackout of %.0f ms from frame %u", S->shim.bo_ms[i], S->shim.bo_f[i]);
}

void fail(const char* fmt, ...) {          // (S->mu held or not: only the status words)
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (S->stopping) {          // (wjoin5) an attempt the player ended: its thread's last failure is no status any more
        SAY("%s (after co-op was turned off: not shown)", b);
        return;
    }
    SAY("%s", b);
    S->why = b;
    S->status = ST_FAILED;
}

extern "C" const char* hulk_app_default_dir(void);     // start.cpp
// the lobby: HULK_NET_WORKER / HULK_NET_KEY, else <app dir>/coop.txt (the URL on its first line, "key=HEX" on another),
// else what the build compiled in (tools/wasm_app.py from netplay.local.json; masked so it is no plain string)
std::string baked(const unsigned char* m, size_t n) {
    std::string out;
    for (size_t i = 0; i + 1 < n; i++) out += (char)(m[i] ^ (uint8_t)(i * 131 + 71));
    return out;
}
void net_config(std::string& url, std::vector<uint8_t>& key) {
    const char* w = getenv("HULK_NET_WORKER");
    const char* k = getenv("HULK_NET_KEY");
    url = w && *w ? w : "";
    std::string ks = k && *k ? k : "", fu, fk;
    const char* a = getenv("HULK_APP_DIR");
    std::string dir = a && *a ? a : hulk_app_default_dir();
    std::vector<uint8_t> t;
    if (!dir.empty() && read_file(dir + "/coop.txt", t)) {
        std::string all(t.begin(), t.end());
        size_t at = 0;
        while (at < all.size()) {
            size_t e = all.find_first_of("\r\n", at);
            std::string l = all.substr(at, e == std::string::npos ? std::string::npos : e - at);
            at = e == std::string::npos ? all.size() : e + 1;
            if (!l.compare(0, 4, "key=")) fk = l.substr(4);
            else if (fu.empty() && !l.empty()) fu = l;
        }
    }
    if (url.empty()) url = fu;
    if (url.empty()) url = baked(kNetBakedUrl, sizeof kNetBakedUrl);
    if (ks.empty()) ks = fk;
    if (ks.empty()) ks = baked(kNetBakedKey, sizeof kNetBakedKey);
    while (!url.empty() && (url.back() == '/' || url.back() == ' ')) url.pop_back();
    key = unhex(ks);
    if (!ks.empty() && key.empty()) key.assign(ks.begin(), ks.end());    // (a key that is not hex: its bytes, as the Worker)
}

// ------------------------------------------------------------------------------------------------ co-op reports (wlog1)
// A report is one JSON object POSTed to the Worker (POST /reports; net/worker/src/index.js, docs/multiplayer.md 18.3):
// the build, platform, role, frame numbers, this peer's status, the session's settings, the last ~2 minutes of state
// hash lines (and the module's per-tag digests, which its stderr carries: native.c's tap) and of this runner's own event
// lines. Home folders, the user's name, the room's code and keys, IP addresses and long hex runs are scrubbed; no save
// data, token or key is ever in it. It goes out when the player chooses Send Co-op Report, or on a DESYNC or a stall
// watchdog while Share Co-op Reports is On (default Off), once a session.
constexpr double kRlKeepMs = 150000;      // a little over two minutes
constexpr size_t kRlMaxLines = 700, kRlMaxBytes = 160 * 1024, kReportMax = 230 * 1024;
struct RlLine { double t; std::string s; };
std::mutex g_rl_mu;
std::deque<RlLine> g_rl;
size_t g_rl_bytes = 0;
std::deque<std::pair<u32, uint64_t>> g_rl_hashes;

void rl_trim(double now) {            // (g_rl_mu held)
    while (!g_rl.empty() && (now - g_rl.front().t > kRlKeepMs || g_rl.size() > kRlMaxLines || g_rl_bytes > kRlMaxBytes)) {
        g_rl_bytes -= g_rl.front().s.size();
        g_rl.pop_front();
    }
}
void hulk_rl_add(const char* s, size_t n) {
    if (!n) return;
    double now = now_ms();
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_rl.push_back({now, std::string(s, std::min<size_t>(n, 400))});
    g_rl_bytes += g_rl.back().s.size();
    rl_trim(now);
}
void hash_note(u32 update, uint64_t hash) {
    std::lock_guard<std::mutex> lk(g_rl_mu);
    g_rl_hashes.push_back({update, hash});
    while (g_rl_hashes.size() > 120) g_rl_hashes.pop_front();
}
// the module's stderr (native.c fd_write): only its co-op lines (the tag digests, joins, rollbacks)
void stderr_tap(const char* s, unsigned n) {
    static const char kPre[] = "hulk: co-op:";
    if (n < sizeof kPre || memcmp(s, kPre, sizeof kPre - 1)) return;
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    hulk_rl_add(s, n);
}

void replace_all(std::string& t, const std::string& a, const std::string& b) {
    if (a.empty()) return;
    for (size_t at = 0; (at = t.find(a, at)) != std::string::npos; at += b.size()) t.replace(at, a.size(), b);
}
bool isword(char c) { return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.'; }
std::string hex_str(const std::vector<uint8_t>& v) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (uint8_t b : v) o += d[b >> 4], o += d[b & 15];
    return o;
}
// what must never leave the machine: the home folder and user name, the room's code and keys, addresses, long hex
std::string scrub(std::string t, const std::vector<std::string>& secrets) {
    for (const std::string& x : secrets) if (x.size() >= 6) replace_all(t, x, "<secret>");
    const char* home = getenv("HOME");
    if (home && strlen(home) > 3) replace_all(t, home, "~");
    for (const char* v : {"USER", "LOGNAME", "USERNAME"}) {
        const char* u = getenv(v);
        if (u && strlen(u) >= 3) replace_all(t, u, "<user>");
    }
    for (const char* pre : {"/Users/", "/home/", "\\Users\\", "/data/user/0/", "/data/data/", "/var/mobile/"}) {
        size_t pl = strlen(pre);
        for (size_t at = 0; (at = t.find(pre, at)) != std::string::npos;) {
            size_t e = at + pl;
            while (e < t.size() && t[e] != '/' && t[e] != '\\' && t[e] != ' ' && t[e] != '"' && t[e] != ')' && t[e] != ',') e++;
            t.replace(at + pl, e - at - pl, "<user>");
            at += pl + 6;
        }
    }
    std::string o;                     // IPv4 addresses and hex runs of 32 digits or more
    for (size_t i = 0; i < t.size();) {
        size_t j = i;
        if (isdigit((unsigned char)t[i]) && (i == 0 || !isword(t[i - 1]))) {
            int parts = 0;
            while (j < t.size() && parts < 4) {
                size_t d = j;
                while (d < t.size() && isdigit((unsigned char)t[d]) && d - j < 4) d++;
                if (d == j) break;
                parts++;
                j = d;
                if (parts < 4 && j < t.size() && t[j] == '.') j++;
                else break;
            }
            if (parts == 4 && (j >= t.size() || !isdigit((unsigned char)t[j]))) {
                o += "<ip>";
                i = j;
                continue;
            }
        }
        if (isxdigit((unsigned char)t[i])) {
            j = i;
            while (j < t.size() && isxdigit((unsigned char)t[j])) j++;
            if (j - i >= 32) {
                o += "<hex>";
                i = j;
                continue;
            }
        }
        o += t[i++];
    }
    return o;
}

const char* platform_name() {
#if defined(__ANDROID__)
    return "android";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#elif defined(_WIN32)
    return "windows";
#else
    return "other";
#endif
}
const char* arch_name() {
#if defined(__aarch64__) || defined(__arm64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x86_64";
#else
    return "other";
#endif
}

bool share_on() { return S->share || env_int("HULK_COOP_SHARE_REPORTS", 0) > 0; }

// (S->mu held) the report's fixed part, as the members of a JSON object; SECRETS: the strings to scrub from the rest
std::string report_head(const char* kind, const char* why, std::vector<std::string>& secrets) {
    secrets.clear();
    if (!S->code.empty()) {
        secrets.push_back(S->code);
        char typed[16];
        if (room_code_typed(S->code.c_str(), typed)) secrets.push_back(typed);
    }
    for (const std::string* k : {&S->token, &S->room_key, &S->peer_key}) if (!k->empty()) secrets.push_back(*k);
    if (!S->app_key.empty()) secrets.push_back(hex_str(S->app_key));
    int players = 1;
    std::string pairs;                 // a tag two peers' reports share, unguessable without the session's peer key
    auto add_pair = [&](const std::vector<uint8_t>& key) {
        if (key.empty()) return;
        if (!pairs.empty()) pairs += ",";
        pairs += json_quote(hmac_hex(key.data(), key.size(), "report").substr(0, 12));
    };
    if (S->role == R_HOST) {
        for (int k = 1; k <= kMaxGuests; k++)
            if (S->peers[k] && !S->peers[k]->left) players++, add_pair(S->peers[k]->key);
    } else if (S->role == R_GUEST) {
        players = 2;
        add_pair(unhex(S->peer_key));
    }
    auto q = [&](const std::string& x) { return json_quote(scrub(x, secrets)); };
    const std::string& host_settings = S->role == R_GUEST ? S->guest_settings : S->settings_json;
    return "\"v\":1,\"kind\":" + q(kind) + ",\"why\":" + q(why) +
           ",\"build\":" + q(build_id()) + ",\"proto\":" + std::to_string(kProto) +
           ",\"platform\":" + q(platform_name()) + ",\"arch\":" + q(arch_name()) +
           ",\"role\":" + q(S->role == R_HOST ? "host" : S->role == R_GUEST ? "guest" : "none") +
           ",\"slot\":" + std::to_string(S->my_slot) + ",\"players\":" + std::to_string(players) +
           ",\"pairs\":[" + pairs + "],\"time\":" + std::to_string((long long)time(nullptr)) +
           ",\"frames\":{\"now\":" + std::to_string(S->f_now) + ",\"settled\":" + std::to_string(S->settled) +
           ",\"last_final\":" + std::to_string(S->last_final) + ",\"delay\":" + std::to_string(S->delay) +
           ",\"hash_every\":" + std::to_string(S->hash_every) + ",\"window\":" + std::to_string(S->window) +
           ",\"played\":" + std::to_string((unsigned long long)S->n_frames) +
           ",\"predicted\":" + std::to_string((unsigned long long)S->n_predicted) +
           ",\"stalls\":" + std::to_string((unsigned long long)S->n_stalls) +
           ",\"rollbacks\":" + std::to_string((unsigned long long)S->n_rollbacks) +
           ",\"hashes_ok\":" + std::to_string(S->hashes_ok) + "}" +
           ",\"status\":{\"state\":" + std::to_string(S->status) + ",\"why\":" + q(S->why) +
           ",\"drop_why\":" + q(S->drop_why) + ",\"desync\":" + (S->desync ? "true" : "false") +
           ",\"session\":" + (S->session ? "true" : "false") + ",\"share\":" + (share_on() ? "true" : "false") +
           ",\"note\":" + q(S->report_note) + "}" +
           ",\"settings\":{\"session\":" + q(host_settings) + "}";
}

// a report's id goes on the Online Co-op row (outside a session: it is game state in one) and in the log
void report_done(bool ok, const std::string& id, const std::string& why) {
    std::lock_guard<std::mutex> lk(S->mu);
    if (ok) {
        S->report_note = "report sent: " + id;
        S->report_until = now_ms() + 60000;
        hulk_status_notice(S->report_note.c_str(), 8000);
        if (S->status == ST_FAILED) S->why += " (report sent: " + id + ")";
        SAY("report sent: %s", id.c_str());
    } else {
        S->report_note = "report not sent: " + why;
        S->report_until = now_ms() + 20000;
        SAY("report not sent: %s", why.c_str());
    }
}

void report_launch(const char* kind, const char* why, int wait_ms) {      // (S->mu held)
    std::string worker = S->worker;
    std::vector<uint8_t> key = S->app_key;
    if (worker.empty()) net_config(worker, key);
    if (worker.empty()) {
        S->report_note = "report not sent: no lobby server";
        S->report_until = now_ms() + 20000;
        SAY("report not sent: no lobby server");
        return;
    }
    std::vector<std::string> secrets;
    std::string head = report_head(kind, why, secrets);
    std::thread([worker, key, head, secrets, wait_ms] {
        // (the tag line of the frame that failed is printed after the check returns)
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
        std::string hashes, log;
        {
            std::lock_guard<std::mutex> lk(g_rl_mu);
            rl_trim(now_ms());
            for (auto& h : g_rl_hashes) {
                char b[48];
                snprintf(b, sizeof b, "%s[%u,\"%016llx\"]", hashes.empty() ? "" : ",", h.first, (unsigned long long)h.second);
                hashes += b;
            }
            for (auto& l : g_rl) log += (log.empty() ? "" : ",") + json_quote(scrub(l.s, secrets));
        }
        std::string body = "{" + head + ",\"hashes\":[" + hashes + "],\"log\":[" + log + "]}";
        while (body.size() > kReportMax && !log.empty()) {      // (the oldest lines go until it fits the Worker's cap)
            size_t cut = log.find("\",\"", log.size() / 4);
            log = cut == std::string::npos ? std::string() : log.substr(cut + 2);
            if (!log.empty() && log[0] == ',') log.erase(0, 1);
            body = "{" + head + ",\"hashes\":[" + hashes + "],\"log\":[" + log + "]}";
        }
        HttpReply r = signed_http(worker, key, "POST", "/reports", body, "", 15000);
        Json j;
        if (r.status == 201 && json_parse(r.body, j) && !j["id"].s.empty()) {
            report_done(true, j["id"].s, "");
        } else {
            std::string why2 = !r.status ? "the lobby server did not answer" : refusal(r);
            if (r.status == 503) why2 = "the lobby does not take reports yet";
            report_done(false, "", why2);
        }
    }).detach();
}

// (S->mu held, from a watchdog or a hash check) a DESYNC or a stall, with the player's Share Co-op Reports On
void report_auto(const char* kind, const char* why) {
    if (!share_on() || S->reported) return;
    S->reported = true;
    SAY("sending a co-op report (%s): Share Co-op Reports is on", kind);
    report_launch(kind, why, 2000);
}
// (wlog2, temporary: the user, 2026-12-07, while co-op's field bugs are chased) a session's end sends this session's
// report as a DESYNC does: once a session, only with the player's Share Co-op Reports On (the default in builds with a
// lobby compiled in). The report's log is the last ~2 minutes. Turn off with kReportOnLeave = false (or
// HULK_COOP_REPORT_LEAVE=0) once those bugs are found. (S->mu held)
constexpr bool kReportOnLeave = true;
void report_leave(const char* why) {
    if (!kReportOnLeave || !env_int("HULK_COOP_REPORT_LEAVE", 1) || !share_on() || S->reported) return;
    S->reported = true;
    SAY("sending a co-op report (leave): Share Co-op Reports is on");
    report_launch("leave", why, 300);         // (short: the player may be quitting the app)
}
// the Send Co-op Report row (menu 10). In a session every peer's menu follows the host's pad: a guest sends only when
// its own player has Share Co-op Reports on
void report_manual() {
    std::lock_guard<std::mutex> lk(S->mu);
    if (S->role == R_GUEST && S->session && !share_on()) {
        SAY("the host chose Send Co-op Report: not sent from this guest (Share Co-op Reports is off here)");
        return;
    }
    report_launch("manual", "the player chose Send Co-op Report", 300);
}

// once: the pump thread, the folder, the knobs
void start_infra() {
    if (S->started) return;
    S->started = true;
    S->dir = temp_root() + "/hulk-coop-" + std::to_string(getpid());
    make_dirs(S->dir);
    S->hash_every = (u32)env_int("HULK_COOP_HASH_EVERY", 60);
    S->resync = env_int("HULK_COOP_RESYNC", 1) != 0;
    S->flags = 0;
    S->relay_only = env_int("HULK_COOP_RELAY_ONLY", 0) != 0;
    parse_shim();
    start_relay();
    juice_set_log_handler([](juice_log_level_t, const char* m) { fprintf(stderr, "hulk: co-op: libjuice: %s\n", m); });
    juice_set_log_level(env_int("HULK_COOP_LOG", 0) >= 3 ? JUICE_LOG_LEVEL_DEBUG : JUICE_LOG_LEVEL_WARN);
    S->pump_thread = std::thread(pump_main);
}

// (S->mu held) this run's attempt ends: the peers are dropped, the session with them
void drop_all() {
    for (int k = 0; k <= kMaxGuests; k++) {
        Peer* p = S->peers[k];
        if (!p) continue;
        if (p->st != P_GONE && p->st != P_CONNECTING) raw_send(p, pkt(T_BYE));
        p->dead = true;
        if (p->agent) juice_destroy(p->agent);
        p->agent = nullptr;
        S->peers[k] = nullptr;          // (the Peer itself stays: queued events may still name it)
    }
    S->session = false;
    S->join_prepared = false;
    S->guest_ready_restore = S->guest_restored = false;
    S->set_next = S->mine_acked = S->mine_last = S->last_final = 0;
    for (u32 i = 0; i < kRing; i++) S->mine_u[i] = S->hash_u[i] = ~0u, S->sets[i].u = ~0u;
    for (u32 i = 0; i < kPlay; i++) S->played[i].u = ~0u;
    S->f_now = S->settled = 0;
    S->adv_avg = 0;
}

// a lobby attempt: host a room, or join CODE (refused while the last attempt's thread is still on its way out)
bool begin(Role role, std::string code) {
    start_infra();
    if (!S->signal_done) {
        SAY("busy: the last co-op attempt is still ending");
        return false;
    }
    if (S->signal_thread.joinable()) S->signal_thread.join();
    std::string url;
    std::vector<uint8_t> key;
    net_config(url, key);
    std::lock_guard<std::mutex> lk(S->mu);
    drop_all();
    S->role = role;
    S->code.clear(), S->token.clear(), S->why.clear();
    S->stopping = false;
    S->desync = false;
    S->resyncing = S->resynced_pending = false;
    S->worker = url;
    S->app_key = key;
    S->room_key.clear(), S->peer_key.clear();
    if (S->worker.empty()) {
        fail("no lobby server: put its URL in coop.txt in the app folder");
        return false;
    }
    S->status = role == R_HOST ? ST_WORKING : ST_JOINING;
    if (role == R_GUEST && code.size() == ROOM_DIGITS_LEN && code.find_first_not_of("0123456789") == std::string::npos)
        S->code = code;                         // (wjoin5: the status names the room at once, as signal_guest will)
    S->join_started = now_ms();
    S->turn.clear(), S->turn_str.clear(), S->stun_host.clear();
    S->signal_done = false;
    S->signal_thread = std::thread([role, code] {
        if (role == R_HOST) signal_host();
        else signal_guest(code);
        S->signal_done = true;
    });
    return true;
}

// a refused guest gives its slot back at once (S->mu held or not; the request runs on its own thread)
void leave_room_async() {
    if (S->role != R_GUEST || S->code.empty() || S->token.empty()) return;
    std::string worker = S->worker, path = "/rooms/" + S->code + "/leave", token = S->token;
    std::vector<uint8_t> key = S->app_key;
    S->token.clear();
    std::thread([worker, key, path, token] { signed_http(worker, key, "POST", path, "{}", token, 3000); }).detach();
}

// the player turned co-op off (or the host did, for everyone): leave the room or end it
void stop() {
    LOG(1, "stop (role %d)", S ? (int)S->role : -1);
    if (!S->started) return;
    std::string code, token;
    Role role;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        if (S->role == R_NONE) return;
        SAY("co-op off: %s", S->role == R_HOST ? "the room ends" : "leaving the room");
        if (S->session) report_leave("this player turned co-op off in a session");
        drop_all();
        S->stopping = true;
        code = S->code, token = S->token, role = S->role;
        S->role = R_NONE;
        S->status = ST_IDLE;
    }
    if (!code.empty() && !token.empty()) {
        std::string worker = S->worker, path = "/rooms/" + code;
        std::vector<uint8_t> key = S->app_key;
        std::thread([worker, key, path, token, role] {
            if (role == R_HOST) signed_http(worker, key, "DELETE", path, "", token, 3000);
            else signed_http(worker, key, "POST", path + "/leave", "{}", token, 3000);
        }).detach();
    }
}

void init_once() {
    if (S) return;
    S = new State();
    hulk_stderr_tap = stderr_tap;                // (wlog1) the module's co-op log lines, for reports
    for (u32 i = 0; i < kRing; i++) S->mine_u[i] = S->hash_u[i] = ~0u;
    g_log = env_int("HULK_COOP_LOG", 0);
    // (wroll3) prediction and rollback, on unless HULK_COOP_ROLLBACK=0; the local input delay 0 (1 as an option)
    S->rollback = env_int("HULK_COOP_ROLLBACK", 1) != 0;
    S->local_delay = (u32)std::min(std::max(env_int("HULK_COOP_INPUT_DELAY", 0), 0), 2);
    S->window = (u32)std::min(std::max(env_int("HULK_COOP_WINDOW", (int)kWindow), 1), (int)kMaxWindow);
    {   // (wroll4) HULK_COOP_PREDICT=last|decay|release[:N]|model[:PARTS] (wpredict1)
        // (wpredict2) the default is the model with parts 5 (the analog buttons and the left stick: what the in-game
        // runs measured; the right stick's rule, part 2, is a knob: model:7); `last` is HULK_COOP_PREDICT=last
        const char* e = getenv("HULK_COOP_PREDICT");
        S->predict = 3;
        if (e && *e)
            S->predict = !strncmp(e, "decay", 5) ? 1 : !strncmp(e, "release", 7) ? 2 : !strncmp(e, "model", 5) ? 3 : 0;
        const char* c = e ? strchr(e, ':') : nullptr;
        if (c) S->predict_n = (u32)std::max(atoi(c + 1), 1);
        else if (S->predict == 3) S->predict_n = 5;       // (wpredict1) model's parts: 1 buttons, 2 right stick, 4 left
                                                           //  stick
        S->pm_log = env_int("HULK_COOP_PREDICT_LOG", 0) != 0;
    }
    S->sync_extrapolate = env_int("HULK_COOP_SYNC_STALE", 1) != 0;
    // (HULK_COOP_MISPREDICT=N, not a HULK_NET_TEST value: a test's environment goes to every peer, the refused ones'
    // own HULK_NET_TEST included)
    S->mispredict = (u32)std::max(env_int("HULK_COOP_MISPREDICT", 0), 0);
    S->mispredict_apart = env_int("HULK_COOP_MISPREDICT_APART", 0) != 0;
    S->partial = env_int("HULK_COOP_PARTIAL", 1) != 0;   // (wnet3: 0, the host relays none and a guest uses none)
    const char* j = getenv("HULK_COOP_JOIN");
    if (j && *j) begin(R_GUEST, j);
    else if (env_int("HULK_COOP_HOST", 0) && !getenv("HULK_PLAY3_LIVE_AT")) begin(R_HOST, "");
    // (w3live: with HULK_PLAY3_LIVE_AT the module makes the room when the recording is dropped, replay.cpp: the Online
    // Co-op row's Host a Game, so no code exists, and no guest can queue, while play3 plays)
}

// ------------------------------------------------------------------------------------------------ the lockstep
// host (S->mu held): the guests in the set for update U
u32 host_mask(u32 u) {
    u32 m = 1;
    for (int k = 1; k <= kMaxGuests; k++) {
        Peer* p = S->peers[k];
        if (!p || !(p->st == P_SENDING || p->st == P_SESSION || p->left)) continue;
        if (p->start == 0 || u < p->start) continue;
        if (p->left && u >= p->left_at) continue;
        m |= 1u << k;
    }
    return m;
}
// this peer's pad (the frame end's sample) for frames U..U+D not yet published: D is the local input delay while
// frames are predicted (0, or 1 as an option), the session's delay while they are not (menus, loads: wroll3)
void publish_mine(u32 u, u32 d) {
    for (u32 v = u; v <= u + d; v++)
        if (S->mine_u[v % kRing] != v) {
            S->mine[v % kRing] = S->local;
            S->mine_u[v % kRing] = v;
            S->mine_last = std::max(S->mine_last, v);
            if (S->role == R_HOST)
                for (int k = 1; k <= kMaxGuests; k++)
                    if (S->peers[k]) S->peers[k]->part_dirty = true;     // (wnet3: the guests have it at once)
        }
}

// host (S->mu held): the sets every pad of which has arrived, in order, up to LIMIT. A guest gone silent leaves from
// his first missing pad.
bool host_joining();
// the newest frame the host may confirm outside step(): the next one to be played, but while a joining guest's
// snapshot is being made only those played (a later guest's first set is the one after the newest made, which must
// be the one after the snapshot's)
u32 confirm_limit() { return S->f_now + (host_joining() ? 0 : 1); }
void host_confirm(u32 limit) {
    if (S->role != R_HOST || !S->session) return;
    for (int k = 1; k <= kMaxGuests; k++) {
        Peer* p = S->peers[k];
        if (p && p->st == P_GONE && !p->left && p->start) {
            p->left = true;
            p->left_at = std::max(S->last_final + 1, p->in_next);
            SAY("player %d left at frame %u", k + 1, p->left_at);
            report_leave("a guest left the session");
            hulk_status_notice("Partner dropped", 6000);
        }
    }
    while (S->last_final < limit) {
        u32 u = S->last_final + 1;
        if (S->mine_u[u % kRing] != u) break;
        u32 mask = host_mask(u);
        bool missing = false;
        for (int k = 1; k <= kMaxGuests && !missing; k++) {
            if (!(mask & (1u << k))) continue;
            Peer* p = S->peers[k];
            if (u >= p->start + S->delay && p->in_u[u % kRing] != u) missing = true;
        }
        if (missing) break;
        SetRec& s = S->sets[u % kRing];
        s.u = u;
        s.mask = mask;
        s.pads[0] = S->mine[u % kRing];
        for (int k = 1; k <= kMaxGuests; k++) {
            Peer* p = S->peers[k];
            s.pads[k] = !(mask & (1u << k)) || u < p->start + S->delay ? kNeutral : p->in[u % kRing];
        }
        S->last_final = u;
        for (int k = 1; k <= kMaxGuests; k++)
            if (S->peers[k] && (mask & (1u << k))) send_set_packets(S->peers[k], true);
    }
}
u32 confirmed_through() { return S->role == R_HOST ? S->last_final : S->set_next - 1; }

// (HULK_COOP_MISPREDICT=N) a predicted pad made wrong on purpose: the left stick pushed far over, which the game
// acts on; the confirmed set then differs and the frames are played again (the test proves they come out the same)
// (HULK_COOP_MISPREDICT_APART=1, wnet3: slot k's at the frames where (u + k) % N == 0, so no frame has two remote
// slots spoilt: players change their input independently, and a frame spoilt in every slot is corrected once a
// relayed pad at a time)
void spoil(u32 u, int k, Pad& p) {
    if (!S->mispredict || (u + (S->mispredict_apart ? (u32)k : 0)) % S->mispredict) return;
    p.b[11] ^= 0x60;
    p.b[13] ^= 0x20;
}
// (wroll4) a remote pad guessed AGE frames past the newest one known of that player (HULK_COOP_PREDICT). A pure
// function of the pad and the age, so the set a frame was played with is the one best() gives again until a pad
// arrives (a guess that moved with time would roll back for nothing); each peer guesses for itself, and what is
// played is only ever settled by the confirmed set, so a guess can never desync. 0 last: the pad again (wroll3);
// 1 decay: the pad for N frames, then its buttons released (the sticks held) for N more, then the sticks centred;
// 2 release: the buttons released at once, the sticks held for N frames, then centred. Bits 8-11 of the buttons
// word (the player's Co-op Skin, netplay.c SKIN_BITS) are kept.
constexpr uint16_t kSkinBits = 0x0f00;
void pad_release(Pad& p) {
    uint16_t b;
    memcpy(&b, p.b, 2);
    b &= kSkinBits;
    memcpy(p.b, &b, 2);
    memset(p.b + 2, 0, 8);
}
void pad_centre(Pad& p) { memset(p.b + 10, 0, 8); }
Pad predict(Pad p, u32 age) {
    u32 n = S->predict_n;
    if (S->predict == 1) {
        if (age > n) pad_release(p);
        if (age > 2 * n) pad_centre(p);
    } else if (S->predict == 2) {
        pad_release(p);
        if (age > n) pad_centre(p);
    }
    return p;
}
// (wpredict1) HULK_COOP_PREDICT=model: a guess learnt from recorded play (tools/coop_predict.py; docs/multiplayer.md
// 30.7). Under kPmMinAge (8) frames past the newest known pad it is that pad (`last`), so normal play's 1-4-frame-old
// guesses are wroll3's exactly; past it, each held analog button is let go and the right stick centred at an age chosen
// by how long it had been held (a resting finger: never), and a left stick in use moves toward a weighted mean of the
// last 10/30/90 frames' sticks (players steer about a general heading; a held stick predicts the next seconds badly).
// Like `decay` it is a pure function of the known pads and the age, so a frame is played again only when real input
// differs, and only confirmed sets settle frames: a guess cannot desync. The plan is made once per known pad (pm[]).
#include "coop_predict_model.h"
// (wpredict2) the tables in use: the header's, or HULK_COOP_PREDICT_TABLES=FILE's (tests: tables fitted without the
// stretch a test plays, tools/coop_predict.py fit --tables-out; read once, before any plan)
static unsigned short g_pm_rel[10][kPmRunBuckets];
static float g_pm_c[kPmAgeBuckets][kPmNCoef];
static void pm_tables_init() {
    static bool done = false;
    if (done) return;
    done = true;
    memcpy(g_pm_rel, kPmRel, sizeof g_pm_rel);
    memcpy(g_pm_c, kPmC, sizeof g_pm_c);
    const char* path = getenv("HULK_COOP_PREDICT_TABLES");
    if (!path || !*path) return;
    FILE* f = fopen(path, "r");
    int ver = 0, nb = 0, nab = 0, nc = 0;
    unsigned short rel[10][kPmRunBuckets];
    float c[kPmAgeBuckets][kPmNCoef];
    bool ok = f && fscanf(f, "hulk-coop-predict %d %d %d %d", &ver, &nb, &nab, &nc) == 4 && ver == 1 &&
              nb == kPmRunBuckets && nab == kPmAgeBuckets && nc == kPmNCoef;
    for (int i = 0; ok && i < 10; i++)
        for (int j = 0; ok && j < kPmRunBuckets; j++) {
            unsigned x;
            ok = fscanf(f, "%u", &x) == 1;
            rel[i][j] = (unsigned short)x;
        }
    for (int i = 0; ok && i < kPmAgeBuckets; i++)
        for (int j = 0; ok && j < kPmNCoef; j++) ok = fscanf(f, "%f", &c[i][j]) == 1;
    if (f) fclose(f);
    if (ok) {
        memcpy(g_pm_rel, rel, sizeof rel);
        memcpy(g_pm_c, c, sizeof c);
    }
    SAY("predict: tables %s %s", path, ok ? "read" : "NOT read (the built-in ones are used)");
}
// (S->mu held) player K's pad of frame V as this peer knows it (a guest's received pad, a confirmed set's, a relayed
// partial one), or null
const Pad* known_pad(int k, u32 v) {
    if (S->role == R_HOST) {
        Peer* p = S->peers[k];
        if (!p || v < p->start + S->delay || p->in_u[v % kRing] != v) return nullptr;
        return &p->in[v % kRing];
    }
    const SetRec& s = S->sets[v % kRing];
    if (s.u == v) return (s.mask >> k & 1) ? &s.pads[k] : nullptr;
    const PartRec& pr = S->part[v % kPlay];
    if (S->partial && pr.u == v && (pr.known >> k & 1)) return &pr.pads[k];
    return nullptr;
}
int16_t pm_s16(const Pad& p, int off) {
    int16_t x;
    memcpy(&x, p.b + off, 2);
    return x;
}
// the run length ending at V of a part of player K's pad (bytes OFF..OFF+N-1 not all zero), at most 601
u32 pm_run(int k, u32 v, int off, int n) {
    u32 r = 0;
    for (; r <= v && r < 601; r++) {
        const Pad* q = known_pad(k, v - r);
        bool on = false;
        for (int i = 0; q && i < n; i++) on |= q->b[off + i] != 0;
        if (!on) break;
    }
    return r;
}
int pm_bucket(const unsigned* edges, int n, u32 x) {
    int b = 0;
    while (b < n - 1 && x > edges[b]) b++;
    return b;
}
int16_t pm_q(float x) {                    // a stick (-1..1) on the session's lattice (netplay.c quant: 1,024 steps
    x = std::min(std::max(x, -1.0f), 1.0f); //  past a dead zone of 3,072)
    int v = (int)lroundf(x * 32767.0f);
    if (v > -3072 && v < 3072) return 0;
    int q = v >= 0 ? (v + 512) / 1024 * 1024 : -((-v + 512) / 1024 * 1024);
    return (int16_t)std::min(std::max(q, -32768), 32767);
}
State::PmEntry& pm_plan(int k, u32 v, const Pad& p) {
    State::PmEntry& e = S->pm[k][v & 3];
    if (e.v == v && !memcmp(e.base.b, p.b, sizeof p.b)) return e;
    pm_tables_init();
    e = State::PmEntry();
    e.v = v;
    e.base = p;
    for (int i = 0; i < 8; i++)
        if (p.b[2 + i]) e.rel[i] = g_pm_rel[i][pm_bucket(kPmRunEdges, kPmRunBuckets, pm_run(k, v, 2 + i, 1))];
    if (pm_s16(p, 14) || pm_s16(p, 16)) {
        int mc = std::max(abs(pm_s16(p, 14)), abs(pm_s16(p, 16))) >= 16384;
        e.rs = g_pm_rel[8 + mc][pm_bucket(kPmRunEdges, kPmRunBuckets, pm_run(k, v, 14, 4))];
    }
    if (pm_s16(p, 10) || pm_s16(p, 12)) {
        e.ls = true;
        float f[kPmNCoef][2] = {}, m[3][2] = {};
        static const u32 kn[3] = {10, 30, 90};
        for (u32 j = 0; j < 90 && j <= v; j++) {
            const Pad* q = known_pad(k, v - j);
            if (!q) continue;
            for (int w = 0; w < 3; w++)
                if (j < kn[w]) m[w][0] += pm_s16(*q, 10) / 32767.0f, m[w][1] += pm_s16(*q, 12) / 32767.0f;
            if (j >= 1 && j <= 7)           // (wpredict2) the sticks of the 7 frames before (an unknown one: 0)
                f[13 + j][0] = pm_s16(*q, 10) / 32767.0f, f[13 + j][1] = pm_s16(*q, 12) / 32767.0f;
        }
        float s0[2] = {pm_s16(p, 10) / 32767.0f, pm_s16(p, 12) / 32767.0f};
        u32 r = pm_run(k, v, 10, 4);
        int cls = 0;
        while (cls < 7 && (r + 1) >> (cls + 1)) cls++;   // floor(log2(r + 1)), at most 7
        for (int a = 0; a < 2; a++) {
            f[0][a] = s0[a];
            for (int w = 0; w < 3; w++) f[1 + w][a] = m[w][a] / kn[w];
            f[4 + cls][a] = s0[a];
            f[12][a] = p.b[9] ? s0[a] : 0;
            f[13][a] = p.b[2] ? s0[a] : 0;
        }
        for (int b = 0; b < kPmAgeBuckets; b++)
            for (int a = 0; a < 2; a++) {
                float g = 0;
                for (int i = 0; i < kPmNCoef; i++) g += g_pm_c[b][i] * f[i][a];
                e.lsq[b][a] = pm_q(g);
            }
    }
    return e;
}
// player K's pad AGE frames past V, the newest of his pads known (P) (HULK_COOP_PREDICT)
Pad predict_k(int k, u32 v, const Pad& p, u32 age) {
    if (S->predict != 3) return predict(p, age);
    if (age < kPmMinAge || k < 0 || k > 2) return p;
    State::PmEntry& e = pm_plan(k, v, p);
    if (S->pm_log && age >= 16 && !e.logged) {
        e.logged = true;
        char hex[37];
        for (int i = 0; i < 18; i++) snprintf(hex + 2 * i, 3, "%02x", p.b[i]);
        SAY("predict plan: slot %d frame %u pad %s rel %u %u %u %u %u %u %u %u rs %u ls %d q %d,%d %d,%d %d,%d %d,%d %d,%d",
            k, v, hex, e.rel[0], e.rel[1], e.rel[2], e.rel[3], e.rel[4], e.rel[5], e.rel[6], e.rel[7], e.rs, e.ls,
            e.lsq[0][0], e.lsq[0][1], e.lsq[2][0], e.lsq[2][1], e.lsq[4][0], e.lsq[4][1], e.lsq[6][0], e.lsq[6][1],
            e.lsq[9][0], e.lsq[9][1]);
    }
    u32 m = S->predict_n;
    Pad o = p;
    for (int i = 0; i < 8; i++)
        if ((m & 1) && e.rel[i] && age >= e.rel[i]) o.b[2 + i] = 0;
    if ((m & 2) && e.rs && age >= e.rs) memset(o.b + 14, 0, 4);
    if ((m & 4) && e.ls) {
        int b = pm_bucket(kPmAgeEdges, kPmAgeBuckets, age);
        memcpy(o.b + 10, e.lsq[b], 4);
    }
    return o;
}
// (S->mu held) the set for frame U as this peer knows it now: the confirmed one (true), else a prediction: each
// remote player's last known pad again (the host: a guest's newest received pad; a guest: the newest set's pads, its
// own published pad in its own slot) and the newest known mask
bool best(u32 u, SetRec& o) {
    o.u = u;
    if (S->role == R_HOST) {
        if (u <= S->last_final && S->sets[u % kRing].u == u) {
            o = S->sets[u % kRing];
            return true;
        }
        o.mask = host_mask(u);
        o.pads[0] = S->mine_u[u % kRing] == u ? S->mine[u % kRing] : S->local;
        for (int k = 1; k <= kMaxGuests; k++) {
            Peer* p = S->peers[k];
            o.pads[k] = kNeutral;
            if (!(o.mask & (1u << k)) || u < p->start + S->delay) continue;
            if (p->in_u[u % kRing] == u) o.pads[k] = p->in[u % kRing];
            else {
                u32 last = p->in_next - 1;
                if (p->in_next > p->start + S->delay && p->in_u[last % kRing] == last)
                    o.pads[k] = predict_k(k, last, p->in[last % kRing], u - last);
                spoil(u, k, o.pads[k]);
            }
        }
        return false;
    }
    if (S->sets[u % kRing].u == u) {
        o = S->sets[u % kRing];
        return true;
    }
    u32 b = S->set_next - 1;
    const SetRec& bs = S->sets[b % kRing];
    // (wnet3) a pad the host relayed for this frame (T_PART) is that player's; a missing one is predicted from the
    // newest pad known before the frame (a partial set's, a complete set's, else the newest complete set's)
    const PartRec& pu = S->part[u % kPlay];
    bool have_part = S->partial && pu.u == u;
    o.mask = have_part ? pu.mask : bs.u == b ? bs.mask : 1u | 1u << S->my_slot;
    for (int k = 0; k < 3; k++) {
        o.pads[k] = kNeutral;
        if (k == S->my_slot || !(o.mask >> k & 1)) continue;
        if (have_part && (pu.known >> k & 1)) {
            o.pads[k] = pu.pads[k];
            continue;
        }
        bool found = false;
        for (u32 v = u - 1; S->partial && v > b && u - v < kPlay; v--) {
            const SetRec& sv = S->sets[v % kRing];
            const PartRec& pv = S->part[v % kPlay];
            if (sv.u == v) {
                if (sv.mask >> k & 1) o.pads[k] = predict_k(k, v, sv.pads[k], u - v);
                found = true;
                break;
            }
            if (pv.u == v && (pv.known >> k & 1)) {
                o.pads[k] = predict_k(k, v, pv.pads[k], u - v);
                found = true;
                break;
            }
        }
        if (!found && bs.u == b && (bs.mask >> k & 1)) o.pads[k] = predict_k(k, b, bs.pads[k], u - b);
        spoil(u, k, o.pads[k]);
    }
    int m = S->my_slot;
    if (o.mask >> m & 1)
        o.pads[m] = u < S->guest_start + S->delay || S->mine_u[u % kRing] != u ? kNeutral : S->mine[u % kRing];
    return false;
}
bool same_set(const SetRec& a, const SetRec& b) {
    return a.mask == b.mask && !memcmp(a.pads, b.pads, sizeof a.pads);
}
// the frames from the oldest not settled on that are played with their confirmed set
void advance_settled() {
    while (S->settled < S->f_now) {
        u32 u = S->settled + 1;
        SetRec b;
        const SetRec& p = S->played[u % kPlay];
        if (p.u != u || !best(u, b) || !same_set(b, p)) break;
        S->settled = u;
    }
}
// the first frame played with another set than this peer would play it with now (0: none)
u32 first_wrong() {
    for (u32 u = S->settled + 1; u <= S->f_now; u++) {
        SetRec b;
        best(u, b);
        const SetRec& p = S->played[u % kPlay];
        if (p.u != u || !same_set(b, p)) return u;
    }
    return 0;
}
// the frame advantage over the slowest remote (GGPO's): (our lead over what it last said - its lead over us) / 2,
// which the latency cancels out of; -1e9 when no remote has said
double advantage() {
    double worst = -1e9;
    for (int k = 0; k <= kMaxGuests; k++) {
        Peer* p = S->peers[k];
        if (!p || !p->synced || p->left || p->st == P_GONE) continue;
        if (S->role == R_HOST && p->st != P_SESSION) continue;
        // (wroll4) a T_SYNC older than 100 ms (a dead link: they come every 15 ms) counts the remote on at 30 frames a
        // second from then: both games still play, and throttling against a stale frame halved this one's speed for
        // the whole outage. A frozen game's network thread still sends them (HULK_COOP_FREEZE), so it is not counted on
        double stale = S->sync_extrapolate ? std::max(0.0, now_ms() - p->sync_at - 100.0) * 0.03 : 0.0;
        double d = ((double)(int32_t)(S->f_now - p->sync_frame) - stale - (double)p->sync_adv) / 2;
        worst = std::max(worst, d);
    }
    return worst;
}
void log_stats(bool force) {
    double now = now_ms();
    if (!force && now - S->last_stats < 10000) return;
    S->last_stats = now;
    const uint64_t* h = S->depth_hist;
    SAY("rollback stats: %llu frame ends, %llu frames predicted (%llu spoilt), %llu rollbacks (depth 1:%llu 2:%llu 3-4:%llu "
        "5-8:%llu 9-16:%llu 17-32:%llu 33-64:%llu 65-128:%llu 129+:%llu; deepest %u), %llu stalls (%.0f ms), %llu throttle "
        "waits (%.0f ms); settled %u of %u; %llu pads from partial sets; window %u, predict %d:%u, blackout drops %llu",
        (unsigned long long)S->n_frames, (unsigned long long)S->n_predicted, (unsigned long long)S->n_mispredict,
        (unsigned long long)S->n_rollbacks, (unsigned long long)h[0], (unsigned long long)h[1], (unsigned long long)h[2],
        (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)h[5], (unsigned long long)h[6],
        (unsigned long long)h[7], (unsigned long long)h[8], S->deepest,
        (unsigned long long)S->n_stalls, S->stall_ms, (unsigned long long)S->n_throttles, S->throttle_ms, S->settled,
        S->f_now, (unsigned long long)S->n_part_pads, S->window, S->predict, S->predict_n,
        (unsigned long long)S->shim.bo_drops);
}
bool any_guest() {
    for (int k = 1; k <= kMaxGuests; k++)
        if (S->peers[k] && (S->peers[k]->st == P_SESSION || S->peers[k]->st == P_SENDING) && !S->peers[k]->left)
            return true;
    return false;
}
bool host_joining() {
    if (S->role != R_HOST) return false;
    for (int k = 1; k <= kMaxGuests; k++)
        if (S->peers[k] && (S->peers[k]->st == P_WANT_JOIN || S->peers[k]->st == P_PREPARING)) return true;
    return false;
}

// The frame end of frame F (net_step): the set for frame F+1 into OUT (1), a rollback (3: INFO[1] the first frame
// played wrong), or no session (0). INFO[0]: the newest settled frame. HOW: 1 the frame may be predicted (gameplay),
// 2 resimulating (a frame before the frontier: the set as known now, never waited for).
int step(u32 f, u32 how, SetRec& o, u32* info) {
    std::unique_lock<std::mutex> lk(S->mu);
    if (!S->session) return 0;
    struct StepGuard {
        StepGuard() { S->in_step = true, S->last_step_at = now_ms(); }
        ~StepGuard() { S->in_step = false, S->last_step_at = now_ms(); }
    } guard_;
    drain();
    S->n_frames++;
    if ((how & 2) || f < S->f_now) {
        host_confirm(confirm_limit());
        best(f + 1, o);
        S->played[(f + 1) % kPlay] = o;
        info[0] = S->settled;
        return 1;
    }
    bool may = (how & 1) && S->rollback && !host_joining();
    publish_mine(f + 1, may ? S->local_delay : S->delay);
    Peer* h = S->role == R_GUEST ? S->peers[0] : nullptr;
    if (h) send_inputs(h, true);
    // the frame advantage: a peer that runs ahead waits for the slowest remote (at most a frame's time a frame)
    double adv = advantage();
    if (adv > -1e8) S->adv_avg = S->adv_avg * 0.9 + adv * 0.1;
    if (may && S->adv_avg > 1.0) {
        static const int cap = env_int("HULK_COOP_THROTTLE_MS", 34);
        double t0 = now_ms();
        S->n_throttles++;
        while (advantage() > 1.0 && now_ms() - t0 < cap) {
            S->cv.wait_for(lk, std::chrono::milliseconds(1));
            drain();
        }
        S->throttle_ms += now_ms() - t0;
        S->adv_avg = std::min(S->adv_avg, 1.0);
    }
    double t0 = now_ms();
    bool stalled = false;
    while (true) {
        if (S->role == R_HOST) host_confirm(f + 1);
        else if (S->resyncing && h && h->st != P_GONE) {
            // (wguest2) this game stops following the session; the host's fresh snapshot is on its way over the same
            // connection (net_frame asks the module to restore it when it has arrived)
            SAY("resync: playing on alone from frame %u until the host's game arrives", f + 1);
            log_stats(true);
            S->session = false, S->resyncing = false, S->resynced_pending = true;
            S->status = ST_JOINING;
            S->join_started = now_ms();
            S->set_next = S->mine_acked = S->mine_last = 0;
            for (u32 i = 0; i < kRing; i++) S->mine_u[i] = S->hash_u[i] = ~0u, S->sets[i].u = ~0u;
            for (u32 i = 0; i < kPlay; i++) S->played[i].u = ~0u, S->part[i].u = ~0u;
            S->f_now = S->settled = 0;
            S->adv_avg = 0;
            return 0;
        }
        else if (!h || h->st == P_GONE || S->desync) {
            SAY("the host has gone: playing on alone from frame %u (nothing this game saves is kept)", f + 1);
            if (!S->desync) hulk_status_notice("Host left - playing on alone", 10000);
            report_leave("the host left the session");
            log_stats(true);
            S->session = false;
            S->status = ST_FAILED;
            S->why = S->desync ? "the games went out of step" : !S->drop_why.empty() ? S->drop_why : "the host has left";
            return 0;
        }
        advance_settled();
        u32 g = first_wrong();
        if (g) {
            u32 d = S->f_now - g + 1;
            S->n_rollbacks++;
            S->depth_hist[d <= 1 ? 0 : d <= 2 ? 1 : d <= 4 ? 2 : d <= 8 ? 3 : d <= 16 ? 4 : d <= 32 ? 5 : d <= 64 ? 6
                          : d <= 128 ? 7 : 8]++;
            if (d > S->deepest) S->deepest = d;
            LOG(2, "frame %u: frame %u was played with another set: rolling back %u frames", f, g, d);
            info[0] = S->settled;
            info[1] = g;
            return 3;
        }
        bool conf = best(f + 1, o);
        if (S->role == R_HOST && !conf && !any_guest() && o.mask == 1) {
            SAY("every guest has left: playing on alone from frame %u", f + 1);
            report_leave("every guest left the session");
            log_stats(true);
            S->session = false;
            return 0;
        }
        if (conf || (may && f + 1 - confirmed_through() <= S->window)) {
            if (!conf) {
                S->n_predicted++;
                if (S->mispredict && (f + 1) % S->mispredict == 0) S->n_mispredict++;
            }
            S->played[(f + 1) % kPlay] = o;
            S->f_now = f + 1;
            advance_settled();
            info[0] = S->settled;
            double waited = now_ms() - t0;
            if (stalled) S->n_stalls++, S->stall_ms += waited;
            if (waited > 50) LOG(1, "frame %u waited %.0f ms for %s", f + 1, waited, conf ? "its set" : "the window");
            log_stats(false);
            return 1;
        }
        stalled = true;
        static const double stall_ms = (double)env_int("HULK_COOP_STALL_MS", 15000);
        if (now_ms() - t0 > stall_ms) {          // (wlife1) a peer that answers pings but plays no frames: drop it
            if (h) {
                SAY("the host sent no set for %.0f ms: leaving the session", now_ms() - t0);
                S->drop_why = "the host's game stopped responding";
                report_auto("stall", "stall watchdog: the host sent no set");
                raw_send(h, pkt(T_BYE));
                h->st = P_GONE;
            } else {
                for (int k = 1; k <= kMaxGuests; k++) {
                    Peer* p = S->peers[k];
                    if (!p || p->left || p->st != P_SESSION || !p->start) continue;
                    u32 u = S->last_final + 1;
                    if (u >= p->start + S->delay && p->in_u[u % kRing] != u) {
                        SAY("slot %d sent no pad for %.0f ms (its game is frozen?): it is dropped", k, now_ms() - t0);
                        raw_send(p, pkt(T_BYE));
                        p->st = P_GONE;
                    }
                }
            }
            t0 = now_ms();
            continue;
        }
        S->cv.wait_for(lk, std::chrono::milliseconds(2));
        drain();
        if (h && now_ms() - t0 > 200) send_inputs(h, false);
    }
}

}  // namespace

// ------------------------------------------------------------------------------------------------ the lobby, for others
// (wplay1) the play data uploader (run/app/playdata.cpp) talks to the same lobby: co-op's address and app key
// (net_config: HULK_NET_WORKER / HULK_NET_KEY, coop.txt, else compiled in), requests signed as co-op's
namespace coopnet {
bool lobby_config(std::string& url, std::vector<uint8_t>& key) {
    net_config(url, key);
    return !url.empty();
}
HttpReply lobby_request(const std::string& url, const std::vector<uint8_t>& key, const char* method,
                        const std::string& path, const std::string& body, int timeout_ms) {
    return signed_http(url, key, method, path, body, "", timeout_ms);
}
std::string app_dir() {
    const char* a = getenv("HULK_APP_DIR");
    return a && *a ? a : hulk_app_default_dir();
}
bool playdata_default() { return HULK_PLAYDATA_DEFAULT != 0; }
}  // namespace coopnet

// ------------------------------------------------------------------------------------------------ the imports
// (netplay.c's coop_set: mask, flags, hash_every, spare (u32 each), then 3 x 20 bytes of pads)
// (wguest2) the status overlay's persistent messages: "Waiting for host" (a guest outside gameplay for 1.5 s) and the leash
static uint32_t g_note_wait, g_note_leash;
static void note_flags() {
    static uint32_t last = ~0u;
    uint32_t f = (g_note_wait ? 1u : 0u) | (g_note_leash ? 2u : 0u);
    if (f != last) last = f, hulk_status_flags(f);
}
static u32 net_frame(u32 local18, u32 update, int* leave) {
    init_once();
    std::lock_guard<std::mutex> lk(S->mu);
    if (!S->started) return 0;
    memcpy(S->local.b, M(local18), 18);
    {   // (wguest2) the module's notes of this frame (bytes 18..29: flags, health, maximum): picture only, a guest's own panel
        u32 w;
        float hp, mx;
        memcpy(&w, M(local18) + 18, 4), memcpy(&hp, M(local18) + 22, 4), memcpy(&mx, M(local18) + 26, 4);
        bool on = S->role == R_GUEST && S->session;
        hulk_status_vitals(on ? (w & 3u) : 0u, hp, mx);
        g_note_leash = on && (w & 4u);
        note_flags();
    }
    // (wcoopmenu1) a guest's own START opens its co-op menu (coopmenu.cpp), which holds this pad neutral while it is
    // open; Leave Game is the Online Co-op row's Off (below, once the lock is free)
    char typed[16] = "";                    // (the room as the menus show it, "ABC-DEFG"; how many play: the newest set's mask)
    int players = 0;
    if (S->role == R_GUEST && S->session) {
        char d[ROOM_DIGITS_LEN + 1];
        if (S->code.size() == ROOM_DIGITS_LEN && room_code_typed(S->code.c_str(), d)) {
            memmove(d + 4, d + 3, strlen(d + 3) + 1);
            d[3] = '-';
            snprintf(typed, sizeof typed, "%s", d);
        }
        const SetRec& cur = S->played[S->f_now % kPlay];
        for (int k = 0; k < 3; k++) players += cur.u == S->f_now && (cur.mask >> k & 1);
    }
    *leave = hulk_coopmenu_pad(S->local.b, S->role == R_GUEST && S->session && !S->stopping, typed, players);
    // (wroll3) a later guest's snapshot holds only settled frames: until every frame played is confirmed, none is
    // predicted (host_joining) and the join waits
    // (wdesync1, tests: HULK_COOP_JOIN_AT=F holds a join until frame F, so a test joins at a chosen frame whatever
    // the host's speed; the queue hosts otherwise join wherever their timing puts it)
    static const u32 join_at = (u32)std::max(env_int("HULK_COOP_JOIN_AT", 0), 0);
    if (S->role == R_HOST && !S->join_prepared && update >= join_at && (!S->session || S->settled >= update)) {
        for (int k = 1; k <= kMaxGuests; k++) {
            Peer* p = S->peers[k];
            if (p && p->st == P_WANT_JOIN && (p->rtt > 0 || now_ms() - p->hello_at > 2000)) {   // (the delay needs a round trip)
                p->st = P_PREPARING;
                S->join_prepared = true;
                S->join_slot = k;
                return 1;
            }
        }
    }
    if (S->role == R_GUEST && S->guest_ready_restore && !S->guest_restored) return 2;
    return 0;
}

u32 w2c_hulk_net_frame(struct w2c_hulk*, u32 local18, u32 update) {
    // (wlife1, tests) HULK_COOP_HANG=FRAME:MS: a guest's game hangs for MS at frame FRAME while it is in a session
    // (the pump thread keeps answering pings, as for a game stuck in a loop): the watchdogs must end it
    static const char* hang = getenv("HULK_COOP_HANG");
    if (hang && S && S->role == R_GUEST && S->session && update == (u32)atoi(hang)) {
        const char* c = strchr(hang, ':');
        SAY("test: this guest's game hangs at frame %u (HULK_COOP_HANG)", update);
        std::this_thread::sleep_for(std::chrono::milliseconds(c ? atoi(c + 1) : 60000));
    }
    int leave = 0;
    u32 r = net_frame(local18, update, &leave);
    if (leave) {
        SAY("the guest's menu: Leave Game");
        stop();
        return 4;               // (the module goes back to its own state: gfx/netplay.c's command 4)
    }
    return r;
}

u32 w2c_hulk_net_host_snap(struct w2c_hulk*, u32 path, u32 cap) {
    std::lock_guard<std::mutex> lk(S->mu);
    std::string p = S->dir + "/host-join.snap";
    if (p.size() + 1 > cap || !S->peers[S->join_slot]) return 0;
    memcpy(M(path), p.c_str(), p.size() + 1);
    return (u32)S->join_slot;       // (the joining guest's slot: the module's first set names it)
}

void w2c_hulk_net_host_ready(struct w2c_hulk*, u32 ok, u32 next_update, u32 settings, u32 pad18) {
    std::string snap, set = (const char*)M(settings);
    Peer* p;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        S->join_prepared = false;
        S->settings_json = set;               // (wlog1: the session's settings, for a report)
        p = S->peers[S->join_slot];
        if (!ok || !p || p->st != P_PREPARING) {
            if (p) p->st = P_GONE;
            return;
        }
        u32 start = next_update;
        if (!S->session) {                        // the first guest: a new session from frame F+1, whose set is
            int d = env_int("HULK_COOP_DELAY", 0);  // the pads in effect now (the module made it its first)
            if (d <= 0) d = p->rtt > 0 ? (int)(p->rtt / 16.7) + 2 : 3;    // (frames: up to 60 a second)
            S->delay = (u32)std::min(std::max(d, 2), 12);
            S->session = true, S->drop_why.clear(), S->last_step_at = now_ms();
            S->reported = false;
            memcpy(S->local.b, M(pad18), 18);
            for (u32 v = next_update; v < next_update + S->delay; v++) {
                S->mine[v % kRing] = S->local;
                S->mine_u[v % kRing] = v;
            }
            S->mine_last = next_update + S->delay - 1;
            SetRec& s0 = S->sets[start % kRing];
            s0.u = start;
            s0.mask = 1u | 1u << S->join_slot;
            s0.pads[0] = S->local;
            s0.pads[1] = s0.pads[2] = kNeutral;
            S->last_final = start;
            S->played[start % kPlay] = s0;          // (wroll3: the session's first frame, played and settled)
            S->f_now = S->settled = start;
            S->adv_avg = 0;
            if (S->rollback)
                SAY("a session from frame %u: rollback (input delay %u, window %u; %u frames ahead in menus and loads; "
                    "rtt %.0f ms)", start, S->local_delay, S->window, S->delay, p->rtt);
            else SAY("a session from frame %u: %u frames of input delay (rtt %.0f ms)", start, S->delay, p->rtt);
        } else {
            start = S->last_final + 1;            // (a later guest: from the first set not yet made)
        }
        next_update = start;
        p->left = false;                          // (wguest2: a resynced guest joins again)
        p->start = start;
        p->in_next = start + S->delay;
        p->set_next = start;
        snap = S->dir + "/host-join.snap";
    }
    std::vector<uint8_t> pkg;
    bool made = make_package(snap, next_update, set, pkg);   // (the files are read without the lock)
    std::lock_guard<std::mutex> lk(S->mu);
    if (!made) {
        p->st = P_GONE;
        return;
    }
    Transfer& x = p->xfer;
    x = Transfer();
    static u32 ids = 0x1000;
    x.id = ++ids;
    x.total = (u32)pkg.size();
    x.nchunks = (u32)((pkg.size() + kChunk - 1) / kChunk);
    x.data = std::move(pkg);
    x.acked.assign(x.nchunks, 0);
    x.sent_at.assign(x.nchunks, 0);
    x.started = now_ms();
    // (wnet3) the slow start's first rate: 16 chunks a round trip, 1 MB/s at least (wcoop3b's start), 8 MB/s at most
    x.rate = x.rate0 = std::min(std::max(16.0 * kChunk / (p->rtt > 0 ? p->rtt : 100.0), 1000.0), 8000.0);
    p->st = P_SENDING;
    SAY("player %d joins at frame %u", p->slot + 1, next_update);
}

u32 w2c_hulk_net_guest_snap(struct w2c_hulk*, u32 path, u32 cap, u32 save, u32 cap2, u32 settings, u32 cap3) {
    std::lock_guard<std::mutex> lk(S->mu);
    if (S->guest_snap.size() + 1 > cap || S->guest_save.size() + 1 > cap2 || S->guest_settings.size() + 1 > cap3) return 0;
    memcpy(M(path), S->guest_snap.c_str(), S->guest_snap.size() + 1);
    memcpy(M(save), S->guest_save.c_str(), S->guest_save.size() + 1);
    memcpy(M(settings), S->guest_settings.c_str(), S->guest_settings.size() + 1);
    if (S->guest_weather) hulk_app_weather_session_seed(S->guest_weather_seed);   // (wweather2: picture only)
    return (u32)S->my_slot;     // (the guest's Hulk: its local view)
}

void w2c_hulk_net_guest_ready(struct w2c_hulk*, u32 ok, u32 next_update) {
    std::lock_guard<std::mutex> lk(S->mu);
    S->guest_restored = true;
    if (!ok || next_update > S->guest_start) {
        SAY("the host's game did not restore (frame %u, start %u): leaving", next_update, S->guest_start);
        if (S->peers[0]) S->peers[0]->st = P_GONE;
        return;
    }
    S->session = true, S->drop_why.clear(), S->last_step_at = now_ms();
    S->reported = false;
    S->status = ST_IN;
    S->mine_acked = S->guest_start + S->delay;
    S->mine_last = S->guest_start + S->delay - 1;
    S->set_next = next_update + 1;              // (frame F+1's set is in the restored state; the first asked is F+2)
    S->f_now = S->settled = next_update;        // (wroll3: net_seed gives the restored set)
    S->adv_avg = 0;
    if (S->rollback)
        SAY("in the host's game from frame %u (rollback: input delay %u, window %u; %u frames ahead in menus)",
            S->guest_start, S->local_delay, S->window, S->delay);
    else SAY("in the host's game from frame %u (input delay %u frames)", S->guest_start, S->delay);
    remove_tree(S->guest_snap);
    if (S->resynced_pending) {
        S->resynced_pending = false;
        S->n_resyncs++;
        SAY("resynced: the host's game restored, from frame %u", S->guest_start);
        hulk_status_notice("Back in sync", 4000);
    }
}

// the frame end's set (gfx/netplay.c ff_coop_frame_end; wroll3): the set for frame FRAME+1 into OUT (1), a rollback
// (3), or no session (0); INFO: the newest settled frame, the first frame played wrong
u32 w2c_hulk_net_step(struct w2c_hulk*, u32 frame, u32 how, u32 out, u32 info) {
    init_once();
    if (!S->started) return 0;
    {   // (wmatrix1, tests) HULK_COOP_FREEZE=FRAME:MS: the game thread hangs once, as a peer's machine does (the pump
        // thread keeps answering pings), so the other peers' stall watchdogs and prediction see it
        static const char* fz = getenv("HULK_COOP_FREEZE");
        static bool frozen = !(fz && *fz);
        if (!frozen && S->session) {
            u32 at = (u32)strtoul(fz, nullptr, 10);
            const char* c = strchr(fz, ':');
            if (frame >= at) {
                frozen = true;
                SAY("freeze: this game's thread sleeps %d ms at frame %u", c ? atoi(c + 1) : 1000, frame);
                std::this_thread::sleep_for(std::chrono::milliseconds(c ? atoi(c + 1) : 1000));
            }
        }
    }
    SetRec s;
    u32 inf[2] = {0, 0};
    if (!(how & 2)) {      // (wguest2) "Waiting for host": a guest in a menu, a load or a mission's end follows the host's pad
        bool guest;
        {
            std::lock_guard<std::mutex> lk(S->mu);
            guest = S->role == R_GUEST && S->session;
            S->menu_frames = guest && !(how & 1) ? S->menu_frames + 1 : 0;
            g_note_wait = guest && S->menu_frames >= 90;
            if (!guest) g_note_leash = 0;
        }
        note_flags();
    }
    int r = step(frame, how, s, inf);
    memcpy(M(info), inf, 8);
    if (r != 1) return (u32)r;
    uint8_t* o = M(out);
    u32 mask = s.mask, flags, every;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        flags = S->flags, every = S->hash_every;
    }
    memcpy(o, &mask, 4);
    memcpy(o + 4, &flags, 4);
    memcpy(o + 8, &every, 4);
    memset(o + 12, 0, 4);
    for (int k = 0; k < 3; k++) {
        memcpy(o + 16 + 20 * k, s.pads[k].b, 18);
        memset(o + 16 + 20 * k + 18, 0, 2);
    }
    return 1;
}
// the set a restored state holds for frame U (the guest's join: the host's set for the frame after its snapshot)
void w2c_hulk_net_seed(struct w2c_hulk*, u32 u, u32 set) {
    std::lock_guard<std::mutex> lk(S->mu);
    if (!S->session) return;
    const uint8_t* q = M(set);
    SetRec s;
    s.u = u;
    memcpy(&s.mask, q, 4);
    for (int k = 0; k < 3; k++) memcpy(s.pads[k].b, q + 16 + 20 * k, 18);
    S->played[u % kPlay] = s;
    if (S->sets[u % kRing].u != u) S->sets[u % kRing] = s;
    S->f_now = S->settled = u;
}

void w2c_hulk_net_hash(struct w2c_hulk*, u32 update, u64 hash) {
    std::lock_guard<std::mutex> lk(S->mu);
    S->hashes[update % kRing] = hash;
    S->hash_u[update % kRing] = update;
    LOG(2, "frame %u state hash %016llx", update, (unsigned long long)hash);
    hash_note(update, hash);
    if (S->role == R_HOST)
        for (int k = 1; k <= kMaxGuests; k++) {
            Peer* p = S->peers[k];
            if (p && p->ghash_u[update % kGhash] == update) {
                p->ghash_u[update % kGhash] = ~0u;
                compare_hash(p, update, p->ghash[update % kGhash]);
            }
        }
    if (S->role == R_GUEST && S->peers[0]) {
        auto r = pkt(T_HASH);
        put32(r, update);
        put64(r, hash);
        send_pkt(S->peers[0], r);
    }
}

// (wjoin5, S->mu held) someone else is in this peer's game or room: a session runs, a guest is connected, being sent
// the game or playing and not gone (a connecting one is not yet anyone), or (a guest) it is in the host's game
static bool has_partners() {
    if (S->role == R_GUEST) return S->session;
    if (S->role != R_HOST) return false;
    if (S->session || S->join_prepared) return true;
    for (int k = 1; k <= kMaxGuests; k++)
        if (S->peers[k] && S->peers[k]->st != P_GONE && S->peers[k]->st != P_CONNECTING && !S->peers[k]->left)
            return true;                    // (a guest that said goodbye is gone, whatever its state still says)
    return false;
}

// the menu's Online Co-op row (gfx/netplay.c): 0 off, 1 host a game, 2 join CODE. A peer of a session gets the host's
// presses too (its menus follow pad 0): a guest ignores "host" and "join" while it is in a game, and "off" leaves.
void w2c_hulk_net_menu(struct w2c_hulk*, u32 what, u32 code) {
    if (what == 9) {          // (wmatrix1) the game's boot config, before any hello (no init: a test's room starts lazily)
        std::string cfg = code ? (const char*)M(code) : "";
        std::lock_guard<std::mutex> lk(g_cfg_mu);
        g_cfg_s = cfg;
        return;
    }
    init_once();
    std::string c = code ? (const char*)M(code) : "";
    bool busy, partners;
    Role role;
    {
        std::lock_guard<std::mutex> lk(S->mu);
        busy = S->role != R_NONE && S->status != ST_FAILED;
        partners = has_partners();
        role = S->role;
    }
    if (what >= 10) {           // (wlog1) 10: send a report now, 11 / 12: Share Co-op Reports off / on
        if (what == 10) report_manual();
        else {
            std::lock_guard<std::mutex> lk(S->mu);
            S->share = what == 12;
        }
        return;
    }
    if (what == 0) {
        bool pending;
        {
            std::lock_guard<std::mutex> lk(S->mu);
            pending = S->pend_what != 0;
            S->pend_what = 0;
            if (pending && S->role == R_NONE) S->status = ST_IDLE;
        }
        if (pending) SAY("co-op off: the attempt waiting to start is dropped");
        stop();
        return;
    }
    if (busy && what == 2 && !partners) {
        // (wjoin5) a join typed while this peer hosts a room nobody is in (or is still making one), or while another
        // join is under way: that room ends (or that join stops) and the typed room is joined, as Off then Join would
        SAY("co-op: %s to join %s", role == R_HOST ? "closing this game's empty room" : "dropping the join under way",
            c.c_str());
        stop();
        busy = false;
    }
    if (busy) SAY("co-op: already %s", S->role == R_HOST ? "hosting" : "joining or in a game");
    else if (!S->signal_done) {
        // (wjoin5) the last attempt's thread is still on its way out (a lobby request, its 150 ms sleep): begin() would
        // refuse, leaving the menu saying "Joining..." with nothing under way; start once it has ended
        std::lock_guard<std::mutex> lk(S->mu);
        S->pend_what = (int)what;
        S->pend_code = c;
        S->status = what == 1 ? ST_WORKING : ST_JOINING;      // (the code shown is pend_code: the old thread's
        S->why.clear();                                         // requests still name S->code)
        SAY("co-op: %s once the last attempt has ended", what == 1 ? "hosting" : "joining");
    } else begin(what == 1 ? R_HOST : R_GUEST, c);
}

// the status line: kind (ST_*), and into BUF the room's code or why it failed
u32 w2c_hulk_net_status(struct w2c_hulk*, u32 buf, u32 cap) {
    init_once();
    {   // (wjoin5) a menu choice that waited for the last attempt's thread (the module asks for the status every frame)
        int pw = 0;
        std::string pc;
        {
            std::lock_guard<std::mutex> lk(S->mu);
            if (S->pend_what && S->signal_done) pw = S->pend_what, pc = S->pend_code, S->pend_what = 0;
        }
        if (pw) {
            SAY("co-op: the last attempt has ended: %s now", pw == 1 ? "hosting" : "joining");
            if (!begin(pw == 1 ? R_HOST : R_GUEST, pc)) {
                std::lock_guard<std::mutex> lk(S->mu);
                if (S->role == R_NONE && S->status != ST_FAILED) S->status = ST_IDLE;
            }
        }
    }
    std::lock_guard<std::mutex> lk(S->mu);
    static const std::string none;
    // (wlog1) idle: only the report's note (S->code may be stale), for a minute
    const std::string& t = S->status == ST_FAILED ? S->why
                           : S->status == ST_IDLE ? (now_ms() < S->report_until ? S->report_note : none)
                           : S->pend_what == 2 ? S->pend_code : S->code;
    if (cap) {
        size_t n = std::min<size_t>(t.size(), cap - 1);
        memcpy(M(buf), t.data(), n);
        M(buf)[n] = 0;
    }
    // (wshare1) bit 8: a lobby address is compiled in (netplay.local.json), so Share Co-op Reports defaults On
    // (wjoin5) bit 9: someone else is in this peer's game or room (has_partners): a typed join is refused, not taken
    return (u32)S->status | (HULK_NET_BAKED_LOBBY ? 0x100u : 0u) | (has_partners() ? 0x200u : 0u);
}

// the app quits (start.cpp hulk_app_quit): the guests get the last sets, everyone a goodbye; a guest's folder goes
extern "C" void hulk_coop_quit(void) {
    if (!S || !S->started) return;
    LOG(1, "the app quits (role %d)", (int)S->role);
    {
        std::unique_lock<std::mutex> lk(S->mu);
        double until = now_ms() + 1500;
        while (S->role == R_HOST && now_ms() < until) {          // the sets the guests still lack
            bool behind = false;
            for (int k = 1; k <= kMaxGuests; k++) {
                Peer* p = S->peers[k];
                if (p && p->st == P_SESSION && !p->left && p->set_next <= S->last_final) behind = true;
            }
            if (!behind) break;
            S->cv.wait_for(lk, std::chrono::milliseconds(5));
        }
        for (int k = 0; k <= kMaxGuests; k++)
            if (S->peers[k]) raw_send(S->peers[k], pkt(T_BYE));
        if (S->hashes_ok || S->desync)
            SAY("%u state hash checks agreed%s", S->hashes_ok, S->desync ? "; a DESYNC was seen" : "");
        if (S->n_frames) log_stats(true);
        S->quitting = true;
    }
    if (S->role == R_HOST && !S->code.empty() && !S->token.empty())
        api("DELETE", room_path(), "", S->token, 2000);
    else if (S->role == R_GUEST && !S->code.empty() && !S->token.empty())
        api("POST", room_path("/leave"), "{}", S->token, 2000);
    if (!S->dir.empty()) remove_tree(S->dir);
    if (S->pump_thread.joinable()) S->pump_thread.join();
    if (S->signal_thread.joinable()) S->signal_thread.detach();
}
