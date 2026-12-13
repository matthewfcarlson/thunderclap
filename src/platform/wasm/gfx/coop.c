/* Co-op Hulks in one instance (wcoop1, D246; port_settings.c `dev_coop_local`, developer mode; docs/multiplayer.md
 * §17 "What was built"; HULK_WASM_GFX=1 builds only).
 *
 * With dev_coop_local = N (2 or 3) the game runs N Hulks: the main actor (P0, pad port 0) and N-1 more (P1, P2) the
 * game's own actor spawner makes from the Hulk template, each driven by its own pad port (1, 2). In an online session
 * (wnet2) the Hulks follow the players: Hulk k exists while slot k is in the session's set (netplay.c hulk_net_mask:
 * game state, the same on every peer at every update), so a guest's Hulk is made after he joins and removed (the
 * game's KillActorByName 0x0002b830) when he leaves; a host alone has none. dev_coop_local stays the developer knob. Every instance of a
 * session simulates every Hulk; which one this instance's picture follows (the local view) is host state that never
 * reaches the simulation. No network here: lane wnet1 puts a remote player's pad in SIM->pads[k] (input.c serves it
 * as XInput port k) and calls hulk_wasm_coop_set_local_view(k).
 *
 * Input. The game reads all four pad ports through one CController (0x000ae4b0 makes four CPhysicalControllers, one
 * per port; 0x000ae130 sums them into its sample blocks), one CSimController (0x000b3b80) that turns those samples into
 * button/stick state each update (0x000b3bc0, called by 0x000b3d80 from UpdateSimulation), and a list of one sim
 * controller (0x000b3d20, `i < 1`) that CControllerAgent::vfunc_4 0x000fd0f0 indexes with the character's controller
 * slot (+0x20a8) to copy the state into his input block. In co-op (entry hooks, tools/wasm_port.py GFX_APP_HOOKS):
 *   0x000ae130  the main CController sums only port 0; for each extra player k a CController of ours (game-state
 *               memory, the game's vftable) holding only the physical controller of port k is summed by the original
 *   0x000b3d80  after the original, each extra CSimController (built by the game's constructor 0x000b3b80 over ours)
 *               is updated as the original updates its own
 *   0x000b3d20  index k (1..N-1) answers player k's sim controller
 * Sticks are camera-relative (0x000fd0f0 reads the camera's matrix, the logic view 0x004e231c +0x1c). Each extra
 * player has a simulated camera of his own: a yaw that the right stick turns and that eases behind him as he runs
 * (game state, from his input block and velocity); while his controller agent runs, the logic view's matrix is that
 * camera's (the game camera's orientation turned about the vertical to his yaw), and put back right after.
 *
 * Spawning: in play (the main actor holds controller slot 0, the game camera is up, no letterbox) for SETTLE updates,
 * each missing player is made at the main actor's side by the actor spawner 0x0002b970 (as am_CreateActorAtPosition:
 * the "hulk" template, team "player", named coop_p1 / coop_p2), then given controller slot k. When the main actor's
 * slot goes to -1 (a cutscene, a script taking control) the extras' slots do too, and come back with it. A player who
 * strays more than LEASH units from the main actor, falls below the world or stands where the rooms cannot be kept
 * resident (stream.c) is put back beside him. Extra Hulks are never expendable (+0x1d78), or the game removes one who
 * is out of resident rooms and 238 units from the main actor (0x0002a960).
 *
 * Moves and reloads (wchal1, docs/multiplayer.md §31 "Challenges"): when a script or the game moves the main actor
 * (more than TELEPORT units in one update: am_SetActorPosition, CharacterReset, a debug warp) the extras are put beside
 * him that update, as they are when a cutscene gives control back and one is more than REJOIN away. A level reload that
 * brings the main actor's object back at the same address (a challenge's or a mission's retry, a challenge's start or
 * end) removes the extras with the level: that is not a down; they are made again at his side once he is in play.
 * Solo challenges (k_solo: chapter 10 missions where a second Hulk breaks the rules: carrying, golf, kicking, juggling,
 * precision landing) remove the extras while the mission runs; their players watch the host (their view falls back
 * to the game camera, their HUD to the host's) and come back beside him when it ends. HULK_COOP_CHAL=0 turns all of
 * this off (A/B tests).
 *
 * Down and respawn (first version of docs/multiplayer.md §8.2): an extra player whose life state leaves 0 (the
 * engine's death: he is removed 1.5 s later by 0x0002ae80) is down; he is made again behind the main actor once he has
 * been down RESPAWN_MIN seconds and the main actor has taken no damage for CALM seconds, or after RESPAWN_MAX seconds
 * whatever happens. The main actor's death is the original's (the mission fails as in single player).
 *
 * Enemies: an AI actor choosing a target (AcquireTargetCondition::vfunc_6 0x001245b0) takes the nearest living Hulk
 * instead of the main actor (see ffh_hulk_app_coop_acquire); scripts' known-player places and targets set on "the
 * Hulk" take the nearest living Hulk too (wtrig1, "mission triggers" below). Attack tokens still mean the main actor.
 *
 * Mission triggers (wtrig1, docs/multiplayer.md §32): the bindings that ask about "the Hulk" by name (a volume's test,
 * distances, the carried prop) answer for any living Hulk, an encounter area starts for any of them (remastered
 * co-op), and the enemy list no longer counts a partner (any co-op session, faithful too: wprop1).
 *
 * The local view (picture only): from the render function 0x001c3e10's entry (camera.c's hook) to World::Render's end
 * (draw_distance.c's), with the local view on player k > 0, the logic view's matrix is player k's picture camera (his
 * yaw, a framing of his own: picture_camera, wcam1); the view's 0x7c bytes are put back exactly as
 * the update left them then (before the next GameClock::Update and its checkpoint), and again at the frame's end and
 * before the next update, so the
 * simulation, the checkpoint records and the snapshots see the game camera only. With co-op on the save and restore
 * happen whatever the local view. Checked: two runs with local views 0 and 1 give byte-identical checkpoint records
 * (wdesync6: the whole of play3 with the second Hulk, and with three spread apart); the game hash differs (render
 * bookkeeping, as for Draw Distance). The guards that make it so (view_guard) hold whenever co-op Hulks exist.
 *
 * Game state (players, cameras, timers, our controller objects) lives in hulk_game_state; everything is computed from
 * game state and the update's dt, so the same pads give the same game on every instance and HULK_ROLLTEST holds.
 * With N = 1 every hook passes straight through.
 *
 * Knobs: HULK_COOP_VIEW=k (the local view at start), HULK_COOP_LOG=1 (spawns, downs, respawns, leashes; 2: every 30
 * updates each player's place). Measurements only (wstream1): HULK_COOP_FROM=F (the developer's Hulks from frame F,
 * e.g. inside a replay of play3), HULK_COOP_SPREAD=D[:EVERY] (the extras put D units out every EVERY updates),
 * HULK_COOP_LEASH=U, HULK_COOP_WALK=SPEED[:EVERY] (wslots1: the extras walked straight out). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../host/hulk_host.h"
#include "../host/sim.h"

#define GAME_STATE __attribute__((section("hulk_game_state")))

#define MAXP 3                          /* the user's limit (D246): the host's Hulk and two guests */
#define SETTLE 30                       /* updates in play before the extras are made */
#define SIDE 2.5f                       /* units to the main actor's side per player at a spawn */
#define BEHIND 5.0f                     /* units behind the main actor at a respawn */
#define LEASH 300.0f                    /* farther from the main actor than this: put back beside him (wstream1; 80 at
                                           * first, 200 after the user's 11-24 note): with the original's 20 room slots
                                           * (a session whose heaps are not scaled) */
#define LEASH_WIDE 400.0f               /* (wslots1) With 40 room slots (remastered heaps; stream.c) an extra Hulk's
                                           * room and whole set fit beside the main actor's at 400 units 85% of the time
                                           * (two Hulks; 49% with 20 slots; three Hulks 63%, 24% with 20), the two
                                           * district slots binding the rest; walked straight out in the city from
                                           * 13,000 an extra reached 400+ in 24 of 25 walks and was never put back (20
                                           * slots: 9 of 24, 17 put back); three Hulks 36 of 48, 12 put back (20 of 48,
                                           * 37). From 38,000 (small sets) no gain. docs/multiplayer.md 19 */
#define LEASH_FAR 800.0f                /* (wslots2) With 64 room slots and 6 district slots (stream.c: the remastered
                                           * heaps, the Room Heap at 320%) an extra Hulk's room and set fit beside the
                                           * main actor's at any distance in the city (two Hulks; three 99-100% to 800
                                           * units, location tables). Walked straight out from 13,000 (leash off) three
                                           * Hulks went as far as each walk could (2.0 units an update: 48 of 48 walks
                                           * past 900, median 1,161; at 1.5, 47 of 48 past 600 where 40 room and 2
                                           * district slots gave 26 of 50 and 34 put back), never put back by the
                                           * stream; from 38,000 as far as the 40-slot build (~1,130). Teleport
                                           * spreads of 500-1,000 units ran clean to 30,000 / 52,000. 800 keeps a third
                                           * below that reach. docs/multiplayer.md 19 */
#define SOFT_FRAC 0.8f                  /* (wguest1) from this share of the leash an extra Hulk is drawn back, not snapped */
#define SOFT_STEP 1.2f                  /* units an update at the leash itself (the Hulk runs at about 0.6) */
#define HD_WINDOW 20.0f                 /* (wguest1) seconds a downed host can be revived; then the original's death runs */
#define HD_REVIVE 2.0f                  /* seconds a partner stays within HD_RADIUS */
#define HD_RADIUS 8.0f
#define HD_INPUT_BYTES 0xf0             /* the input block's buttons and sticks (CH_INPUT) */
#define FALL_Y -45.0f                   /* below this: put back (the engine's own limit for the main actor is -50) */
#define HOLD_MAX 60                     /* updates an extra Hulk is held at the edge of the resident rooms (stream.c puts him back
                                           * at 45 away) */
#define RESPAWN_MIN 5.0f                /* seconds down before a respawn */
#define CALM 5.0f                       /* seconds without damage to the main actor before a respawn */
#define INV_SECONDS 3.0f                /* invulnerable after a respawn (waudit1; docs/multiplayer.md 8.2) */
#define FN_INV_A 0x00036140u            /* CCharacter (+0x114) / (+0x1b1c): the counters CInvulnerableAction raises (1) and */
#define FN_INV_B 0x000361c0u            /* lowers (0) while it runs */
#define TELEPORT 20.0f                  /* (wchal1) units the main actor moved in one update: a scripted move (he runs ~1) */
#define REJOIN 25.0f                    /* (wchal1) farther than this when a cutscene gives control back: put beside him */
#define RESPAWN_MAX 30.0f               /* respawn after this many seconds down whatever happens */
#define TURN_RATE 2.6f                  /* radians/s of camera yaw at full right stick */
#define FOLLOW 1.6f                     /* 1/s: the camera eases behind a running player */
#define FOLLOW_SPEED 3.0f               /* units/s: below this the camera does not follow */

/* the game */
#define WORLD_PTR 0x004dd700u           /* +0x20 the actor manager (+0x124 the main actor), +0x08 the camera manager */
#define VIEW_PTR 0x004e231cu            /* the logic view (0x7c bytes): +0x1c camera-to-world, +0x5c field of view */
#define VIEW_SIZE 0x7c
#define LV_MATRIX 0x1c
#define LV_STALE 0x6c
#define LV_FOV 0x5c
#define FN_SPAWN 0x0002b970u            /* CActorManager: (template, x, y, z, angle, team, anim, flag, name, ground) */
#define FN_FIND 0x00024280u             /* CActorManager: (name hash lo, hi) -> the actor */
#define FN_HASH 0x0027b020u             /* name -> 64-bit hash (cdecl) */
#define FN_SET_POS 0x0003f400u          /* CCharacter: (vec3*) */
#define FN_NODE_POS 0x00059a50u         /* a scene node's position */
#define FN_SIMCTL_CTOR 0x000b3b80u      /* CSimController(source) */
#define FN_SIMCTL_UPDATE 0x000b3bc0u    /* CSimController update (arg) */
#define FN_SIMCTL_RESET 0x000b3b50u     /* CSimController reset (1) */
#define FN_KILL_BY_NAME 0x0002b830u     /* CActorManager: KillActorByName (name): removes the actor (am_KillActorByName) */
#define CH_VELOCITY 0x80
#define CH_HEALTH 0x1b0c
#define CH_SLOT 0x20a8
#define CH_NEVER_EXPENDABLE 0x1d78
#define CH_LIFE 0x20b0
#define CH_INPUT 0x1f58
#define IN_STICK1 (0x9c + 0x38)         /* the right stick: state, held, x, y, magnitude, angle */
#define CC_SIZE 0x138                   /* CController: +0x10 count, +0x14 items */
#define SC_SIZE 0x224                   /* CSimController */
#define FLAG_4E222C 0x004e222cu         /* input held off after a menu (0x000ae130 clears it) */

static int g_n = 1;                     /* the setting: Hulks in the session (1: off) */
uint32_t hulk_net_mask(void);           /* netplay.c: the online session's players (bit k: slot k), 0 without one */
void hulk_coop_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));   /* netplay.c: printed once settled (wroll3) */
/* (wnet2) Hulk k is wanted: the developer setting's, or slot k is in the online session */
static int want(int k) { return k == 0 || k < g_n || (hulk_net_mask() >> k & 1); }
/* the Hulks the hooks look at: 1 + the highest wanted extra (1: every hook passes straight through) */
static int coop_from(void) {             /* HULK_COOP_FROM=F: the developer's Hulks from frame F (tests in a replay) */
    static int f = -1;
    if (f < 0) f = getenv("HULK_COOP_FROM") ? atoi(getenv("HULK_COOP_FROM")) : 0;
    return f;
}
static int coop_n(void) {
    uint32_t m = hulk_net_mask() & ((1u << MAXP) - 1);
    int n = (int)SIM->frame >= coop_from() ? g_n : 1;
    for (int k = 1; k < MAXP; k++)
        if (m >> k & 1 && k + 1 > n) n = k + 1;
    return n;
}
int hulk_wasm_stream_room_state(const float pos[3], int* room);
int hulk_wasm_stream_put_back(int k);   /* stream.c (wstream1): player k's room could not be kept resident */
int hulk_wasm_stream_room_slots(void);   /* stream.c (wslots1): the manager's room slots (game state) */
int hulk_wasm_stream_district_slots(void);   /* stream.c (wslots2): its district slots (game state) */
/* the leash: LEASH_FAR with 64 room and 6 district slots, LEASH_WIDE with 40 room slots, else LEASH (HULK_COOP_LEASH=U
 * overrides it: measurements only) */
static float leash_units(void) {
    static float l = -1;
    if (l < 0) {
        const char* e = getenv("HULK_COOP_LEASH");
        l = e && atof(e) > 10 ? (float)atof(e) : 0;
    }
    if (l > 0) return l;
    int rooms = hulk_wasm_stream_room_slots();
    return rooms >= 64 && hulk_wasm_stream_district_slots() >= 6 ? LEASH_FAR : rooms >= 40 ? LEASH_WIDE : LEASH;
}
static int g_view;                      /* the local view (host state, never game state) */
static int log_level(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_COOP_LOG") ? atoi(getenv("HULK_COOP_LOG")) : 0;
    return l;
}

typedef struct {
    uint32_t ch;                        /* his character (0: none) */
    int32_t down;                       /* 1: down (dead or removed), waiting to respawn */
    float down_t;                       /* the clock when he went down */
    float yaw;                          /* his camera's yaw (radians; atan2 of the forward row's x, z) */
    int32_t spawned;                    /* made at least once in this level */
    int32_t inv;                        /* (waudit1) invulnerable after a respawn (the game's counters are up) */
    float inv_t;                        /* the clock when it ends */
} player;

static struct {
    uint32_t main;                      /* the main actor the extras were made for */
    int32_t settle;
    float clock;                        /* game seconds (UpdateSimulation's dt) */
    float main_health, calm_t;          /* the main actor's health at the last update, the clock of his last damage */
    player p[MAXP];
    int32_t ready;                      /* our controller objects are built */
    uint8_t cc[MAXP][CC_SIZE] __attribute__((aligned(8)));     /* CControllers holding one port each */
    uint32_t items[MAXP][1];
    uint8_t sc[MAXP][SC_SIZE] __attribute__((aligned(8)));     /* their CSimControllers */
    /* the local view's picture camera */
    int32_t view_on;
    uint32_t view_obj;
    uint8_t view_base[VIEW_SIZE];
    /* (wdesync3) every Hulk's place and camera at the end of the last update, for the multi-Hulk rules below (game
     * state: what the simulation decides by them must be the same on every peer) */
    int32_t h_ok[MAXP];
    float h_pos[MAXP][3];
    int32_t cam_ok[MAXP];
    float cam[MAXP][16];
    uint32_t focus;                     /* the spawners' turn (each call takes the next Hulk) */
    /* (wfloor2) the last place each extra Hulk stood in a resident room, and the updates he has been held there */
    float safe[MAXP][3];
    int32_t safe_ok[MAXP], hold_n[MAXP];
    /* (wguest1) the leash's soft zone: an extra Hulk past SOFT_FRAC of the leash is drawn towards the main actor, harder
     * the farther he is (game state: the same on every peer); tether[k] is 1 while he is in it */
    int32_t tether[MAXP];
    /* (wguest1) the host's down: his health fell to 0 or less while a partner is up; he stands, held, until a partner
     * stays near him for HD_REVIVE seconds (half health, a few seconds of invulnerability) or HD_WINDOW runs out */
    int32_t hd, hd_inv;
    float hd_t, hd_prog, hd_inv_t;
    /* (wchal1) the main actor's place at the last update (a scripted move of more than TELEPORT units in one update takes
     * the extra Hulks along) and whether a solo challenge keeps the extras out (their players watch the host) */
    int32_t m_ok;
    float m_pos[3];
    int32_t solo;
    int32_t slot0_prev;                 /* the main actor's controller slot at the last update (-1: a cutscene) */
} g_co GAME_STATE;

