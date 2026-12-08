"""tools/play_data.py: a chunk packed as run/app/playdata.cpp packs it decodes to the same records, and ingest's
statelog lines are what tools/coop_predict.py reads (wplay1). Needs libzstd (as tools/disc_pack.py)."""
import os
import random
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import play_data  # noqa: E402
import coop_predict  # noqa: E402


def records(n=500, seed=1):
    rnd = random.Random(seed)
    out, x, z = [], 1000.0, -500.0
    for i in range(n):
        r = [0] * len(play_data.FIELDS)
        F = {k: j for j, k in enumerate(play_data.FIELDS)}
        r[F["frame"]] = 4000 + i
        r[F["flags"]] = 1 | 2 | (4 << 16) | (1 << 8)
        r[F["lx"]] = rnd.randint(-32768, 32767) if i % 7 else 0
        r[F["buttons"]] = rnd.choice([0, 0x10, 0x1000])
        x += 0.2
        z -= 0.1
        r[F["px"]], r[F["pz"]] = int(x * 64), int(z * 64)
        r[F["vx"]] = rnd.randint(-2000, 2000)
        r[F["en0_dx"]], r[F["en0_dz"]] = 48, -64
        r[F["health"]] = -2000000000 if i == 3 else 16000
        out.append(r)
    return out


def test_round_trip():
    rec = records()
    b = play_data.pack(rec, seq=7)
    h, got = play_data.decode(b)
    assert h["records"] == len(rec) and h["seq"] == 7 and h["fields"] == len(play_data.FIELDS)
    assert got.tolist() == rec


def test_statelog_lines():
    rec = records(50)
    _, got = play_data.decode(play_data.pack(rec))
    lines = play_data.statelog_lines(got)
    m = [coop_predict.ST.search(l) for l in lines]
    assert all(m), lines[0]
    assert int(m[0].group(1)) == 4000 and m[0].group(4) == "1"
    assert abs(float(m[0].group(18)) - 5.0) < 1e-6          # the nearest enemy: (3, -4) units


if __name__ == "__main__":
    test_round_trip()
    test_statelog_lines()
    print("ok")
