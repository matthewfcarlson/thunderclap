// Play data, the runner's side (wplay1; docs/multiplayer.md 18.4). The module's gfx/playdata.c hands over a record a
// frame of this player's own play (the `play_data` import); this packs them into chunks, keeps a bounded queue of chunk
// files in <app dir>/playdata/queue and uploads them to the lobby Worker (POST /playdata, signed with the app key like
// every lobby request) from a thread of its own: the game thread only appends a record under a lock.
//
// A chunk ends at a save (the game opened a save game), when it holds kChunkMax records (5 minutes of 30 Hz play), and
// when the app quits (written to the queue only; it goes up at the next launch). A chunk file:
//   0  "HPD1"            4  u16 header bytes (96)   6  u16 chunk format (1)
//   8  install id (8 random bytes, made when first needed; Share Play Data Off forgets it, On later makes a new one)
//  16  session id (8 random bytes a launch)         24 u32 chunk number in the session
//  28  u32 records       32 u32 the first record's frame   36 u32 the packed columns' bytes (before zstd)
//  40  u16 fields a record   42 u8 flags (bit 0: HULK_PLAYDATA=1, a test or replay)   43 u8 platform (0 macOS, 1 Linux,
//      2 Android, 3 other)   44 u8 arch (0 arm64, 1 x86_64, 2 other)   45 u8 why it ended (1 save, 2 full, 3 quit)
//  46  u16 record version (gfx/playdata.c PD_VERSION)   48 u64 the fields predicted from two records (bit f)
//  56  the build id (40 bytes, NUL padded)   96  zstd frame of the columns: field by field, each record's value less its
//      prediction (the field's previous value, or for the bits set at 48 the line through the previous two; 0 before
//      the first), zigzagged, as LEB128 varints. tools/play_data.py reads it.
// Nothing here identifies the player: no names, paths, addresses, room codes or clock times (the Worker keeps the day
// a chunk arrived); the install id is random and goes with the row.
//
// Uploads: only with a lobby configured and the row On; never from a test (HULK_PLAYDATA=1) unless HULK_PLAYDATA_UPLOAD=1.
// The queue keeps at most kQueueFiles files and kQueueBytes bytes, dropping the oldest. A refused chunk (400/413) is
// dropped; a rate or daily limit, a server without the store (503) or no answer waits and tries again later.
// Knobs: HULK_PLAYDATA=1 (record in any run; the module's), HULK_PLAYDATA_DIR=DIR (the folder; tests),
// HULK_PLAYDATA_UPLOAD=0|1 (a scripted run, HULK_INPUT, HULK_NO_UI, HULK_BOT ..., never records or sends without HULK_PLAYDATA=1), HULK_PLAYDATA_CHUNK=N (records a chunk, tests), HULK_PLAYDATA_LOG=1.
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
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "game.h"
#include "netplay_net.h"

#if __has_include("hulk_build_id.h")
#include "hulk_build_id.h"
#endif
#ifndef HULK_BUILD_ID
#define HULK_BUILD_ID "unknown"
#endif

using namespace coopnet;
extern "C" uint8_t* hulk_run_memory(void);    // run/native.c