void hulk_wasm_coop_apply(int value) {
    g_n = value >= 2 && value <= MAXP ? value : 1;
    if (g_n > 1) SIM->pads_in |= (1u << g_n) - 1;              /* gamepads in ports 1..N-1 */
    static int once;
    if (!once) {
        once = 1;
        const char* v = getenv("HULK_COOP_VIEW");
        if (v && *v) g_view = atoi(v);
    }
}
int hulk_wasm_coop_players(void) { return coop_n(); }
/* wnet1: which Hulk this instance's camera follows (0: the host's, the main actor) */
void hulk_wasm_coop_set_local_view(int k) { g_view = k; }
int hulk_wasm_coop_local_view(void) { return g_view; }
/* (wpredict2) extra Hulk K's camera yaw (bot.c's HULK_STATELOG; read only) */
float hulk_wasm_coop_cam_yaw(int k) { return k > 0 && k < MAXP ? g_co.p[k].yaw : 0.0f; }
/* player k's character (0: none), for the HUD and the net layer */
uint32_t hulk_wasm_coop_player(int k) {
    if (k == 0) {
        uint32_t w = *(uint32_t*)PTR(WORLD_PTR), am = w ? *(uint32_t*)PTR(w + 0x20) : 0;
        return am ? *(uint32_t*)PTR(am + 0x124) : 0;
    }
    return k > 0 && k < coop_n() && want(k) && !g_co.p[k].down ? g_co.p[k].ch : 0;
}

static uint32_t rd(uint32_t a) { return a ? *(uint32_t*)PTR(a) : 0; }
static float rf(uint32_t a) { return *(float*)PTR(a); }
static void wf(uint32_t a, float v) { *(float*)PTR(a) = v; }
static uint32_t actor_mgr(void) {
    uint32_t w = rd(WORLD_PTR);
    return w ? rd(w + 0x20) : 0;
}
static uint32_t A(const void* p) { return (uint32_t)(uintptr_t)p; }

static int actor_pos(uint32_t ch, float out[3]) {
    uint32_t node = rd(ch + 0x10);
    uint32_t p[3] = {0, 0, 0};
    if (!node || !(ff_call_this(FN_NODE_POS, node, 1, A(p)) & 0xff)) return 0;
    memcpy(out, p, sizeof p);
    return 1;
}
static uint32_t find_actor(const char* name) {
    uint32_t am = actor_mgr();
    if (!am) return 0;
    uint32_t st[1] = {A(name)};
    uint64_t rb[2] = {0, 0};
    ff_dispatch(FN_HASH, 0, 0, st, rb);
    return ff_call_this(FN_FIND, am, 2, (uint32_t)rb[0], (uint32_t)(rb[0] >> 32));
}
static const char* name_of(int k) { return k == 1 ? "coop_p1" : "coop_p2"; }

/* in play: the game camera (the camera manager's flags, none of 0x5e) and no letterbox (tutorial_skip.c's test) */
static int game_camera(void) {
    uint32_t view = rd(VIEW_PTR), w = rd(WORLD_PTR), cmgr = w ? rd(w + 8) : 0, lb = view ? rd(view + 0x14) : 0;
    int letterbox = lb && rf(lb + 0x28) != rf(0x003f32e0u) && rf(lb + 0x18) != rf(0x003f32e0u);
    return view && cmgr && (rd(cmgr + 4) & 0x5e) == 0 && !letterbox;
}
static float wrap(float a) {
    while (a > 3.14159265f) a -= 6.28318531f;
    while (a < -3.14159265f) a += 6.28318531f;
    return a;
}

/* ---------------------------------------------------------------------------------------------- input */
void ffgo_000ae130(uint32_t, uint32_t, void*, void*);
void ffgo_000b3d80(uint32_t, uint32_t, void*, void*);
void ffgo_000b3d20(uint32_t, uint32_t, void*, void*);

static int ours_cc(uint32_t c) {
    for (int k = 1; k < MAXP; k++)
        if (c == A(g_co.cc[k])) return 1;
    return 0;
}
/* CController sum (0x000ae130): the main one sums port 0 only, ours each sum their own port */
void ffh_hulk_app_coop_accum(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int n = coop_n();
    if (n < 2 || ours_cc(ecx) || rd(ecx + 0x10) != 4) {
        ffgo_000ae130(ecx, edx, st, rb);
        return;
    }
    uint8_t flag0 = *(uint8_t*)PTR(FLAG_4E222C);
    *(uint32_t*)PTR(ecx + 0x10) = 1;
    ffgo_000ae130(ecx, edx, st, rb);
    *(uint32_t*)PTR(ecx + 0x10) = 4;
    uint8_t flag1 = *(uint8_t*)PTR(FLAG_4E222C);
    uint32_t items = rd(ecx + 0x14);
    for (int k = 1; k < n; k++) {
        uint32_t c = A(g_co.cc[k]);
        if (!rd(c)) {                                           /* built once: the game's vftable, one item */
            memcpy(PTR(c), PTR(ecx), CC_SIZE);
            *(uint32_t*)PTR(c + 0x04) = 1;                      /* (a reference: never released) */
            *(uint32_t*)PTR(c + 0x10) = 1;
            *(uint32_t*)PTR(c + 0x14) = A(g_co.items[k]);
        }
        g_co.items[k][0] = items ? rd(items + 4u * (uint32_t)k) : 0;
        *(uint8_t*)PTR(FLAG_4E222C) = flag0;
        uint64_t r[2];
        ffgo_000ae130(c, 0, st, r);
        /* the physical controllers of ports 1..3 carry the flag that sums them into the C/D blocks (0xac, 0xf0), which
         * a sim controller reads as its second sample; player k's are his first: move them to A/B (0x18, 0x5c) */
        uint32_t any = 0;
        for (uint32_t w = 0; w < 0x44; w += 4) any |= rd(c + 0xac + w) | rd(c + 0xf0 + w);
        if (any) {                                              /* (one item: A/B are empty then) */
            memcpy(PTR(c + 0x18), PTR(c + 0xac), 0x44);
            memcpy(PTR(c + 0x5c), PTR(c + 0xf0), 0x44);
            memset(PTR(c + 0xac), 0, 0x44);
            memset(PTR(c + 0xf0), 0, 0x44);
        }
    }
    *(uint8_t*)PTR(FLAG_4E222C) = flag1;
}

/* the sim controllers' update (0x000b3d80, UpdateSimulation): ours after the original's */
void ffh_hulk_app_coop_simctl(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_000b3d80(ecx, edx, st, rb);
    int n = coop_n();
    if (n < 2 || !ecx) return;
    uint32_t arg = ARG(0);
    for (int k = 1; k < n; k++) {
        uint32_t c = A(g_co.cc[k]), s = A(g_co.sc[k]);
        if (!rd(c)) continue;                                   /* (the CController sum has not run yet) */
        if (!rd(s)) {
            ff_call_this(FN_SIMCTL_CTOR, s, 1, c);
            ff_call_this(rd(rd(s)), s, 0);                      /* AddRef, as 0x000b3c90 does: kept */
        }
        if (*(uint8_t*)PTR(ecx + 8))
            ff_call_this(FN_SIMCTL_UPDATE, s, 1, arg);
        else
            ff_call_this(FN_SIMCTL_RESET, s, 1, 1u);
    }
}

/* the sim controller list (0x000b3d20): index k answers player k's */
void ffh_hulk_app_coop_simget(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int32_t i = (int32_t)ARG(0);
    int n = coop_n();
    if (n >= 2 && i >= 1 && i < n && rd(A(g_co.sc[i]))) {
        RET(A(g_co.sc[i]));
        return;
    }
    ffgo_000b3d20(ecx, edx, st, rb);
}

/* player k's camera matrix: the logic view's (the game camera's) turned about the vertical to k's yaw and, when POS,
 * moved to frame k as the game camera frames the main actor */
static int player_camera(int k, float out[16], int pos) {
    uint32_t v = rd(VIEW_PTR), ch = g_co.p[k].ch, mainch = hulk_wasm_coop_player(0);
    if (!v || !ch) return 0;
    const float* m = (const float*)PTR(v + LV_MATRIX);
    float d = g_co.p[k].yaw - atan2f(m[8], m[10]), c = cosf(d), s = sinf(d);
    memcpy(out, m, 64);
    for (int r = 0; r < 3; r++) {
        float x = m[4 * r], z = m[4 * r + 2];
        out[4 * r] = x * c + z * s;
        out[4 * r + 2] = -x * s + z * c;
    }
    if (pos) {
        float pk[3], p0[3];
        if (!actor_pos(ch, pk) || !mainch || !actor_pos(mainch, p0)) return 0;
        float ox = m[12] - p0[0], oy = m[13] - p0[1], oz = m[14] - p0[2];
        out[12] = pk[0] + ox * c + oz * s;
        out[13] = pk[1] + oy;
        out[14] = pk[2] - ox * s + oz * c;
    }
    return 1;
}

/* (wcam1) player k's PICTURE camera (the local view, the audio listener; host state, never the simulation). Until
 * wcam1 the picture took player_camera(k, POS=1): the host's game camera's offset from the host's Hulk, its pitch and
 * roll carried to Hulk k. Every move of the host's camera (its follow lag and re-framing as he runs and jumps, its
 * shake, its pull-in at walls, traversal.c's pull-back at speed) moved an idle guest's picture. Now the picture has a
 * framing of its own: the yaw is k's simulated one (game state, as before; the sticks still follow player_camera's
 * POS=0 matrix), the pitch, distance and height are fixed at the game camera's resting follow framing (measured,
 * below), the right stick's y tilts it (eased back when let go), and the point it looks at follows Hulk k smoothed
 * (host state stepped by the frames the game advanced since the last picture, so a rollback's correction or a landing
 * glides instead of snapping). The multi-Hulk rules (hulks_note) keep player_camera(k, 1): what the simulation reads
 * must be the same on every peer. HULK_COOP_PICCAM=0 gives the old framing back (A/B shots). */
/* the game camera at rest behind a standing Hulk (coop-sprint, wcam1's camlog): 9.884 units back horizontally, 4.212
 * up, its forward row's y -0.1642; so 10.02 units from a look point 2.57 above his place, 0.165 rad down */
#define PIC_PITCH 0.165f                /* radians below the horizontal */
#define PIC_DIST 10.02f                 /* from the look point back along the forward row */
#define PIC_FOCUS_H 2.57f               /* the look point above the Hulk's place */
#define PIC_FOLLOW_H 10.0f              /* 1/s: the look point's horizontal follow */
#define PIC_FOLLOW_V 5.0f               /* 1/s: and vertical (jumps and landings glide) */
#define PIC_SNAP 12.0f                  /* units: a jump of the Hulk farther than this (leash, respawn) cuts */
#define PIC_LOOK_RATE 1.2f              /* radians/s of tilt at full right stick y */
#define PIC_LOOK_UP 0.35f               /* the tilt's limits: up, */
#define PIC_LOOK_DOWN 0.45f             /* down */
#define PIC_LOOK_BACK 1.5f              /* 1/s: the tilt eases back when the stick is let go */
static struct {
    uint32_t ch, frame;
    int ok;
    float focus[3], look;
} g_pic[MAXP];
static int pic_on(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("HULK_COOP_PICCAM") && *getenv("HULK_COOP_PICCAM") == '0');
    return on;
}
static int picture_camera(int k, float out[16], int step) {
    if (!pic_on()) return player_camera(k, out, 1);
    float rot[16], pk[3];
    uint32_t ch = g_co.p[k].ch;
    if (!player_camera(k, rot, 0) || !actor_pos(ch, pk)) return 0;
    float tgt[3] = {pk[0], pk[1] + PIC_FOCUS_H, pk[2]};
    __typeof__(g_pic[0])* s = &g_pic[k];
    if (step) {
        float dx = tgt[0] - s->focus[0], dy = tgt[1] - s->focus[1], dz = tgt[2] - s->focus[2];
        if (!s->ok || s->ch != ch || dx * dx + dy * dy + dz * dz > PIC_SNAP * PIC_SNAP || SIM->frame < s->frame) {
            memcpy(s->focus, tgt, 12);
            s->look = 0;
        } else {
            uint32_t n = SIM->frame - s->frame;
            float dt = (float)(n > 30 ? 30 : n) / 30.0f, ah = 1 - expf(-dt * PIC_FOLLOW_H), av = 1 - expf(-dt * PIC_FOLLOW_V);
            s->focus[0] += dx * ah, s->focus[1] += dy * av, s->focus[2] += dz * ah;
            float sy = rf(ch + CH_INPUT + IN_STICK1 + 12);
            if (sy > 0.2f || sy < -0.2f) s->look -= sy * PIC_LOOK_RATE * dt;
            else s->look -= s->look * (1 - expf(-dt * PIC_LOOK_BACK));
            if (s->look < -PIC_LOOK_UP) s->look = -PIC_LOOK_UP;
            if (s->look > PIC_LOOK_DOWN) s->look = PIC_LOOK_DOWN;
        }
        s->ch = ch, s->frame = SIM->frame, s->ok = 1;
    }
    const float* f0 = s->ok && s->ch == ch ? s->focus : tgt;
    float yaw = g_co.p[k].yaw, p = PIC_PITCH + (s->ok && s->ch == ch ? s->look : 0), cp = cosf(p), sp = sinf(p);
    float hx = sinf(yaw), hz = cosf(yaw);
    /* right: horizontal, on the side the game's right row is (its handedness); up = the one of f x r, r x f above */
    float rx = hz, rz = -hx;
    if (rot[0] * rx + rot[2] * rz < 0) rx = -rx, rz = -rz;
    float f[3] = {hx * cp, -sp, hz * cp}, r[3] = {rx, 0, rz};
    float u[3] = {f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0]};
    if (u[1] < 0) u[0] = -u[0], u[1] = -u[1], u[2] = -u[2];
    memcpy(out, rot, 64);
    for (int i = 0; i < 3; i++) out[i] = r[i], out[4 + i] = u[i], out[8 + i] = f[i];
    for (int i = 0; i < 3; i++) out[12 + i] = f0[i] - f[i] * PIC_DIST;
    return 1;
}

/* (wfloor2) the local view's camera clear of the ground. The picture camera of player k > 0 is a framing of his Hulk
 * (picture_camera; until wcam1 the game camera's framing of the main actor carried to him); the game camera avoids the geometry
 * around the main actor, not around him, so at a cliff foot or under a ledge it ended inside the rock and the guest
 * saw his Hulk from under the world (the picture of a Hulk "falling through the floor"). The ground query
 * (CWorldCollisionManager 0x00201f20, the point-down query props use, which writes nothing but its outputs) is asked
 * at the camera: a camera at or below the ground surface there (looked for from CAM_UP above the higher of the camera
 * and the Hulk) is brought towards the Hulk's head until it is above it. Picture only: host state, never in the
 * simulation (view_apply; the audio listener keeps the unmoved camera). HULK_COOP_CAMCLEAR=0 turns it off. */
#define FN_GROUND_DOWN 0x00201f20u
#define CAM_UP 25.0f
#define CAM_MARGIN 0.8f
#define CAM_MIN_T 0.2f
static int ground_at(float x, float z, float from_y, float* hit_y) {
    uint32_t w = rd(WORLD_PTR), mgr = w ? rd(w + 0x24) : 0;
    if (!mgr) return 0;
    float from[3] = {x, from_y, z}, hit[3] = {0, 0, 0}, nrm[3] = {0, 0, 0};
    if (!(ff_call_this(FN_GROUND_DOWN, mgr, 6, A(from), 1u, A(hit), A(nrm), 0u, 0u) & 0xff)) return 0;
    *hit_y = hit[1];
    return 1;
}
static int cam_blocked(const float c[3], float top) {
    float gy;
    return ground_at(c[0], c[2], top, &gy) && gy > c[1] - CAM_MARGIN;
}
static void camera_clear(int k, float cam[16]) {
    static int on = -1;
    if (on < 0) on = !(getenv("HULK_COOP_CAMCLEAR") && *getenv("HULK_COOP_CAMCLEAR") == '0');
    float pk[3];
    if (!on || !g_co.p[k].ch || !actor_pos(g_co.p[k].ch, pk)) return;
    float head[3] = {pk[0], pk[1] + 2.0f, pk[2]};
    float c0[3] = {cam[12], cam[13], cam[14]};
    float top = (c0[1] > head[1] ? c0[1] : head[1]) + CAM_UP;
    if (!cam_blocked(c0, top)) return;
    float lo = CAM_MIN_T, hi = 1.0f;
    for (int i = 0; i < 6; i++) {
        float t = 0.5f * (lo + hi), c[3] = {head[0] + (c0[0] - head[0]) * t, head[1] + (c0[1] - head[1]) * t,
                                           head[2] + (c0[2] - head[2]) * t};
        if (cam_blocked(c, top)) hi = t;
        else lo = t;
    }
    cam[12] = head[0] + (c0[0] - head[0]) * lo, cam[13] = head[1] + (c0[1] - head[1]) * lo,
    cam[14] = head[2] + (c0[2] - head[2]) * lo;
    static int logged;
    if (log_level() && logged++ < 40)
        hulk_coop_logf("hulk: floor: frame %u: player %d's camera was in the ground at (%.1f, %.1f, %.1f), pulled to %.2f\n",
                SIM->frame, k, (double)c0[0], (double)c0[1], (double)c0[2], (double)lo);
}

/* CControllerAgent::vfunc_4 0x000fd0f0 (traversal.c's hook calls this for the original): for an extra player's
 * character the logic view's matrix is his camera's while it runs */
void ffgo_000fd0f0(uint32_t, uint32_t, void*, void*);
void hulk_wasm_coop_ctrl_agent(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int k = 0, n = coop_n(), held = 0;
    if (n >= 2) {
        uint32_t obj = rd(ecx + 0x58);
        uint32_t ch = obj ? ff_call_this(rd(rd(obj) + 6 * 4), obj, 0) : 0;
        for (int j = 1; j < n; j++)
            if (ch && ch == g_co.p[j].ch && !g_co.p[j].down) k = j;
        if (g_co.hd && ch && ch == hulk_wasm_coop_player(0)) held = ch;
    }
    float cam[16], keep[16];
    uint32_t v = rd(VIEW_PTR);
    if (!k || !v || !player_camera(k, cam, 0)) {
        ffgo_000fd0f0(ecx, edx, st, rb);
        if (held) memset(PTR(held + CH_INPUT), 0, HD_INPUT_BYTES);      /* (wguest1) a downed host's pad does nothing */
        return;
    }
    memcpy(keep, PTR(v + LV_MATRIX), 64);
    memcpy(PTR(v + LV_MATRIX), cam, 64);
    ffgo_000fd0f0(ecx, edx, st, rb);
    memcpy(PTR(v + LV_MATRIX), keep, 64);
}

/* ---------------------------------------------------------------------------------------------- enemies */
/* AcquireTargetCondition::vfunc_6 0x001245b0: an AI actor with no target on another team than the main actor's takes
 * the main actor's target object (+0x12c). In co-op it takes the nearest living Hulk's: the main actor slot of the
 * actor manager holds that Hulk while the original runs (it reads no other main-actor state), then the main actor
 * again. Once an enemy has a target the original keeps it (the condition's other branches), so this is the
 * engagement's choice with the game's own hysteresis. */
