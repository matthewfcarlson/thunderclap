#!/usr/bin/env python3
"""(wpredict1) The co-op remote-pad predictor: data, models, offline scoring, table fitting, in-game log summary.

In online co-op a peer plays on with a guess for each remote player's missing pad and rolls back when the real pad
arrives (docs/multiplayer.md sections 22, 30). `HULK_COOP_PREDICT=model` (run/app/netplay.cpp predict_k) is a small
learnt guess; its tables are src/platform/wasm/run/app/coop_predict_model.h, written by `fit`.

Data (wpredict2): the pads the game read in a replay of play4 from game frame 56,000, with the Hulk's state, from
bot.c's HULK_STATELOG (`wasm_build_job.py test --exe JOB --test play4:92000 --test-env HULK_STATELOG=56000`, then
`ingest` its stdout's `hulk: st` lines into build/coop_predict/play4log*). Local only, never committed. The older
`play4` / `play3` data map the recordings' polls to frames uniformly: the same pad changes at the wrong frames (the
stick in use 30% of frames against the 60% the game read), which wpredict1's tables were fitted on.
Pads are quantised as sessions publish them (netplay.c quant).

  coop_predict.py ingest STATELOG              a play4 replay's HULK_STATELOG lines -> the play4log cache
  coop_predict.py cv [--per] [--models M,...]  5-fold blocked cross-validation (25 s blocks stratified by scenario,
                                               a 240-frame guard), every in-play frame a start; stick drift and the
                                               Hulk's displacement at 15/30/60/90/150 frames; block-bootstrap intervals
  coop_predict.py eval [--data play4log|play4|play3]   wpredict1's two-fold comparison (contiguous halves)
  coop_predict.py fit [--out H] [--tables-out F] [--hold-out K | --chunk K/N]   fit the tables (all of play4log, or
                                               all but a half / contiguous chunk K of N) -> C header / a table file
                                               for HULK_COOP_PREDICT_TABLES
  coop_predict.py script FROM TO AT            play4log rows FROM..TO as HULK_INPUT items from game frame AT
  coop_predict.py gaps DIR...                  per-blackout corrections from fetched co-op test logs

Metrics (eval): `gap` is wroll4's one-shot one (a gap of L frames after frame t: does it need a rollback, the left
stick's drift |sum(guess - real)| / 32767 in frames of full-stick running, the remote Hulk's place error at the
correction; phantom-button frames). `sim` plays the session: the remote pad of frame u arrives at local frame u + 1..3,
blackouts (30/60/90/150 frames every 300) hold back what is sent in them; at each frame end every unsettled frame's
played guess is compared with the best set known now and the first that differs is a rollback, whose correction is the
left stick's |sum(new - played)| over the frames played again."""
import argparse
import glob
import math
import os
import re
import statistics
import struct
import sys

import numpy as np

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "tools"))
CACHE = os.path.join(ROOT, "build", "coop_predict")

# ------------------------------------------------------------------------------------------------------------ data
def frames_of(path, poll0, poll1, nframes):
    import playthrough as P
    ev = [(struct.unpack_from("<I", x, 0)[0], x[4:22]) for x in P.read_hrp(path)["entries"]]
    out, j, cur = [], 0, bytes(18)
    for f in range(nframes):
        p = poll0 + (poll1 - poll0) * (f + 1) / nframes
        while j < len(ev) and ev[j][0] <= p:
            cur = ev[j][1]
            j += 1
        out.append(cur)
    return out

def quantise_stream(pads):
    """as a session publishes its pad (netplay.c quant): triggers / analog buttons by 32, sticks 1,024 steps past a
    dead zone of 3,072, each moved only when it changed by a step"""
    qp, qt, out = [0] * 8, [0] * 4, []
    for b in pads:
        b = bytearray(b)
        for i in range(8):
            v = b[2 + i]
            d = abs(v - qp[i])
            if v < 16: qp[i] = 0
            elif v > 255 - 16: qp[i] = 255
            elif d >= 32: qp[i] = (v + 16) // 32 * 32
            b[2 + i] = qp[i]
        for i in range(4):
            v = struct.unpack_from("<h", b, 10 + 2 * i)[0]
            raw = 0 if -3072 < v < 3072 else v
            if abs(raw - qt[i]) >= 1024 or raw == 0:
                q = (raw + 512) // 1024 * 1024 if raw >= 0 else -((-raw + 512) // 1024 * 1024)
                qt[i] = max(-32768, min(32767, q))
            struct.pack_into("<h", b, 10 + 2 * i, qt[i])
        b[1] &= 0xf0
        out.append(bytes(b))
    return out

def logged(name):
    """(wpdata1) ingested sessions with a state log: HULK_STATELOG replays (`...log`) and play-data sessions (`pd-...`,
    tools/play_data.py ingest); a name of neither kind is the old poll-mapped play4 / play3"""
    return all(n.endswith("log") or n.startswith("pd-") for n in name.split(","))

def load(name):
    """(frames, 18) uint8: the quantised pads, cached under build/coop_predict"""
    os.makedirs(CACHE, exist_ok=True)
    c = os.path.join(CACHE, name + ".npy")
    if os.path.exists(c):
        return np.load(c)
    if logged(name) and "," in name:                 # (sessions joined: a 300-frame neutral seam, never in play)
        parts = [load(n) for n in name.split(",")]
        return np.concatenate(sum([[x, np.zeros((300, 18), np.uint8)] for x in parts], [])[:-1])
    if logged(name):
        raise SystemExit("no %s: run `coop_predict.py ingest STATELOG --name %s` first (a replay with HULK_STATELOG)" % (c, name))
    if name == "play4":
        p = frames_of(os.path.join(ROOT, "build/playthrough/play4/play4.hrp"), 1231391, 1304773, 91518 - 56564)
    elif name == "play3":
        p = frames_of(os.path.join(ROOT, "build/rp1/play3.hrp"), 0, 1231391, 56564)
    else:
        raise SystemExit("unknown data " + name)
    a = np.frombuffer(b"".join(quantise_stream(p)), dtype=np.uint8).reshape(-1, 18).copy()
    np.save(c, a)
    return a

def lstick(P):
    return P[:, 10:14].view("<i2").astype(np.float64) / 32767

def runlen(col, v, cap=601):
    n = 0
    while v - n >= 0 and col[v - n] and n < cap:
        n += 1
    return n

def runlens(active):
    r = np.zeros(len(active), np.int64)
    c = 0
    for i, x in enumerate(active):
        c = c + 1 if x else 0
        r[i] = c
    return r

