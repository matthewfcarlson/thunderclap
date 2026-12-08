#!/usr/bin/env python3
"""(wpredict1) The co-op remote-pad predictor: data, models, offline scoring, table fitting, in-game log summary.

In online co-op a peer plays on with a guess for each remote player's missing pad and rolls back when the real pad
arrives (docs/multiplayer.md sections 22, 30). `HULK_COOP_PREDICT=model` (run/app/netplay.cpp predict_k) is a small
learnt guess; its tables are src/platform/wasm/run/app/coop_predict_model.h, written by `fit`.

Data: the player's own recorded pad input, read from local recordings (never committed): play4.hrp's live segment
(build/playthrough/play4/play4.hrp, polls 1,231,391..1,304,773 over frames 56,564..91,518; its earlier entries are
play3's) and, as an out-of-sample check, play3 (build/rp1/play3.hrp, the xemu recording; polls mapped to frames
uniformly, an approximation). Pads are quantised as sessions publish them (netplay.c quant).

  coop_predict.py eval [--data play4|play3]    two-fold held-out comparison (contiguous halves, 160-frame guard)
  coop_predict.py fit --out H [--hold-out K]   fit the model's tables (all of play4, or all but fold K) -> C header
  coop_predict.py script FROM TO AT            play4 frames FROM..TO as HULK_INPUT items from game frame AT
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

def load(name):
    """(frames, 18) uint8: the quantised pads, cached under build/coop_predict"""
    os.makedirs(CACHE, exist_ok=True)
    c = os.path.join(CACHE, name + ".npy")
    if os.path.exists(c):
        return np.load(c)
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
NCOEF = 14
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
    return np.stack([s0, mean(10), mean(30), mean(90)] + [s0 * x for x in oh] + [s0 * rt, s0 * a])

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

# -------------------------------------------------------------------------------------------------------- commands
def cmd_eval(a):
    quiet = (lambda *x: None) if not a.verbose else print
    if a.data == "play3":
        P4, P = load("play4"), load("play3")
        rel, C = fit_rel(P4, np.ones(len(P4), bool), log=quiet), fit_stick(P4, np.ones(len(P4), bool))
        print("== trained on all of play4, scored on play3 (%d frames)" % len(P))
        for pol in (Last(), Decay("decay", 15), Decay("decay", 30), Model(rel, None, "age"), Model(rel, C)):
            print(fmt(pol.name, score(P, pol, 0, len(P))), flush=True)
        return
    P = load("play4")
    for fold in (0, 1):
        train, (lo, hi) = masks(len(P), fold)
        print("== play4 fold %d: scored on frames %d-%d, fitted on the rest (160-frame guard)" % (fold, lo, hi))
        rel, C = fit_rel(P, train, log=quiet), fit_stick(P, train)
        for pol in (Last(), Decay("decay", 15), Decay("decay", 30), Model(rel, None, "age"), Model(rel, C)):
            print(fmt(pol.name, score(P, pol, lo, hi)), flush=True)

def cmd_fit(a):
    P = load("play4")
    N = len(P)
    if a.hold_out is None:
        train, desc = np.ones(N, bool), "all of play4's live segment (%d frames)" % N
    else:
        train, (lo, hi) = masks(N, a.hold_out)
        desc = "play4's live segment but frames %d-%d (+-160, held out)" % (lo, hi)
    rel, C = fit_rel(P, train), fit_stick(P, train)
    def age(x): return 0 if x >= NEVER else int(x)
    L = ["// (wpredict1) generated by tools/coop_predict.py fit: the tables of HULK_COOP_PREDICT=model (run/app/netplay.cpp",
         "// predict_k; docs/multiplayer.md 30.7). Fitted on %s: the player's own pad" % desc,
         "// input (sticks, analog buttons), no game content. Do not edit: regenerate.",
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
          "// class 0-7 (floor log2(run + 1)), s0 x right trigger held, s0 x A held}, sticks in -1..1",
          "static const float kPmC[%d][%d] = {" % (NAB, NCOEF)]
    for row in C:
        L.append("    {%s}," % ", ".join("%.6ff" % x for x in row))
    L.append("};")
    open(a.out, "w").write("\n".join(L) + "\n")
    print("wrote", a.out)

def cmd_script(a):
    P = load("play4")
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
    e.add_argument("--data", default="play4", choices=("play4", "play3"))
    e.add_argument("--verbose", action="store_true")
    f = sp.add_parser("fit")
    f.add_argument("--out", required=True)
    f.add_argument("--hold-out", type=int, choices=(0, 1))
    s = sp.add_parser("script")
    s.add_argument("frm", type=int)
    s.add_argument("to", type=int)
    s.add_argument("at", type=int)
    g = sp.add_parser("gaps")
    g.add_argument("dirs", nargs="+")
    g.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    {"eval": cmd_eval, "fit": cmd_fit, "script": cmd_script, "gaps": cmd_gaps}[a.cmd](a)

if __name__ == "__main__":
    main()