#define FN_OWNER_CTX 0x000592a0u
#define FN_CTX_CHAR 0x00059a30u
void ffgo_001245b0(uint32_t, uint32_t, void*, void*);
static uint32_t g_pick[MAXP], g_pick_main, g_pick_calls;       /* (waudit1, host state, log only) */
void ffh_hulk_app_coop_acquire(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t am = actor_mgr(), mainch = am ? rd(am + 0x124) : 0, owner = ARG(1);
    int n = coop_n();
    if (n < 2 || !mainch || !owner) {
        ffgo_001245b0(ecx, edx, st, rb);
        return;
    }
    g_pick_calls++;
    uint32_t ctx = ff_call_this(FN_OWNER_CTX, owner, 0), self = ctx ? ff_call_this(FN_CTX_CHAR, ctx, 0) : 0;
    uint32_t best = mainch;
    float ps[3], q[3];
    int is_player = self == mainch;
    for (int k = 1; k < n; k++)
        if (self && self == g_co.p[k].ch) is_player = 1;
    if (self && !is_player && !rd(self + 0x328) && actor_pos(self, ps)) {
        float bd = 1e30f;
        for (int k = 0; k < n; k++) {
            uint32_t ch = k ? (g_co.p[k].down ? 0 : g_co.p[k].ch) : mainch;
            if (!ch || (k == 0 && g_co.hd) || rd(ch + CH_LIFE) != 0 || !actor_pos(ch, q)) continue;
            float dx = q[0] - ps[0], dy = q[1] - ps[1], dz = q[2] - ps[2], d = dx * dx + dy * dy + dz * dz;
            if (d < bd) bd = d, best = ch;
        }
    }
    if (best == mainch) {
        if (self && !is_player && !rd(self + 0x328)) g_pick_main++;
        ffgo_001245b0(ecx, edx, st, rb);
        return;
    }
    *(uint32_t*)PTR(am + 0x124) = best;
    ffgo_001245b0(ecx, edx, st, rb);
    *(uint32_t*)PTR(am + 0x124) = mainch;
    for (int k = 1; k < n; k++)
        if (best == g_co.p[k].ch) g_pick[k]++;
    if (log_level() && rd(self + 0x328))
        hulk_coop_logf("hulk: coop: frame %u: an enemy (0x%08x) takes player %s's target\n", SIM->frame, self,
                best == g_co.p[1].ch ? "1" : "2");
}

/* ---------------------------------------------------------------------------------------------- the players */
int hulk_wasm_skin_spawn_begin(int k);   /* skins.c (wskin1, D248): 1 when Hulk k's skin is ready, 0 to wait */
void hulk_wasm_skin_spawn_end(void);
int hulk_wasm_skin_reskin(int k);         /* skins.c: a comic gave Hulk k a skin: make him again */
static int spawn(int k, int respawn) {
    uint32_t am = actor_mgr(), mainch = hulk_wasm_coop_player(0);
    float p0[3];
    uint32_t v = rd(VIEW_PTR);
    if (!am || !mainch || !v || !actor_pos(mainch, p0)) return 0;
    const float* m = (const float*)PTR(v + LV_MATRIX);
    float rx = m[0], rz = m[2], fx = m[8], fz = m[10];
    float rl = sqrtf(rx * rx + rz * rz), fl = sqrtf(fx * fx + fz * fz);
    if (!(rl > 1e-3f) || !(fl > 1e-3f)) return 0;
    rx /= rl, rz /= rl, fx /= fl, fz /= fl;
    float pos[3];
    if (respawn) {
        float side = k == 1 ? -1.5f : 1.5f;
        pos[0] = p0[0] - fx * BEHIND + rx * side, pos[1] = p0[1] + 1.0f, pos[2] = p0[2] - fz * BEHIND + rz * side;
    } else {
        float side = (k == 1 ? -1.0f : 1.0f) * SIDE;
        pos[0] = p0[0] + rx * side, pos[1] = p0[1] + 1.0f, pos[2] = p0[2] + rz * side;
    }
    float yaw = atan2f(fx, fz), deg = yaw * 57.2957795f;
    uint32_t angle;
    memcpy(&angle, &deg, 4);
    uint32_t x, y, z;
    memcpy(&x, &pos[0], 4), memcpy(&y, &pos[1], 4), memcpy(&z, &pos[2], 4);
    if (!hulk_wasm_skin_spawn_begin(k)) return 0;   /* (his own skin still loading: the next update tries again) */
    uint32_t ok = ff_call_this(FN_SPAWN, am, 10, A("hulk"), x, y, z, angle, A("player"), A("none"), 0u, A(name_of(k)),
                               1u) & 0xff;
    hulk_wasm_skin_spawn_end();
    uint32_t ch = ok ? find_actor(name_of(k)) : 0;
    if (log_level())
        hulk_coop_logf("hulk: coop: frame %u: %s player %d at (%.1f, %.1f, %.1f): %s (0x%08x)\n", SIM->frame,
                respawn ? "respawn" : "spawn", k, (double)pos[0], (double)pos[1], (double)pos[2],
                ch ? "ok" : "FAILED", ch);
    if (!ch) return 0;
    *(int32_t*)PTR(ch + CH_SLOT) = k;
    /* never expendable (am_SetNeverExpendable 0x00026ab0's byte): each update 0x0002a960 removes an actor whose room is
     * not resident and who is more than sqrt(56700) = 238 units from the main actor, unless the actor has this byte
     * (wstream1); a Hulk out of resident rooms is coop.c's business (fell, stream, leash) */
    *(uint8_t*)PTR(ch + CH_NEVER_EXPENDABLE) = 1;
    g_co.p[k].ch = ch;
    g_co.p[k].down = 0;
    g_co.p[k].yaw = yaw;
    g_co.p[k].spawned = 1;
    g_co.p[k].inv = 0;
    if (respawn) {                                              /* (waudit1) a few seconds of invulnerability, by the game's own counters */
        ff_call_this(FN_INV_A, ch, 1, 1u);
        ff_call_this(FN_INV_B, ch, 1, 1u);
        g_co.p[k].inv = 1;
        g_co.p[k].inv_t = g_co.clock + INV_SECONDS;
        if (log_level()) hulk_coop_logf("hulk: coop: frame %u: player %d invulnerable for %.0f s (counters %u, %u)\n", SIM->frame, k,
                (double)INV_SECONDS, rd(ch + 0x114), rd(ch + 0x1b1c));
    }
    g_co.safe_ok[k] = 0, g_co.hold_n[k] = 0;
    return 1;
}

static void put_back(int k, uint32_t ch, const char* why) {
    uint32_t mainch = hulk_wasm_coop_player(0), v = rd(VIEW_PTR);
    float p0[3];
    if (!mainch || !v || !actor_pos(mainch, p0)) return;
    const float* m = (const float*)PTR(v + LV_MATRIX);
    float fx = m[8], fz = m[10], fl = sqrtf(fx * fx + fz * fz);
    if (!(fl > 1e-3f)) return;
    float pos[3] = {p0[0] - fx / fl * BEHIND, p0[1] + 1.0f, p0[2] - fz / fl * BEHIND};
    ff_call_this(FN_SET_POS, ch, 1, A(pos));
    wf(ch + CH_VELOCITY, 0), wf(ch + CH_VELOCITY + 4, 0), wf(ch + CH_VELOCITY + 8, 0);
    g_co.safe_ok[k] = 0, g_co.hold_n[k] = 0;
    if (log_level())
        hulk_coop_logf("hulk: coop: frame %u: player %d put back (%s)\n", SIM->frame, k, why);
}

/* HULK_COOP_SPREAD=D[:EVERY] (measurements only): every EVERY updates (300) player k is put D units from the main
 * actor, each player in another direction, turning a little each time (streaming and memory under load) */
static void spread_test(int k, uint32_t ch, const float p0[3], int ok) {
    static float d = -1;
    static int every = 300;
    if (d < 0) {
        const char* e = getenv("HULK_COOP_SPREAD");
        d = e ? (float)atof(e) : 0;
        const char* c = e ? strchr(e, ':') : 0;
        if (c && atoi(c + 1) > 0) every = atoi(c + 1);
    }
    if (!(d > 0) || !ok || SIM->frame % (uint32_t)every) return;
    float a = (float)k * 2.0943951f + (float)(SIM->frame / (uint32_t)every) * 0.7f;
    float pos[3] = {p0[0] + d * sinf(a), p0[1] + 3.0f, p0[2] + d * cosf(a)};
    ff_call_this(FN_SET_POS, ch, 1, A(pos));
    wf(ch + CH_VELOCITY, 0), wf(ch + CH_VELOCITY + 4, 0), wf(ch + CH_VELOCITY + 8, 0);
    if (log_level()) {
        int room = 0, rs = hulk_wasm_stream_room_state(pos, &room);
        hulk_coop_logf("hulk: coop: frame %u: player %d spread to (%.1f, %.1f, %.1f): room %d state %d\n", SIM->frame, k,
                (double)pos[0], (double)pos[1], (double)pos[2], room, rs);
    }
}

/* (wslots1) HULK_COOP_WALK=SPEED[:EVERY] (measurements only): every EVERY updates (600) player k starts again beside the
 * main actor and is then moved SPEED units an update straight away from him, each player in another direction, turning
 * a little each time: how far an extra Hulk gets before the rooms ahead are not resident and he is held at their edge
 * (the streaming's reach). Each walk's end logs the farthest distance he reached and the updates he was held */
static void walk_test(int k, uint32_t ch, const float p0[3], int ok) {
    static float speed = -1;
    static int every = 600;
    static float dir[MAXP][2], far_[MAXP], last[MAXP][3];
    static int held[MAXP], started[MAXP];
    if (speed < 0) {
        const char* e = getenv("HULK_COOP_WALK");
        speed = e ? (float)atof(e) : 0;
        const char* c = e ? strchr(e, ':') : 0;
        if (c && atoi(c + 1) > 0) every = atoi(c + 1);
    }
    if (!(speed > 0) || !ok) return;
    float pk[3];
    if (!actor_pos(ch, pk)) return;
    if (SIM->frame % (uint32_t)every == 0) {
        if (started[k])
            hulk_coop_logf("hulk: coop: frame %u: player %d walk end: reached %.1f, held %d of %d updates\n", SIM->frame, k,
                           (double)far_[k], held[k], every);
        float a = (float)k * 2.0943951f + (float)(SIM->frame / (uint32_t)every) * 0.7f;
        dir[k][0] = sinf(a), dir[k][1] = cosf(a);
        float pos[3] = {p0[0] + 3.0f * dir[k][0], p0[1] + 1.0f, p0[2] + 3.0f * dir[k][1]};
        ff_call_this(FN_SET_POS, ch, 1, A(pos));
        far_[k] = 0, held[k] = 0, started[k] = 1;
        memcpy(last[k], pos, sizeof pos);
        return;
    }
    if (!started[k]) return;
    float dx = pk[0] - p0[0], dz = pk[2] - p0[2], d = sqrtf(dx * dx + dz * dz);
    if (d > far_[k]) far_[k] = d;
    float mx = pk[0] - last[k][0], mz = pk[2] - last[k][2];
    held[k] += mx * mx + mz * mz < 0.25f * speed * speed;     /* (moved less than half a step: held) */
    float pos[3] = {pk[0] + speed * dir[k][0], pk[1] + 0.2f, pk[2] + speed * dir[k][1]};
    ff_call_this(FN_SET_POS, ch, 1, A(pos));
    wf(ch + CH_VELOCITY, 0), wf(ch + CH_VELOCITY + 4, 0), wf(ch + CH_VELOCITY + 8, 0);
    memcpy(last[k], pk, sizeof pk);
}

/* (wnet2) Hulk k's player has left the session: the game removes his actor (as a script's am_KillActorByName) */
static void remove_player(int k) {
    player* p = &g_co.p[k];
    const char* why = g_co.solo && want(k) ? "a solo challenge" : "left the session";
    if (p->ch && find_actor(name_of(k)) == p->ch) {
        uint32_t am = actor_mgr();
        if (am) ff_call_this(FN_KILL_BY_NAME, am, 1, A(name_of(k)));
        if (log_level()) hulk_coop_logf("hulk: coop: frame %u: player %d removed (%s)\n", SIM->frame, k, why);
    }
    p->ch = 0, p->down = 0, p->spawned = 0, p->inv = 0;
}

static void update_camera(int k, uint32_t ch, float dt) {
    player* p = &g_co.p[k];
    uint32_t in = ch + CH_INPUT + IN_STICK1;
    float sx = rf(in + 8);
    if (sx > 0.2f || sx < -0.2f) p->yaw = wrap(p->yaw + sx * TURN_RATE * dt);
    else {
        float vx = rf(ch + CH_VELOCITY), vz = rf(ch + CH_VELOCITY + 8), sp = sqrtf(vx * vx + vz * vz);
        if (sp > FOLLOW_SPEED) {
            float d = wrap(atan2f(vx, vz) - p->yaw), a = dt * FOLLOW;
            if (a > 1) a = 1;
            if (d < 2.6f && d > -2.6f) p->yaw = wrap(p->yaw + d * a);   /* (not towards the camera: running at it) */
        }
    }
}

/* (wfloor2) the fall detector (HULK_COOP_LOG >= 1; host state, log only: nothing here reads or writes game state). A
 * Hulk that descends without a pause for FW_DROP units is reported with his room's stream state (0 out, 1 resident,
 * 2 wanted not yet resident, 3 resident unwanted), the main actor's height and the character's own ground result
 * (+0x1a39 grounded, the vectors at +0x1a3c / +0x1a48 / +0x1a60); the descent's end is reported too. */
#define FW_DROP 25.0f
static struct {
    float y[MAXP], from[MAXP];
    int n[MAXP], armed[MAXP], unres[MAXP];
    uint32_t ch[MAXP];
} g_fw;
static void fw_ground(uint32_t ch, char* out, size_t cap) {
    snprintf(out, cap, "gr %d v3c (%.1f %.1f %.1f) v48 (%.1f %.1f %.1f) v60 (%.1f %.1f %.1f)", (int)*(uint8_t*)PTR(ch + 0x1a39),
             (double)rf(ch + 0x1a3c), (double)rf(ch + 0x1a40), (double)rf(ch + 0x1a44), (double)rf(ch + 0x1a48),
             (double)rf(ch + 0x1a4c), (double)rf(ch + 0x1a50), (double)rf(ch + 0x1a60), (double)rf(ch + 0x1a64),
             (double)rf(ch + 0x1a68));
}
static void floor_watch(int k, uint32_t ch, const float pk[3], const float p0[3], int have0) {
    if (!log_level()) return;
    char gr[160];
    fw_ground(ch, gr, sizeof gr);
    if (g_fw.ch[k] != ch) {
        g_fw.ch[k] = ch, g_fw.y[k] = pk[1], g_fw.from[k] = pk[1], g_fw.n[k] = 0, g_fw.armed[k] = 0, g_fw.unres[k] = 0;
        return;
    }
    if (k) {                                    /* an extra Hulk in a room that is not resident has no floor */
        int room = 0, rs = hulk_wasm_stream_room_state(pk, &room);
        int bad = rs == 0 || rs == 2;
        if (bad) {
            if (g_fw.unres[k]++ == 0 || g_fw.unres[k] == 30)
                hulk_coop_logf("hulk: floor: frame %u: UNRES player %d in room %d state %d (update %d) at (%.1f, %.1f, %.1f)\n",
                        SIM->frame, k, room, rs, g_fw.unres[k], (double)pk[0], (double)pk[1], (double)pk[2]);
        } else if (g_fw.unres[k]) {
            hulk_coop_logf("hulk: floor: frame %u: UNRES END player %d in room %d state %d after %d updates, y %.1f\n",
                    SIM->frame, k, room, rs, g_fw.unres[k], (double)pk[1]);
            g_fw.unres[k] = 0;
        }
    }
    float dy = pk[1] - g_fw.y[k];
    g_fw.y[k] = pk[1];
    if (dy < -0.02f && dy > -8.0f) {
        if (g_fw.n[k]++ == 0) g_fw.from[k] = pk[1] - dy;
        if (!g_fw.armed[k] && g_fw.from[k] - pk[1] >= FW_DROP) {
            g_fw.armed[k] = 1;
            int room = 0, rs = hulk_wasm_stream_room_state(pk, &room);
            hulk_coop_logf("hulk: floor: frame %u: FALL player %d: %.1f -> %.1f after %d updates at (%.1f, %.1f) room %d state %d, main y %.1f; %s\n",
                    SIM->frame, k, (double)g_fw.from[k], (double)pk[1], g_fw.n[k], (double)pk[0], (double)pk[2], room, rs,
                    have0 ? (double)p0[1] : 0.0, gr);
        }
    } else {
        if (g_fw.armed[k]) {
            int room = 0, rs = hulk_wasm_stream_room_state(pk, &room);
            /* (wfall1) the ground under him, looked for from just above where the descent began and from 60 above: a
             * surface well above where he stopped is one he went through (BELOW GROUND) */
            float g1 = 0, g2 = 0;
            int h1 = ground_at(pk[0], pk[2], g_fw.from[k] + 1.0f, &g1), h2 = ground_at(pk[0], pk[2], pk[1] + 60.0f, &g2);
            int below = h1 && g1 > pk[1] + 2.0f;
            hulk_coop_logf("hulk: floor: frame %u: FALL END player %d: %.1f -> %.1f in %d updates (dy %.2f) room %d state %d, main y %.1f; "
                    "ground %s%.1f / %s%.1f%s; %s\n",
                    SIM->frame, k, (double)g_fw.from[k], (double)pk[1], g_fw.n[k], (double)dy, room, rs,
                    have0 ? (double)p0[1] : 0.0, h1 ? "" : "none ", (double)g1, h2 ? "" : "none ", (double)g2,
                    below ? " BELOW GROUND" : "", gr);
        }
        g_fw.n[k] = 0, g_fw.armed[k] = 0;
    }
}

/* (wguest1) the leash's feedback: between SOFT_FRAC * leash and the leash an extra Hulk is moved towards the main actor
 * by a step that grows with the distance (the hard put-back at the leash stays as the backstop that keeps his rooms
 * resident), only while his room is resident (the hold at the edge of the rooms is stream's own). The straying player's
 * own pad gets a short tug every 20 updates (rumble.c; picture/feel only). Game state only: pos, dx, dz come from it. */
