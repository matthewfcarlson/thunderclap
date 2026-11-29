# Density and military response (wcrowd1, D257c)

How the game decides how many cars, pedestrians, cows and soldiers are around, and what the remastered **Density** and
**Military Response** rows change (`src/platform/wasm/gfx/density.c`, port_settings.c rows `density` / `military`).
No script text is reproduced here; the numbers are the values the shipped scripts pass to the game's bindings.

## 1. Who decides

Everything is script-driven tuning handed to fixed-size C++ lists. The scripts never spawn ambient objects
themselves: they set caps, and the managers' updates fill up to them.

| what | binding (address) | where it lands | the C++ limit | downtown asks |
|---|---|---|---|---|
| pedestrians | `amb_SetMaxActiveCivilianCount` 0x00079370 | DAT_004dd040 | refused above 20: CAmbientsManager's civilian list (+0x354c, 20 entries, count +0x359c) | 10 |
| vehicles (pool) | `amb_SetMaxTotalVehicleCount` 0x00079440 | CAmbientsManager +0x3748; rescales the per-type counts (+0x36f0) by new/old | refused above 20: the vehicle list (+0x374c, 20) | 18 |
| vehicles (moving) | `amb_SetMaxActiveVehicleCount` 0x00079420 | +0x3744 | refused above the pool (+0x3748) | 7 |
| cows | `amb_SetMaxActiveCattleCount` 0x0007abc0 | DAT_004dd044 | refused above 10 (the herd list, 10) | (outskirts) |
| fighters | none (constructor 0x00025a90) | CActorManager +0x32c = 9 | the actor table (+0x10, 69 ids) | - |
| heat waves | `tvm_AddCharacterToEncounterGenerator` 0x001fdc90 -> 0x001f93e0 | a CEncounterGenerator slot's min / max / total | 16 slots a generator, 8 generators | e.g. 2/2/2 |

- **Missions** call the same bindings (a mission that wants an empty city sets 0); every location's scenario script
  sets its own values at load (downtown day / dusk / night: pool 18, moving 7, pedestrians 10).
- **Pedestrians thin out in fights.** The civilian update 0x00080900 caps them at
  `max - (characters / DAT_0049b894) * max` once three or more characters live (DAT_0049b894 = 8,
  `amb_SetAllowedCharacterCount`, which no script calls): with 8 characters about, no pedestrians spawn. Cows use the
  same rule with a literal 1/8 (0x0007ee10). Spawn / despawn radii: 50 / 70 units (DAT_0049b898 / 89c), panic 15 / 25.
- **The vehicle update** 0x0007efc0 spawns (0x0007e680) while fewer than the moving cap are driving and the list is
  below the pool; parked and wrecked ones count against the pool. Vehicles are smart props (CSPManager's 2,048 slots).

## 2. Heat and the military response (ERS)

- **Heat is Lua** (`ers` in each location's `common.fig`): prop damage and kills add points (minor 1, medium 3, major
  10, soldier 8, vehicle 10, hulkbuster / airplane / big 20, civilian 5 on downtown dusk; other locations differ), it
  decays on a tick, and level thresholds (downtown dusk 0 / 3 / 10 / 30 / 50) pick a response.
- **A response is a wave** added to one of the location's two heat generators, `cloud` (ers.cloud: police at the first
  levels, then soldiers and vehicles) and `strike_team` (ers.strike_team), through
  `tvm_AddCharacterToEncounterGenerator(generator, table)` with a template (infantry, police, missile soldiers,
  assaulters, comanches, harriers, blackhawks, tanks, bradleys, MLRS, wardens...) and min / max / total. Heat waves give
  min = max = total: a wave of exactly N (downtown dusk: 1-8 of a type; harriers up to 8, comanches up to 7).
