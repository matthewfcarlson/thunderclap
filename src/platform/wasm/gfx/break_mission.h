/* Breakable Buildings: mission protection (wbreak4, D258 stage 3a; gfx/break_mission.c, docs/destructible-buildings.md
 * §11). The running mission's protected and no-collapse buildings, from its data handler file, in game state. */
#ifndef HULK_BREAK_MISSION_H
#define HULK_BREAK_MISSION_H
#include <stdint.h>
#include "break_geom.h"

#define BKM_BITS 4096                 /* buildings of a location (downtown: 1,270) */
#define BKM_W (BKM_BITS / 32)

int bkm_game_key(void);               /* the game-flow manager's chapter << 8 | mission, or -1 */
int bkm_scenario_state(void);         /* the scenario manager's mission state, or -1 */
void bkm_timeline(void);              /* (every update: a mission's end, game state; logs every mission / state change) */
void bkm_track(void);
/* the set for the game's mission in location loc, made again when the mission, location or policy (1 protect, 2 missions
 * break too) changed; restore(loc, bid) drops a protected building's damage (1 when it had some). 1 when made again */
int bkm_update(int loc, int policy, int (*restore)(int loc, int bid));
int bkm_protected(int loc, int bid);  /* takes no damage while the mission runs */
int bkm_nocollapse(int loc, int bid); /* never collapses (a spawn, checkpoint or mission marker beside it) */
int bkm_in_mission(void);             /* the set's mission runs (not free roam) */
int bkm_running(void);                /* the loaded mission runs now (the game's state) */
int bkm_loaded_key(void);             /* the mission whose .dh the game loaded last, or -1 */
uint32_t bkm_hash(void);              /* the set's hash (peers and rollbacks compare it) */
void bkm_reset(void);
/* a character (not a Hulk) within margin of the footprint, between its ground and roof: 1 and its place */
int bkm_character_in(const bk_foot* f, float margin, float out[3]);

#endif