namespace {

constexpr uint32_t kChunkMaxDefault = 9000;          // 5 minutes of 30 Hz play
constexpr uint32_t kChunkMin = 300;                  // a save sooner than 10 s into a chunk leaves it open
constexpr uint32_t kChunkMinQuit = 30;
constexpr size_t kQueueFiles = 64, kQueueBytes = 24u << 20;
constexpr size_t kUploadMax = 600u << 10;            // (the Worker takes bodies up to 1 MB of base64)
constexpr uint32_t kMaxFields = 256;
constexpr uint64_t kOrder2 = 1ull << 0 | 1ull << 9 | 1ull << 10 | 1ull << 11;   // frame and place: a line
constexpr int kZstdLevel = 12;

struct Raw {                                         // a chunk's records, still to be packed
    std::vector<int32_t> rec;
    uint32_t nf = 0, ver = 0, seq = 0, reason = 0;
};

struct PD {
    std::mutex mu;
    std::condition_variable cv;
    bool inited = false, forced = false, scripted = false, row = false, upload = false, quitting = false;
    int log = 0;
    std::string dir;                                 // <app dir>/playdata or HULK_PLAYDATA_DIR
    uint8_t session[8] = {};
    uint32_t seq = 0, chunk_max = kChunkMaxDefault;
    Raw cur;
    std::deque<Raw> pending;
    std::thread th;
    double wait_until = 0;                           // (uploads) no try before this
    double backoff = 0;
} *P;

int env_int(const char* n, int d) {
    const char* e = getenv(n);
    return e && *e ? atoi(e) : d;
}
#define PLOG(lvl, ...)                                                        \
    do {                                                                      \
        if (P->log >= (lvl)) {                                                \
            char l_[400];                                                     \
            int n_ = snprintf(l_, sizeof l_ - 1, "hulk-app: play data: " __VA_ARGS__);   \
            n_ = n_ < 0 ? 0 : n_ > (int)sizeof l_ - 2 ? (int)sizeof l_ - 2 : n_; \
            l_[n_] = '\n';                                                    \
            fwrite(l_, 1, n_ + 1, stderr);                                    \
        }                                                                     \
    } while (0)

void init_once() {
    if (P) return;
    P = new PD();
    P->forced = env_int("HULK_PLAYDATA", 0) == 1;
    // a scripted or test run is never a player's play, whatever its settings (queue builds can carry the maintainer's
    // lobby and default): nothing is recorded or sent unless HULK_PLAYDATA=1 asks
    for (const char* v : {"HULK_INPUT", "HULK_KEY_SCRIPT", "HULK_INPUT_SOURCE", "HULK_CKPT", "HULK_ROLLTEST", "HULK_NO_UI",
                          "HULK_BOT", "HULK_REPLAY", "HULK_COOP_HOST_INPUT"}) {
        const char* e = getenv(v);
        if (e && *e && strcmp(e, "0")) P->scripted = true;
    }
    P->log = env_int("HULK_PLAYDATA_LOG", P->forced ? 1 : 0);
    P->upload = !P->forced || env_int("HULK_PLAYDATA_UPLOAD", 0) == 1;
    P->chunk_max = (uint32_t)std::max(env_int("HULK_PLAYDATA_CHUNK", (int)kChunkMaxDefault), 30);
    const char* d = getenv("HULK_PLAYDATA_DIR");
    if (d && *d) P->dir = d;
    else if (P->forced) P->dir = temp_root() + "/hulk-playdata";    // (a test never writes the player's folder)
    else {
        std::string a = app_dir();
        P->dir = a.empty() ? "" : a + "/playdata";
    }
    std::vector<uint8_t> s = unhex(random_hex(8));
    memcpy(P->session, s.data(), std::min<size_t>(8, s.size()));
    P->row = P->forced;
}

std::string qdir() { return P->dir + "/queue"; }

// the install id: made when a chunk first needs one, forgotten when the row goes Off
bool install_id(uint8_t out[8]) {
    std::string f = P->dir + "/install.id";
    std::vector<uint8_t> b;
    if (read_file(f, b) && b.size() >= 16) {
        std::vector<uint8_t> id = unhex(std::string(b.begin(), b.begin() + 16));
        if (id.size() == 8) { memcpy(out, id.data(), 8); return true; }
    }
    std::string h = random_hex(8);
    if (!make_dirs(P->dir) || !write_file(f, (const uint8_t*)h.data(), h.size())) return false;
    std::vector<uint8_t> id = unhex(h);
    memcpy(out, id.data(), 8);
    return true;
}

void put16(std::vector<uint8_t>& v, uint32_t x) { v.push_back((uint8_t)x), v.push_back((uint8_t)(x >> 8)); }
void put32(std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i))); }
uint8_t platform_id() {
#if defined(__ANDROID__)
    return 2;
#elif defined(__APPLE__)
    return 0;
#elif defined(__linux__)
    return 1;
#else
    return 3;       // (Windows, wwin1; and any other)
#endif
}
uint8_t arch_id() {
#if defined(__aarch64__) || defined(__arm64__)
    return 0;
#elif defined(__x86_64__)
    return 1;
#else
    return 2;
#endif
}

// a chunk file's bytes (empty: nothing to keep)
std::vector<uint8_t> pack(const Raw& r) {
    std::vector<uint8_t> out;
    uint32_t n = r.nf ? (uint32_t)(r.rec.size() / r.nf) : 0;
    if (!n) return out;
    std::vector<uint8_t> cols;
    cols.reserve((size_t)n * r.nf * 2);
    for (uint32_t f = 0; f < r.nf; f++) {
        bool two = f < 64 && (kOrder2 >> f & 1);
        int64_t a = 0, b = 0;                        // the previous two values
        for (uint32_t i = 0; i < n; i++) {
            int64_t x = r.rec[(size_t)i * r.nf + f];
            int64_t pred = i == 0 ? 0 : (two && i >= 2) ? 2 * a - b : a;
            int64_t d = x - pred;
            uint64_t z = (uint64_t)((d << 1) ^ (d >> 63));
            while (z >= 0x80) cols.push_back((uint8_t)(z | 0x80)), z >>= 7;
            cols.push_back((uint8_t)z);
            b = a, a = x;
        }
    }
    std::vector<uint8_t> z;
    if (!zstd_pack(cols.data(), cols.size(), z, kZstdLevel, 0)) return out;
    uint8_t inst[8];
    if (!install_id(inst)) return out;
    out.insert(out.end(), {'H', 'P', 'D', '1'});
    put16(out, 96), put16(out, 1);
    out.insert(out.end(), inst, inst + 8);
    out.insert(out.end(), P->session, P->session + 8);
    put32(out, r.seq), put32(out, n), put32(out, (uint32_t)r.rec[0]), put32(out, (uint32_t)cols.size());
    put16(out, r.nf);
    out.push_back(P->forced ? 1 : 0), out.push_back(platform_id()), out.push_back(arch_id()), out.push_back((uint8_t)r.reason);
    put16(out, r.ver);
    put32(out, (uint32_t)kOrder2), put32(out, (uint32_t)(kOrder2 >> 32));
    char build[40] = {};
    const char* bid = HULK_BUILD_ID;
    for (int i = 0; i < 39 && bid[i]; i++) build[i] = (bid[i] >= 0x20 && bid[i] < 0x7f) ? bid[i] : '?';
    out.insert(out.end(), build, build + 40);
    out.insert(out.end(), z.begin(), z.end());
    return out;
}

