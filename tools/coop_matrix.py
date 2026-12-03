#!/usr/bin/env python3
"""The co-op test matrix (wmatrix1; docs/multiplayer.md section 28): the cells `wasm_build_job.py --test
coop-matrix:FRAMES[:CELLS]` runs, each one a `coop` test (tools/wasm_build_run.py test_coop) with per-peer settings,
executable and scripted pad. CELLS is a comma list of names or groups (`all`, `quick`, `nightly` = all); `python
tools/coop_matrix.py list` prints them.

A cell is {peers, env (every peer), peer_env {host|guest1|guest2: env}, peer_exe {role: "x86"}, rejoin: presents,
expect_drop: bool, frames: minimum frames}. Every cell compares every peer's state hashes and probe tags against the
host's from the join on and fails on a DESYNC, a stall-watchdog trip or a differing tag (the first one is printed with
the probe's name), unless it expects the drop."""
import random
import sys

R1 = "remastered=1"
R0 = "remastered=0"


def pad_script(seed, a, b):
    """A seeded pad script (HULK_INPUT items from frame a to b): walking, turning and button taps, so the peers' Hulks do
    different things from each other (tools' gen_input of the wdesync lanes)."""
    r = random.Random(seed)
    btn = [(0, 0), (0, 1), (0, 2), (0, 4), (0, 8), (0, 0x40), (0, 0x80), (0, 0x41)]
    out, f = [], a
    while f < b:
        n = r.choice([20, 30, 45, 60, 90])
        lx, ly = r.choice([(0, 0), (0, 32767), (-30000, 20000), (30000, 20000), (0, -30000), (20000, -20000)])
        v, m = r.choice(btn)
        out.append("%d-%d:%d/%x/%d/%d" % (f, f + n - 1, v, m, lx, ly))
        f += n + r.choice([0, 0, 5, 10])
    return ",".join(out)


def cell(name, why, peers=2, env=None, peer_env=None, peer_exe=None, **kw):
    c = {"name": name, "why": why, "peers": peers, "env": dict(env or {}), "peer_env": peer_env or {},
         "peer_exe": peer_exe or {}}
    c.update(kw)
    return c