void hulk_wasm_rumble_leash(int k, uint32_t key, float s);
static void leash_soft(int k, uint32_t ch, const float pk[3], float dx, float dz, float leash) {
    float soft = leash * SOFT_FRAC, d2 = dx * dx + dz * dz;
    if (d2 <= soft * soft) {
        g_co.tether[k] = 0;
        return;
    }
    int room = 0;
    int rs = hulk_wasm_stream_room_state(pk, &room);
    if (rs != 1 && rs != 3) return;
    float d = sqrtf(d2), f = (d - soft) / (leash - soft);
    if (f > 1) f = 1;
    float step = SOFT_STEP * f, pos[3] = {pk[0] - dx / d * step, pk[1], pk[2] - dz / d * step};
    ff_call_this(FN_SET_POS, ch, 1, A(pos));
    if (!g_co.tether[k] && log_level())
        hulk_coop_logf("hulk: coop: frame %u: player %d pulled back (%.0f units from the main actor, leash %.0f)\n", SIM->frame, k,
                (double)d, (double)leash);
    g_co.tether[k] = 1;
    if (SIM->frame % 20 == 0) hulk_wasm_rumble_leash(k, ch ^ 0x4c454153u, 0.25f + 0.5f * f);
}

/* (wguest2, whud1) picture only: the runner's small partner panel on a guest (bottom left): the host's Hulk, his health and
 * its maximum and whether he is down (wguest1's host down), with whether the leash is drawing this guest back. Since
 * whud1 the game's own HUD shows the guest's own health and rage (hulk_wasm_coop_hud_actor), so the panel shows the
 * partner. 0: no extra local Hulk in a session yet. Reads game state, writes none. */
int hulk_wasm_coop_local_vitals(float* health, float* max, int* down, int* tether) {
    int k = g_view;
    uint32_t mainch = hulk_wasm_coop_player(0);
    if (!hulk_net_mask() || k <= 0 || k >= coop_n() || !want(k) || !g_co.p[k].spawned || !mainch || mainch != g_co.main) return 0;
    *health = rf(mainch + CH_HEALTH), *max = rf(mainch + 0x1b10);
    *down = g_co.hd ? 1 : 0, *tether = g_co.tether[k] ? 1 : 0;
    return 1;
}

/* (whud1) the Hulk this peer's HUD gauge (health and rage, HUDOverlay +0x14 for FUN_000cbc40 / FUN_000cc7e0) follows,
 * hud_coop.c: 0 the game's own (the main actor: no co-op, the local view is player 0's, or the local extra Hulk was not
 * made yet), 1 *ch (the local view's extra Hulk, also while he is down or dying: players_update keeps p->ch only while
 * the actor is in the level, so the bar empties), 2 none: his Hulk was removed (waiting to be made again) or the level
 * changed under him (the gauge holds where it was). From game state and the local view only, so a resimulated frame
 * decides as its first pass did. */
int hulk_wasm_coop_hud_actor(uint32_t* ch) {
    int k = g_view;
    if (k <= 0 || k >= coop_n() || !want(k)) return 0;
    const player* p = &g_co.p[k];
    uint32_t mainch = hulk_wasm_coop_player(0);
    if (!mainch || mainch != g_co.main) return p->spawned ? 2 : 0;
    if (p->ch) return *ch = p->ch, 1;
    return p->spawned ? 2 : 0;
}

/* (wguest1) the host's down. SetHealth 0x0003b1c0 (combat.c's hook calls this first): the main actor's health falling to
 * 0 or less while a partner is up is held at 1 and he is down: the game never posts the zero-health event that fails
 * the mission (docs/multiplayer.md 8.1: the script's reaction to it). Script and fall kills do not come through here and
 * still fail the mission. HULK_COOP_HD=0 turns it off; HULK_COOP_HD_WINDOW=S and HULK_COOP_HD_RADIUS=U override the window
 * and radius (tests). */
static float hd_knob(const char* name, float dflt) {
    const char* e = getenv(name);
    return e && *e ? (float)atof(e) : dflt;
}
static int hd_enabled(void) {
    static int v = -1;
    if (v < 0) v = hd_knob("HULK_COOP_HD", 1) != 0;
    return v;
}
static int partner_up(void) {
    for (int k = 1; k < coop_n(); k++)
        if (want(k) && g_co.p[k].ch && !g_co.p[k].down && rd(g_co.p[k].ch + CH_LIFE) == 0) return 1;
    return 0;
}
int hulk_wasm_coop_host_is_down(void) { return g_co.hd; }
void hulk_wasm_coop_host_down(uint32_t ch, float* health) {
    if (g_co.hd || !hd_enabled() || coop_n() < 2 || ch != hulk_wasm_coop_player(0) || !(*health <= 0)) return;
    if (rd(ch + CH_LIFE) != 0 || (int32_t)rd(ch + CH_SLOT) != 0 || !partner_up()) return;
    *health = rf(ch + 0x1b10) * hd_knob("HULK_COOP_HD_SHARE", 0.3f);     /* (a health of 5% froze the tutorial's updates, 30% does not: wguest1) */
    if (!(*health >= 1.0f)) *health = 1.0f;
    g_co.hd = 1, g_co.hd_t = g_co.clock, g_co.hd_prog = 0, g_co.hd_inv = 0;
    if (!getenv("HULK_COOP_HD_NOINV")) {
        ff_call_this(FN_INV_A, ch, 1, 1u);
        ff_call_this(FN_INV_B, ch, 1, 1u);
    }
    if (log_level()) hulk_coop_logf("hulk: coop: frame %u: the host is down (revive window %.0f s)\n", SIM->frame,
            (double)hd_knob("HULK_COOP_HD_WINDOW", HD_WINDOW));
}
/* every update while the host is down: the partners' nearness revives him, the window or the last partner's fall ends it */
static void host_down_update(float dt, uint32_t mainch, int in_game) {
    if (g_co.hd_inv && g_co.clock >= g_co.hd_inv_t) {           /* a revive's invulnerability ends */
        g_co.hd_inv = 0;
        ff_call_this(FN_INV_A, mainch, 1, 0u);
        ff_call_this(FN_INV_B, mainch, 1, 0u);
    }
    if (!g_co.hd) return;
    float p0[3], pk[3];
    uint32_t life = rd(mainch + CH_LIFE);
    if (log_level() >= 2 && SIM->frame % 30 == 0)
        hulk_coop_logf("hulk: coop: frame %u: host down: life %u slot %d health %.0f clock %.1f of %.1f, revive %.1f, partner %d, camera %d\n",
                SIM->frame, life, (int)(int32_t)rd(mainch + CH_SLOT), (double)rf(mainch + CH_HEALTH), (double)(g_co.clock - g_co.hd_t),
                (double)hd_knob("HULK_COOP_HD_WINDOW", HD_WINDOW), (double)g_co.hd_prog, partner_up(), in_game);
    int near = 0;
    if (life == 0 && in_game && actor_pos(mainch, p0)) {
        float r = hd_knob("HULK_COOP_HD_RADIUS", HD_RADIUS);
        for (int k = 1; k < coop_n(); k++) {
            player* p = &g_co.p[k];
            if (!want(k) || !p->ch || p->down || !actor_pos(p->ch, pk)) continue;
            float dx = pk[0] - p0[0], dy = pk[1] - p0[1], dz = pk[2] - p0[2];
            if (dx * dx + dy * dy + dz * dz <= r * r) near = 1;
        }
    }
    g_co.hd_prog = near ? g_co.hd_prog + dt : (g_co.hd_prog > dt ? g_co.hd_prog - dt : 0);
    uint32_t zero = 0;
    if (life == 0 && g_co.hd_prog >= HD_REVIVE) {               /* revived: half health, a few seconds of invulnerability */
        float half = rf(mainch + 0x1b10) * 0.5f;
        uint32_t hb;
        memcpy(&hb, &half, 4);
        g_co.hd = 0;
        ff_call_this(0x0003b1c0u, mainch, 2, hb, 1u);
        g_co.hd_inv = 1, g_co.hd_inv_t = g_co.clock + INV_SECONDS;
        if (log_level()) hulk_coop_logf("hulk: coop: frame %u: the host is revived after %.1f s (health %.0f)\n", SIM->frame,
                (double)(g_co.clock - g_co.hd_t), (double)rf(mainch + CH_HEALTH));
    } else if (life != 0 || !partner_up() || g_co.clock - g_co.hd_t >= hd_knob("HULK_COOP_HD_WINDOW", HD_WINDOW)) {
        g_co.hd = 0;                                            /* the window is out: the original's death runs */
        ff_call_this(FN_INV_A, mainch, 1, 0u);
        ff_call_this(FN_INV_B, mainch, 1, 0u);
        if (log_level()) hulk_coop_logf("hulk: coop: frame %u: the host's revive window is over: he dies\n", SIM->frame);
        if (life == 0) ff_call_this(0x0003b1c0u, mainch, 2, zero, 1u);
    }
}

/* HULK_COOP_TEST_HOSTDOWN=F (tests): at the first update from frame F the host's health is set to 0 as damage would */
static void host_down_test(uint32_t mainch) {
    static int f = -2;
    if (f == -2) f = getenv("HULK_COOP_TEST_HOSTDOWN") ? atoi(getenv("HULK_COOP_TEST_HOSTDOWN")) : -1;
    if (f < 0 || (int)SIM->frame < f || g_co.hd || !g_co.p[1].ch) return;
    static int done;
    if (done) return;
    done = 1;
    float h = 0;
    if (getenv("HULK_COOP_TEST_HP")) h = (float)atof(getenv("HULK_COOP_TEST_HP"));    /* (diagnosis: a plain health set) */
    else hulk_wasm_coop_host_down(mainch, &h);
    uint32_t hb;
    memcpy(&hb, &h, 4);
    ff_call_this(0x0003b1c0u, mainch, 2, hb, 1u);
}

/* (whud1) HULK_COOP_TEST_GUESTHP=F:HP[,F:HP...] (tests): at frame F (every pass of it: a resimulation sets it again) player
 * 1's health is set to HP as damage would (SetHealth 0x0003b1c0), so his own HUD gauge moves while the host's does not */
static void guest_hp_test(void) {
    static const char* e = (const char*)1;
    if (e == (const char*)1) e = getenv("HULK_COOP_TEST_GUESTHP");
    if (!e || !g_co.p[1].ch || g_co.p[1].down) return;
    for (const char* q = e; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : 0) {
        if ((uint32_t)atoi(q) != SIM->frame || !strchr(q, ':')) continue;
        float h = (float)atof(strchr(q, ':') + 1);
        uint32_t hb;
        memcpy(&hb, &h, 4);
        ff_call_this(0x0003b1c0u, g_co.p[1].ch, 2, hb, 1u);
        hulk_coop_logf("hulk: coop: frame %u: test: player 1's health set to %.0f (now %.0f of %.0f)\n", SIM->frame,
                       (double)h, (double)rf(g_co.p[1].ch + CH_HEALTH), (double)rf(g_co.p[1].ch + 0x1b10));
    }
}

/* (wchal1) Challenges (chapter 10's side missions, docs/multiplayer.md 31). A challenge starts with a level load (a
 * marker's gfm_SetNextMission + MISSION_NEXT), so the extras are made at the main actor's side once he is in play after
 * its intro, as at any load. Two more rules:
 *   - a scripted move of the main actor (am_SetActorPosition: the field goals put him back on the tee before every kick;
 *     any mission's warp) of more than TELEPORT units in one update takes every extra Hulk along, beside him, at once;
 *   - in the solo challenges below an extra Hulk would take or spoil the one object the challenge is about (the ball, the
 *     car to kick, the soldier to juggle or bat, the ambulance) or could not take part at all (one jump into the flares):
 *     while the game flow's mission is one of them the extras are not in the world and their players watch the host
 *     (their picture falls back to the game camera, as for a downed player); they are made again beside the host when
 *     the game leaves it (its end, a load back to the city).
 * Both decide from game state only (the main actor's place, the flow manager's chapter and mission), so every peer
 * agrees. HULK_COOP_CHAL=0 turns both off (A/B). */
static const uint8_t k_solo[] = {1, 24, 27, 32, 37, 38, 39, 40, 41, 45};
int bkm_game_key(void);                 /* break_mission.c: the game flow's chapter << 8 | mission (-1: none) */
static int chal_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_COOP_CHAL") ? atoi(getenv("HULK_COOP_CHAL")) != 0 : 1;
    return on;
}
static int solo_challenge(void) {
    int key = bkm_game_key();
    if (!chal_on() || key < 0 || key >> 8 != 10) return 0;
    for (size_t i = 0; i < sizeof k_solo; i++)
        if ((key & 0xff) == k_solo[i]) return 1;
    return 0;
}
/* every extra Hulk in the world farther than MIN_D from the main actor at p0 put beside him (his own facing: the camera
 * has not followed him yet) */
static void bring_along(uint32_t mainch, const float p0[3], float min_d, const char* why) {
    uint32_t node = rd(mainch + 0x10), dr = node ? rd(node + 0x18) : 0;
    float fx = dr ? rf(dr + 0x30) : 0, fz = dr ? rf(dr + 0x38) : 1, fl = sqrtf(fx * fx + fz * fz);
    if (!(fl > 1e-3f)) fx = 0, fz = 1, fl = 1;
    fx /= fl, fz /= fl;
    for (int k = 1; k < coop_n(); k++) {
        player* p = &g_co.p[k];
        float pk[3];
        if (!p->ch || p->down || find_actor(name_of(k)) != p->ch || !actor_pos(p->ch, pk)) continue;
        float dx = pk[0] - p0[0], dz = pk[2] - p0[2], d = sqrtf(dx * dx + dz * dz);
        if (d <= min_d) continue;
        float side = (k == 1 ? -1.0f : 1.0f) * SIDE;
        float pos[3] = {p0[0] + fz * side, p0[1] + 1.0f, p0[2] - fx * side};
        ff_call_this(FN_SET_POS, p->ch, 1, A(pos));
        wf(p->ch + CH_VELOCITY, 0), wf(p->ch + CH_VELOCITY + 4, 0), wf(p->ch + CH_VELOCITY + 8, 0);
        p->yaw = atan2f(fx, fz);
        g_co.safe_ok[k] = 0, g_co.hold_n[k] = 0, g_co.tether[k] = 0;
        if (log_level())
            hulk_coop_logf("hulk: coop: frame %u: player %d brought along (%s; he was %.0f units away)\n", SIM->frame, k, why,
                    (double)d);
    }
}