# ---------------------------------------------------------------------------------------------------------- models
SKIN = 0x0f00
MIN_AGE = 8                                    # under it every model is `last` (normal play's guesses are 1-4 old)
EDGES = [1, 2, 3, 4, 6, 8, 11, 16, 22, 30, 40, 55, 75, 100, 135, 180, 240, 320, 430, 600, 10 ** 9]   # run lengths
NB = len(EDGES)
AGE_EDGES = [11, 15, 23, 31, 47, 63, 95, 127, 191, 10 ** 9]                                      # ages >= MIN_AGE
NAB = len(AGE_EDGES)
NCOEF = 21                                     # (wpredict2: + the sticks of the 7 frames before the start)
NEVER = 10 ** 6
COMPS = ["a%d" % i for i in range(8)] + ["rs0", "rs1"]   # analog buttons, right stick under / over half

def bucket(edges, x):
    return int(np.searchsorted(edges, x))

def release(p):
    w = (int(p[0]) | int(p[1]) << 8) & SKIN
    p[0], p[1] = w & 0xff, w >> 8
    p[2:10] = 0

def centre(p):
    p[10:18] = 0

class Last:
    name = "last"
    def rollout(self, P, v, A):
        return np.repeat(P[v][None], A, 0)

class Decay:
    """wroll4's decay:N / release:N"""
    def __init__(self, kind, n):
        self.kind, self.n, self.name = kind, n, "%s:%d" % (kind, n)
    def rollout(self, P, v, A):
        out = np.repeat(P[v][None], A, 0)
        for a in range(1, A + 1):
            p = out[a - 1]
            if self.kind == "decay":
                if a > self.n: release(p)
                if a > 2 * self.n: centre(p)
            else:
                release(p)
                if a > self.n: centre(p)
        return out

def stick_feats(P, v):
    """the left stick's history at v as 14 vectors: s0, the means of the last 10/30/90 frames, s0 x its run-length
    class (floor log2(run + 1), 0-7), s0 x right trigger held, s0 x A held (a rotation-equivariant linear model)"""
    st = P[max(v - 89, 0):v + 1, 10:14].view("<i2")[:, :2].astype(np.float64) / 32767
    s0 = st[-1]
    def mean(n): return st[-n:].sum(0) / n
    r = runlen((P[:, 10:14] != 0).any(1), v)
    oh = np.zeros(8)
    oh[min(int(r + 1).bit_length() - 1, 7)] = 1
    rt = 1.0 if P[v, 9] else 0.0
    a = 1.0 if P[v, 2] else 0.0
    raw = [st[-1 - j] if len(st) > j else np.zeros(2) for j in range(1, 8)]
    return np.stack([s0, mean(10), mean(30), mean(90)] + [s0 * x for x in oh] + [s0 * rt, s0 * a] + raw)

def qstick(x):
    v = int(math.floor(max(-1.0, min(1.0, x)) * 32767 + 0.5)) if x >= 0 else -int(math.floor(-max(-1.0, x) * 32767 + 0.5))
    if -3072 < v < 3072: return 0
    q = (v + 512) // 1024 * 1024 if v >= 0 else -((-v + 512) // 1024 * 1024)
    return max(-32768, min(32767, q))

class Model:
    """HULK_COOP_PREDICT=model (netplay.cpp predict_k): `last` under MIN_AGE; past it each held analog button is let
    go, and the right stick centred, at the age rel[comp][run-length bucket] (0 / NEVER: kept), and a left stick in use
    is sum C[age bucket] * stick_feats on the session's lattice. With C None the left stick is kept (`age` only)."""
    def __init__(self, rel, C=None, name="model"):
        self.rel, self.C, self.name = rel, C, name
    def rollout(self, P, v, A):
        p0 = P[v]
        out = np.repeat(p0[None], A, 0)
        for i in range(8):
            if p0[2 + i]:
                a = self.rel["a%d" % i][bucket(EDGES, runlen(P[:, 2 + i] != 0, v))]
                if a <= A: out[max(a, MIN_AGE) - 1:, 2 + i] = 0
        rs = p0[14:18].view("<i2")
        if rs.any():
            mc = int(max(abs(int(rs[0])), abs(int(rs[1]))) >= 16384)
            a = self.rel["rs%d" % mc][bucket(EDGES, runlen((P[:, 14:18] != 0).any(1), v))]
            if a <= A: out[max(a, MIN_AGE) - 1:, 14:18] = 0
        if self.C is not None and p0[10:14].any():
            f = stick_feats(P, v)
            for b in range(NAB):
                lo = MIN_AGE if b == 0 else AGE_EDGES[b - 1] + 1
                if lo > A: break
                g = self.C[b] @ f
                q = np.array([qstick(g[0]), qstick(g[1])], "<i2").view(np.uint8)
                out[lo - 1:min(AGE_EDGES[b], A), 10:14] = q
        return out

# ------------------------------------------------------------------------------------------------------------- fit
GAPS = (30, 90, 150)

def comp_losses(P, kind, idx, mag, train, stride=2):
    """one component's training cuts (held at the cut): run length r and the loss of letting it go at age a (1..G+1,
    G+1 never) averaged over GAPS: buttons the frames held wrongly, sticks the drift"""
    st = lstick(P) if kind == "btn" else P[:, 10:18].view("<i2").astype(np.float64) / 32767
    if kind == "btn":
        act = P[:, 2 + idx] != 0
        sel_act = act
    else:
        xy = st[:, 2 * idx:2 * idx + 2]
        act = (xy != 0).any(1)
        sel_act = act & ((np.abs(P[:, 10 + 4 * idx:14 + 4 * idx].view("<i2")).max(1) >= 16384) == bool(mag))
    R = runlens(act)
    N, Gm = len(P), max(GAPS)
    sel = np.nonzero(sel_act & train)[0]
    sel = sel[sel + Gm < N][::stride]
    sel = sel[train[sel + Gm]]
    L = np.zeros((len(sel), Gm + 1))
    for G in GAPS:
        if kind == "btn":
            h = np.stack([act[sel + k] for k in range(1, G + 1)], 1).astype(np.float64)
            ch = np.concatenate([np.zeros((len(sel), 1)), np.cumsum(1 - h, 1)], 1)
            cm = np.concatenate([np.zeros((len(sel), 1)), np.cumsum(h, 1)], 1)
            a = np.arange(1, G + 2)
            l = ch[:, a - 1] + (cm[:, -1:] - cm[:, a - 1])
        else:
            S = sum(xy[sel + k] for k in range(1, G + 1))
            a = np.arange(1, G + 2)
            g = xy[sel][:, None, :] * (a - 1)[None, :, None]
            l = np.hypot(*(g - S[:, None, :]).transpose(2, 0, 1))
        L += np.concatenate([l, np.repeat(l[:, -1:], Gm - G, 1)], 1)
    return R[sel], L / len(GAPS)