def cells():
    """name -> cell. Frames are presents; the first join is the host's A press at 1,800."""
    out = {}

    def add(c):
        out[c["name"]] = c
        return c
    add(cell("on-on", "Remastered On, both", env={"HULK_SETTINGS": R1}))
    add(cell("off-off", "faithful, both (Remastered Off)", env={"HULK_SETTINGS": R0}))
    add(cell("on-off", "host Remastered On, guest booted Off (heap scale and string table of a faithful boot)",
             peer_env={"host": {"HULK_SETTINGS": R1}, "guest1": {"HULK_SETTINGS": R0}}))
    add(cell("off-on", "host Off, guest On",
             peer_env={"host": {"HULK_SETTINGS": R0}, "guest1": {"HULK_SETTINGS": R1}}))
    add(cell("strcap", "the guest's string-table capacity is not the host's (HULK_STR_CAP)",
             env={"HULK_SETTINGS": R1}, peer_env={"guest1": {"HULK_STR_CAP": "3000"}}))
    add(cell("heapscale", "the guest's heap scale is not the host's (HULK_HEAP_SCALE)",
             env={"HULK_SETTINGS": R1}, peer_env={"guest1": {"HULK_HEAP_SCALE": "300"}}))
    add(cell("tutskip-host", "Tutorial Skip On on the host, Off on the guest",
             peer_env={"host": {"HULK_SETTINGS": R1 + ",tutorial_skip=1"},
                       "guest1": {"HULK_SETTINGS": R1 + ",tutorial_skip=0"}}))
    add(cell("tutskip-guest", "Tutorial Skip Off on the host, On on the guest",
             peer_env={"host": {"HULK_SETTINGS": R1 + ",tutorial_skip=0"},
                       "guest1": {"HULK_SETTINGS": R1 + ",tutorial_skip=1"}}))
    add(cell("moves", "Traversal Moves On on the host only", env={},
             peer_env={"host": {"HULK_SETTINGS": R1 + ",remaster_moves=1"},
                       "guest1": {"HULK_SETTINGS": R1 + ",remaster_moves=0"}}))
    add(cell("play", "both Hulks walk, turn and tap buttons (seeded scripts)", env={"HULK_SETTINGS": R1},
             peer_env={"host": {"HULK_INPUT_EXTRA": pad_script(11, 2100, 9000)},
                       "guest1": {"HULK_INPUT_EXTRA": pad_script(12, 2100, 9000)}}))
    add(cell("three", "3 players, all Remastered On", peers=3, env={"HULK_SETTINGS": R1}))
    add(cell("three-mixed", "3 players: host On, guest 1 Off, guest 2 On", peers=3,
             peer_env={"host": {"HULK_SETTINGS": R1}, "guest1": {"HULK_SETTINGS": R0},
                       "guest2": {"HULK_SETTINGS": R1}}))
    # (HULK_COOP_CFG=strict: the host refuses a guest whose boot config differs, with the row's text; the default lets the
    # pairings above join, which they pass)
    add(cell("strict-on-on", "strict boot-config check, both Remastered On: untouched",
             env={"HULK_SETTINGS": R1, "HULK_COOP_CFG": "strict"}))
    add(cell("strict-off-off", "strict boot-config check, both Off: untouched",
             env={"HULK_SETTINGS": R0, "HULK_COOP_CFG": "strict"}))
    add(cell("refuse-on-off", "strict: host On, guest Off: the guest's row says to turn it On and restart",
             env={"HULK_COOP_CFG": "strict"}, expect_refused="Host runs Remastered Edition: turn it On and restart",
             peer_env={"host": {"HULK_SETTINGS": R1}, "guest1": {"HULK_SETTINGS": R0}}))
    add(cell("refuse-off-on", "strict: host Off, guest On: the guest's row says to turn it Off and restart",
             env={"HULK_COOP_CFG": "strict"}, expect_refused="Host runs the original game: turn Remastered Edition Off and restart",
             peer_env={"host": {"HULK_SETTINGS": R0}, "guest1": {"HULK_SETTINGS": R1}}))
    add(cell("x86-guest", "arm64 host, x86-64 guest under Rosetta (needs --x86-app)",
             env={"HULK_SETTINGS": R1, "HULK_NET_BUILD": "matrix-x86"}, peer_exe={"guest1": "x86"},
             peer_env={"host": {"HULK_INPUT_EXTRA": pad_script(21, 2100, 7000)},
                       "guest1": {"HULK_INPUT_EXTRA": pad_script(22, 2100, 7000)}}))
    add(cell("x86-host", "x86-64 host under Rosetta, arm64 guest (needs --x86-app)",
             env={"HULK_SETTINGS": R1, "HULK_NET_BUILD": "matrix-x86"}, peer_exe={"host": "x86"},
             peer_env={"host": {"HULK_INPUT_EXTRA": pad_script(23, 2100, 7000)},
                       "guest1": {"HULK_INPUT_EXTRA": pad_script(24, 2100, 7000)}}))
    add(cell("rejoin", "guest 1 leaves at its present 5,000 and a new guest 1 joins the same room",
             env={"HULK_SETTINGS": R1}, rejoin=5000, frames=14000))
    add(cell("loss", "5% loss, 40 ms + 60 ms jitter, 10% reordered, 3% duplicated on every peer",
             env={"HULK_SETTINGS": R1, "HULK_COOP_SHIM": "seed=5,delay=40,jitter=60,loss=5,reorder=10,dup=3"},
             peer_env={"host": {"HULK_INPUT_EXTRA": pad_script(31, 2100, 8000)},
                       "guest1": {"HULK_INPUT_EXTRA": pad_script(32, 2100, 8000)}}))
    add(cell("freeze", "guest 1's game hangs for 4 s at frame 4,000 (the host plays on, then the guest catches up)",
             env={"HULK_SETTINGS": R1}, peer_env={"guest1": {"HULK_COOP_FREEZE": "4000:4000"}}))
    add(cell("freeze-drop", "guest 1 hangs past the host's stall watchdog (3 s): dropped, the host plays on",
             env={"HULK_SETTINGS": R1, "HULK_COOP_STALL_MS": "3000"},
             peer_env={"guest1": {"HULK_COOP_FREEZE": "4000:9000"}}, expect_drop=True))
    return out


GROUPS = {
    "quick": ["on-on", "off-off", "on-off", "off-on", "three-mixed", "refuse-on-off"],
    "all": list(cells()),
}
GROUPS["nightly"] = GROUPS["all"]


def select(spec):
    """CELLS (comma list of cell and group names; empty: all) -> [cell]"""
    c = cells()
    names = []
    for n in [x for x in (spec or "all").replace("+", ",").split(",") if x]:
        for m in GROUPS.get(n, [n]):
            if m not in c:
                raise SystemExit("coop-matrix: no cell %s (cells: %s; groups: %s)" % (m, ", ".join(c), ", ".join(GROUPS)))
            if m not in names:
                names.append(m)
    return [c[n] for n in names]


if __name__ == "__main__":
    if sys.argv[1:2] == ["list"]:
        for c in cells().values():
            print("%-14s %d peers  %s" % (c["name"], c["peers"], c["why"]))
