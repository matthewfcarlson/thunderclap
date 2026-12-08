#!/usr/bin/env python3
"""Play data from the netplay Worker (wplay1; docs/multiplayer.md 18.4): list, download, decode and ingest the chunks the
players' Share Play Data row sends (run/app/playdata.cpp writes them, gfx/playdata.c records them).

  build/venv/bin/python tools/play_data.py list [--json]
  build/venv/bin/python tools/play_data.py fetch-all [--dir build/play-data] [--delete]
  build/venv/bin/python tools/play_data.py decode CHUNK... [--csv OUT]
  build/venv/bin/python tools/play_data.py ingest [--dir build/play-data] [--min-play N]

The maintainer only: list, fetch and delete need `report_read_key` (the Worker's REPORT_READ_KEY) in netplay.local.json
(HULK_NETPLAY_CONFIG names another), and every request is signed with its app key. No key is ever printed.
`fetch-all` saves every listed chunk not already in DIR/chunks (and with --delete removes it from the bucket once saved).
`ingest` decodes DIR/chunks, joins each session's chunks in order and writes, per session, a HULK_STATELOG-style text
(DIR/st/NAME.st, the lines tools/coop_predict.py reads) and runs coop_predict's ingest on it (build/coop_predict/NAME.npy
and NAME.state.npz), plus NAME.world.npz beside them (every field of the record, for the world-context work). The names
go to DIR/names.txt; train with `coop_predict.py cv --data NAME,NAME,...`. DIR is local only (build/ is gitignored).
"""
import argparse
import hashlib
import hmac
import json
import os
import re
import secrets
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import netplay_keys  # noqa: E402

KEY_RE = re.compile(r"^pd/\d{4}-\d{2}-\d{2}/[0-9a-f]{16}/[0-9a-f]{16}-\d{6}-[a-z2-7]{6}\.hpd$")
HEADER = 96
# gfx/playdata.c's record, version 1 (the same order)
FIELDS = ["frame", "flags", "buttons", "analog_abxy", "analog_bwlr", "lx", "ly", "rx", "ry",
          "px", "py", "pz", "vx", "vy", "vz", "yaw", "health", "health_max", "f1b14", "f1b28", "mission", "mstate",
          "n10", "n30", "prop_dx", "prop_dy", "prop_dz", "prop_kind"]
for _k in range(4):
    FIELDS += ["en%d_%s" % (_k, s) for s in ("dx", "dy", "dz", "health", "kind", "team")]
for _k in range(2):
    FIELDS += ["hulk%d_%s" % (_k, s) for s in ("dx", "dy", "dz")]
FIELDS += ["pitch"]
assert len(FIELDS) == 59
# flags
FL_INPLAY, FL_HULK, FL_SESSION, FL_FORCED, FL_PROP = 1, 2, 4, 8, 16
PLATFORMS = {0: "macos", 1: "linux", 2: "android", 3: "other"}
ARCHS = {0: "arm64", 1: "x86_64", 2: "other"}
REASONS = {1: "save", 2: "full", 3: "quit"}


# ------------------------------------------------------------------------------------------------ the Worker
def key_bytes(k):
    if re.fullmatch(r"[0-9a-fA-F]+", k) and len(k) % 2 == 0 and len(k) >= 32:
        return bytes.fromhex(k)
    return k.encode()


def signed(method, url, app_key, admin, body=b"", timeout=30):
    """(status, bytes) of a request signed as the game's (docs/multiplayer.md 18.1)."""
    path = urllib.parse.urlsplit(url).path
    t = str(int(time.time()))
    nonce = secrets.token_hex(16)
    msg = "hulk-v1\n%s\n%s\n%s\n%s\n%s" % (method, path, t, nonce, hashlib.sha256(body).hexdigest())
    sig = hmac.new(key_bytes(app_key), msg.encode(), hashlib.sha256).hexdigest()
    headers = {"X-Hulk-Time": t, "X-Hulk-Nonce": nonce, "X-Hulk-Sig": sig, "User-Agent": "hulk-play-data/1",
               "X-Hulk-Admin": admin}
    if body:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=body or None, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def worker_cfg(a):
    cfg = netplay_keys.load()
    base = (a.worker or os.environ.get("HULK_NET_WORKER") or cfg.get("worker_url") or "").rstrip("/")
    if not base:
        raise SystemExit("no worker_url in %s (or --worker URL)" % netplay_keys.config_path())
    if not cfg.get("app_key"):
        raise SystemExit("no app_key in %s (netplay_keys.py init)" % netplay_keys.config_path())
    if not cfg.get("report_read_key"):
        raise SystemExit("play data needs report_read_key in %s (netplay_keys.py init --report-key)" %
                         netplay_keys.config_path())
    return base, cfg["app_key"], cfg["report_read_key"]