def fit_rel(P, train, min_cuts=20, log=print):
    """per component and run-length bucket, the release age (MIN_AGE..150, or never) with the least mean loss"""
    rel = {c: np.full(NB, NEVER) for c in COMPS}
    for name in COMPS:
        kind, idx, mag = ("btn", int(name[1]), 0) if name[0] == "a" else ("stick", 1, int(name[2]))
        r, L = comp_losses(P, kind, idx, mag, train)
        if len(r) < min_cuts: continue
        b = np.searchsorted(EDGES, r)
        row, tl, tm = [], 0.0, 0.0
        for k in range(NB):
            m = b == k
            if m.sum() < min_cuts:
                row.append("-")
                continue
            l = L[m].mean(0)
            a = int(np.argmin(l[MIN_AGE - 1:])) + MIN_AGE
            if l[a - 1] >= l[-1] - 1e-9: a = len(l)
            rel[name][k] = a if a < len(l) else NEVER
            tl += l[-1] * m.sum()
            tm += l[a - 1] * m.sum()
            row.append("N" if a >= len(l) else str(a))
        log("  %s: %d cuts, loss %.2f (last) -> %.2f; release age by run length: %s" % (name, len(r), tl / len(r), tm / len(r), " ".join(row)))
    return rel

def fit_stick(P, train, lam=1.0, Gm=150, stride=2):
    """C[age bucket] by ridge over training cuts with the left stick in use: the mean real stick over the bucket's
    ages (x and y rows share the coefficients)"""
    st = lstick(P)[:, :2]
    use = (st != 0).any(1)
    cuts = np.array([t for t in range(0, len(P) - Gm - 1, stride) if use[t] and train[t] and train[t + Gm]])
    Fs = np.array([stick_feats(P, t) for t in cuts])
    cs = np.concatenate([np.zeros((1, 2)), np.cumsum(st, 0)])
    C = np.zeros((NAB, NCOEF))
    X = np.concatenate([Fs[:, :, 0], Fs[:, :, 1]])
    lo = MIN_AGE
    for b, hi in enumerate(AGE_EDGES):
        hi = min(hi, Gm)
        if lo > hi:
            C[b] = C[b - 1]
            continue
        Y = (cs[cuts + hi + 1] - cs[cuts + lo]) / (hi - lo + 1)
        y = np.concatenate([Y[:, 0], Y[:, 1]])
        C[b] = np.linalg.solve(X.T @ X + lam * np.eye(NCOEF), X.T @ y)
        lo = hi + 1
    return C

def masks(N, fold, nfold=2, guard=160):
    b = np.linspace(0, N, nfold + 1).astype(int)
    lo, hi = b[fold], b[fold + 1]
    train = np.ones(N, bool)
    train[max(lo - guard, 0):min(hi + guard, N)] = False
    return train, (lo, hi)

# ------------------------------------------------------------------------------------------------------------ eval
def gap(P, pol, cuts, L):
    st = lstick(P)
    roll = drift = phantom = k = 0
    for t in cuts:
        if t + L >= len(P): continue
        g = pol.rollout(P, t, L)
        r = P[t + 1:t + L + 1]
        k += 1
        if (g != r).any(): roll += 1
        gs = g[:, 10:14].view("<i2").astype(np.float64) / 32767
        drift += np.hypot(*(gs[:, :2] - st[t + 1:t + L + 1, :2]).sum(0))
        gw = g[:, 0].astype(int) | g[:, 1].astype(int) << 8
        rw = r[:, 0].astype(int) | r[:, 1].astype(int) << 8
        phantom += (((gw & ~rw & ~SKIN) != 0) | ((g[:, 2:10] >= 32) & (r[:, 2:10] < 32)).any(1)).sum()
    return dict(n=k, roll=100 * roll / k, drift=drift / k, phantom=phantom / k)

def sim(P, pol, lo, hi, blackouts=(), seed=1):
    rng = np.random.default_rng(seed)
    lat = rng.integers(1, 4, hi)
    arrive = np.arange(hi) + lat
    for s, B in blackouts:
        m = (np.arange(hi) >= s) & (np.arange(hi) < s + B)
        arrive[m] = s + B + lat[m]
    amax = np.maximum.accumulate(arrive)
    cache = {}
    def guess(k, u):
        a = u - k
        c = cache.get(k)
        if c is None or len(c) < a:
            c = pol.rollout(P, k, max(a, 8 if c is None else 2 * len(c)))
            cache[k] = c
            if len(cache) > 64: cache.pop(next(iter(cache)))
        return c[a - 1]
    played, settled, kp = {lo + 1: P[lo + 1]}, lo, lo
    corr, depth, gaps, normal, frames = [], [], {}, 0, 0
    def near(f): return any(s - 5 <= f < s + B + 40 for s, B in blackouts)
    for f in range(lo + 1, hi - 1):
        k = max(min(int(np.searchsorted(amax, f, side="right")) - 1, f), kp)
        if k > kp:
            first, new = None, {}
            for u in range(settled + 1, f + 1):
                b = P[u] if u <= k else guess(k, u)
                if first is None and not np.array_equal(b, played[u]): first = u
                if first is not None: new[u] = b
            if first is not None:
                d = sum((new[u][10:14].view("<i2").astype(np.float64) - played[u][10:14].view("<i2")) / 32767 for u in range(first, f + 1))
                c = float(np.hypot(d[0], d[1]))
                played.update(new)
                corr.append(c)
                depth.append(f - first + 1)
                if not near(f): normal += 1
                for i, (s, B) in enumerate(blackouts):
                    if s + B <= f < s + B + 60: gaps.setdefault(i, []).append(c)
            for u in range(settled + 1, k + 1): played.pop(u, None)
            settled = kp = k
        played[f + 1] = P[f + 1] if f + 1 <= k else guess(k, f + 1)
        frames += 1
    nf = frames - sum(B + 45 for s, B in blackouts)
    corr, depth = np.array(corr), np.array(depth)
    sh = depth <= 16
    gs = [sum(gaps.get(i, [0.0])) for i in range(len(blackouts))] or [0.0]
    return dict(rb_per_s=30 * normal / max(nf, 1), shallow=float(corr[sh].mean()) if sh.any() else 0.0,
                gaps=len(blackouts), gap_sum=float(np.mean(gs)),
                gap_none=sum(1 for i in range(len(blackouts)) if i not in gaps))

def score(P, pol, lo, hi):
    act = [t for t in range(lo, hi - 160, 7) if P[t, 2:18].any() or (int(P[t, 0]) | int(P[t, 1]) << 8)]
    r = {"gap%d" % L: gap(P, pol, act, L) for L in (30, 90, 150)}
    bl = [(s, (30, 60, 90, 150)[i % 4]) for i, s in enumerate(range(lo + 300, hi - 400, 300))]
    r["sim_bl"] = sim(P, pol, lo, hi, bl)
    r["sim"] = sim(P, pol, lo, hi, ())
    return r