- **The generator's update** (CEncounter 0x001f9810): for each slot, when fewer than `min` of its template are alive,
  it spawns up to `max` minus the living, bounded by what is left of `total` (the encounter map's count; -1 unlimited),
  at a locator of the slot's type (rooftop, intersection, ...).
- **The response runs in free roam.** The location script switches it on only in the `acquire_mission` player state
  (the `cloud` generator enabled, `ers_activate` posted); missions turn it off or leave it off.
- **Missions build their own generators** (c01m04's `generator_bradleys`, c02m01's `u1tanks`...) whose counts their
  objectives follow; only c00m10 builds its own `strike_team`.
- **The character cap** (CActorManager +0x32c = 9, the main Hulk included): after every spawn the spawner 0x0002b970
  calls 0x0002b590, which kills the lowest-priority expendable character while more than 9 live (never the main actor,
  never one with +0x1d78 set: co-op Hulks set it). So the largest waves (8 harriers) just fill it, and in a co-op session
  each extra Hulk takes one of the 9.

## 3. The rows

Both are remastered-only Gameplay Options rows, `Original / More / Lots` (Military's choices are Density's strings,
"Original" is char_light's: 4 new strings), and change the simulation, so they are per session
(`changes_game`, playthrough.py SIM_KEYS): replays and tests pin Original, netplay guests take the host's.

- **Density** scales every value a script hands the four ambient bindings by 1.5 (More) or 2 (Lots), rounded half
  up, never above the game's own limits (20 / 20 / pool / 10); 0 stays 0. Downtown becomes pool 20, moving 11 / 14,
  pedestrians 15 / 20. Entry hooks on the bindings (tools/wasm_port.py GFX_APP_HOOKS; Lua reaches them through
  ff_dispatch) scale the argument and run the original.
- **Military Response** scales the `cloud` and `strike_team` generators' min / max / total by 1.5 / 2 (an entry hook on the slot
  add 0x001f93e0, called from 0x001fdc90's TU), and raises the character cap before every UpdateSimulation to
  `1 + 8k + (Hulks - 1)` (13 / 17 solo) with the pedestrians' share DAT_0049b894 = cap - 1, so a fight thins the
  pedestrians as it did. Back at Original both words return to 9 / 8. Mission generators keep their counts.
- **When a change applies.** The hooks keep each script's last value (hulk_game_state), so a change of Density sends
  them through the bindings again before the next update (pool, moving, pedestrians, cows); the character cap follows
  Military Response at once, and its waves at the next one the heat adds. `HULK_DENSITY_FROM=F` (tests) holds both
  rows at Original until frame F, so a replay keeps its recorded path into the city before they take hold;
  `HULK_DENSITY_LOG=1` logs each scaled value, wave and cap.
- **Nothing is spawned by us**, and every list keeps its original size: the game's managers decide where and when.

## 4. Costs and limits

Measured in play3 / play4 replays with the rows pinned from a frame in the city (`HULK_DENSITY_FROM`; the runs
leave the recording's path after it, so a level's runs are compared over the stretch before the paths part):

- **Live counts** (HULK_DENSITY_LOG=2, downtown night): Original up to 10 pedestrians and 7-8 vehicles; Lots up to
  20 / 14-19, More 15 / 11. Characters reached 10-12 of 17 in the first heat wave (Original sits at 9 of 9). A first-level
  heat wave of police (2 + 1 + 1) becomes 3 + 2 + 2 (More) or 4 + 2 + 2 (Lots).
- **Heaps** (HULK_HEAP_LOG, the doubled heaps): no heap passed half its doubled size at Lots; the busiest, id 10, peaked
  at 606 of 1,700 KiB (Original 467-612), id 6 at 967 of 2,424. No out-of-memory spin in any run.
- **CPU** (null renderer, unpaced, studio): ~631 -> ~514 updates/s over play3 16,200-17,400 (Original -> Lots), about
  +0.35 ms an update, ~1% of the 33 ms a 30 Hz update has; More about half that.
- **GPU** (Metal, 1280x960, the Desktop preset): ~470-490 draws an update at every level and frame GPU 3.6-5.9 ms in
  every run, within the windows' noise (pedestrians and cars are a few dozen small draws; the city dominates).
- **Rollback:** the ring's state grew from 57.2 to 58.7 MB and its peak from 38 to 49 MB at Lots; resimulation 1.7 ->
  3.0 ms a frame (play4's fight vs play3's street).
- **Streaming and handles:** unchanged (the rows add no rooms; bgfx vertex buffers stayed ~930 of 4,096).
- Quality Preset: Density is Original on Handheld Battery (the CPU is the battery's) and More on Performance, Quality
  and Desktop; Military Response is difficulty and never a preset's.

Going past 20 pedestrians or vehicles needs larger lists in CAmbientsManager (a remastered layout under HULK_PORT_ABI,
D252) and is not done.
