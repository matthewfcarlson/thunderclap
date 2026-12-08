// The runner's play data side (src/platform/wasm/run/app/playdata.cpp) without the game (wplay1): records made up as
// gfx/playdata.c's (version 1, 59 fields) go through the `play_data` import exactly as the module calls it; the chunks
// go to the queue folder and up to a lobby server (net/worker/test/local_server.mjs). tests/net/playdata_loop.sh runs it.
//   playdata_test record N CSV   the row On, N records (a save after N/3: its chunk ends there), the app quits (the
//                                rest goes to the queue); CSV gets the records as fed (the decoder's expectation)
//   playdata_test send S         the row On again: the queue goes up; waits up to S seconds for it to empty
//   playdata_test off            the row Off: the queue and the install id go
#include <dirent.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

#include "game.h"

static uint8_t g_mem[1 << 16];
extern "C" uint8_t* hulk_run_memory(void) { return g_mem; }
extern "C" const char* hulk_app_default_dir(void) { return ""; }
extern "C" int hulk_coopmenu_pad(uint8_t*, int, const char*, int) { return 0; }
extern "C" int hdisc_open(const char*) { return -1; }
extern "C" int64_t hdisc_pread(int, void*, size_t, uint64_t) { return -1; }
extern "C" uint64_t hdisc_size(int) { return 0; }
extern "C" void hdisc_close(int) {}
extern "C" void hulk_status_notice(const char*, int) {}
extern "C" void hulk_status_flags(uint32_t) {}
extern "C" void hulk_status_vitals(uint32_t, float, float) {}
extern "C" uint32_t hulk_app_weather_seed(void) { return 1; }
extern "C" void hulk_app_weather_session_seed(uint32_t) {}
extern "C" u32 w2c_hulk_play_data(struct w2c_hulk*, u32 what, u32 ptr, u32 len);
extern "C" void hulk_playdata_quit(void);

static int queued() {
    std::string d = std::string(getenv("HULK_PLAYDATA_DIR")) + "/queue";
    DIR* dp = opendir(d.c_str());
    if (!dp) return 0;
    int n = 0;
    while (dirent* e = readdir(dp)) n += strstr(e->d_name, ".hpd") != nullptr;
    closedir(dp);
    return n;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::string mode = argv[1];
    u32 flags = w2c_hulk_play_data(nullptr, 0, 0, 0);
    printf("playdata_test: flags %u\n", flags);
    if (mode == "off") {
        w2c_hulk_play_data(nullptr, 3, 0, 0);
        printf("playdata_test: off, %d queued\n", queued());
        return 0;
    }
    w2c_hulk_play_data(nullptr, 4, 0, 0);
    if (mode == "send") {
        int s = argc > 2 ? atoi(argv[2]) : 20;
        for (int i = 0; i < s * 10 && queued(); i++) usleep(100000);
        printf("playdata_test: %d left in the queue\n", queued());
        return queued() ? 1 : 0;
    }
    int n = atoi(argv[2]);
    FILE* csv = fopen(argv[3], "w");
    const u32 A = 0x100;
    int32_t* r = (int32_t*)(g_mem + A);
    double x = 812.5, z = -230.25, yaw = 0.3;
    for (int i = 0; i < n; i++) {
        memset(r, 0, 59 * 4);
        int inplay = (i % 1000) > 120;                  // (a menu stretch now and then)
        r[0] = 6000 + i;
        r[1] = (inplay ? 1 : 0) | 2 | (4 << 16) | ((i % 400) < 200 ? (1 << 8) : 0) | ((i % 300) < 50 ? 16 : 0);
        r[2] = (i % 90) < 6 ? 0x0010 : 0;
        r[3] = (i % 45) < 3 ? 0xff : 0;                 // A held now and then
        double ang = i * 0.01;
        r[5] = (int32_t)(30000 * cos(ang)), r[6] = (int32_t)(30000 * sin(ang));
        x += 0.18 * cos(ang), z += 0.18 * sin(ang), yaw += 0.002;
        r[9] = (int32_t)lrint(x * 64), r[10] = (int32_t)lrint((3.0 + sin(i * 0.05)) * 64), r[11] = (int32_t)lrint(z * 64);
        r[12] = (int32_t)lrint(0.18 * 30 * cos(ang) * 256), r[14] = (int32_t)lrint(0.18 * 30 * sin(ang) * 256);
        r[15] = (int32_t)lrint(remainder(yaw, 6.2831853) * 10000);
        r[16] = 16 * 1000, r[17] = 16 * 1000, r[20] = 0x0102, r[21] = 0;
        r[22] = (i % 400) < 200 ? 2 : 0, r[23] = (i % 400) < 200 ? 5 : 1;
        if ((i % 400) < 200) r[28] = 16 * 3 + (i % 17), r[30] = -16 * 4, r[31] = 4 * 200, r[32] = 0x3f9abc, r[33] = 3;
        r[58] = -1500;
        w2c_hulk_play_data(nullptr, 1, A, 59 * 4 | 1u << 16);
        for (int f = 0; f < 59; f++) fprintf(csv, f ? ",%d" : "%d", r[f]);
        fputc('\n', csv);
        if (i == n / 3) w2c_hulk_play_data(nullptr, 2, 0, 1);       // a save
    }
    fclose(csv);
    hulk_playdata_quit();
    printf("playdata_test: %d records, %d chunk(s) queued\n", n, queued());
    return 0;
}