def fmt(name, r):
    s = "%-9s" % name
    for L in (30, 90, 150):
        g = r["gap%d" % L]
        s += " | %3d: rb %5.1f%% drift %5.2f phantom %5.2f" % (L, g["roll"], g["drift"], g["phantom"])
    b = r["sim_bl"]
    return s + " || sim: rollbacks/s %.3f shallow %.3f | %d gaps: correction %.2f, none %d" % (
        r["sim"]["rb_per_s"], r["sim"]["shallow"], b["gaps"], b["gap_sum"], b["gap_none"])

# ------------------------------------------------------------------------------------------- blocked cross-validation
# (wpredict2) every in-play frame of the live segment is a start: the guess for ages 1..150 from the newest known pad
# (the start), scored at horizons 15/30/60/90/150 against the real pads and, with a state log (HULK_STATELOG on a play4
# replay), against the Hulk's displacement. Blocks of BLOCK frames go to 5 folds stratified by their scenario mix; a
# held-out block's neighbours within GUARD frames never train. Intervals: a bootstrap over held-out blocks.
HZ = (15, 30, 60, 90, 150)
BLOCK = 750                                   # 25 s
GUARD = 150 + 90                              # a target's 150 frames + the history's 90
SCEN = ["out", "idle", "move", "sprint", "air", "climb", "combat"]

ST = re.compile(r"hulk: st (\d+) (\d) (\d+) (\d) (\S+) (\S+) (\S+) (\S+) (\S+) (\S+) (\d+) (\S+) (\S+) (\S+) (\S+) (\S+) ([0-9a-f]+) (\S+) (\d+) (\d+) (\S+) (\S+) ([0-9a-f]{36})")
SCOLS = ["frame", "slot", "gs", "inplay", "px", "py", "pz", "vx", "vy", "vz", "gr", "yaw", "lsx", "lsy", "rsx", "rsy", "bt",
         "end", "n10", "n30", "prd", "hp"]                     # (+ the pad's hex, kept apart)

def read_statelog(path, slot=0):
    """{column: array} of one slot's HULK_STATELOG lines (bot.c), by frame, and "pad": the pads the game read (N, 18)"""
    rows, pads = [], []
    for m in ST.finditer(open(path, errors="replace").read()):
        if int(m.group(2)) != slot: continue
        r = list(m.groups())
        r[16] = int(r[16], 16)
        pads.append(bytes.fromhex(r.pop()))
        rows.append([float(x) for x in r])
    a = np.array(rows)
    _, i = np.unique(a[:, 0], return_index=True)
    out = {c: a[i, j] for j, c in enumerate(SCOLS)}
    out["pad"] = [pads[j] for j in i]
    return out

def load_logged(path, slot=0):
    """(P, S): the pads the game read, quantised as a session publishes them, and the state, one row a frame from the
    log's first frame (a frame the log lacks: the previous row's again, have 0)"""
    s = read_statelog(path, slot)
    fr = s["frame"].astype(int)
    n = fr[-1] - fr[0] + 1
    j = np.searchsorted(fr, fr[0] + np.arange(n), side="right") - 1
    have = fr[j] == fr[0] + np.arange(n)
    pads = quantise_stream([s["pad"][k] for k in j])
    P = np.frombuffer(b"".join(pads), dtype=np.uint8).reshape(-1, 18).copy()
    S = {c: s[c][j] for c in SCOLS}
    S["have"] = have
    last = int(np.nonzero(P[:, 2:18].any(1) | P[:, 0:2].any(1))[0][-1]) + 1   # (the recording's end: a neutral pad on)
    P = P[:last]
    S = {c: v[:last] for c, v in S.items()}
    S["gr"] = (np.abs(S["vy"]) <= 0.01).astype(float)
    return P, S

def scenarios(P, S):
    """a label a frame: out (no state, not in play, not in the game), airborne / climbing (off the ground: rising fast
    is a wall run or climb), combat (a hostile within 10 units), sprint (the right trigger held and moving fast), move,
    idle"""
    N = len(P)
    lab = np.full(N, SCEN.index("idle"))
    sp = np.hypot(S["vx"], S["vz"])
    stick = (lstick(P)[:, :2] != 0).any(1)
    lab[(sp > 1.0) | stick] = SCEN.index("move")
    lab[(P[:, 9] > 0) & (sp > 1.0)] = SCEN.index("sprint")
    lab[S["n10"] > 0] = SCEN.index("combat")
    air = np.abs(S["vy"]) > 0.01                 # (the grounded byte +0x1a39 reads 1 throughout a replay: unused)
    lab[air] = SCEN.index("air")
    lab[air & (S["vy"] > 2.0) & (sp < 4.0)] = SCEN.index("climb")   # rising with little ground speed: a wall
    lab[~S["have"].astype(bool) | (S["inplay"] == 0) | (S["gs"] != 4)] = SCEN.index("out")
    return lab

def make_folds(lab, nfold=5, block=BLOCK, seed=0):
    """block -> fold, greedy so each fold's scenario mix (in-play frames) matches the whole"""
    N = len(lab)
    nb = (N + block - 1) // block
    cnt = np.zeros((nb, len(SCEN)))
    for b in range(nb):
        cnt[b] = np.bincount(lab[b * block:(b + 1) * block], minlength=len(SCEN))
    tot = cnt[:, 1:].sum(0)
    share = tot / tot.sum()
    rare = cnt[:, 1:] / np.maximum(cnt[:, 1:].sum(1, keepdims=True), 1) / np.maximum(share, 1e-9)
    order = np.argsort(-rare.max(1))
    fc = np.zeros((nfold, len(SCEN) - 1))
    fold = np.zeros(nb, int)
    for b in order:
        best = None
        nblk = np.bincount(fold[np.isin(np.arange(nb), order[:list(order).index(b)])], minlength=nfold)
        for f in np.nonzero(nblk == nblk.min())[0]:        # (round robin: the folds' sizes stay equal)
            c = fc.copy()
            c[f] += cnt[b, 1:]
            dev = ((c / np.maximum(c.sum(1, keepdims=True), 1) - share) ** 2).sum()
            if best is None or dev < best[0]: best = (dev, f)
        fold[b] = best[1]
        fc[best[1]] += cnt[b, 1:]
    return fold, cnt

# features: each a 2-vector, the model sum C[bucket][i] * f_i (rotation-equivariant in the stick's plane)
def cam_rows(yaw):
    """forward (sin, cos) and right (cos, -sin) of a camera yaw, in the x/z plane"""
    return np.stack([np.sin(yaw), np.cos(yaw)], -1), np.stack([np.cos(yaw), -np.sin(yaw)], -1)