def get_list(a):
    base, key, admin = worker_cfg(a)
    out, cursor = [], None
    while True:
        url = "%s/playdata" % base + ("?cursor=%s" % urllib.parse.quote(cursor) if cursor else "")
        status, body = signed("GET", url, key, admin)
        if status != 200:
            raise SystemExit("the Worker answered %d (no play data store, or a wrong read key: 404)" % status)
        j = json.loads(body)
        out += j.get("objects") or []
        cursor = j.get("cursor")
        if not cursor:
            return out


def cmd_list(a):
    objs = get_list(a)
    if a.json:
        print(json.dumps(objs, indent=1))
        return 0
    if not objs:
        print("no play data")
        return 0
    print("%-10s  %-16s  %-16s  %5s  %6s  %-7s  %-6s  %-6s  %-12s  %7s" % (
        "day", "install", "session", "chunk", "recs", "plat", "arch", "why", "build", "KB"))
    total = 0
    for o in objs:
        m = o.get("meta") or {}
        total += o.get("size") or 0
        print("%-10s  %-16s  %-16s  %5s  %6s  %-7s  %-6s  %-6s  %-12s  %7.1f" % (
            o["key"][3:13], m.get("install", "-"), m.get("session", "-"), m.get("seq", "-"), m.get("records", "-"),
            PLATFORMS.get(int(m.get("platform", 3)), "?"), ARCHS.get(int(m.get("arch", 2)), "?"),
            REASONS.get(int(m.get("reason", 0)), "-"), (m.get("build") or "-")[:12], (o.get("size") or 0) / 1024.0))
    print("%d chunk(s), %.1f MB" % (len(objs), total / 1048576.0))
    return 0


def local_name(key):
    return key[3:].replace("/", "_")


def cmd_fetch_all(a):
    base, key, admin = worker_cfg(a)
    objs = get_list(a)
    d = os.path.join(a.dir, "chunks")
    os.makedirs(d, exist_ok=True)
    n = gone = 0
    for o in objs:
        k = o["key"]
        if not KEY_RE.match(k):
            continue
        path = os.path.join(d, local_name(k))
        if not os.path.exists(path):
            status, body = signed("GET", "%s/playdata/%s" % (base, k), key, admin)
            if status != 200:
                print("%s: the Worker answered %d" % (k, status), file=sys.stderr)
                continue
            with open(path + ".tmp", "wb") as f:
                f.write(body)
            os.replace(path + ".tmp", path)
            n += 1
        if a.delete and os.path.exists(path):
            status, _ = signed("DELETE", "%s/playdata/%s" % (base, k), key, admin)
            gone += status == 200
    print("%d new chunk(s) in %s (%d listed%s)" % (n, d, len(objs), ", %d deleted from the bucket" % gone if a.delete else ""))
    return 0


# ------------------------------------------------------------------------------------------------ chunks
_zstd = None


def zstd():
    global _zstd
    if _zstd is None:
        import disc_pack
        _zstd = disc_pack.Zstd()
    return _zstd


def read_header(b):
    if len(b) < HEADER or b[:4] != b"HPD1":
        raise ValueError("not a play data chunk")
    hl, fmt = struct.unpack_from("<HH", b, 4)
    if hl != HEADER or fmt != 1:
        raise ValueError("chunk format %d (header %d) unknown" % (fmt, hl))
    seq, nrec, first, raw, nf = struct.unpack_from("<IIIIH", b, 24)
    flags, plat, arch, reason = struct.unpack_from("<BBBB", b, 42)
    ver, order2 = struct.unpack_from("<HQ", b, 46)
    return {"install": b[8:16].hex(), "session": b[16:24].hex(), "seq": seq, "records": nrec, "first": first,
            "raw": raw, "fields": nf, "flags": flags, "platform": plat, "arch": arch, "reason": reason,
            "version": ver, "order2": order2, "build": b[56:96].split(b"\0")[0].decode("ascii", "replace")}


def unvarints(buf, count):
    """COUNT LEB128 varints from BUF (numpy, vectorised) as uint64."""
    import numpy as np
    a = np.frombuffer(buf, dtype=np.uint8)
    ends = np.nonzero(a < 0x80)[0]
    if len(ends) < count:
        raise ValueError("columns cut short (%d of %d values)" % (len(ends), count))
    ends = ends[:count]
    starts = np.concatenate([[0], ends[:-1] + 1])
    out = np.zeros(count, dtype=np.uint64)
    lens = ends - starts + 1
    for j in range(int(lens.max())):
        sel = lens > j
        out[sel] |= (a[starts[sel] + j].astype(np.uint64) & np.uint64(0x7f)) << np.uint64(7 * j)
    return out