static void players_update(float dt) {
    uint32_t mainch = hulk_wasm_coop_player(0);
    if (!mainch) {
        if (g_co.hd && log_level()) hulk_coop_logf("hulk: coop: frame %u: no main actor while the host is down\n", SIM->frame);
        g_co.settle = 0;
        return;
    }
    if (mainch != g_co.main) {                                  /* a new level (or the first): the extras are gone */
        g_co.main = mainch;
        g_co.settle = 0;
        for (int k = 1; k < MAXP; k++) g_co.p[k].ch = 0, g_co.p[k].down = 0, g_co.p[k].spawned = 0;
        g_co.main_health = rf(mainch + CH_HEALTH);
        g_co.calm_t = g_co.clock;
        g_co.hd = g_co.hd_inv = 0;
        g_co.tether[1] = g_co.tether[2] = 0;
        g_co.m_ok = 0;
        g_co.slot0_prev = 0;
    }
    float h = rf(mainch + CH_HEALTH);
    if (h < g_co.main_health) g_co.calm_t = g_co.clock;
    g_co.main_health = h;
    int32_t slot0 = (int32_t)rd(mainch + CH_SLOT);
    int in_play = slot0 == 0 && game_camera() && rd(mainch + CH_LIFE) == 0;
    g_co.settle = in_play ? g_co.settle + 1 : 0;
    float p0[3];
    int have0 = actor_pos(mainch, p0);
    int n = coop_n();
    if (chal_on() && have0 && g_co.m_ok && n > 1) {              /* (wchal1) a scripted move: the extras come along */
        float dx = p0[0] - g_co.m_pos[0], dy = p0[1] - g_co.m_pos[1], dz = p0[2] - g_co.m_pos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        float lim = TELEPORT + 100.0f * dt;                     /* (a long update: no Hulk covers 100 units a second) */
        if (d2 > lim * lim) bring_along(mainch, p0, 0, "the main actor was moved");
    }
    /* (wchal1) control given back after a cutscene or an intro (it may have walked or carried the main actor away):
     * an extra Hulk left far behind is put beside him at once, not by the leash later */
    if (chal_on() && have0 && n > 1 && slot0 >= 0 && g_co.slot0_prev < 0 && g_co.m_ok)
        bring_along(mainch, p0, REJOIN, "control back after a cutscene");
    g_co.slot0_prev = slot0;
    g_co.m_ok = have0;
    if (have0) memcpy(g_co.m_pos, p0, sizeof p0);
    int solo = solo_challenge();
    if (solo != g_co.solo) {
        g_co.solo = solo;
        if (log_level())
            hulk_coop_logf("hulk: coop: frame %u: %s (mission %04x)\n", SIM->frame,
                    solo ? "a solo challenge: the partners watch the host" : "the solo challenge is over", bkm_game_key());
    }
    host_down_update(dt, mainch, g_co.hd ? game_camera() : 0);
    host_down_test(mainch);
    guest_hp_test();
    if (n > 1 && in_play && have0) floor_watch(0, mainch, p0, p0, have0);
    /* (wcoop3b) a player above the highest one still wanted (slot 2 leaving while slot 1 plays on) is past n: the
       loop below never saw him, and his Hulk stayed in the world */
    for (int k = n; k < MAXP; k++)
        if (g_co.p[k].ch || g_co.p[k].spawned) remove_player(k);
    for (int k = 1; k < n; k++) {
        player* p = &g_co.p[k];
        if (!want(k) || solo) {                                 /* (wnet2) his player left the session: no Hulk; */
            remove_player(k);                                   /* (wchal1) a solo challenge: he watches the host */
            continue;
        }
        if (p->ch && !p->down) {
            uint32_t found = find_actor(name_of(k));
            if (found != p->ch && chal_on()) {
                /* (wchal1) alive and gone: the level went (a reload: a challenge's or a mission's retry, a challenge's
                 * start or end) while the main actor's object came back at the same address. Made again at his side
                 * once he is in play, as after any load (not the down rule's respawn behind him 5 s later) */
                p->ch = 0, p->spawned = 0;
                g_co.settle = 0;
                if (log_level())
                    hulk_coop_logf("hulk: coop: frame %u: player %d went with the level: made again beside the main actor\n",
                            SIM->frame, k);
                continue;
            }
            if (found != p->ch || rd(p->ch + CH_LIFE) != 0) {   /* dead, removed */
                p->down = 1;
                p->down_t = g_co.clock;
                if (log_level()) {
                    float q[3] = {0, 0, 0};
                    int room = 0, rs = found == p->ch && actor_pos(p->ch, q) ? hulk_wasm_stream_room_state(q, &room) : -2;
                    hulk_coop_logf("hulk: coop: frame %u: player %d down (%s, life %d; room %d state %d at %.1f %.1f %.1f)\n",
                            SIM->frame, k, found != p->ch ? "removed" : "dead",
                            found == p->ch ? (int)rd(p->ch + CH_LIFE) : -1, room, rs, (double)q[0], (double)q[1], (double)q[2]);
                }
                if (found != p->ch) p->ch = 0;
            }
        }
        if (p->down && p->ch && find_actor(name_of(k)) != p->ch) p->ch = 0;     /* (removed while down) */
        if (!p->ch || p->down) {
            if (g_co.settle < SETTLE || p->ch) continue;        /* (a dying body still in the world: wait) */
            if (!p->spawned) spawn(k, 0);
            else if (p->down) {
                float t = g_co.clock - p->down_t;
                if ((t >= RESPAWN_MIN && g_co.clock - g_co.calm_t >= CALM) || t >= RESPAWN_MAX) spawn(k, 1);
            } else
                spawn(k, 1);
            continue;
        }
        uint32_t ch = p->ch;
        if (p->inv && g_co.clock >= p->inv_t) {                 /* (waudit1) the respawn's invulnerability ends */
            p->inv = 0;
            ff_call_this(FN_INV_A, ch, 1, 0u);
            ff_call_this(FN_INV_B, ch, 1, 0u);
            if (log_level()) hulk_coop_logf("hulk: coop: frame %u: player %d vulnerable again (counters %u, %u)\n", SIM->frame, k,
                    rd(ch + 0x114), rd(ch + 0x1b1c));
        }
        if (hulk_wasm_skin_reskin(k)) {                         /* (wskin1) a comic's skin: made again with it */
            remove_player(k);
            continue;
        }
        int32_t want = slot0 >= 0 ? k : -1;                     /* a cutscene takes every Hulk's control */
        if ((int32_t)rd(ch + CH_SLOT) != want) *(int32_t*)PTR(ch + CH_SLOT) = want;
        float pk[3];
        if (in_play && have0 && actor_pos(ch, pk)) {
            floor_watch(k, ch, pk, p0, have0);
            /* (wfloor2) a room that is not resident has no floor: an extra Hulk who walks, jumps or lands into one
             * would fall through the world until stream.c puts him back (45 updates), so he is held where he last
             * stood in a resident room, stopped, until his room is there. Game state only. */
            {
                int hroom = 0, hrs = hulk_wasm_stream_room_state(pk, &hroom);
                if (hrs == 0 || hrs == 2) {
                    if (g_co.safe_ok[k] && g_co.hold_n[k] < HOLD_MAX) {
                        float sp[3] = {g_co.safe[k][0], g_co.safe[k][1], g_co.safe[k][2]};
                        ff_call_this(FN_SET_POS, ch, 1, A(sp));
                        wf(ch + CH_VELOCITY, 0), wf(ch + CH_VELOCITY + 4, 0), wf(ch + CH_VELOCITY + 8, 0);
                        if (g_co.hold_n[k]++ == 0 && log_level())
                            hulk_coop_logf("hulk: coop: frame %u: player %d held at the edge of the resident rooms (room %d state %d)\n",
                                    SIM->frame, k, hroom, hrs);
                        pk[0] = sp[0], pk[1] = sp[1], pk[2] = sp[2];
                    }
                } else if (hrs > 0) {
                    memcpy(g_co.safe[k], pk, sizeof pk);
                    g_co.safe_ok[k] = 1;
                    g_co.hold_n[k] = 0;
                }
            }
            float dx = pk[0] - p0[0], dz = pk[2] - p0[2], leash = leash_units();
            if (pk[1] < FALL_Y) put_back(k, ch, "fell");
            else if (dx * dx + dz * dz > leash * leash) put_back(k, ch, "leash");
            else if (hulk_wasm_stream_put_back(k)) put_back(k, ch, "stream");
            else leash_soft(k, ch, pk, dx, dz, leash);
        }
        spread_test(k, ch, p0, have0 && in_play);
        walk_test(k, ch, p0, have0 && in_play);
        update_camera(k, ch, dt);
        if (log_level() >= 2 && SIM->frame % 30 == 0 && actor_pos(ch, pk))
            hulk_coop_logf("hulk: coop: frame %u: player %d at (%.1f, %.1f, %.1f) health %.0f (host %.0f) yaw %.2f slot %d\n",
                    SIM->frame, k, (double)pk[0], (double)pk[1], (double)pk[2], (double)rf(ch + CH_HEALTH),
                    (double)rf(mainch + CH_HEALTH), (double)p->yaw, (int)(int32_t)rd(ch + CH_SLOT));
    }
}

/* ---------------------------------------------------------------------------------------------- the local view */
/* put the logic view back as the update left it (the frame's end, and before the next update) */
void hulk_wasm_coop_view_restore(void) {
    if (!g_co.view_on) return;
    g_co.view_on = 0;
    uint32_t v = rd(VIEW_PTR);
    if (v && v == g_co.view_obj) memcpy(PTR(v), g_co.view_base, VIEW_SIZE);
}
void hulk_wasm_traversal_render_end(void);   /* traversal.c */
static void view_apply(void) {
    uint32_t v = rd(VIEW_PTR);
    if (!v) return;
    memcpy(g_co.view_base, PTR(v), VIEW_SIZE);                  /* (whatever the view: the same bytes come back) */
    g_co.view_obj = v;
    g_co.view_on = 1;
    int k = g_view;
    float cam[16];
    if (k <= 0 || k >= coop_n() || !want(k) || !g_co.p[k].ch || g_co.p[k].down || !game_camera() || !picture_camera(k, cam, 1)) return;
    /* (wcam1) traversal.c's pull-back and wider field of view follow the main actor's charge sprint: not this picture's */
    if (pic_on()) {
        hulk_wasm_traversal_render_end();
        memcpy(g_co.view_base, PTR(v), VIEW_SIZE);
    }
    float pre[3] = {cam[12], cam[13], cam[14]};
    camera_clear(k, cam);
    /* (wcam1) HULK_COOP_CAMLOG=1: one line a picture: the camera's offset from Hulk k before the ground clear, its
     * forward row's y, the clear's move, the game camera's offset from the main actor and its forward y, k's yaw, both
     * Hulks' speeds and the field of view (build/wcam1/scripts/camstat.py sums them) */
    if (getenv("HULK_COOP_CAMLOG")) {
        float pk[3], p0[3], *m = (float*)PTR(v + LV_MATRIX);
        uint32_t c0 = hulk_wasm_coop_player(0);
        if (actor_pos(g_co.p[k].ch, pk) && c0 && actor_pos(c0, p0)) {
            float ox = pre[0] - pk[0], oy = pre[1] - pk[1], oz = pre[2] - pk[2];
            float hx = m[12] - p0[0], hy = m[13] - p0[1], hz = m[14] - p0[2];
            uint32_t ch = g_co.p[k].ch;
            fprintf(stderr, "hulk: camlog: frame %u k %d off %.3f %.3f %.3f hd %.3f pitch %.4f clear %.3f %.3f %.3f "
                    "host hd %.3f hy %.3f hpitch %.4f yaw %.4f vk %.2f v0 %.2f fov %.4f\n", SIM->frame, k, (double)ox,
                    (double)oy, (double)oz, (double)sqrtf(ox * ox + oz * oz), (double)cam[9], (double)(cam[12] - pre[0]),
                    (double)(cam[13] - pre[1]), (double)(cam[14] - pre[2]), (double)sqrtf(hx * hx + hz * hz), (double)hy,
                    (double)m[9], (double)g_co.p[k].yaw,
                    (double)sqrtf(rf(ch + CH_VELOCITY) * rf(ch + CH_VELOCITY) + rf(ch + CH_VELOCITY + 8) * rf(ch + CH_VELOCITY + 8)),
                    (double)sqrtf(rf(c0 + CH_VELOCITY) * rf(c0 + CH_VELOCITY) + rf(c0 + CH_VELOCITY + 8) * rf(c0 + CH_VELOCITY + 8)),
                    (double)rf(v + LV_FOV));
        }
    }
    memcpy(PTR(v + LV_MATRIX), cam, 64);
    *(uint8_t*)PTR(v + LV_STALE) = 0;
}

/* (wmap1) the minimap (gfx/minimap.c; picture only, host state): the session's Hulks for the map's draw. Returns the
 * Hulks in the session (0 outside one) and fills ch[k] (his character, 0: none or down), *local (the Hulk this
 * instance's picture follows: g_view when he is up and the game camera is active, else 0, the main actor) and fwd, the
 * forward row of that Hulk's camera as the picture shows it (the logic view's own for the main actor). */
int hulk_wasm_coop_map_info(uint32_t ch[MAXP], int* local, float fwd[3]) {
    int n = coop_n();
    if (n < 2) return 0;
    for (int k = 0; k < MAXP; k++) ch[k] = k < n ? hulk_wasm_coop_player(k) : 0;
    uint32_t v = rd(VIEW_PTR);
    int k = g_view;
    *local = 0;
    if (v) memcpy(fwd, PTR(v + LV_MATRIX + 32), 12);
    if (k > 0 && k < n && want(k) && g_co.p[k].ch && !g_co.p[k].down && game_camera()) {
        float cam[16];
        if (player_camera(k, cam, 0)) {
            *local = k;
            memcpy(fwd, cam + 8, 12);
        }
    }
    return n;
}

/* (waudio1) the listener of this instance's Spatial Audio (gfx/audio.c): 1 and the game camera's and the local view's
 * camera-to-world matrices while the picture follows another player's Hulk, whether or not the local camera is in the
 * logic view right now (read only; host state) */
int hulk_wasm_coop_listen_xform(float game[16], float local[16]) {
    int k = g_view;
    uint32_t v = rd(VIEW_PTR);
    if (!v || k <= 0 || k >= coop_n() || !want(k) || !g_co.p[k].ch || g_co.p[k].down || !game_camera()) return 0;
    if (g_co.view_on && v == g_co.view_obj && memcmp(g_co.view_base + LV_MATRIX, PTR(v + LV_MATRIX), 64)) {
        memcpy(game, g_co.view_base + LV_MATRIX, 64);           /* (view_apply put the local camera in) */
        memcpy(local, PTR(v + LV_MATRIX), 64);
        return 1;
    }
    memcpy(game, PTR(v + LV_MATRIX), 64);
    return picture_camera(k, local, 0);
}

/* The render function's entry (camera.c's hook on 0x001c3e10) to World::Render's end (draw_distance.c's): the local
 * view is in the logic view only while the world is drawn (wdesync2); the rest of the render function advances the
 * particle generators by the view. It used to go in at the update's end, but CGame's tick (0x00087630) runs the sound and effects
 * managers' update (0x001eb2a0 -> 0x001f22f0) after UpdateSimulation, which reads the logic view and draws from the
 * gameplay RNG (0x4e5ad0) and pure3d's particle generators (0x554be4) by what it sees: with each peer's picture on its
 * own Hulk, a host sprinting off parted the peers' particle generators (coop:9000:2, "desync" at 4440) and then their
 * gameplay RNG (3 peers, ~4,500-7,000). What the render function itself leaves in game state is put right below
 * (wdesync3: the particle generators, the view's frustum, World::Render's culled branch); still view-dependent: the
 * poses evaluated while drawing (docs/multiplayer.md "Local view"). HULK_COOP_RNG_LOG=1 logs a frame whose drawing moved the gameplay RNG while
 * a local view was in (=2: the particle generators too, which the world's drawing moves by itself). */
static uint8_t g_rng_seen[8 + 40];
static int rng_log(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_COOP_RNG_LOG") ? atoi(getenv("HULK_COOP_RNG_LOG")) : 0;
    return l;
}
void hulk_wasm_coop_render_begin(void) {
    if (coop_n() < 2) return;
    view_apply();
    if (rng_log()) memcpy(g_rng_seen, PTR(0x004e5ad0u), 8), memcpy(g_rng_seen + 8, PTR(0x00554be4u), 40);
}
void hulk_wasm_coop_render_end(void) {
    int l = g_co.view_on ? rng_log() : 0;
    if (l && memcmp(g_rng_seen, PTR(0x004e5ad0u), 8))
        fprintf(stderr, "hulk: coop-view: frame %u: the world's drawing moved the gameplay RNG (local view %d)\n",
                SIM->frame, g_view);
    else if (l >= 2 && memcmp(g_rng_seen + 8, PTR(0x00554be4u), 40))
        fprintf(stderr, "hulk: coop-view: frame %u: the world's drawing moved the particle generators (local view %d)\n",
                SIM->frame, g_view);
    hulk_wasm_coop_view_restore();
}
/* (wdesync6) The guards below (the drawing's leftovers put right, the particle controllers advanced in the simulation)
 * hold in an online session and whenever co-op Hulks exist (the developer's dev_coop_local, HULK_COOP_FROM in a replay):
 * until wdesync6 they held in sessions only, so the developer's local views 0 and 1 parted (play3 with two Hulks: a
 * particle tag at 1,337, the Hulks at 4,399) and §17's views-0/1 check could not see a session's view dependence. One
 * Hulk outside a session (faithful runs, replays, play3): off, as before. */
static int view_guard(void) { return hulk_net_mask() != 0 || coop_n() >= 2; }
/* (wdesync3) In a session nothing a peer's own picture does may stay in the simulation's state. Two things the
 * render function leaves behind are put right here (camera.c calls these around it, draw_distance.c at World::Render's
 * end); docs/multiplayer.md "Local view".
 *
 * The logic view's frustum: the CameraState at the view's +0 (built by 0x001c1f30 from the view's matrix, field of
 * view and planes +0x5c..+0x68 whenever the view's built byte +0x6c is 0) is the one the simulation culls by too (the
 * visibility test 0x001c4010 of the props' streaming 0x001e6390, the vehicles' update 0x00084c40 and the AI; the
 * vehicle spawner's road check 0x0007c5b0 reads its planes directly, never asking whether they are built). The render
 * function builds it from the picture's camera (a guest's local view, traversal.c's pull-back, camera.c's own), and
 * the view's bytes coming back leave it so. Once the view is back, the frustum is built again from the view's own
 * bytes, on every peer (the same bytes give the same frustum), as the original's render leaves it built from the game
 * camera. */
void hulk_wasm_coop_ctx_rebuild(void) {
    if (!view_guard()) return;
    uint32_t v = rd(VIEW_PTR);
    if (!v || !rd(v)) return;
    ff_call_this(0x001c1f30u, rd(v), 5, v + LV_MATRIX, rd(v + 0x5c), rd(v + 0x60), rd(v + 0x64), rd(v + 0x68));
}
/* pure3d's particle generators (0x554be4, 40 bytes: the six in a row): each peer draws the particle systems its own
 * picture sees, and drawing one steps the generators, so with each guest's picture on his own Hulk the peers'
 * generators parted (coop-sprint:12000:3: "PARTICLE" at 3,840 on every run). While the render function runs the
 * generators hold this peer's own state (host state, carried on from frame to frame: what is drawn may differ), and
 * the shared one, which only the simulation steps, comes back after it. */
#define PRNG_ADDR 0x00554be4u
#define PRNG_BYTES 40
static uint8_t g_prng_mine[PRNG_BYTES], g_prng_shared[PRNG_BYTES];
static int g_prng_in, g_prng_have;
void hulk_wasm_coop_prng_begin(void) {
    if (!view_guard() || g_prng_in) return;
    memcpy(g_prng_shared, PTR(PRNG_ADDR), PRNG_BYTES);
    if (!g_prng_have) memcpy(g_prng_mine, g_prng_shared, PRNG_BYTES), g_prng_have = 1;
    memcpy(PTR(PRNG_ADDR), g_prng_mine, PRNG_BYTES);
    g_prng_in = 1;
}
/* (wdesync6) HUDOverlay's update (hud_coop.c's hook on vfunc_3 0x000d0240) runs in the simulation, but whud1's gauge
 * (FUN_000cbc40) follows each peer's own Hulk: it sets its animated parts' frames (SimpleFrameController::vfunc_14
 * 0x00285930 on the gauge's ParticleControllers), and the parts, advanced in the simulation (the hook above), emit from
 * the particle generators: with local views 0 and 1 the generators parted (play3 with the developer's Hulks from 38,000:
 * the gauge's rage part set to frame 100 on view 1 only, the particle tag parted at 37,955). So while the HUD updates,
 * the generators are this peer's own, as while it draws: the HUD's particles never step the shared ones. 1: begun. */
int hulk_wasm_coop_prng_hud_begin(void) {
    if (g_prng_in) return 0;
    hulk_wasm_coop_prng_begin();
    return g_prng_in;
}
void hulk_wasm_coop_prng_end(void) {
    if (!g_prng_in) return;
    g_prng_in = 0;
    memcpy(g_prng_mine, PTR(PRNG_ADDR), PRNG_BYTES);
    memcpy(PTR(PRNG_ADDR), g_prng_shared, PRNG_BYTES);
}
/* World::Render's culled branch 0x001c4b20 (an active Render::Object out of the picture: its fade blend at +0x80 jumps
 * to its target +0x84, the rate +0x88 goes to 0, +0xac counts) is game state the props' streaming 0x001e6390 reads: a
 * prop whose fade has run out is deinstanced. Taken by each peer's own picture, peers instanced and freed other props
 * (the Prop heap's chunks parted ~50 frames into a far-apart sprint; coop-sprint:12000:3, MISPREDICT=5, desynced at
 * 5,460 on mac2). So in a session the branch is put off while World::Render runs (the entry hook below, tools/
 * wasm_port.py GFX_APP_HOOKS) and, once the view and its frustum are back, every active object on World::Render's list
 * (its +0x138, count +0x538, active byte +0xa8) whose sphere (0x001c4b50) the game camera's frustum (the view's own
 * test 0x001c4010) does not see takes it, on every peer alike. The picture is drawn by its own camera as before. */