// the queue's files, oldest first (names sort by time: <unix ms, 13 digits>-<session>-<seq>.hpd)
void queue_files(std::vector<std::string>& names) {
    names.clear();
    std::vector<std::string> all;
    list_files(qdir(), all);
    for (auto& f : all)
        if (f.size() > 4 && f.find('/') == std::string::npos && f.compare(f.size() - 4, 4, ".hpd") == 0) names.push_back(f);
    std::sort(names.begin(), names.end());
}
void bound_queue() {
    std::vector<std::string> names;
    queue_files(names);
    std::vector<size_t> sizes;
    size_t total = 0;
    for (auto& f : names) {
        std::vector<uint8_t> b;
        size_t sz = read_file(qdir() + "/" + f, b) ? b.size() : 0;
        sizes.push_back(sz), total += sz;
    }
    for (size_t i = 0; i < names.size() && (names.size() - i > kQueueFiles || total > kQueueBytes); i++) {
        unlink((qdir() + "/" + names[i]).c_str());
        total -= sizes[i];
        PLOG(1, "the queue is full: dropped the oldest chunk");
    }
}
void store(const Raw& r) {
    std::vector<uint8_t> b = pack(r);
    if (b.empty()) { PLOG(1, "chunk %u not kept (no folder, or packing failed)", r.seq); return; }
    char name[96];
    long long ms = (long long)time(nullptr) * 1000;   // (a file name's order only: the name never leaves the device)
    snprintf(name, sizeof name, "%013lld-%02x%02x%02x%02x-%06u.hpd", ms, P->session[0], P->session[1], P->session[2],
             P->session[3], r.seq);
    if (!make_dirs(qdir()) || !write_file(qdir() + "/" + name, b.data(), b.size())) {
        PLOG(1, "chunk %u not written", r.seq);
        return;
    }
    uint32_t n = (uint32_t)(r.rec.size() / r.nf);
    PLOG(1, "chunk %u: %u records, %zu bytes (%.1f bytes a record)", r.seq, n, b.size(), (double)b.size() / n);
    bound_queue();
}

std::string b64(const std::vector<uint8_t>& v) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((v.size() + 2) / 3 * 4);
    for (size_t i = 0; i < v.size(); i += 3) {
        uint32_t x = (uint32_t)v[i] << 16 | (i + 1 < v.size() ? (uint32_t)v[i + 1] << 8 : 0) | (i + 2 < v.size() ? v[i + 2] : 0);
        o += t[x >> 18 & 63], o += t[x >> 12 & 63];
        o += i + 1 < v.size() ? t[x >> 6 & 63] : '=';
        o += i + 2 < v.size() ? t[x & 63] : '=';
    }
    return o;
}