def decode(b):
    """(header, records: int64 array (records, fields))"""
    import numpy as np
    h = read_header(b)
    cols = zstd().decompress(b[HEADER:], h["raw"])
    n, nf = h["records"], h["fields"]
    z = unvarints(cols, n * nf).reshape(nf, n)
    d = (z >> np.uint64(1)).astype(np.int64) ^ -(z & np.uint64(1)).astype(np.int64)
    rec = np.zeros((nf, n), dtype=np.int64)
    for f in range(nf):
        two = f < 64 and (h["order2"] >> f) & 1
        if not two:
            rec[f] = np.cumsum(d[f])
        else:        # x[i] = d[i] + 2 x[i-1] - x[i-2] from i >= 2; x[1] = d[1] + x[0]
            x = rec[f]
            x[0] = d[f][0]
            if n > 1:
                x[1] = d[f][1] + x[0]
            # the second difference is d: cumulative sums twice, from the first slope
            if n > 2:
                slope0 = x[1] - x[0]
                dd = d[f][2:]
                slopes = slope0 + np.cumsum(dd)
                x[2:] = x[1] + np.cumsum(slopes)
    return h, rec.T.copy()


def pack(records, order2=(1 << 0 | 1 << 9 | 1 << 10 | 1 << 11), install=b"\x11" * 8, session=b"\x22" * 8, seq=0,
         version=1, reason=1, build="test"):
    """A chunk as run/app/playdata.cpp packs it (tests)."""
    n, nf = len(records), len(records[0])
    cols = bytearray()
    for f in range(nf):
        a = b = 0
        two = f < 64 and (order2 >> f) & 1
        for i in range(n):
            x = int(records[i][f])
            pred = 0 if i == 0 else (2 * a - b if two and i >= 2 else a)
            dlt = x - pred
            zz = (dlt << 1) ^ (dlt >> 63) if dlt >= 0 else ((-dlt) << 1) - 1
            while zz >= 0x80:
                cols.append((zz & 0x7f) | 0x80)
                zz >>= 7
            cols.append(zz)
            b, a = a, x
    z = zstd().compress(bytes(cols), 12)
    h = bytearray(b"HPD1") + struct.pack("<HH", HEADER, 1) + install + session
    h += struct.pack("<IIIIH", seq, n, int(records[0][0]) & 0xffffffff, len(cols), nf)
    h += struct.pack("<BBBBHQ", 0, 0, 0, reason, version, order2)
    h += build.encode()[:39].ljust(40, b"\0")
    assert len(h) == HEADER
    return bytes(h) + z


def cmd_decode(a):
    for p in a.chunks:
        b = open(p, "rb").read()
        h, rec = decode(b)
        play = int(((rec[:, 1] & FL_INPLAY) != 0).sum()) if h["version"] == 1 else -1
        print("%s: install %s session %s chunk %d: %d records (frames %d..%d), %d in play, %d bytes (%.1f a record), "
              "record v%d, %s/%s, ended by %s, build %s" % (
                  os.path.basename(p), h["install"], h["session"], h["seq"], h["records"], rec[0, 0], rec[-1, 0], play,
                  len(b), len(b) / max(1, h["records"]), h["version"], PLATFORMS.get(h["platform"], "?"),
                  ARCHS.get(h["arch"], "?"), REASONS.get(h["reason"], "?"), h["build"]))
        if a.csv:
            names = FIELDS if h["version"] == 1 and h["fields"] == len(FIELDS) else ["f%d" % i for i in range(h["fields"])]
            with open(a.csv, "w") as f:
                f.write(",".join(names) + "\n")
                for r in rec:
                    f.write(",".join(str(int(x)) for x in r) + "\n")
    return 0