static int g_cull_defer;
void ffgo_001c4b20(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_cull(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (g_cull_defer) return;
    ffgo_001c4b20(ecx, edx, st, rb);
}
void hulk_wasm_coop_cull_begin(void) { g_cull_defer = view_guard(); }
void hulk_wasm_coop_pose_restore(int end);
static uint32_t g_pose_hold;
void hulk_wasm_coop_cull_end(uint32_t mgr) {
    hulk_wasm_coop_pose_restore(0);             /* (wdesync4: the drawing's poses back first; the culling's own stay) */
    if (!g_cull_defer) return;
    uint32_t hold = g_pose_hold;
    g_pose_hold = 0;
    g_cull_defer = 0;
    uint32_t v = rd(VIEW_PTR), n = rd(mgr + 0x538);
    if (!v || n > 0x100) {
        g_pose_hold = hold;
        return;
    }
    static float sph[4];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t m = rd(mgr + 0x138 + 4 * i);
        if (!m || !*(uint8_t*)PTR(m + 0xa8)) continue;
        memset(sph, 0, sizeof sph);
        ff_call_this(0x001c4b50u, m, 1, A(sph));
        if (!(ff_call_this(0x001c4010u, v, 1, A(sph)) & 0xff)) ff_call_this(0x001c4b20u, m, 0);
    }
    g_pose_hold = hold;
}
/* (wdesync4) Poses. A pure3d::Pose (+0x0c bones; +0x10 n*16 and +0x14 n*64 the local pose in two forms, +0x18 n*16
 * (optional) and +0x1c n*64 the world pose; +0x20/+0x22/+0x23 dirty flags, +0x24 a count of evaluations) is evaluated
 * by 0x00284820 (its inlined twins 0x00284860 / 0x002848b0 read a bone after it): each of its four steps runs only when
 * its flag is set, so an evaluation is a pure function of the local pose, but drawing evaluates what each peer's own
 * picture draws (PolySkin::vfunc_8 0x002b7900, the composite drawables, the shadow skins) and the simulation reads the
 * world pose later (the culling sphere 0x001c4b50 of the deferred culled branch, attachments, physics). With each
 * guest's picture on his own Hulk the peers' poses (Persistent heap) parted. The actors' poses (CCharacter +0x120) are
 * already clean when drawn (the simulation evaluates them: a far-apart sprint's drawing found none of them dirty), so
 * the drawing changes their count and each PolySkin's bone list (+0x58: 64-byte matrices from +8 to +0xc, filled from
 * the pose by its display); the poses it does evaluate (0..17 a frame) are props' and other drawables'. PolySkin's
 * +0x6c / +0x70 (slot 6 called with (0, 1) before the pose) were null on every PolySkin drawn there. So in a session,
 * while the render function runs, every pose an evaluation touches and every bone list a PolySkin's display fills is
 * saved first and put back after the drawing (World::Render's end, before the deferred culling, whose own evaluations
 * stay; the render function's end): the drawing leaves no pose state behind, on every peer alike (frame-end snapshots
 * of a far-apart 3-peer sprint: every pose's words and arrays agree; before, the counts and the bone lists differed).
 * Still each peer's own: the shadow skins' caches and volumes (ShadowSkinImpl::vfunc_6 0x002b6f30 -> 0x002b57d0, the
 * Persistent heap's ShadowMesh vertices) and the Rendering heap's display lists, written only by the drawing.
 * Host state: the saves live only during one render function. */
#define POSE_SAVES 4096                 /* (waudit1: 512 and 4 MB before; a full table is reported, never silent) */
#define POSE_POOL (8u << 20)
static struct { uint32_t addr, n, at, late; } g_psave[POSE_SAVES];
static uint8_t* g_ppool;
static uint32_t g_pn, g_pused, g_pose_full, g_pose_lost, g_pose_cap = POSE_SAVES;
/* HULK_COOP_POSE_CAP=N (tests): at most N saves, to see the full table's report */
static uint32_t pose_cap(void) {
    static int on;
    if (!on) {
        on = 1;
        const char* e = getenv("HULK_COOP_POSE_CAP");
        if (e && atoi(e) > 0 && (uint32_t)atoi(e) < POSE_SAVES) g_pose_cap = (uint32_t)atoi(e);
    }
    return g_pose_cap;
}
static void psave(uint32_t addr, uint32_t n, uint32_t late) {
    if (!addr || !n || n > (1u << 20)) return;
    for (uint32_t i = 0; i < g_pn; i++)
        if (g_psave[i].addr == addr) return;
    if (!g_ppool) g_ppool = malloc(POSE_POOL);
    if (!g_ppool || g_pn >= pose_cap() || g_pused + n > POSE_POOL) {
        g_pose_full++;
        return;
    }
    g_psave[g_pn].addr = addr, g_psave[g_pn].n = n, g_psave[g_pn].at = g_pused, g_psave[g_pn].late = late;
    memcpy(g_ppool + g_pused, PTR(addr), n);
    g_pused += (n + 3) & ~3u, g_pn++;
}
static void pose_save(uint32_t pose) {
    uint32_t n = pose ? rd(pose + 0xc) : 0;
    if (!n || n > 512) return;
    psave(pose + 0x20, 8, 0);
    psave(rd(pose + 0x10), n * 16, 0);
    psave(rd(pose + 0x14), n * 64, 0);
    psave(rd(pose + 0x18), n * 16, 0);
    psave(rd(pose + 0x1c), n * 64, 0);
}
void hulk_wasm_coop_pose_begin(void) { g_pose_hold = (uint32_t)view_guard(), g_pn = g_pused = 0; }
/* the drawing's pose state back (World::Render's end; the render function's end, which also stops the saving) */
void hulk_wasm_coop_pose_restore(int end) {
    /* (wvis2) The bone lists (late) stay until the render function's end: the skinned primitives hand their matrices
     * to the pddi front end when pure3d's display lists are flushed, after World::Render, so lists put back at
     * World::Render's end drew every Hulk the game had not made before the first frame (an extra co-op Hulk) with
     * the matrices of its creation: invisible. The poses go back at World::Render's end as they did (the deferred
     * culling reads them); a pose restored there, its list already filled from it, is not read again by the drawing. */
    for (uint32_t i = g_pn; i-- > 0;)
        if (g_psave[i].addr && (end || !g_psave[i].late)) memcpy(PTR(g_psave[i].addr), g_ppool + g_psave[i].at, g_psave[i].n);
    if (g_pose_full) {      /* (waudit1) a save that did not fit leaves that pose's drawing in game state: a desync waits */
        static uint32_t last_say;
        g_pose_lost += g_pose_full;
        if (!last_say || SIM->frame - last_say >= 300 || SIM->frame < last_say) {
            last_say = SIM->frame ? SIM->frame : 1;
            fprintf(stderr, "hulk: coop: WARNING frame %u: %u pose saves did not fit (%u of %u slots, %u KiB used; %u lost in all): "
                    "this peer's drawing now leaves poses in the game state and a DESYNC may follow\n", SIM->frame,
                    g_pose_full, g_pn, pose_cap(), g_pused >> 10, g_pose_lost);
        }
    }
    g_pose_full = 0;
    if (!end) {
        for (uint32_t i = 0; i < g_pn; i++)
            if (!g_psave[i].late) g_psave[i].addr = 0;      /* (put back: a later save of it is a new one) */
        return;
    }
    g_pn = g_pused = 0;
    g_pose_hold = 0;
}
void ffgo_00284820(uint32_t, uint32_t, void*, void*);
void ffgo_00284860(uint32_t, uint32_t, void*, void*);
void ffgo_002848b0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_pose(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (g_pose_hold) pose_save(ecx);
    ffgo_00284820(ecx, edx, st, rb);
}
void ffh_hulk_app_coop_pose_bone(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (g_pose_hold) pose_save(ecx);
    ffgo_00284860(ecx, edx, st, rb);
}
void ffh_hulk_app_coop_pose_bone2(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    if (g_pose_hold) pose_save(ecx);
    ffgo_002848b0(ecx, edx, st, rb);
}
/* PolySkin::vfunc_8 (skins.c's hook calls this first): its bone list and its pose */
void hulk_wasm_coop_pose_skin(uint32_t ps) {
    if (!g_pose_hold || !ps) return;
    uint32_t bl = rd(ps + 0x58), a = bl ? rd(bl + 8) : 0, b = bl ? rd(bl + 0xc) : 0;
    if (bl && a && b > a && b - a <= 512 * 64) psave(a, b - a, 1);
    pose_save(rd(ps + 0x60));
}
/* (wdesync4) two more parts of a session's digest (netplay.c, at GameClock::Update's entry with the replay probe's
 * tags; sessions only, so replays and faithful runs are unchanged): the props, CSPManager's instanced smart props (the
 * World's +0x0c: +0x1e620 a list of 128, +0x1e820 its count; each prop's address, vftable, state +0x40, hit points
 * +0x108 and place, its scene node +0xa0 -> +0x10 matrix +0x40), and the poses, every Hulk's bone matrices (CCharacter
 * +0x120's local +0x14 and world +0x1c, 64 bytes a bone). A prop instanced on one peer only or a pose drawn into one
 * peer's state shows here at once, before it reaches the actors. */
static uint32_t dig_words(uint32_t h, const void* p, uint32_t n) {
    const uint32_t* w = (const uint32_t*)p;
    for (uint32_t i = 0; i < n / 4; i++) h = (h ^ w[i]) * 0x01000193u;
    return h;
}
void hulk_wasm_coop_digest_extra(uint32_t out[2]) {
    uint32_t w = rd(WORLD_PTR), spm = w ? rd(w + 0x0c) : 0, h = 0x811c9dc5u;
    uint32_t n = spm ? rd(spm + 0x1e820) : 0;
    if (n > 128) n = 128;
    h = dig_words(h, &n, 4);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t pr = rd(spm + 0x1e620 + 4 * i), v[4] = {pr, rd(pr), pr ? rd(pr + 0x40) : 0, pr ? rd(pr + 0x108) : 0};
        h = dig_words(h, v, sizeof v);
        uint32_t pi = pr ? rd(pr + 0xa0) : 0, m0 = pi ? rd(pi + 0x10) : 0;
        if (m0 >= XBE_BASE) h = dig_words(h, PTR(m0 + 0x40), 12);
    }
    out[0] = h;
    h = 0x811c9dc5u;
    for (int k = 0; k < MAXP; k++) {
        uint32_t ch = hulk_wasm_coop_player(k), pose = ch ? rd(ch + 0x120) : 0, b = pose ? rd(pose + 0xc) : 0;
        h = dig_words(h, &b, 4);
        if (!b || b > 512) continue;
        if (rd(pose + 0x14)) h = dig_words(h, PTR(rd(pose + 0x14)), b * 64);
        if (rd(pose + 0x1c)) h = dig_words(h, PTR(rd(pose + 0x1c)), b * 64);
    }
    out[1] = h;
}
/* (wdesync4) Particle systems. An effect's particle controller (pure3d::ParticleController) only gathers time in the
 * simulation (slot 6 0x002a6fd0: +0x4c += dt x rate, from the effect manager's update through CompositeDrawable /
 * ParticleSystem slot 6); its emitters and its frame time advance by that time only when it is drawn (slot 7
 * 0x002a7150: frame time +0x34, every emitter's update, +0x4c back to 0). Yet the simulation decides by them when an
 * effect is over (CompositeDrawable slot 7 -> ParticleSystem slot 7 -> the controller's slot 22 0x002a71d0: frame time at
 * its end and no live particles) and frees it: with each peer drawing what its own picture sees, the peers freed effects
 * a frame or more apart and the Effect heap (5) parted (a far-apart 3-peer sprint, lockstep: 3,200-5,500). So in a
 * session the controller advances (its own slot 7) right after gathering its time in the simulation, on every peer
 * alike, from the shared particle generators; the drawing then finds nothing gathered. */
void ffgo_002a6fd0(uint32_t, uint32_t, void*, void*);
int hulk_wasm_rendering(void);                 /* camera.c */
void ffh_hulk_app_coop_particles(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_002a6fd0(ecx, edx, st, rb);
    if (!ecx || !view_guard() || hulk_wasm_rendering()) return;
    uint32_t vt = rd(ecx), adv = vt ? rd(vt + 7 * 4) : 0;
    if (adv) ff_call_this(adv, ecx, 0);
}
void hulk_wasm_coop_pre_update(void) { hulk_wasm_coop_view_restore(); }
/* ------------------------------------------------------------------------------- the multi-Hulk rules (wdesync3)
 * The simulation's culling and its spawning and despawning asked about one Hulk (the main actor) and one camera (the
 * game camera, the host's). With co-op Hulks (an online session or the developer's local ones) every Hulk counts, by
 * each one's place and camera at the end of the last update (hulks_note; game state, so every peer decides alike):
 *   - an object counts as seen when any Hulk's camera sees it (the view's visibility test 0x001c4010: the props'
 *     streaming, the vehicles' update, the AI, the deferred culled branch above);
 *   - the ambient and actor despawn distances (vehicles 0x0007efc0, pedestrians 0x00080900, cows 0x0007ee10, expendable
 *     actors 0x0002a960) and the props' streaming distance (0x001e6390, wdesync4) are to the nearest Hulk
 *     (hulk_coop_nearest_hulk, called by those blocks' wasm builds: include/compat/hulk_coop.h);
 *   - the spawners (vehicles 0x0007e680, cows 0x0007e740, pedestrians 0x00080820) take the Hulks in turn: while one runs
 *     for Hulk k the actor manager's main actor is his and the logic view (with its frustum) his camera;
 *   - a throw (PropThrowAction::vfunc_4 0x001841a0) aims by the thrower's own camera.
 * Picture-only state (what each peer draws) stays each peer's own. One Hulk: every rule passes straight through. */
static uint32_t g_rule_n[5];              /* (HULK_COOP_LOG=2: host-state counts) seen by another Hulk, spawns for
                                           an extra Hulk, throws by one, despawn checks moved to another Hulk */
static void hulks_note(void) {
    int n = coop_n();
    if (n >= 2 && log_level() >= 2 && SIM->frame % 600 == 0)
        fprintf(stderr, "hulk: coop rules: frame %u: seen by another Hulk %u, spawns for an extra Hulk %u, throws %u, "
                "distances to an extra Hulk %u, sound objects nearer another Hulk %u; target picks: calls %u, host %u, guest1 %u, guest2 %u\n", SIM->frame, g_rule_n[0], g_rule_n[1], g_rule_n[2], g_rule_n[3], g_rule_n[4], g_pick_calls, g_pick_main, g_pick[1], g_pick[2]);
    uint32_t v = rd(VIEW_PTR);
    for (int k = 0; k < MAXP; k++) {
        uint32_t ch = k < n ? hulk_wasm_coop_player(k) : 0;
        g_co.h_ok[k] = ch && n >= 2 && actor_pos(ch, g_co.h_pos[k]);
        if (k == 0) {
            g_co.cam_ok[0] = g_co.h_ok[0] && v;
            if (v) memcpy(g_co.cam[0], PTR(v + LV_MATRIX), 64);
        } else {
            g_co.cam_ok[k] = g_co.h_ok[k] && v && game_camera() && player_camera(k, g_co.cam[k], 1);
        }
    }
}
/* (wbot1) the local view's camera-to-world matrix (rows right, up, forward, place; read only, host state): the game
 * camera's for the host's view, player k's own for a guest's; 0 when there is none now (the bot steers by it) */
int hulk_wasm_coop_local_cam(float cam[16]) {
    uint32_t v = rd(VIEW_PTR);
    int k = g_view;
    if (!v) return 0;
    if (k > 0 && k < coop_n() && want(k) && g_co.p[k].ch && !g_co.p[k].down && game_camera() && player_camera(k, cam, 0))
        return 1;
    memcpy(cam, PTR(v + LV_MATRIX), 64);
    return 1;
}
/* the Hulk nearest (horizontally) to POS: his place in OUT, 1; 0 without co-op Hulks (the block keeps its main actor) */
int hulk_coop_nearest_hulk(const float* pos, float* out) {
    int best = -1;
    float bd = 0;
    for (int k = 0; k < MAXP; k++) {
        if (!g_co.h_ok[k]) continue;
        float dx = g_co.h_pos[k][0] - pos[0], dz = g_co.h_pos[k][2] - pos[2], d = dx * dx + dz * dz;
        if (best < 0 || d < bd) best = k, bd = d;
    }
    if (best < 0) return 0;
    if (best > 0) g_rule_n[3]++;
    memcpy(out, g_co.h_pos[best], 12);
    return 1;
}
/* (wroll4) Hulk K's (0..) place at the last update's end, from game state; 0 when he is not in play (netplay.c: how
 * far a rollback's correction moved each Hulk) */
int hulk_wasm_coop_hulk_pos(int k, float* out) {
    if (k < 0 || k >= MAXP || !g_co.h_ok[k]) return 0;
    memcpy(out, g_co.h_pos[k], 12);
    return 1;
}
/* (wdesync5) co-op Hulk K's (1..) place at the last update's end, from game state; 0 when he is not in play
 * (tutorial_skip.c: any Hulk walking into the star ends the mission) */
int hulk_wasm_coop_extra_hulk_pos(int k, float* out) {
    if (k < 1 || k >= MAXP || !g_co.h_ok[k]) return 0;
    memcpy(out, g_co.h_pos[k], 12);
    return 1;
}
/* whether camera K (camera-to-world rows: right, up, forward, place) sees the sphere S (x, y, z, radius): its field of
 * view is the logic view's (+0x5c, the whole angle) with the picture's 4:3, out to 400 units; generous by the radius */