def feat_all(P, S, kind):
    """(N, nf, 2) features of every frame as a start. kind: a '+'-joined list of parts: base (wpredict1's 14), raw (the
    sticks of the 7 frames before the start), vel (the Hulk's velocity in the start's camera frame, on the ground and in
    the air), gate (the start's stick x airborne, x combat, x speed)"""
    N = len(P)
    st = lstick(P)[:, :2]
    parts = kind.split("+")
    F = []
    cs = np.concatenate([np.zeros((1, 2)), np.cumsum(st, 0)])
    idx = np.arange(N)
    def mean(n):
        lo = np.maximum(idx - n + 1, 0)
        return (cs[idx + 1] - cs[lo]) / n
    use = (st != 0).any(1)
    R = runlens(use)
    cls = np.minimum(np.floor(np.log2(R + 1)).astype(int), 7)
    s0 = st
    if "base" in parts or "means" in parts:
        F += [s0, mean(10), mean(30), mean(90)]
    if "base" in parts:
        for c in range(8): F.append(s0 * (cls == c)[:, None])
        F.append(s0 * (P[:, 9] != 0)[:, None])
        F.append(s0 * (P[:, 2] != 0)[:, None])
    if "s0" in parts and "base" not in parts and "means" not in parts:
        F.append(s0)
    if "raw" in parts:
        for j in range(1, 8): F.append(np.concatenate([np.zeros((j, 2)), st[:-j]]))
    if S is not None and ("vel" in parts or "gate" in parts):
        fw, rt = cam_rows(S["yaw"])
        v = np.stack([S["vx"], S["vz"]], -1) / VSCALE
        vc = np.stack([(v * rt).sum(1), (v * fw).sum(1)], -1)
        air = (np.abs(S["vy"]) > 0.01)[:, None]
        if "vel" in parts:
            F += [vc * ~air, vc * air]
        if "gate" in parts:
            sp = np.minimum(np.hypot(S["vx"], S["vz"]) / VSCALE, 2)[:, None]
            F += [s0 * air, s0 * (S["n10"] > 0)[:, None], s0 * sp, mean(90) * (S["n10"] > 0)[:, None]]
    return np.stack(F, 1)

VSCALE = 10.0                                 # velocity units of a full-stick run (set from the log: fit_gain)

def bucket_of_age():
    a = np.arange(1, 151)
    b = np.searchsorted(AGE_EDGES, a)
    return a, b

def fit_C(F, st, starts, lam=1.0, target="stick", W=None, Gm=150):
    """per age bucket ridge over the training starts (stick in use at the start): target 'stick' the mean real stick over
    the bucket's ages; 'cam' the same expressed in the start's camera frame (each future stick turned by the camera's
    turn since the start: a world heading)"""
    nf = F.shape[1]
    C = np.zeros((NAB, nf))
    X = np.concatenate([F[starts, :, 0], F[starts, :, 1]])
    XtX = X.T @ X + lam * np.eye(nf)
    lo = MIN_AGE
    for b, hi in enumerate(AGE_EDGES):
        hi = min(hi, Gm)
        if lo > hi:
            C[b] = C[b - 1]
            continue
        Y = np.zeros((len(starts), 2))
        for a in range(lo, hi + 1):
            r = st[starts + a]
            if target == "cam":
                d = W[starts + a] - W[starts]
                c, s = np.cos(d), np.sin(d)
                r = np.stack([c * r[:, 0] + s * r[:, 1], -s * r[:, 0] + c * r[:, 1]], -1)
            Y += r
        Y /= hi - lo + 1
        C[b] = np.linalg.solve(XtX, X.T @ np.concatenate([Y[:, 0], Y[:, 1]]))
        lo = hi + 1
    return C