# ------------------------------------------------------------------------------------------------ ingest
def statelog_lines(rec):
    """HULK_STATELOG-style lines (gfx/bot.c's format, which coop_predict.ST reads) of version-1 records"""
    import numpy as np
    F = {n: i for i, n in enumerate(FIELDS)}
    out = []
    en_d = np.full(len(rec), -1.0)
    for k in range(4):
        dx, dz = rec[:, F["en%d_dx" % k]] / 16.0, rec[:, F["en%d_dz" % k]] / 16.0
        has = (rec[:, F["flags"]] >> (8 + k)) & 1
        d = np.where(has == 1, np.sqrt(dx * dx + dz * dz), np.inf)
        en_d = np.where((d < np.where(en_d < 0, np.inf, en_d)), d, en_d)
    prd = np.where(rec[:, F["flags"]] & FL_PROP, np.hypot(rec[:, F["prop_dx"]] / 16.0, rec[:, F["prop_dz"]] / 16.0), -1.0)
    for i, r in enumerate(rec):
        fl = int(r[F["flags"]])
        slot = (fl >> 5) & 3
        gs = (fl >> 16) & 0xff
        pad = struct.pack("<H", int(r[F["buttons"]]) & 0xffff) + struct.pack("<II", int(r[F["analog_abxy"]]) & 0xffffffff,
                                                                             int(r[F["analog_bwlr"]]) & 0xffffffff)
        pad += struct.pack("<hhhh", *(max(-32768, min(32767, int(r[F[c]]))) for c in ("lx", "ly", "rx", "ry")))
        out.append("hulk: st %d %d %d %d %.3f %.3f %.3f %.4f %.4f %.4f 1 %.4f 0 0 0 0 0 %.1f %d %d %.1f %.0f %s\n" % (
            r[F["frame"]], slot, gs, 1 if fl & FL_INPLAY else 0, r[F["px"]] / 64.0, r[F["py"]] / 64.0, r[F["pz"]] / 64.0,
            r[F["vx"]] / 256.0, r[F["vy"]] / 256.0, r[F["vz"]] / 256.0, r[F["yaw"]] / 10000.0, en_d[i], r[F["n10"]],
            r[F["n30"]], prd[i], r[F["health"]] / 16.0, pad.hex()))
    return out


def cmd_ingest(a):
    import numpy as np
    d = os.path.join(a.dir, "chunks")
    sessions = {}
    for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        if not f.endswith(".hpd"):
            continue
        try:
            b = open(os.path.join(d, f), "rb").read()
            h = read_header(b)
        except (OSError, ValueError) as e:
            print("%s: skipped (%s)" % (f, e), file=sys.stderr)
            continue
        if h["version"] != 1 or h["fields"] != len(FIELDS):
            print("%s: record version %d (%d fields): not ingested" % (f, h["version"], h["fields"]), file=sys.stderr)
            continue
        sessions.setdefault((h["install"], h["session"]), []).append((h["seq"], os.path.join(d, f)))
    import coop_predict
    os.makedirs(os.path.join(a.dir, "st"), exist_ok=True)
    names = []
    for (inst, sess), parts in sorted(sessions.items()):
        parts.sort()
        recs = [decode(open(p, "rb").read())[1] for _, p in parts]
        rec = np.concatenate(recs)
        # a session's frames must rise (a guest's join or a restore can step back: keep the rising run)
        keep = np.concatenate([[True], np.diff(rec[:, 0]) > 0])
        rec = rec[keep]
        play = int(((rec[:, 1] & FL_INPLAY) != 0).sum())
        name = "pd-%s-%s" % (inst[:6], sess[:6])
        if play < a.min_play:
            print("%s: %d records, %d in play: under --min-play, skipped" % (name, len(rec), play))
            continue
        st = os.path.join(a.dir, "st", name + ".st")
        with open(st, "w") as f:
            f.writelines(statelog_lines(rec))
        try:
            coop_predict.cmd_ingest(argparse.Namespace(state=st, name=name))
        except (IndexError, ValueError) as e:
            print("%s: coop_predict ingest failed (%s)" % (name, e), file=sys.stderr)
            continue
        np.savez(os.path.join(coop_predict.CACHE, name + ".world.npz"), fields=np.array(FIELDS), records=rec)
        names.append(name)
        print("%s: %d chunk(s), %d records, %d in play" % (name, len(parts), len(rec), play))
    with open(os.path.join(a.dir, "names.txt"), "w") as f:
        f.write(",".join(names) + "\n")
    print("%d session(s) ingested; coop_predict.py cv --data %s" % (len(names), ",".join(names) or "-"))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    q = sub.add_parser("list")
    q.add_argument("--json", action="store_true")
    q.add_argument("--worker", help="the Worker's URL (default: HULK_NET_WORKER, then worker_url in the config)")
    q.set_defaults(fn=cmd_list)
    q = sub.add_parser("fetch-all")
    q.add_argument("--dir", default=os.path.join(ROOT, "build", "play-data"))
    q.add_argument("--delete", action="store_true", help="delete each chunk from the bucket once it is saved here")
    q.add_argument("--worker")
    q.set_defaults(fn=cmd_fetch_all)
    q = sub.add_parser("decode")
    q.add_argument("chunks", nargs="+")
    q.add_argument("--csv")
    q.set_defaults(fn=cmd_decode)
    q = sub.add_parser("ingest")
    q.add_argument("--dir", default=os.path.join(ROOT, "build", "play-data"))
    q.add_argument("--min-play", type=int, default=300, help="sessions with fewer in-play records are skipped")
    q.set_defaults(fn=cmd_ingest)
    a = p.parse_args(argv)
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