static int cam_sees(int k, const float* s) {
    const float* m = g_co.cam[k];
    uint32_t v = rd(VIEW_PTR);
    float fov = v ? rf(v + LV_FOV) : 1.2f;
    if (!(fov > 0.1f && fov < 3.0f)) fov = 1.2f;
    float d[3] = {s[0] - m[12], s[1] - m[13], s[2] - m[14]}, r = s[3] > 0 ? s[3] : 0;
    float x = d[0] * m[0] + d[1] * m[1] + d[2] * m[2];
    float y = d[0] * m[4] + d[1] * m[5] + d[2] * m[6];
    float z = d[0] * m[8] + d[1] * m[9] + d[2] * m[10];
    float tx = tanf(fov * 0.5f), ty = tx * 0.75f;
    if (z + r < 0.1f || z - r > 400.0f) return 0;
    return fabsf(x) - r * 1.25f <= z * tx && fabsf(y) - r * 1.25f <= z * ty;
}
void ffgo_001c4010(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_vis(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t sp = ARG(0);
    ffgo_001c4010(ecx, edx, st, rb);
    if ((*(uint32_t*)rb & 0xff) || g_co.view_on || coop_n() < 2 || !sp) return;
    for (int k = 1; k < MAXP; k++)
        if (g_co.cam_ok[k] && cam_sees(k, (const float*)PTR(sp))) {
            g_rule_n[0]++;
            RET(1);
            return;
        }
}
/* (wsnd1) The sound objects (CSoundVoiceManager): each frame 0x001f42d0 measures an object's distance (+0x6c) from the
 * "hulk" sound object (the main actor; from its listener object outside the game camera, 0x000997a0), and the voice
 * update 0x001f5c20 sorts the objects by it and gives voices only to those under their type's distance (0x004c7e10:
 * 5000, 200, 100, 75, 50, 25 for types 1..6) while the type's count lasts (0x004c7dfc: 2, 12, 10, 10, 10, 1). Every
 * Hulk's sound object is type 1 (0x001ed320: the "hulk" template), so the main actor's two voices took type 1's whole
 * count and a co-op Hulk never made a sound (his blows, steps, voice), and the objects near a guest far from the host
 * lost the other types' counts and distances. With co-op Hulks the distance is to the nearest Hulk (each Hulk's place
 * at the update's end, game state) and type 1's count is the original's for each Hulk in play, during the voice
 * update only. Every peer decides alike; one Hulk: both pass straight through. */
#define SND_TYPE1_CAP 0x004c7dfcu       /* the voice update's count of type 1 (int; types 1..6 from here) */
void ffgo_001f42d0(uint32_t, uint32_t, void*, void*);
void ffgo_001f5c20(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_snd_obj(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t id = ARG(0);
    ffgo_001f42d0(ecx, edx, st, rb);
    uint32_t w = rd(WORLD_PTR), cmgr = w ? rd(w + 8) : 0;
    if (coop_n() < 2 || !ecx || !id || !cmgr || (rd(cmgr + 4) & 0x5e)) return;
    uint32_t node = ff_call_this(0x001f31a0u, ecx, 1, id);     /* (the object the original just placed) */
    if (!node) return;
    const float* p = (const float*)PTR(node + 0x30);
    float d = rf(node + 0x6c);
    int moved = 0;
    for (int k = 1; k < MAXP; k++) {
        if (!g_co.h_ok[k]) continue;
        float dx = p[0] - g_co.h_pos[k][0], dy = p[1] - g_co.h_pos[k][1], dz = p[2] - g_co.h_pos[k][2];
        float dk = sqrtf(dx * dx + dy * dy + dz * dz);
        if (dk < d) d = dk, moved = 1;
    }
    if (moved) {
        wf(node + 0x6c, d);
        g_rule_n[4]++;
    }
}
void ffh_hulk_app_coop_snd_voices(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int nh = 0;
    if (coop_n() >= 2)
        for (int k = 0; k < MAXP; k++) nh += g_co.h_ok[k];
    if (nh < 2) {
        ffgo_001f5c20(ecx, edx, st, rb);
        return;
    }
    int32_t cap = *(int32_t*)PTR(SND_TYPE1_CAP);
    *(int32_t*)PTR(SND_TYPE1_CAP) = cap * nh;
    ffgo_001f5c20(ecx, edx, st, rb);
    *(int32_t*)PTR(SND_TYPE1_CAP) = cap;
}
/* (wsnd1) The sound objects' update 0x001ed320 (UpdateSimulation's) plays footsteps (0x001ed0b0: a foot's ball bone
 * reaching the ground) for the main actor only; with co-op Hulks it plays each extra Hulk's too, after the original. */
void ffgo_001ed320(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_snd_steps(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t world = ARG(0);
    ffgo_001ed320(ecx, edx, st, rb);
    if (coop_n() < 2 || !ecx || !world || !*(uint8_t*)PTR(0x0049caa0u)) return;
    for (int k = 1; k < MAXP; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float p[3];
        if (ch && rd(ch + 0x120) && actor_pos(ch, p)) ff_call_this(0x001ed0b0u, ecx, 1, ch);
    }
}
/* (wfall1) the ambients' blocks. CAmbientsManager (0x00080b70's this) keeps the pedestrians and the traffic of seven
 * blocks of the city (rooms) around the main actor: the block keys at +0x1920 + 0x3f0 * g (rewritten by the streaming's
 * room callbacks, 0x0007da70 under 0x002089f0, before this update), their cells and counts after them. A pedestrian
 * (+0x354c, count +0x359c) remembers its block at +0xbc, and the game looks it up again without checking it was found
 * (0x0007a200 -> -1): the walk 0x0007bf80 then reads its next waypoint from block -1 (memory before the table) and the
 * removal 0x0007b3e0 drops counts there. In the original no pedestrian outlives its block: it is despawned by its
 * distance to the main actor before his blocks move on. With co-op Hulks the distance is to the nearest Hulk (the
 * multi-Hulk rules), so a pedestrian near a guest outlived its block: play3 with the developer's second Hulk from 13,000
 * walked one to a garbage waypoint, its pose went NaN and FUN_0022ca90's NaN contract trapped at ~15,900 (wdesync6's
 * open trap; with this off it traps at 15,870 from 13,000, with it on it runs on: jobs 116110 / 116109).
 * Whenever co-op Hulks exist, a pedestrian whose block is gone is removed before the update, as a far one would be (its
 * block word cleared first, so the removal drops no count of another block); a never-despawn one (+0x28 bit 8) is left.
 * So a pedestrian near a guest but outside the main actor's seven blocks vanishes. Vehicles keep a block too (+0x38,
 * looked up the same way by the lane changes 0x0007b4f0) but no run has shown one outliving it: not handled. Game state
 * only: every peer removes the same ones at the same update. HULK_COOP_AMBPRUNE=0: off (A/B tests). */
#define AMB_KEYS 0x1920u
#define AMB_KEY_STRIDE 0x3f0u
#define AMB_PEDS 0x354cu
#define AMB_NPEDS 0x359cu
#define FN_PED_REMOVE 0x0007b3e0u
static int amb_block_in(uint32_t mgr, int32_t key) {
    for (uint32_t g = 0; g < 7; g++)
        if ((int32_t)rd(mgr + AMB_KEYS + AMB_KEY_STRIDE * g) == key) return 1;
    return 0;
}
static void amb_prune(uint32_t mgr) {
    static int off = -1;
    if (off < 0) off = getenv("HULK_COOP_AMBPRUNE") && *getenv("HULK_COOP_AMBPRUNE") == '0';
    int extra = 0;
    for (int k = 1; k < MAXP; k++) extra |= g_co.h_ok[k];
    if (off || !mgr || !extra) return;
    for (int i = 0; i < (int)rd(mgr + AMB_NPEDS) && i < 20; i++) {
        uint32_t it = rd(mgr + AMB_PEDS + 4u * (uint32_t)i);
        int32_t key = it ? (int32_t)rd(it + 0xbc) : -1;
        if (!it || key < 0 || (rd(it + 0x28) & 0x100) || amb_block_in(mgr, key)) continue;
        if (log_level()) hulk_coop_logf("hulk: coop: frame %u: pedestrian %d removed: its block %d left the ambients\n", SIM->frame, i,
                                        (int)key);
        *(int32_t*)PTR(it + 0xbc) = -1;
        ff_call_this(FN_PED_REMOVE, mgr, 1, (uint32_t)i);
        i--;
    }
}
void ffgo_00080b70(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_ambients(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    amb_prune(ecx);
    ffgo_00080b70(ecx, edx, st, rb);
}
/* a spawner's call for the next Hulk in turn */
static void focus_call(void (*orig)(uint32_t, uint32_t, void*, void*), uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int n = coop_n(), k = n >= 2 ? (int)(g_co.focus++ % (uint32_t)n) : 0;
    uint32_t am = actor_mgr(), v = rd(VIEW_PTR), ch = k ? hulk_wasm_coop_player(k) : 0;
    if (!k || !ch || !am || !v || !g_co.cam_ok[k] || g_co.view_on) {
        orig(ecx, edx, st, rb);
        return;
    }
    uint8_t keep[VIEW_SIZE];
    uint32_t mainch = rd(am + 0x124);
    memcpy(keep, PTR(v), VIEW_SIZE);
    memcpy(PTR(v + LV_MATRIX), g_co.cam[k], 64);
    if (rd(v)) ff_call_this(0x001c1f30u, rd(v), 5, v + LV_MATRIX, rd(v + 0x5c), rd(v + 0x60), rd(v + 0x64), rd(v + 0x68));
    *(uint32_t*)PTR(am + 0x124) = ch;
    g_rule_n[1]++;
    orig(ecx, edx, st, rb);
    *(uint32_t*)PTR(am + 0x124) = mainch;
    memcpy(PTR(v), keep, VIEW_SIZE);
    if (rd(v)) ff_call_this(0x001c1f30u, rd(v), 5, v + LV_MATRIX, rd(v + 0x5c), rd(v + 0x60), rd(v + 0x64), rd(v + 0x68));
}
void ffgo_0007e680(uint32_t, uint32_t, void*, void*);
void ffgo_0007e740(uint32_t, uint32_t, void*, void*);
void ffgo_00080820(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_spawn_cars(uint32_t ecx, uint32_t edx, void* st, void* rb) { focus_call(ffgo_0007e680, ecx, edx, st, rb); }
void ffh_hulk_app_coop_spawn_cows(uint32_t ecx, uint32_t edx, void* st, void* rb) { focus_call(ffgo_0007e740, ecx, edx, st, rb); }
void ffh_hulk_app_coop_spawn_peds(uint32_t ecx, uint32_t edx, void* st, void* rb) { focus_call(ffgo_00080820, ecx, edx, st, rb); }
/* a throw by an extra Hulk aims along his own camera (the original adds the logic view's forward row, +0x3c) */
void ffgo_001841a0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_throw(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    int k = 0, n = coop_n();
    uint32_t v = rd(VIEW_PTR);
    if (n >= 2 && v && !g_co.view_on) {
        uint32_t ctx = rd(ecx + 0x20) ? ff_call_this(FN_OWNER_CTX, rd(ecx + 0x20), 0) : 0;
        uint32_t ch = ctx ? ff_call_this(FN_CTX_CHAR, ctx, 0) : 0;
        for (int j = 1; j < n; j++)
            if (ch && ch == g_co.p[j].ch && !g_co.p[j].down && g_co.cam_ok[j]) k = j;
    }
    if (!k) {
        ffgo_001841a0(ecx, edx, st, rb);
        return;
    }
    float keep[16];
    g_rule_n[2]++;
    memcpy(keep, PTR(v + LV_MATRIX), 64);
    memcpy(PTR(v + LV_MATRIX), g_co.cam[k], 48);                /* (his orientation; the place stays) */
    ffgo_001841a0(ecx, edx, st, rb);
    memcpy(PTR(v + LV_MATRIX), keep, 64);
}

/* ------------------------------------------------------------------------------------------------ partners (waudit3)
 * Hulks on one team do not hurt each other. Punches, blasts and the charge are already safe (team tests); a thrown prop is
 * not known to be: the smart prop's collision with a character (0x001da540) calls 0x00043ae0 with the prop's instigator
 * (+0x1fc) first, which reaches the damage entry 0x00043350 (this: the victim; its second argument a Target: kind +0xc
 * == 1, unit +8: the attacker). In a session a damage whose victim is one Hulk of the session and whose attacker (the
 * word itself, or a Target's unit) is another is not applied. HULK_COOP_FF=1 turns the filter off (tests: a hit that
 * should hurt); (tests count the 'damage to his partner ignored' log lines). */
static int ff_on(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("HULK_COOP_FF") && atoi(getenv("HULK_COOP_FF")) == 1);
    return on;
}
static int addr_ok(uint32_t a) { return a >= XBE_BASE && a < ARENA_HI - 64; }
static int is_hulk(uint32_t a) {
    int n = coop_n();
    if (!a || n < 2) return 0;
    if (a == hulk_wasm_coop_player(0)) return 1;
    for (int k = 1; k < n; k++)
        if (a == g_co.p[k].ch && !g_co.p[k].down) return 1;
    return 0;
}
static uint32_t attacker_hulk(uint32_t w) {
    if (!addr_ok(w)) return 0;
    if (is_hulk(w)) return w;
    if (rd(w + 0xc) == 1 && is_hulk(rd(w + 8))) return rd(w + 8);
    return 0;
}
static int partner_hit(uint32_t victim, uint32_t attacker) {
    if (!ff_on() || coop_n() < 2 || !is_hulk(victim)) return 0;
    uint32_t a = attacker_hulk(attacker);
    if (!a || a == victim) return 0;
    /* (wbot1) no running count and no per-frame dedupe: both depend on which frames this instance simulated (predicted
     * ones, played again), which parted the peers' logs in a soak; hulk_coop_logf drops a rolled-back frame's lines and
     * prints the settled ones, so every peer prints the same lines */
    hulk_coop_logf("hulk: coop: frame %u: a Hulk's damage to his partner ignored (victim 0x%08x, attacker 0x%08x)\n",
            SIM->frame, victim, a);
    return 1;
}
/* (wchal1) combat.c's hook on 0x000437a0 (a hit with a reaction: the damage through 0x00043350, then the reaction
 * queued whatever the damage did): a partner's hit (the request's attacker ref +0x4c) gets neither. Before, only the
 * damage was refused and the knock-back still threw the partner about: in c10m05 a guest's punches walked an idle host
 * out of the challenge's arena and failed it. */
int hulk_wasm_coop_partner_reaction(uint32_t victim, uint32_t attacker_ref) {
    return partner_hit(victim, attacker_ref);
}
void ffgo_00043350(uint32_t, uint32_t, void*, void*);
void ffgo_00043ae0(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_dmg(uint32_t ecx, uint32_t edx, void* st, void* rb) {      /* 0x00043350 (victim, amount, Target*, ...) */
    if (partner_hit(ecx, ARG(1))) { RET(0); return; }
    ffgo_00043350(ecx, edx, st, rb);
}
void ffh_hulk_app_coop_dmg2(uint32_t ecx, uint32_t edx, void* st, void* rb) {     /* 0x00043ae0 (victim, instigator, ...) */
    if (partner_hit(ecx, ARG(0))) { RET(0); return; }
    ffgo_00043ae0(ecx, edx, st, rb);
}

/* ---------------------------------------------------------------------------------------------- mission triggers */
/* (wtrig1, docs/multiplayer.md §32 "Mission triggers") Either Hulk counts. The scripts ask about "the Hulk" by name
 * (the main actor's); the bindings below resolve that name to the main actor only, so a guest could not reach a place,
 * stand in a volume or carry a prop for a mission. Entry hooks on the bindings' C++ (option (a) of §9.2: one test,
 * "does this name resolve to the main actor?", in the binding layer) give them a co-op meaning when it does:
 *   tvm_IsActorInTriggerVolume 0x001fcc00          any living Hulk inside (the volumes track every actor: 0x001fc6a0)
 *   am_GetActorLocatorDistance 0x0002b4f0          the nearest living Hulk's distance
 *   am_GetActorActorDistance 0x0002b450            the same, whichever argument names the Hulk
 *   am_IsPropAttachedName 0x0002a250               any living Hulk carries it
 *   am_GetPropAttachedUID 0x0002a1a0, ...NameDangerous 0x0002a200, ...WeaponizableType 0x0002a2b0
 *                                                  the main actor's prop, else the first partner's who carries one
 *   am_SetTarget 0x00029500 (actor, "hulk")        the living Hulk nearest that actor
 *   am_UpdateKnownPlayerPos(NoAttack) 0x000290a0 / 0x000290f0   the living Hulk nearest that enemy (as enemies' own
 *                                                  choice of target, ffh_hulk_app_coop_acquire: the actor manager's
 *                                                  main actor slot holds him while the original runs)
 * and one engine-side check: an encounter area's test of the main actor (Area 0x001f9040, from the trigger volumes'
 * update 0x001fc6a0 through the encounter generator 0x001fa7d0) passes for any living Hulk inside its radius. These
 * are remastered co-op only; the enemy list (am_GetEnemyCount / am_GetEnemyName, below) skips the partners in every
 * co-op session, faithful too (wprop1).
 * A partner is asked by his own actor name (coop_p1 / coop_p2): the original runs again with that name, so every
 * answer is the game's own. Teleports of the Hulk (am_SetActorPosition) already take the partners along (wchal1,
 * TELEPORT). Unchanged: am_GetActorPosition / Orientation / Velocity (no point to be nearest to: the scripts' own
 * distances from it still mean the main actor), health and life (the host's death still fails a mission, wguest1),
 * the controller hand-off (wcoop1) and the scripts' OnEnter / OnExit events (posted per actor already, with the
 * actor's name). Game state only (the Hulks' places, life and names), so every peer answers alike; with one Hulk, a
 * faithful session (but the enemy list's, wprop1) or HULK_COOP_TRIG=0 every hook passes straight through. HULK_COOP_TRIG_LOG=1 logs each answer a
 * partner decided (tests). */
#define FN_PROP_HELD 0x00035ef0u        /* CCharacter: the attached prop (arg 0), 0 when none */
int hulk_remastered(void);              /* port_settings.c */
static int trig_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_COOP_TRIG") ? atoi(getenv("HULK_COOP_TRIG")) != 0 : 1;
    return on && coop_n() >= 2 && hulk_remastered();
}
static int trig_log(void) {
    static int l = -1;
    if (l < 0) l = getenv("HULK_COOP_TRIG_LOG") ? atoi(getenv("HULK_COOP_TRIG_LOG")) : 0;
    return l;
}
/* the main actor, when NAME (a script's string) resolves to him; 0 otherwise */
static uint32_t trig_main(uint32_t name) {
    uint32_t mainch = hulk_wasm_coop_player(0);
    return name && mainch && find_actor((const char*)PTR(name)) == mainch ? mainch : 0;
}
/* partner k's character while he is in the world and alive (0: not) */
static uint32_t trig_partner(int k) {
    uint32_t ch = hulk_wasm_coop_player(k);       /* (his actor by name: a reload frees him before players_update sees it) */
    return ch && find_actor(name_of(k)) == ch && rd(ch + CH_LIFE) == 0 ? ch : 0;
}
static uint32_t trig_nearest(uint32_t self) {    /* the living Hulk nearest SELF (the main actor when he is the one) */
    uint32_t mainch = hulk_wasm_coop_player(0), best = mainch;
    float ps[3], q[3], bd = 1e30f;
    if (!self || !actor_pos(self, ps)) return best;
    for (int k = 0; k < coop_n(); k++) {
        uint32_t ch = k ? trig_partner(k) : mainch;
        if (!ch || ch == self || (k == 0 && (g_co.hd || rd(ch + CH_LIFE) != 0)) || !actor_pos(ch, q)) continue;
        float dx = q[0] - ps[0], dy = q[1] - ps[1], dz = q[2] - ps[2], d = dx * dx + dy * dy + dz * dz;
        if (d < bd) bd = d, best = ch;
    }
    return best;
}
static int trig_index(uint32_t ch) {
    for (int k = 1; k < MAXP; k++)
        if (ch && ch == g_co.p[k].ch) return k;
    return 0;
}
static void trig_note(const char* what, int k) {
    if (trig_log()) hulk_coop_logf("hulk: coop: frame %u: trig: %s: player %d\n", SIM->frame, what, k);
}
typedef void (*ffgo_fn)(uint32_t, uint32_t, void*, void*);
/* ANY: run the original for the main actor, then (while it answers no) for each partner named in argument I */
static void trig_any(ffgo_fn orig, const char* what, int i, uint32_t ecx, uint32_t edx, void* st, void* rb) {
    orig(ecx, edx, st, rb);
    if ((*(uint32_t*)rb & 0xff) || !trig_on() || !trig_main(ARG(i))) return;
    uint32_t save = ARG(i);
    for (int k = 1; k < coop_n(); k++) {
        if (!trig_partner(k)) continue;
        uint64_t r[2] = {0, 0};
        ARG(i) = A(name_of(k));
        orig(ecx, edx, st, r);
        ARG(i) = save;
        if (r[0] & 0xff) {
            memcpy(rb, r, sizeof r);
            trig_note(what, k);
            return;
        }
    }
}
/* NEAREST: a distance (st0; -1 when either is missing): the least of the main actor's and each partner's */
static void trig_min(ffgo_fn orig, const char* what, uint32_t ecx, uint32_t edx, void* st, void* rb) {
    orig(ecx, edx, st, rb);
    if (!trig_on()) return;
    int i = trig_main(ARG(0)) ? 0 : trig_main(ARG(1)) ? 1 : -1;
    if (i < 0 || ARG(0) == ARG(1)) return;
    uint32_t save = ARG(i);
    double best = ((double*)rb)[1];
    int who = 0;
    uint32_t other = ARG(1 - i);
    for (int k = 1; k < coop_n(); k++) {
        uint32_t ch = trig_partner(k);
        if (!ch || (other && find_actor((const char*)PTR(other)) == ch)) continue;   /* the Hulk vs that partner: his own place */
        double r[2] = {0, 0};
        ARG(i) = A(name_of(k));
        orig(ecx, edx, st, r);
        ARG(i) = save;
        if (r[1] >= 0 && (best < 0 || r[1] < best)) memcpy(rb, r, sizeof r), best = r[1], who = k;
    }
    if (who) trig_note(what, who);
}
void ffgo_001fcc00(uint32_t, uint32_t, void*, void*);
void ffgo_0002b4f0(uint32_t, uint32_t, void*, void*);
void ffgo_0002b450(uint32_t, uint32_t, void*, void*);
void ffgo_0002a250(uint32_t, uint32_t, void*, void*);
void ffgo_0002a1a0(uint32_t, uint32_t, void*, void*);
void ffgo_0002a200(uint32_t, uint32_t, void*, void*);
void ffgo_0002a2b0(uint32_t, uint32_t, void*, void*);
void ffgo_00029500(uint32_t, uint32_t, void*, void*);
void ffgo_000290a0(uint32_t, uint32_t, void*, void*);
void ffgo_000290f0(uint32_t, uint32_t, void*, void*);
void ffgo_001f9040(uint32_t, uint32_t, void*, void*);
void ffh_hulk_app_coop_tvm_in(uint32_t ecx, uint32_t edx, void* st, void* rb) {      /* 0x001fcc00 (actor, volume) */
    trig_any(ffgo_001fcc00, "in volume", 0, ecx, edx, st, rb);
}
void ffh_hulk_app_coop_loc_dist(uint32_t ecx, uint32_t edx, void* st, void* rb) {    /* 0x0002b4f0 (actor, locator) */
    trig_min(ffgo_0002b4f0, "locator distance", ecx, edx, st, rb);
}
void ffh_hulk_app_coop_act_dist(uint32_t ecx, uint32_t edx, void* st, void* rb) {    /* 0x0002b450 (actor, actor) */
    trig_min(ffgo_0002b450, "actor distance", ecx, edx, st, rb);
}
void ffh_hulk_app_coop_prop_is(uint32_t ecx, uint32_t edx, void* st, void* rb) {     /* 0x0002a250 (actor, prop name) */
    trig_any(ffgo_0002a250, "carries the prop", 0, ecx, edx, st, rb);
}
/* the main actor's attached prop, else the first living partner's who carries one */
static void trig_prop(ffgo_fn orig, const char* what, uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t mainch = trig_on() ? trig_main(ARG(0)) : 0;
    if (mainch && !ff_call_this(FN_PROP_HELD, mainch, 1, 0u))
        for (int k = 1; k < coop_n(); k++) {
            uint32_t ch = trig_partner(k);
            if (!ch || !ff_call_this(FN_PROP_HELD, ch, 1, 0u)) continue;
            uint32_t save = ARG(0);
            ARG(0) = A(name_of(k));
            orig(ecx, edx, st, rb);
            ARG(0) = save;
            trig_note(what, k);
            return;
        }
    orig(ecx, edx, st, rb);
}
void ffh_hulk_app_coop_prop_uid(uint32_t ecx, uint32_t edx, void* st, void* rb) {    /* 0x0002a1a0 (actor) */
    trig_prop(ffgo_0002a1a0, "prop uid", ecx, edx, st, rb);
}
void ffh_hulk_app_coop_prop_name(uint32_t ecx, uint32_t edx, void* st, void* rb) {   /* 0x0002a200 (actor) */
    trig_prop(ffgo_0002a200, "prop name", ecx, edx, st, rb);
}
void ffh_hulk_app_coop_prop_type(uint32_t ecx, uint32_t edx, void* st, void* rb) {   /* 0x0002a2b0 (actor) */
    trig_prop(ffgo_0002a2b0, "prop type", ecx, edx, st, rb);
}
/* am_SetTarget(actor, "hulk"): the living Hulk nearest the actor */
void ffh_hulk_app_coop_set_target(uint32_t ecx, uint32_t edx, void* st, void* rb) {  /* 0x00029500 (actor, target) */
    uint32_t self = trig_on() && trig_main(ARG(1)) && ARG(0) ? find_actor((const char*)PTR(ARG(0))) : 0;
    int k = self && !trig_index(self) && self != hulk_wasm_coop_player(0) ? trig_index(trig_nearest(self)) : 0;
    if (!k) {
        ffgo_00029500(ecx, edx, st, rb);
        return;
    }
    uint32_t save = ARG(1);
    ARG(1) = A(name_of(k));
    ffgo_00029500(ecx, edx, st, rb);
    ARG(1) = save;
    trig_note("target", k);
}
/* am_UpdateKnownPlayerPos(NoAttack)(enemy): the enemy learns the nearest living Hulk's place */
static void trig_known(ffgo_fn orig, uint32_t ecx, uint32_t edx, void* st, void* rb) {
    uint32_t am = actor_mgr(), mainch = am ? rd(am + 0x124) : 0;
    uint32_t self = trig_on() && mainch && ARG(0) ? find_actor((const char*)PTR(ARG(0))) : 0;
    uint32_t best = self && self != mainch && !trig_index(self) ? trig_nearest(self) : mainch;
    if (!best || best == mainch) {
        orig(ecx, edx, st, rb);
        return;
    }
    *(uint32_t*)PTR(am + 0x124) = best;
    orig(ecx, edx, st, rb);
    *(uint32_t*)PTR(am + 0x124) = mainch;
    trig_note("known place", trig_index(best));
}
void ffh_hulk_app_coop_known(uint32_t ecx, uint32_t edx, void* st, void* rb) {       /* 0x000290a0 (enemy) */
    trig_known(ffgo_000290a0, ecx, edx, st, rb);
}
void ffh_hulk_app_coop_known_na(uint32_t ecx, uint32_t edx, void* st, void* rb) {    /* 0x000290f0 (enemy) */
    trig_known(ffgo_000290f0, ecx, edx, st, rb);
}
/* an encounter area's test of a unit (Area 0x001f9040 (unit, target)): for the main actor, any living Hulk */
void ffh_hulk_app_coop_area(uint32_t ecx, uint32_t edx, void* st, void* rb) {
    ffgo_001f9040(ecx, edx, st, rb);
    if ((*(uint32_t*)rb & 0xff) || !trig_on() || !ARG(0) || ARG(0) != hulk_wasm_coop_player(0)) return;
    uint32_t save = ARG(0);
    for (int k = 1; k < coop_n(); k++) {
        uint32_t ch = trig_partner(k);
        if (!ch) continue;
        uint64_t r[2] = {0, 0};
        ARG(0) = ch;
        ffgo_001f9040(ecx, edx, st, r);
        ARG(0) = save;
        if (r[0] & 0xff) {
            memcpy(rb, r, sizeof r);
            trig_note("encounter area", k);
            return;
        }
    }
}
/* The enemy list. am_GetEnemyCount 0x00024800 and am_GetEnemyName 0x000248e0 walk the actor manager's actors (+0x0c
 * count, +0x10 ids) and skip only the main actor, so a partner Hulk counted as an enemy: a "no enemies left" check
 * never came true with a guest in the world, and enemy i could name him. In co-op they skip the partners too (by
 * actor name; living or not). By team (0x00024840) matches the actors' team name, which a Hulk's never is. */
void ffgo_00024800(uint32_t, uint32_t, void*, void*);
void ffgo_000248e0(uint32_t, uint32_t, void*, void*);
static int trig_is_partner_name(uint32_t s) {
    if (!s) return 0;
    for (int k = 1; k < coop_n(); k++)
        if (!strcmp((const char*)PTR(s), name_of(k))) return 1;
    return 0;
}
/* (wprop1) unlike the other triggers this one applies in a faithful co-op session too (user, 2026-12-13): a guest's Hulk
 * is never an enemy of the original game's goals either. HULK_COOP_TRIG=0 still turns it off; one Hulk passes through */
static int trig_enemies_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HULK_COOP_TRIG") ? atoi(getenv("HULK_COOP_TRIG")) != 0 : 1;
    return on && coop_n() >= 2;
}
void ffh_hulk_app_coop_enemy_n(uint32_t ecx, uint32_t edx, void* st, void* rb) {   /* 0x00024800 () -> int */
    ffgo_00024800(ecx, edx, st, rb);
    if (!trig_enemies_on()) return;
    int n = (int)*(uint32_t*)rb, m = n;
    uint32_t save = ARG(0);
    for (int i = 0; i < n; i++) {
        uint64_t r[2] = {0, 0};
        ARG(0) = (uint32_t)i;
        ffgo_000248e0(ecx, edx, st, r);
        if (trig_is_partner_name((uint32_t)r[0])) m--;
    }
    ARG(0) = save;
    *(uint32_t*)rb = (uint32_t)m;
}
void ffh_hulk_app_coop_enemy_name(uint32_t ecx, uint32_t edx, void* st, void* rb) {   /* 0x000248e0 (index) -> name */
    ffgo_000248e0(ecx, edx, st, rb);
    if (!trig_enemies_on() || (int)ARG(0) < 0) return;
    uint64_t n[2] = {0, 0};
    ffgo_00024800(ecx, edx, st, n);
    int want = (int)ARG(0), found = 0;
    uint32_t save = ARG(0);
    for (int i = 0; i < (int)(uint32_t)n[0]; i++) {
        uint64_t r[2] = {0, 0};
        ARG(0) = (uint32_t)i;
        ffgo_000248e0(ecx, edx, st, r);
        if (trig_is_partner_name((uint32_t)r[0])) continue;
        if (found++ == want) { ARG(0) = save; memcpy(rb, r, sizeof r); return; }
    }
    ARG(0) = (uint32_t)n[0];             /* past the end: the original's own "none" answer */
    ffgo_000248e0(ecx, edx, st, rb);
    ARG(0) = save;
}
/* (wchal1) Tests only. HULK_COOP_TEST_PROBE=N: every N updates, a line with the mission, its script state and score
 * (c10.score, the challenges' own) and every Hulk's place and controller slot. It runs Lua (our own read of the
 * challenge's globals) and so moves the script heap: never in a gate run. Reach a challenge with HULK_COMBAT_WARP. */
#define SCRIPT_PTR 0x004e23ccu          /* the ScriptHandler singleton (FUN_001d4c90) */
#define FN_DOSTRING 0x001d3f00u         /* ScriptHandler::DoString(text, chunk name) */
#define FN_GETSTRING 0x001d27b0u        /* ScriptHandler::sh_GetString(global name) */
int bkm_scenario_state(void);           /* break_mission.c: the scenario manager's state (World +0x2c +0x0c) */
int bkm_game_key(void);                 /* break_mission.c: the game flow's chapter << 8 | mission */
static int32_t g_test_moved GAME_STATE;
static int32_t g_test_lua_done GAME_STATE;
static void test_lua(const char* text) {
    static const char chunk[] = "=port_coop_test";
    uint32_t sh = rd(SCRIPT_PTR);
    if (sh) ff_call_this(FN_DOSTRING, sh, 2, A(text), A(chunk));
}
static void chal_test(void) {
    /* HULK_COOP_TEST_MOVE=F:DX:DZ (tests): at frame F the main actor is moved by (DX, DZ) as a script's am_SetActorPosition
     * would (CCharacter's set-position 0x0003f400), once (the done flag is game state: a resimulation moves him again) */
    static int mf = -2;
    static float mdx, mdz;
    if (mf == -2) {
        mf = -1;
        const char* e = getenv("HULK_COOP_TEST_MOVE");
        if (e && sscanf(e, "%d:%f:%f", &mf, &mdx, &mdz) != 3) mf = -1;
    }
    uint32_t mc = hulk_wasm_coop_player(0);
    float mp[3];
    if (mf >= 0 && (int)SIM->frame >= mf && !g_test_moved && mc && actor_pos(mc, mp)) {
        g_test_moved = 1;
        mp[0] += mdx, mp[2] += mdz, mp[1] += 1.0f;
        ff_call_this(FN_SET_POS, mc, 1, A(mp));
        hulk_coop_logf("hulk: coop: frame %u: test: the main actor moved by (%.0f, %.0f) to (%.1f, %.1f, %.1f)\n", SIM->frame,
                       (double)mdx, (double)mdz, (double)mp[0], (double)mp[1], (double)mp[2]);
    }
    /* HULK_COOP_TEST_LUA=F:TEXT[|F:TEXT...] (tests): at frame F (in play) the script handler runs TEXT once, e.g.
     * sm_SetMissionState(MISSION_FAILING) or a gfm_SetNextMission + MISSION_IMMEDIATELOAD out of a challenge (the
     * count done is game state) */
    static int ln = -1, lf[4];
    static char lt[4][200];
    if (ln < 0) {
        ln = 0;
        const char* e = getenv("HULK_COOP_TEST_LUA");
        while (e && *e && ln < 4) {
            int n = 0;
            if (sscanf(e, "%d:%n", &lf[ln], &n) != 1 || !n) break;
            e += n;
            const char* bar = strchr(e, '|');
            size_t len = bar ? (size_t)(bar - e) : strlen(e);
            if (len >= sizeof lt[0]) len = sizeof lt[0] - 1;
            memcpy(lt[ln], e, len), lt[ln][len] = 0;
            ln++;
            e = bar ? bar + 1 : "";
        }
    }
    if (g_test_lua_done < ln && (int)SIM->frame >= lf[g_test_lua_done] && mc) {
        hulk_coop_logf("hulk: coop: frame %u: test: Lua %s\n", SIM->frame, lt[g_test_lua_done]);
        test_lua(lt[g_test_lua_done++]);
    }
    static int every;
    static int every_read;
    if (!every_read) every_read = 1, every = getenv("HULK_COOP_TEST_PROBE") ? atoi(getenv("HULK_COOP_TEST_PROBE")) : 0;
    int lua = every > 0;                                        /* (N < 0: places and the mission only, no Lua) */
    uint32_t ev = (uint32_t)(every < 0 ? -every : every);
    if (!ev || SIM->frame % ev) return;
    uint32_t sh = rd(SCRIPT_PTR);
    if (!sh || !hulk_wasm_coop_player(0)) return;
    static const char* own = (const char*)1;            /* (wtrig1) HULK_COOP_TEST_PROBE_LUA=TEXT: the probe's own chunk
                                                         * instead (it sets __PORT_CHAL__) */
    if (own == (const char*)1) own = getenv("HULK_COOP_TEST_PROBE_LUA");
    if (lua && own && *own) test_lua(own);
    else if (lua) test_lua("local m='c'..tostring(gfm_GetChapter())..'m'..tostring(gfm_GetMission()) "
             "local s=game_state_current and game_state_current[m] "
             "local k5=c10m5 and c10m5.enemy and c10m5.enemy.total_killed local d11=c10m11 and c10m11.destroyed_count "
             "local g11=c10m11 and c10m11.damaged_count "
             "__PORT_CHAL__=m..' state '..tostring(s)..' score '..tostring(c10 and c10.score)..' killed(c10m5) '.."
             "tostring(k5)..' destroyed/damaged(c10m11) '..tostring(d11)..'/'..tostring(g11)");
    uint32_t p = lua ? ff_call_this(FN_GETSTRING, sh, 1, A("__PORT_CHAL__")) : 0;
    char where[160] = "";
    for (int k = 0; k < MAXP; k++) {
        uint32_t ch = hulk_wasm_coop_player(k);
        float q[3];
        if (ch && actor_pos(ch, q))
            snprintf(where + strlen(where), sizeof where - strlen(where), " p%d (%.1f %.1f %.1f) slot %d", k, (double)q[0],
                     (double)q[1], (double)q[2], (int)(int32_t)rd(ch + CH_SLOT));
    }
    hulk_coop_logf("hulk: coop: frame %u: probe: %s; scenario %d gfm %04x;%s\n", SIM->frame, p ? (const char*)PTR(p) : "?",
                   bkm_scenario_state(), bkm_game_key(), where);
}

void hulk_wasm_coop_update(int kind, float dt) {
    if (kind != 6 && kind != 7) chal_test();
    if (coop_n() < 2) {                                         /* (the last guest left: his Hulk goes too) */
        for (int k = 1; k < MAXP; k++)
            if (g_co.p[k].ch && kind != 6 && kind != 7) remove_player(k);
        if (g_co.hd && kind != 6 && kind != 7) {               /* (wguest1) the last partner left while the host was down */
            uint32_t mc = hulk_wasm_coop_player(0);
            g_co.hd = 0;
            if (mc && rd(mc + CH_LIFE) == 0) {
                ff_call_this(FN_INV_A, mc, 1, 0u);
                ff_call_this(FN_INV_B, mc, 1, 0u);
                ff_call_this(0x0003b1c0u, mc, 2, 0u, 1u);
            }
        }
        hulks_note();
        return;
    }
    int advance = kind != 6 && kind != 7;
    if (advance && dt > 0 && dt < 1) g_co.clock += dt;
    if (advance) players_update(dt > 0 && dt < 1 ? dt : 0);
    hulks_note();
}