// one pass over the queue: oldest first, at most 4 chunks a pass
void upload_some() {
    if (!P->upload || now_ms() < P->wait_until) return;
    std::string url;
    std::vector<uint8_t> key;
    if (!lobby_config(url, key)) return;
    std::vector<std::string> names;
    queue_files(names);
    for (size_t i = 0; i < names.size() && i < 4; i++) {
        {
            std::lock_guard<std::mutex> lk(P->mu);
            if (!P->row || P->quitting) return;
        }
        std::string f = qdir() + "/" + names[i];
        std::vector<uint8_t> b;
        if (!read_file(f, b)) continue;
        if (b.size() > kUploadMax || b.size() < 96 || memcmp(b.data(), "HPD1", 4)) { unlink(f.c_str()); continue; }
        std::string body = "{\"v\":1,\"data\":\"" + b64(b) + "\"}";
        HttpReply r = lobby_request(url, key, "POST", "/playdata", body, 20000);
        if (r.status == 201) {
            unlink(f.c_str());
            P->backoff = 0;
            PLOG(1, "chunk sent (%zu bytes)", b.size());
            continue;
        }
        double wait;
        if (r.status == 400 || r.status == 413) { unlink(f.c_str()); PLOG(1, "chunk refused (%d): dropped", r.status); continue; }
        if (r.status == 429) wait = r.body.find("daily") != std::string::npos ? 2 * 3600e3 : 15 * 60e3;
        else if (r.status == 503 || r.status == 401) wait = 3600e3;
        else {
            P->backoff = P->backoff ? std::min(P->backoff * 2, 30 * 60e3) : 60e3;
            wait = P->backoff;
        }
        P->wait_until = now_ms() + wait;
        PLOG(1, "not sent (%d%s%s): trying again in %.0f s", r.status, r.err.empty() ? "" : ": ", r.err.c_str(), wait / 1000);
        return;
    }
}

void worker() {
    std::unique_lock<std::mutex> lk(P->mu);
    while (!P->quitting) {
        while (!P->pending.empty()) {
            Raw r = std::move(P->pending.front());
            P->pending.pop_front();
            lk.unlock();
            store(r);
            lk.lock();
        }
        lk.unlock();
        upload_some();
        lk.lock();
        if (P->quitting) break;
        P->cv.wait_for(lk, std::chrono::seconds(60));
    }
}

// (P->mu held) the current chunk goes to the packer
void end_chunk(uint32_t reason, uint32_t min) {
    if (!P->cur.nf || P->cur.rec.size() / P->cur.nf < min) return;
    P->cur.reason = reason;
    P->cur.seq = P->seq++;
    P->pending.push_back(std::move(P->cur));
    P->cur = Raw();
    if (!P->th.joinable()) P->th = std::thread(worker);
    P->cv.notify_all();
}

}  // namespace

// the module's play_data import (gfx/playdata.c): 0 the flags (bit 0: Share Play Data defaults On in this build, bit 1:
// recording is useful: a lobby to send to, or a test); 1 a record (PTR, LEN bytes; LEN's high half the record version);
// 2 end the chunk (a save); 3 / 4 the row Off / On
extern "C" u32 w2c_hulk_play_data(struct w2c_hulk*, u32 what, u32 ptr, u32 len) {
    init_once();
    if (what == 0) {
        std::string url;
        std::vector<uint8_t> key;
        bool lobby = lobby_config(url, key);
        return (playdata_default() ? 1u : 0u) | ((lobby && !P->scripted) || P->forced ? 2u : 0u);
    }
    std::lock_guard<std::mutex> lk(P->mu);
    if (P->quitting) return 0;
    if (what == 1) {
        uint32_t bytes = len & 0xffff, ver = len >> 16, nf = bytes / 4;
        if (!P->row || !ptr || !nf || nf > kMaxFields || P->dir.empty()) return 0;
        if (P->cur.nf && (P->cur.nf != nf || P->cur.ver != ver)) end_chunk(2, 1);
        P->cur.nf = nf, P->cur.ver = ver;
        const int32_t* r = (const int32_t*)(hulk_run_memory() + ptr);
        P->cur.rec.insert(P->cur.rec.end(), r, r + nf);
        if (P->cur.rec.size() / nf >= P->chunk_max) end_chunk(2, 1);
        return 1;
    }
    if (what == 2) { end_chunk(len ? len : 1, kChunkMin); return 0; }
    if ((what == 3 || what == 4) && !P->forced && !P->scripted) {
        bool on = what == 4;
        if (on == P->row && on) return 0;
        P->row = on;
        if (!on) {                       // Off: what is not sent yet and the install id go
            P->cur = Raw();
            P->pending.clear();
            if (!P->dir.empty()) {
                std::vector<std::string> names;
                queue_files(names);
                for (auto& f : names) unlink((qdir() + "/" + f).c_str());
                unlink((P->dir + "/install.id").c_str());
            }
        } else if (!P->th.joinable()) {  // On: send what an earlier session left
            P->th = std::thread(worker);
        }
    }
    return 0;
}

// the app quits (start.cpp hulk_app_quit): the chunk under way is written to the queue (sent at the next launch)
extern "C" void hulk_playdata_quit(void) {
    if (!P) return;
    std::deque<Raw> todo;
    {
        std::lock_guard<std::mutex> lk(P->mu);
        end_chunk(3, kChunkMinQuit);
        todo.swap(P->pending);
        P->quitting = true;
        P->cv.notify_all();
    }
    for (auto& r : todo) store(r);
    if (P->th.joinable()) P->th.detach();    // (an upload under way ends with the process)
}
