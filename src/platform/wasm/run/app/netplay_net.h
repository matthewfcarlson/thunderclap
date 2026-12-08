// Online co-op, the runner's helpers (wnet1; netplay.cpp is the session): HTTP to the lobby Worker, a small JSON
// reader, zlib loaded at run time, files. Host code only: nothing here is game state.
#pragma once
#include <stdint.h>
#include <string>
#include <utility>
#include <vector>

namespace coopnet {

// ---- HTTP: http:// by a plain socket (local Workers, tests), https:// through libcurl loaded at run time (macOS,
// Linux) or Android's HttpURLConnection (JNI: GameActivity.hulkHttp)
struct HttpReply {
    int status = 0;             // 0: no answer (err says why)
    std::string body, err;
};
// EXTRA: more request headers, each "Name: value" (wnet2: the request's signature)
HttpReply http(const char* method, const std::string& url, const std::string& body, const std::string& bearer,
               int timeout_ms = 10000, const std::vector<std::string>& extra = {});

// ---- SHA-256 / HMAC-SHA256 (libjuice's), hex, randomness (wnet2: the lobby's handshake)
std::string sha256_hex(const void* p, size_t n);
std::string hmac_hex(const void* key, size_t key_n, const std::string& msg);
std::vector<uint8_t> unhex(const std::string& h);      // (empty on anything but even-length hex)
std::string random_hex(size_t bytes);

// ---- JSON (what the Worker answers; numbers as doubles)
struct Json {
    enum Kind { NUL, BOOL, NUM, STR, ARR, OBJ } kind = NUL;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    struct Member;                                      // (not std::pair: libstdc++ rejects a pair of an incomplete type)
    std::vector<Member> o;
    const Json& operator[](const char* key) const;      // a missing key: a null
    const Json& operator[](size_t i) const;
    bool ok() const { return kind != NUL; }
    int i() const { return (int)n; }
};
struct Json::Member {
    std::string first;
    Json second;
    Member(std::string k, Json v) : first(std::move(k)), second(std::move(v)) {}
};
bool json_parse(const std::string& text, Json& out);
std::string json_quote(const std::string& s);

// ---- zstd (run/zstd_dec.c, built into every runner; wjoin3): one frame at LEVEL, long-distance matching with a
// 2^WINDOW_LOG window when WINDOW_LOG > 0; an unpack must give exactly DST_N bytes
bool zstd_pack(const uint8_t* src, size_t n, std::vector<uint8_t>& out, int level, int window_log);
bool zstd_unpack(const uint8_t* src, size_t n, uint8_t* dst, size_t dst_n);

// ---- files
bool read_file(const std::string& path, std::vector<uint8_t>& out);
bool write_file(const std::string& path, const uint8_t* p, size_t n);
bool make_dirs(const std::string& path);            // mkdir -p
void remove_tree(const std::string& path);          // rm -rf (only paths this run made)
// every regular file under ROOT, as paths relative to it ("U/abc/save.dat"), sorted
void list_files(const std::string& root, std::vector<std::string>& out);
std::string temp_root();                            // where a run keeps its co-op files (TMPDIR, Android's cache)

double now_ms();                                    // monotonic

// ---- the lobby for other runner parts (wplay1, netplay.cpp): co-op's address and app key (false: no lobby
// configured), a request signed as co-op's, the app's folder, and Share Play Data's default in this build
bool lobby_config(std::string& url, std::vector<uint8_t>& key);
HttpReply lobby_request(const std::string& url, const std::vector<uint8_t>& key, const char* method,
                        const std::string& path, const std::string& body, int timeout_ms);
std::string app_dir();
bool playdata_default();
}  // namespace coopnet