def qstick_v(x):
    v = np.where(x >= 0, np.floor(np.clip(x, -1, 1) * 32767 + 0.5), -np.floor(-np.clip(x, -1, 1) * 32767 + 0.5))
    q = np.where(v >= 0, (v + 512) // 1024 * 1024, -((-v + 512) // 1024 * 1024))
    q = np.clip(q, -32768, 32767)
    return np.where((v > -3072) & (v < 3072), 0, q) / 32767

def guesses(F, C, st, starts):
    """(len(starts), 150, 2): the left-stick guess at ages 1..150 (`last` under MIN_AGE; C None: `last` throughout); a
    centred stick at the start stays centred (as predict_k)"""
    s0 = st[starts]
    g = np.repeat(s0[:, None, :], 150, 1)
    if C is None: return g
    use = (s0 != 0).any(1)
    f = F[starts]
    a, b = bucket_of_age()
    for k in range(NAB):
        ages = (a >= MIN_AGE) & (b == k)
        if not ages.any(): continue
        v = qstick_v(np.einsum("i,nia->na", C[k], f))
        ui, ai = np.nonzero(use)[0], np.nonzero(ages)[0]
        g[ui[:, None], ai[None, :]] = v[ui][:, None, :]
    return g

def errors(g, st, starts, S=None, gain=None):
    """per start and horizon: the stick drift |sum(guess - real)| (frames of full stick) and, with a state log, the
    displacement error |sum gain * camera(t) * (guess - real)| (units)"""
    d = g - st[starts[:, None] + np.arange(1, 151)[None, :]]
    cd = np.cumsum(d, 1)
    drift = np.stack([np.hypot(*cd[:, H - 1].T) for H in HZ], 1)
    if S is None: return drift, None
    t = starts[:, None] + np.arange(1, 151)[None, :]
    fw, rt = cam_rows(S["yaw"][t])
    k = gain[t][..., None] if gain is not None else 1.0
    w = (d[..., 0:1] * rt + d[..., 1:2] * fw) * k
    cw = np.cumsum(w, 1)
    disp = np.stack([np.hypot(*cw[:, H - 1].T) for H in HZ], 1)
    return drift, disp

def fit_gain(P, S, lab, lags=(0, 1, 2, 3)):
    """units a frame of horizontal velocity per full stick through the camera, by scenario (least squares of the
    velocity a few frames on against the camera-turned stick); and the proxy's check: the real displacement over H
    frames against the sum of gain x camera-turned stick, R^2 per scenario"""
    st = lstick(P)[:, :2]
    fw, rt = cam_rows(S["yaw"])
    w = st[:, 0:1] * rt + st[:, 1:2] * fw
    v = np.stack([S["vx"], S["vz"]], -1)
    gain = np.zeros(len(P))
    rep = {}
    for si, sn in enumerate(SCEN):
        if sn == "out": continue
        m = np.nonzero(lab == si)[0]
        m = m[m + max(lags) < len(P)]
        if len(m) < 50: continue
        best = None
        for L in lags:
            x, y = w[m].ravel(), v[m + L].ravel()
            k = (x @ y) / max(x @ x, 1e-9)
            r2 = 1 - ((y - k * x) ** 2).sum() / max(((y - y.mean()) ** 2).sum(), 1e-9)
            if best is None or r2 > best[1]: best = (k, r2, L)
        gain[lab == si] = best[0]
        rep[sn] = best
    return gain, w, rep

def proxy_check(P, S, lab, gain, w, dt=1 / 30):
    pos = np.stack([S["px"], S["pz"]], -1)
    kw = w * gain[:, None] * dt
    ck = np.concatenate([np.zeros((1, 2)), np.cumsum(kw, 0)])
    out = {}
    for si, sn in enumerate(SCEN):
        if sn == "out": continue
        row = []
        for H in HZ:
            t = np.nonzero(lab[:len(P) - H] == si)[0]
            t = t[(lab[t + H] != 0)]
            if len(t) < 50:
                row.append(None)
                continue
            real = pos[t + H] - pos[t]
            prx = ck[t + H] - ck[t]
            big = np.hypot(*real.T) < 200        # (a put-back or teleport is not motion)
            real, prx = real[big], prx[big]
            r2 = 1 - ((real - prx) ** 2).sum() / max(((real - real.mean(0)) ** 2).sum(), 1e-9)
            row.append((r2, float(np.hypot(*real.T).mean()), float(np.hypot(*(real - prx).T).mean())))
        out[sn] = row
    return out

MODELS = {   # name: (feature parts, target; None: `last`)
    "last": None,
    "wp1": ("base", "stick"),
    "base+raw": ("base+raw", "stick"),
    "means+raw": ("means+raw", "stick"),
    "base+raw+vel": ("base+raw+vel", "stick"),
    "base+raw+vel+gate": ("base+raw+vel+gate", "stick"),
    "base+raw+vel+gate/cam": ("base+raw+vel+gate", "cam"),
    "base/cam": ("base", "cam"),
}

def boot(per_block, nb=2000, seed=1):
    """per_block: list of (sum a, sum b, n): the mean of a - b per start and its 95% interval, resampling blocks"""
    x = np.array(per_block, float)
    x = x[x[:, 2] > 0]
    if not len(x): return (0.0, 0.0, 0.0)
    rng = np.random.default_rng(seed)
    m = (x[:, 0].sum() - x[:, 1].sum()) / x[:, 2].sum()
    i = rng.integers(0, len(x), (nb, len(x)))
    bs = (x[i, 0].sum(1) - x[i, 1].sum(1)) / np.maximum(x[i, 2].sum(1), 1)
    return m, float(np.percentile(bs, 2.5)), float(np.percentile(bs, 97.5))

def cmd_cv(a):
    if a.state:
        P, S = load_logged(a.state)
        print("== the state log's own pads: %d frames from game frame %d" % (len(P), int(S["frame"][0])))
    elif logged(a.data):
        P, S = load(a.data), load_state_cache(a.data)
        print("== %s (ingested): %d frames" % (a.data, len(P)))
    else:
        P, S = load("play4"), None
    N = len(P)
    st = lstick(P)[:, :2]
    if S is not None:
        lab = scenarios(P, S)
    else:
        lab = np.where((st != 0).any(1), SCEN.index("move"), SCEN.index("idle"))
    fold, cnt = make_folds(lab, a.folds)
    nb = len(fold)
    print("== %d frames, %d blocks of %d (%.0f s), %d folds; scenario frames:" % (N, nb, BLOCK, BLOCK / 30, a.folds))
    tot = cnt.sum(0)
    print("   " + ", ".join("%s %d (%.1f%%)" % (s, tot[i], 100 * tot[i] / N) for i, s in enumerate(SCEN)))
    for f in range(a.folds):
        c = cnt[fold == f].sum(0)
        ip = c[1:].sum()
        print("   fold %d: %d blocks, %d in play: " % (f, (fold == f).sum(), ip) + ", ".join("%s %.1f%%" % (s, 100 * c[i] / max(ip, 1)) for i, s in enumerate(SCEN) if i))
    gain = w = None
    if S is not None:
        gain, w, rep = fit_gain(P, S, lab)
        print("== gain (units/s per full stick through the camera; R^2 of the velocity, its lag in frames):")
        print("   " + ", ".join("%s %.1f (R2 %.2f, lag %d)" % (k, v[0], v[1], v[2]) for k, v in rep.items()))
        pc = proxy_check(P, S, lab, gain, w)
        print("== the proxy (sum of gain x camera-turned stick) against the real displacement: R^2 / mean |real| / mean |error| (units) at %s frames" % "/".join(map(str, HZ)))
        for k, row in pc.items():
            print("   %-7s " % k + " | ".join("-" if r is None else "%.2f %.1f %.1f" % r for r in row))
        gain = gain / 30.0
    blk = np.arange(N) // BLOCK
    valid = (np.arange(N) >= 90) & (np.arange(N) + 150 < N) & (lab != 0)
    names = [m for m in (a.models.split(",") if a.models else MODELS)]
    feats = {}
    res = {m: {"drift": np.zeros((N, len(HZ))), "disp": np.zeros((N, len(HZ)))} for m in names}
    W = S["yaw"] if S is not None else None
    for f in range(a.folds):
        held = np.isin(blk, np.nonzero(fold == f)[0])
        near = np.convolve(held.astype(float), np.ones(2 * GUARD + 1), "same") > 0
        train = valid & ~near & (st != 0).any(1)
        train_idx = np.nonzero(train)[0][::a.stride]
        test_idx = np.nonzero(valid & held)[0]
        for m in names:
            spec = MODELS[m]
            if spec is None:
                C, F = None, None
            else:
                kind, target = spec
                if kind not in feats: feats[kind] = feat_all(P, S, kind)
                F = feats[kind]
                C = fit_C(F, st, train_idx, lam=a.lam, target=target, W=W)
            for c0 in range(0, len(test_idx), 4000):
                ti = test_idx[c0:c0 + 4000]
                g = guesses(F, C, st, ti)
                dr, dp = errors(g, st, ti, S, gain)
                res[m]["drift"][ti] = dr
                if dp is not None: res[m]["disp"][ti] = dp
    act = valid & (st != 0).any(1)
    eff = int(act.sum() / 150)
    print("== starts: %d in play (%d with the stick in use; about %d independent 5 s windows, %d blocks)" % (valid.sum(), act.sum(), eff, nb))
    metrics = ["drift"] + (["disp"] if S is not None else [])
    for metric in metrics:
        unit = "frames of full stick" if metric == "drift" else "units"
        for subset, sm in (("stick in use at the start", act), ("all in-play starts", valid)):
            print("== %s (%s), %s: mean per start at %s frames; vs last: mean difference [95%% block-bootstrap interval]" % (metric, unit, subset, "/".join(map(str, HZ))))
            for m in names:
                e = res[m][metric]
                row = "   %-22s " % m + " ".join("%6.2f" % e[sm, h].mean() for h in range(len(HZ)))
                if m != "last":
                    el = res["last"][metric]
                    for h in (1, 2, 4):
                        pb = [(e[sm & (blk == b), h].sum(), el[sm & (blk == b), h].sum(), (sm & (blk == b)).sum()) for b in range(nb)]
                        d, lo, hi = boot(pb)
                        row += " | H%d %+.2f [%+.2f, %+.2f]" % (HZ[h], d, lo, hi)
                print(row)
        if a.per:
            h = HZ.index(a.per_h)
            print("== %s at %d frames, stick in use, per fold and per scenario: model - last [95%% interval] (starts)" % (metric, a.per_h))
            for m in names:
                if m == "last": continue
                e, el = res[m][metric][:, h], res["last"][metric][:, h]
                row = "   %-22s" % m
                for f in range(a.folds):
                    sm = act & np.isin(blk, np.nonzero(fold == f)[0])
                    pb = [(e[sm & (blk == b)].sum(), el[sm & (blk == b)].sum(), (sm & (blk == b)).sum()) for b in range(nb)]
                    d, lo, hi = boot(pb)
                    row += " f%d %+.2f [%+.2f,%+.2f]" % (f, d, lo, hi)
                print(row)
                row = "   %-22s" % ""
                for si, sn in enumerate(SCEN):
                    if si == 0: continue
                    sm = act & (lab == si)
                    if sm.sum() < 30: continue
                    pb = [(e[sm & (blk == b)].sum(), el[sm & (blk == b)].sum(), (sm & (blk == b)).sum()) for b in range(nb)]
                    d, lo, hi = boot(pb)
                    row += " %s %+.2f [%+.2f,%+.2f] (%d, %d blocks)" % (sn, d, lo, hi, sm.sum(), len({b for b in blk[sm]}))
                print(row)

# -------------------------------------------------------------------------------------------------------- commands
def cmd_eval(a):
    quiet = (lambda *x: None) if not a.verbose else print
    if a.data == "play3":
        P4, P = load("play4log"), load("play3")
        rel, C = fit_rel(P4, np.ones(len(P4), bool), log=quiet), fit_stick(P4, np.ones(len(P4), bool))
        print("== trained on all of play4, scored on play3 (%d frames)" % len(P))
        for pol in (Last(), Decay("decay", 15), Decay("decay", 30), Model(rel, None, "age"), Model(rel, C)):
            print(fmt(pol.name, score(P, pol, 0, len(P))), flush=True)
        return
    P = load(a.data)
    for fold in (0, 1):
        train, (lo, hi) = masks(len(P), fold)
        print("== play4 fold %d: scored on frames %d-%d, fitted on the rest (160-frame guard)" % (fold, lo, hi))
        rel, C = fit_rel(P, train, log=quiet), fit_stick(P, train)
        for pol in (Last(), Decay("decay", 15), Decay("decay", 30), Model(rel, None, "age"), Model(rel, C)):
            print(fmt(pol.name, score(P, pol, lo, hi)), flush=True)

def chunk_train(N, k, n, guard=GUARD):
    """all frames but contiguous chunk K of N (and GUARD frames each side): the in-game runs' held-out stretches"""
    b = np.linspace(0, N, n + 1).astype(int)
    train = np.ones(N, bool)
    train[max(b[k] - guard, 0):min(b[k + 1] + guard, N)] = False
    return train, (int(b[k]), int(b[k + 1]))

def cmd_ingest(a):
    """a play4 replay's HULK_STATELOG stdout -> the cache's play4log.npy (the pads the game read, quantised as a
    session publishes them, one row a game frame from the log's first) and play4log.state.npz"""
    P, S = load_logged(a.state)
    os.makedirs(CACHE, exist_ok=True)
    np.save(os.path.join(CACHE, a.name + ".npy"), P)
    np.savez(os.path.join(CACHE, a.name + ".state.npz"), **{k: np.asarray(v) for k, v in S.items()})
    print("%s: %d frames from game frame %d" % (a.name, len(P), int(S["frame"][0])))

def load_state_cache(name="play4log"):
    if "," in name:
        parts = [load_state_cache(n) for n in name.split(",")]
        out = {}
        for k in parts[0]:
            seam = np.zeros(300, parts[0][k].dtype)
            out[k] = np.concatenate(sum([[x[k], seam] for x in parts], [])[:-1])
        return out
    z = np.load(os.path.join(CACHE, name + ".state.npz"))
    return {k: z[k] for k in z.files}

def cmd_fit(a):
    P = load(a.data)
    N = len(P)
    if a.chunk:
        k, n = (int(x) for x in a.chunk.split("/"))
        train, (lo, hi) = chunk_train(N, k, n)
        desc = "%s but frames %d-%d (+-%d, held out)" % (a.data, lo, hi, GUARD)
    elif a.hold_out is None:
        train, desc = np.ones(N, bool), "all of %s (%d frames)" % (a.data, N)
    else:
        train, (lo, hi) = masks(N, a.hold_out)
        desc = "%s but frames %d-%d (+-160, held out)" % (a.data, lo, hi)
    rel, C = fit_rel(P, train), fit_stick(P, train)
    # (wpdata1) a play-data session's name carries its install / session ids: never into the tracked header
    desc = re.sub(r"pd-[0-9a-f]+-[0-9a-f]+", "a play-data session", desc)
    def age(x): return 0 if x >= NEVER else int(x)
    if a.tables_out:            # (HULK_COOP_PREDICT_TABLES: the same numbers for a test run, read at start)
        with open(a.tables_out, "w") as f:
            f.write("hulk-coop-predict 1 %d %d %d\n" % (NB, NAB, NCOEF))
            for c in COMPS: f.write(" ".join(str(age(x)) for x in rel[c]) + "\n")
            for row in C: f.write(" ".join("%.6f" % x for x in row) + "\n")
        print("wrote", a.tables_out, "(" + desc + ")")
        if not a.out: return
    L = ["// (wpredict1, wpredict2) generated by tools/coop_predict.py fit: the tables of HULK_COOP_PREDICT=model",
         "// (run/app/netplay.cpp predict_k; docs/multiplayer.md 30.7, 30.8). Fitted on %s:" % desc,
         "// the player's own pad input as the game read it (sticks, analog buttons), no game content. Do not edit: regenerate.",
         "#pragma once",
         "static const unsigned kPmMinAge = %d;   // under this age the guess is the last known pad (`last`)" % MIN_AGE,
         "static const int kPmRunBuckets = %d;" % NB,
         "static const unsigned kPmRunEdges[%d] = {%s, 0xffffffffu};   // run lengths (inclusive upper edges)" % (NB, ", ".join(str(e) for e in EDGES[:-1])),
         "// the age (0: never) analog buttons 0-7 and the right stick (under / over half) are let go at, by run length",
         "static const unsigned short kPmRel[10][%d] = {" % NB]
    for c in COMPS:
        L.append("    {%s},   // %s" % (", ".join(str(age(x)) for x in rel[c]), c))
    L += ["};",
          "static const int kPmAgeBuckets = %d;" % NAB,
          "static const unsigned kPmAgeEdges[%d] = {%s, 0xffffffffu};" % (NAB, ", ".join(str(e) for e in AGE_EDGES[:-1])),
          "// the left stick in use, by age bucket: sum C[i] * f_i, f = {s0, the means of the last 10/30/90 frames, s0 x run-length",
          "// class 0-7 (floor log2(run + 1)), s0 x right trigger held, s0 x A held, the sticks of the 7 frames before}, sticks",
          "// in -1..1",
          "static const int kPmNCoef = %d;" % NCOEF,
          "static const float kPmC[%d][%d] = {" % (NAB, NCOEF)]
    for row in C:
        L.append("    {%s}," % ", ".join("%.6ff" % x for x in row))
    L.append("};")
    open(a.out, "w").write("\n".join(L) + "\n")
    print("wrote", a.out)

def cmd_script(a):
    P = load("play4log")
    items, cur, start = [], None, None
    def flush(end):
        if cur is not None and cur != (0, 0, 0): items.append("%d-%d:0/%x/%d/%d" % ((start, end) + cur))
    for i in range(a.frm, a.to):
        p = P[i]
        k = (sum(1 << j for j in range(8) if p[2 + j] >= 32),) + tuple(int(x) for x in p[10:14].view("<i2"))
        if k != cur:
            flush(a.at + i - a.frm - 1)
            cur, start = k, a.at + i - a.frm
    flush(a.at + a.to - a.frm - 1)
    sys.stdout.write(",".join(items))

RB = re.compile(r"rollback at frame (\d+): from frame (\d+), (\d+) frames again in ([\d.]+) ms.*?remote Hulks moved ([\d.]+)")
BO = re.compile(r"impairment: blackout at frame (\d+) for (\d+) ms")

def cmd_gaps(a):
    """per peer: each blackout's first deep (17+) rollback's correction ('remote Hulks moved'), the gap's total (every
    rollback from the blackout's start to 120 frames past its end), and outside the gaps the rollbacks a second and the
    shallow mean; then pooled by predictor (the stats line's `predict K:N`) over every run given"""
    pool = {}
    names = {0: "last", 1: "decay", 2: "release", 3: "model"}
    for d in a.dirs:
        for so in sorted(glob.glob(os.path.join(d, "**", "stdout.txt"), recursive=True)):
            role = so.split(os.sep)[-2]
            if role not in ("host", "guest1", "guest2"): continue
            t = open(so, errors="replace").read()
            rbs = [(int(x), int(y), int(z), float(w), float(m)) for x, y, z, w, m in RB.findall(t)]
            bos = [(int(x), int(y)) for x, y in BO.findall(t)]
            pm = re.findall(r"predict (\d+):(\d+)", t)
            pol = (names.get(int(pm[-1][0]), "?") + (":" + pm[-1][1] if pm[-1][0] in "12" else "")) if pm else "?"
            first, sums = [], []
            for f0, ms in bos:
                end = f0 + int(ms / 33.3)
                deep = [r for r in rbs if f0 <= r[0] <= end + 200 and r[0] - r[1] > 16]
                if deep: first.append(deep[0][4])
                sums.append(sum(r[4] for r in rbs if f0 <= r[0] <= end + 120))
            def ingap(f): return any(f0 - 5 <= f <= f0 + int(ms / 33.3) + 120 for f0, ms in bos)
            normal = [r for r in rbs if not ingap(r[0])]
            fr = re.findall(r"rollback stats: (\d+) frame ends", t)
            nf = max((int(fr[-1]) if fr else 0) - sum(int(ms / 33.3) + 125 for _, ms in bos), 1)
            sh = [r[4] for r in normal if r[0] - r[1] <= 16]
            p = pool.setdefault(pol, dict(first=[], sums=[], rb=0, nf=0, sh=[], gaps=0, desync=0, peers=0))
            p["first"] += first; p["sums"] += sums; p["rb"] += len(normal); p["nf"] += nf; p["sh"] += sh
            p["gaps"] += len(bos); p["desync"] += "DESYNC" in t; p["peers"] += 1
            if a.verbose:
                print("%-50s %-9s desync=%-5s rollbacks/s %.2f shallow %.3f | %d gaps, %d deep: first %s | total %s" % (
                    os.path.relpath(os.path.dirname(so), d), pol, "DESYNC" in t, 30 * len(normal) / nf,
                    statistics.mean(sh) if sh else 0.0, len(bos), len(first),
                    " ".join("%.1f" % x for x in first), " ".join("%.1f" % x for x in sums)))
    for pol, p in sorted(pool.items()):
        f, s = p["first"], p["sums"]
        print("%-9s %2d peers, %3d gaps (%d rolled back deep), DESYNC %d | first deep correction mean %.2f median %.2f max %.2f"
              " | gap total mean %.2f median %.2f | outside gaps: rollbacks/s %.2f, shallow mean %.3f" % (
                  pol, p["peers"], p["gaps"], len(f), p["desync"], statistics.mean(f) if f else 0, statistics.median(f) if f else 0,
                  max(f) if f else 0, statistics.mean(s) if s else 0, statistics.median(s) if s else 0,
                  30 * p["rb"] / max(p["nf"], 1), statistics.mean(p["sh"]) if p["sh"] else 0))

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    e = sp.add_parser("eval")
    e.add_argument("--data", default="play4log", choices=("play4log", "play4", "play3"))
    e.add_argument("--verbose", action="store_true")
    f = sp.add_parser("fit")
    f.add_argument("--out")
    f.add_argument("--tables-out", help="the tables as HULK_COOP_PREDICT_TABLES reads them")
    f.add_argument("--data", default="play4log,play3log")
    f.add_argument("--hold-out", type=int, choices=(0, 1))
    f.add_argument("--chunk", help="K/N: hold out contiguous chunk K of N (+ the guard)")
    i = sp.add_parser("ingest")
    i.add_argument("state")
    i.add_argument("--name", default="play4log")
    s = sp.add_parser("script")
    s.add_argument("frm", type=int)
    s.add_argument("to", type=int)
    s.add_argument("at", type=int)
    c = sp.add_parser("cv")
    c.add_argument("--state", help="a HULK_STATELOG stdout of a play4 replay (bot.c)")
    c.add_argument("--folds", type=int, default=5)
    c.add_argument("--data", default="play4log,play3log", help="ingested sessions, comma-joined")
    c.add_argument("--models", help="comma-separated names of MODELS (default all)")
    c.add_argument("--lam", type=float, default=1.0)
    c.add_argument("--stride", type=int, default=2)
    c.add_argument("--per", action="store_true", help="per fold and per scenario")
    c.add_argument("--per-h", type=int, default=60)
    g = sp.add_parser("gaps")
    g.add_argument("dirs", nargs="+")
    g.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    {"eval": cmd_eval, "fit": cmd_fit, "cv": cmd_cv, "ingest": cmd_ingest, "script": cmd_script, "gaps": cmd_gaps}[a.cmd](a)

if __name__ == "__main__":
    main()
