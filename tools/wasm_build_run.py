#!/usr/bin/env python3
"""Host side of tools/wasm_build_job.py: a wasm port build (the headless hulk-aot or the macOS app hulk-app and its
bundle) as one queue job (stdlib only). It runs inside the job's run directory (jobq: a clone of `git archive` of the base
commit plus the submitter's overlay) with the spec in wbrun/spec.json.

What it uses on the host (docs/compute.md "Wasm builds"; `wasm_build_job.py setup` puts them there):
  * WB/tc/<emscripten-V>, WB/tc/<wabt-V>: copies of the submitter's Emscripten (its LLVM, Binaryen and prebuilt system
    libraries; FROZEN_CACHE, so the libraries are the submitter's bytes) and wabt (wasm2c and its runtime sources);
  * WB/inputs-STAMP: the local-only build inputs (build/functions.csv; the app's third-party pieces: SDL3 with video,
    bgfx/bimg/bx and their headers, the Metal shader binaries, mingw-w64's headers, FFmpeg's headers), by content hash;
  * the host's own LLVM (`clang++` on the job's PATH, ~/llvm/bin), the Command Line Tools (/usr/bin/clang, xcrun) and
    its checkout's build/ (venv, the XBE through isos/).
The run directory's `build` (a symlink to the host checkout's build/) becomes a directory of symlinks to it with
third_party and functions.csv taken from the inputs, so the tools' ROOT/build paths find the shipped pieces and
nothing is written into the host's shared build/.

The wasm inputs (snapshot + binding map) are wbrun/wasm-in.tgz (tools/wasm_inputs.py's tarball, unpacked once per host
into WB/winputs/<hash>) or, with spec inputs "make", made in this job (`wasm_inputs.py job`: the run directory's tree,
so tree edits in the overlay count). The build directory is a per-host lineage, WB/ws/LINEAGE/out (one job at a time;
flock): wasm_port's content-keyed front-end IR (out/ir), the aot objects and wasm_app's app-inputs.json stamp survive
between jobs, so a rebuild with the same inputs compiles only what changed. The headless target uses the same stamp
(wasm_app.inputs_stamp): equal stamp and compile.json present skips `wasm_port.py compile`.

Outputs: wb-out/{summary.json, hulk-aot | hulk-app (+ Hulk.app with bundle), hulk.wasm (spec keep_wasm), link.json,
compile-summary.json}. Exit status: 0 done, 3 toolchain or inputs missing on the host, 4 a build step failed.

Metal tests (wqgpu1; metal, metal-input, metal-ab; wplay5: metal / metal-ab of a playthrough, judged by its own
records): the app with the real Metal renderer, its window hidden, on the host's GPU (the queue user is logged in at
the console, so a job started over ssh reaches the window server and the Metal device directly). One Metal run at a
time per host: the daemon dispatches at most `gpu_max` (1) `gpu` jobs per host, and every Metal run also holds
~/hulk-jobs/gpu.lock (the wait is reported). Each role's directory keeps
shots/game-N.png (HULK_GFX_SHOT_GAME), stats.txt (the gfxstats: and `... cost:` lines), stdout.txt and, for replays,
trace.txt.ckref; with a control, shots-diff/ holds |cand - ctl| x4 images and the summary the per-shot differences.
"""
import fcntl
import hashlib
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time

WB = os.path.expanduser("~/hulk-jobs/wasm")
RUN = os.getcwd()
OUTD = os.path.join(RUN, "wb-out")
PY = sys.executable
KEEP_WINPUTS = 6
KEEP_LINEAGES = 8
WINPUT_LOCKS = []      # (held for the job's life)


def log(msg):
    print("[wb %s] %s" % (time.strftime("%H:%M:%S"), msg), flush=True)


def sha_file(p):
    h = hashlib.sha1()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def run(argv, env, summ, step):
    t = time.time()
    log("$ " + " ".join(argv))
    r = subprocess.run(argv, cwd=RUN, env=env, stdin=subprocess.DEVNULL)
    summ["steps"][step] = {"rc": r.returncode, "s": round(time.time() - t, 1)}
    write_summary(summ)
    if r.returncode:
        log("%s failed (rc %d)" % (step, r.returncode))
        summ["result"] = "failed: " + step
        write_summary(summ)
        sys.exit(4)


def write_summary(summ):
    os.makedirs(OUTD, exist_ok=True)
    with open(os.path.join(OUTD, "summary.json"), "w") as f:
        json.dump(summ, f, indent=1)


def fail(summ, why, code=3):
    log(why)
    summ["result"] = why
    write_summary(summ)
    sys.exit(code)


def link_build(inputs):
    """RUN/build: a directory of symlinks to the host checkout's build/, third_party and functions.csv from INPUTS."""
    b = os.path.join(RUN, "build")
    if not os.path.islink(b):
        return
    host = os.path.realpath(b)
    os.unlink(b)
    os.makedirs(b)
    own = {"third_party": os.path.join(inputs, "third_party"), "functions.csv": os.path.join(inputs, "functions.csv"),
           "ckpt": os.path.join(inputs, "ckpt"), "rp1": None}
    for n in sorted(os.listdir(host)):
        if n not in own:
            os.symlink(os.path.join(host, n), os.path.join(b, n))
    for n, t in own.items():
        if t and os.path.exists(t):
            os.symlink(t, os.path.join(b, n))
    # the recordings the tests replay travel with the job (wbrun/<name>.hrp, as wine_build_job ships them)
    os.makedirs(os.path.join(b, "rp1"))
    for f in os.listdir(os.path.join(RUN, "wbrun")):
        if f.endswith(".hrp"):
            os.symlink(os.path.join(RUN, "wbrun", f), os.path.join(b, "rp1", f))


def wasm_inputs(spec, summ, env):
    """(snap dir, bindings path) of the build's wasm inputs."""
    if spec["inputs"] == "make":
        run([PY, "tools/wasm_inputs.py", "job", "--commit", spec["commit"], "--jobs", str(spec["jobs"])],
            dict(env, PYTHONHASHSEED="0"), summ, "inputs")
        out = os.path.join(RUN, "wasm-in/out")
        return os.path.join(out, "snap"), os.path.join(out, "bindings.json")
    tgz = os.path.join(RUN, "wbrun/wasm-in.tgz")
    key = sha_file(tgz)[:16]
    d = os.path.join(WB, "winputs", key)
    os.makedirs(os.path.join(WB, "winputs"), exist_ok=True)
    # (rev5) one unpacker at a time; a job holds a shared lock on its inputs while it builds from them, so pruning
    # (below, by another job) never removes a directory in use
    # KEY.lock: shared while a job builds from the directory (pruning takes it exclusively, never waiting);
    # KEY.unpack.lock: one unpacker at a time (rev5: a second job must not wait out the first one's tests)
    lk = open(os.path.join(WB, "winputs", key + ".lock"), "a+")
    fcntl.flock(lk, fcntl.LOCK_SH)
    if not os.path.exists(os.path.join(d, ".complete")):
        ul = open(os.path.join(WB, "winputs", key + ".unpack.lock"), "a+")
        fcntl.flock(ul, fcntl.LOCK_EX)
    else:
        ul = None
    if not os.path.exists(os.path.join(d, ".complete")):
        tmp = d + ".tmp%d" % os.getpid()
        shutil.rmtree(tmp, ignore_errors=True)
        os.makedirs(tmp)
        with tarfile.open(tgz) as t:
            t.extractall(tmp, filter="data")
        shutil.rmtree(d, ignore_errors=True)
        os.replace(os.path.join(tmp, "wasm-inputs"), d)
        shutil.rmtree(tmp, ignore_errors=True)
        open(os.path.join(d, ".complete"), "w").close()
    os.utime(d)
    if ul:
        ul.close()
    WINPUT_LOCKS.append(lk)             # (released once the build is done: the tests do not read the inputs)
    old = sorted((os.path.join(WB, "winputs", n) for n in os.listdir(os.path.join(WB, "winputs"))
                  if ".tmp" not in n and not n.endswith(".lock")), key=os.path.getmtime, reverse=True)
    old = [p for p in old if os.path.basename(p) != key]
    for p in old[KEEP_WINPUTS:]:
        try:
            g = open(p + ".lock", "a+")
            fcntl.flock(g, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            continue        # (in use)
        shutil.rmtree(p, ignore_errors=True)
        g.close()
    summ["wasm_inputs"] = {"tgz": key, "meta": json.load(open(os.path.join(d, "meta.json")))}
    return os.path.join(d, "snap"), os.path.join(d, "bindings.json")


def lock_lineage(name, summ):
    d = os.path.join(WB, "ws", name)
    os.makedirs(d, exist_ok=True)
    f = open(os.path.join(d, ".lock"), "w")
    t = time.time()
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        log("lineage %s is busy: waiting" % name)
        fcntl.flock(f, fcntl.LOCK_EX)
    summ["lineage_wait_s"] = round(time.time() - t, 1)
    os.utime(d)
    # the KEEP_LINEAGES most recently used lineages stay (a busy one is never removed: its lock is held)
    ws = os.path.join(WB, "ws")
    old = sorted((os.path.join(ws, n) for n in os.listdir(ws)), key=os.path.getmtime, reverse=True)
    for p in old[KEEP_LINEAGES:]:
        try:
            g = open(os.path.join(p, ".lock"), "w")
            fcntl.flock(g, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            continue
        shutil.rmtree(p, ignore_errors=True)
        log("removed old lineage %s" % os.path.basename(p))
    return f, d


def prune_ir(env, out):
    """After a full compile: drop front-end IR whose key no TU of the current snapshot has (the cache only grows)."""
    code = ("import sys; sys.path.insert(0, 'tools'); import wasm_port as w\n"
            "print('\\n'.join(w.tu_key(t['path']) for t in w.manifest()))")
    r = subprocess.run([PY, "-c", code], cwd=RUN, env=env, capture_output=True, text=True)
    if r.returncode:
        log("ir prune skipped: %s" % r.stderr[-300:])
        return
    keys = set(r.stdout.split())
    ird = os.path.join(out, "ir")
    n = 0
    for f in os.listdir(ird) if os.path.isdir(ird) else []:
        if f.endswith(".ll") and f.rsplit(".", 2)[-2] not in keys:
            os.remove(os.path.join(ird, f))
            n += 1
    log("ir: removed %d stale front-end files" % n)



# ---------------------------------------------------------------------------------------------- tests
# (wbuild1, lead 11-22) runs of the built (or shipped) executables on this host: play3 replays checked against the
# original's records (build/ckpt/play3.ckref), HULK_ROLLTEST round trips and scripted HULK_INPUT runs with
# HULK_HASH_EVERY; with a control executable each test runs on both and the candidate is compared with the control.
START_SCRIPT = "300-305:10,400-405:0/1,1000-1005:0/1"     # START, then A: through the front end into the game
HASH = re.compile(r"hulk: frame (\d+) game hash (0x[0-9a-f]+)")
# (wmatrix1) HULK_COOP_TAGS=1's per-frame probe tags (gfx/netplay.c), and the stall watchdogs' lines (netplay.cpp)
COOP_TAGS = re.compile(r"hulk: co-op: frame (\d+) tags ((?:[0-9a-f]{8} ?)+)")
TAG_NAMES = ["legacy", "flow", "clock", "rng", "hulk", "camera", "actors", "mission", "sound", "particle", "props", "poses"]
STALL_LINE = re.compile(r"sent no set for|sent no pad for|stopped responding")
COOP_HASH = re.compile(r"hulk: co-op: frame (\d+) state hash ([0-9a-f]+)")


GPU_LOCK = os.path.expanduser("~/hulk-jobs/gpu.lock")
METAL_KINDS = ("metal", "metal-ab", "metal-input")
# a Metal run's defaults (a test's --test-env may change HULK_GFX_STATS; renderer, window and shot paths are the job's)
METAL_ENV = {"HULK_GFX_RENDERER": "metal", "HULK_GFX_HIDDEN": "1", "SDL_MAC_BACKGROUND_APP": "1"}
METAL_DEFAULTS = {"HULK_GFX_STATS": "300"}
COST = re.compile(r"^hulk-app: (.+?) cost: (.*)$")
STATS = re.compile(r"^gfxstats: (\d+) upd \| wall ([0-9.]+) ms/upd.*bgfx cpu ([0-9.]+) gpu ([0-9.]+) wait ([0-9.]+) ms")


class gpu_lock:
    """The host's GPU, one Metal run at a time (beside the daemon's gpu_max): (held, seconds waited)."""
    def __init__(self):
        os.makedirs(os.path.dirname(GPU_LOCK), exist_ok=True)
        self.f = open(GPU_LOCK, "a+")
        t = time.time()
        try:
            fcntl.flock(self.f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            log("the GPU is busy (another Metal run on this host): waiting")
            fcntl.flock(self.f, fcntl.LOCK_EX)
        self.wait_s = round(time.time() - t, 1)
        self.f.seek(0)
        self.f.truncate()
        self.f.write("%s %d %s\n" % (os.environ.get("JOBQ_JOB"), os.getpid(), time.strftime("%H:%M:%S")))
        self.f.flush()

    def close(self):
        self.f.close()


def host_gpu():
    r = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True)
    return r.stdout.strip() or None


def metal_env(t, out):
    """The Metal run's environment additions: METAL_DEFAULTS < the test's env < METAL_ENV and the job's paths."""
    os.makedirs(os.path.join(out, "shots"), exist_ok=True)
    env = dict(METAL_DEFAULTS)
    env.update(t.get("env", {}))
    env.update(METAL_ENV)
    env["HULK_GFX_SHOT_DIR"] = os.path.join(out, "shots")
    if t.get("shots"):
        env["HULK_GFX_SHOT_GAME"] = ",".join(str(x) for x in t["shots"])
    else:
        env.pop("HULK_GFX_SHOT_GAME", None)
    return env


def read_tga(p):
    """(header, width, height, BGRA bytes) of an uncompressed 32-bit TGA (bgfx's screenshots), else None."""
    try:
        d = open(p, "rb").read()
    except OSError:
        return None
    if len(d) < 18 or d[2] != 2 or d[16] != 32:
        return None
    w, h = d[12] | d[13] << 8, d[14] | d[15] << 8
    px = d[18 + d[0]:18 + d[0] + w * h * 4]
    return (d[:18 + d[0]], w, h, px) if len(px) == w * h * 4 else None


def tga_fill(p, thresh=8):
    """(wwin4) where a screenshot's picture is: (W, H, (x0, y0, x1, y1)) of the pixels brighter than THRESH in any
    channel, or None for no readable TGA / an all-black one."""
    t = read_tga(p)
    if not t:
        return None
    _, w, h, px = t
    m = bytes(map(max, px[0::4], px[1::4], px[2::4]))       # (BGRA: the brightest colour channel of each pixel)
    rows = [y for y in range(h) if max(m[y * w:(y + 1) * w]) > thresh]
    cols = [x for x in range(w) if max(m[x::w]) > thresh]
    return (w, h, (cols[0], rows[0], cols[-1] + 1, rows[-1] + 1)) if rows and cols else None


def fills_window(f, tol=0.04):
    """The picture of a shot fills its window as the display's aspect allows: centred, and as large as the window
    lets it be (a bar or two around it, never a picture in a corner). f: tga_fill's result."""
    if not f:
        return False
    w, h, (x0, y0, x1, y1) = f
    centred = abs((x0 + x1) - w) <= tol * w * 2 and abs((y0 + y1) - h) <= tol * h * 2
    big = (x1 - x0) >= (1 - tol) * w or (y1 - y0) >= (1 - tol) * h
    return centred and big


def tga_diff(a, b, out_tga):
    """Per-channel |a - b| over RGB: {mean, max, share of pixels off by more than 8}; writes the difference x4."""
    A, B = read_tga(a), read_tga(b)
    if not A or not B or A[1:3] != B[1:3]:
        return {"error": "unreadable or different sizes"}
    pa, pb = A[3], B[3]
    if pa == pb:
        return {"identical": True, "mean": 0.0, "max": 0, "px_over_8": 0.0}
    d = bytearray(len(pa))
    tot = mx = over = 0
    for i in range(0, len(pa), 4):
        e0, e1, e2 = abs(pa[i] - pb[i]), abs(pa[i + 1] - pb[i + 1]), abs(pa[i + 2] - pb[i + 2])
        m = max(e0, e1, e2)
        if m:
            tot += e0 + e1 + e2
            mx = max(mx, m)
            over += m > 8
            d[i], d[i + 1], d[i + 2] = min(255, e0 * 4), min(255, e1 * 4), min(255, e2 * 4)
        d[i + 3] = 255
    with open(out_tga, "wb") as f:
        f.write(A[0] + bytes(d))
    n = len(pa) // 4
    return {"identical": False, "mean": round(tot / (3.0 * n), 4), "max": mx, "px_over_8": round(over / float(n), 5)}


def to_png(d):
    """Every .tga in D as .png (sips; the TGA kept only when the conversion fails)."""
    for f in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        if f.endswith(".tga"):
            p = os.path.join(d, f)
            r = subprocess.run(["sips", "-s", "format", "png", p, "--out", p[:-4] + ".png"], capture_output=True)
            if r.returncode == 0 and os.path.exists(p[:-4] + ".png"):
                os.remove(p)


def metal_report(t, out, txt):
    """What a Metal run left: renderer, shots, the gfxstats and A/B cost lines (also written to stats.txt)."""
    lines = txt.splitlines()
    keep = [l for l in lines if l.startswith("gfxstats:") or COST.match(l)]
    with open(os.path.join(out, "stats.txt"), "w") as f:
        f.write("\n".join(keep) + ("\n" if keep else ""))
    got = sorted(int(f[5:-4]) for f in os.listdir(os.path.join(out, "shots")) if re.fullmatch(r"game-\d+\.tga", f))
    want = t.get("shots") or []
    r = {"metal": any("bgfx Metal" in l for l in lines), "shots": got, "shots_missing": [x for x in want if x not in got]}
    st = [STATS.match(l) for l in lines]
    st = [m for m in st if m]
    if st:
        # the mean over the stats windows (each HULK_GFX_STATS updates): wall, bgfx CPU and GPU ms per update
        n = sum(int(m.group(1)) for m in st)
        r["stats"] = {"windows": len(st), "updates": n,
                      "ms_per_upd": {k: round(sum(int(m.group(1)) * float(m.group(i)) for m in st) / n, 3)
                                     for k, i in (("wall", 2), ("bgfx_cpu", 3), ("gpu", 4), ("wait", 5))}}
    costs = {}
    for l in lines:
        m = COST.match(l)
        if m:
            costs[m.group(1)] = m.group(2)        # (the last report of each pass: the longest average)
    if costs:
        r["ab"] = costs
    return r


def fresh(d):
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    return d


def exe_env(exe, out, extra):
    """The image's environment for a run in OUT: private save / title / user data and app dirs, no UI, the null
    renderer for the app unless the test names one."""
    data = os.path.join(RUN, "isos/extracted")
    env = dict(os.environ, HULK_DATA_DIR=data, HULK_SAVE_DIR=fresh(os.path.join(out, "save")),
               HULK_TDATA_DIR=fresh(os.path.join(out, "tdata")), HULK_UDATA_DIR=fresh(os.path.join(out, "udata")),
               HULK_APP_DIR=fresh(os.path.join(out, "appdir")), HULK_NO_UI="1", SDL_AUDIO_DRIVER="dummy")
    if os.path.basename(exe) in ("hulk-app", "hulk-wine"):
        env["HULK_GFX_RENDERER"] = "null"
    # (wskin3) a free run from saves: `--files SAVE/U/...=wbrun/free.seed/U/...` ships them, copied into each run's save
    seed = os.path.join(RUN, "wbrun", "free.seed")
    if os.path.isdir(seed):
        shutil.copytree(seed, env["HULK_SAVE_DIR"], dirs_exist_ok=True)
    env.update(extra)
    return env


def free_run(exe, out, extra, timeout):
    """One run without a recording: (exit code or 'timeout', stdout text)."""
    env = exe_env(exe, out, extra)
    t0 = time.time()
    with open(os.path.join(out, "stdout.txt"), "wb") as so:
        p = subprocess.Popen([exe, os.path.join(RUN, "isos/extracted/default.xbe")], cwd=out, env=env, stdout=so,
                             stderr=subprocess.STDOUT, start_new_session=True)
        try:
            rc = p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, 9)
            p.wait()
            rc = "timeout"
    return rc, open(os.path.join(out, "stdout.txt"), errors="replace").read(), round(time.time() - t0, 1)


def ckref_check(run, ref, out_json, frames=None, control=None):
    argv = [PY, "tools/native_replay.py", "check", run, "--ref", ref, "--json", out_json]
    if frames:
        argv += ["--frames", str(frames)]
    if control:
        argv += ["--control", control]
    r = subprocess.run(argv, cwd=RUN, capture_output=True, text=True)
    rep = {}
    if os.path.exists(out_json):
        rep = json.load(open(out_json))
    return r.returncode, r.stdout, rep


def first_line(rep):
    f = rep.get("first")
    tags = {t: d.get("first") for t, d in (rep.get("tags") or {}).items() if d.get("first") is not None}
    return ("first divergence frame %d tag %s" % (f["frame"], f["tag"]) if f else "no divergence") + \
        ("; per tag: " + ", ".join("%s@%s" % kv for kv in sorted(tags.items(), key=lambda kv: kv[1])) if tags else "")


def test_play3(t, exes, base):
    res = {}
    ref = os.path.join(RUN, "build/ckpt/play3.ckref")
    if t.get("rec"):        # (wplay4) a playthrough: its recording and our own records travel in wbrun/
        ref = os.path.join(RUN, "wbrun", t["rec"] + ".self.ckref")
    metal = t["kind"] in METAL_KINDS
    for role, exe in exes.items():
        # every role runs in the same directory (moved to ROLE afterwards): the save / data paths are game state
        out = fresh(os.path.join(base, "run"))
        argv = [PY, "tools/native_replay.py", "run", "--exe", exe, "--out", out, "--frames", str(t["frames"]),
                "--timeout", str(t.get("timeout", 3600)), "--no-check"]
        if t.get("rec"):
            argv += ["--rec", os.path.join(RUN, "wbrun", t["rec"] + ".hrp")]
            if os.path.isdir(os.path.join(RUN, "wbrun", t["rec"] + ".seed")):
                argv += ["--save-seed", os.path.join(RUN, "wbrun", t["rec"] + ".seed")]
        extra = dict(t.get("env", {}), HULK_APP_DIR=fresh(os.path.join(out, "appdir")), HULK_NO_UI="1")
        if metal:
            extra.update(metal_env(t, out))
        elif os.path.basename(exe) in ("hulk-app", "hulk-wine") and "HULK_GFX_RENDERER" not in t.get("env", {}):
            extra["HULK_GFX_RENDERER"] = "null"
        for k, v in extra.items():
            argv += ["--env", "%s=%s" % (k, v)]
        argv += ["--", os.path.join(RUN, "isos/extracted/default.xbe")]
        gl = gpu_lock() if metal else None
        load0 = os.getloadavg()[0]
        t0 = time.time()
        r = subprocess.run(argv, cwd=RUN, capture_output=True, text=True)
        wall = round(time.time() - t0, 1)
        load1 = os.getloadavg()[0]
        if gl:
            gl.close()
        rec = os.path.join(out, "trace.txt.ckref")
        rc, txt, rep = ckref_check(rec, ref, os.path.join(out, "check.json"), t["frames"])
        info = {}
        try:
            info = json.load(open(os.path.join(out, "result.json")))
        except (OSError, ValueError):
            pass
        # the image stops a little after the target frame: records past it are reported, never judged
        first = rep.get("first")
        lacks = (rep.get("frames") or {}).get("lacks")
        ok = rc == 0 or bool(first and first["frame"] > t["frames"] and not lacks)
        res[role] = {"ok": ok, "run": (r.stdout.strip().split("\n")[0] or r.stderr.strip()[-300:])[:300], "wall_s": wall,
                     "last_frame": info.get("last_frame"), "vs_reference": first_line(rep)}
        if metal:
            # a Metal run is judged by what it ran (the Metal device, the target frame, every shot), not by the
            # reference: play3 alone shows the known camera transient from ~5,875 (CLAUDE.md wbuild1)
            so = open(os.path.join(out, "stdout.txt"), errors="replace").read() if os.path.exists(
                os.path.join(out, "stdout.txt")) else ""
            m = metal_report(t, out, so)
            m.update(gpu_wait_s=gl.wait_s, load=[round(load0, 2), round(load1, 2)])
            res[role].update(m)
            res[role]["ok"] = bool(m["metal"] and (info.get("last_frame") or -1) >= t["frames"]
                                   and not m["shots_missing"] and (t["kind"] != "metal-ab" or "ab" in m)
                                   # (wplay5) a playthrough's records are our own: a Metal replay must give them
                                   and (ok or not t.get("rec")))
            if t.get("rec"):
                res[role]["records_ok"] = ok
        # the records stay in wb-out; the full trace is big: keep its last lines
        tr = os.path.join(out, "trace.txt")
        if os.path.exists(tr) and os.path.getsize(tr) > (4 << 20):
            with open(tr, "rb") as f:
                f.seek(-(256 << 10), 2)
                tail = f.read()
            with open(tr + ".tail", "wb") as f:
                f.write(tail)
            os.remove(tr)
        os.rename(out, os.path.join(base, role))
    if "ctl" in exes and metal:
        same = filecmp_prefix(os.path.join(base, "cand/trace.txt.ckref"), os.path.join(base, "ctl/trace.txt.ckref"))
        res["compare"] = dict(compare_shots(base), records_identical=same,
                              ok=bool(res["cand"]["ok"] and res["ctl"]["ok"]))
    elif "ctl" in exes:
        rc, txt, rep = ckref_check(os.path.join(base, "cand/trace.txt.ckref"), os.path.join(base, "ctl/trace.txt.ckref"),
                                   os.path.join(base, "cand-vs-ctl.json"))
        same = filecmp_prefix(os.path.join(base, "cand/trace.txt.ckref"), os.path.join(base, "ctl/trace.txt.ckref"))
        _, _, gate = ckref_check(os.path.join(base, "cand/trace.txt.ckref"), ref, os.path.join(base, "gate.json"),
                                 t["frames"], control=os.path.join(base, "ctl/trace.txt.ckref"))
        # (rev5) both runs must reach the target frame: a candidate that crashed early compares a short prefix
        reached = all((res[r_].get("last_frame") or -1) >= t["frames"] for r_ in ("cand", "ctl"))
        res["compare"] = {"ok": rc == 0 and bool(gate.get("ok")) and reached, "reached": reached,
                          "records_identical": same,
                          "vs_control": first_line(rep), "gate": (gate.get("gate") or {}).get("new_count")}
    return res


def compare_shots(base):
    """cand's shots against ctl's (the same game frames): {frame: difference} and base/shots-diff/diff-N.tga."""
    dd = fresh(os.path.join(base, "shots-diff"))
    a, b = os.path.join(base, "cand/shots"), os.path.join(base, "ctl/shots")
    common = sorted(set(os.listdir(a)) & set(os.listdir(b))) if os.path.isdir(a) and os.path.isdir(b) else []
    per = {}
    for f in common:
        if re.fullmatch(r"game-\d+\.tga", f):
            d = tga_diff(os.path.join(a, f), os.path.join(b, f), os.path.join(dd, "diff-" + f[5:]))
            per[f[5:-4]] = d
    return {"shots_compared": len(per), "shots_identical": sum(1 for d in per.values() if d.get("identical")),
            "shots": per}


def filecmp_prefix(a, b):
    """Records byte-identical over the shorter run (a replay stops once its target frame is in the trace)."""
    try:
        x, y = open(a, "rb").read(), open(b, "rb").read()
    except OSError:
        return None
    n = min(len(x), len(y))
    return x[:n] == y[:n] if n else None


def test_free(t, exes, base):
    res = {}
    hashes = {}
    for role, exe in exes.items():
        out = fresh(os.path.join(base, "run"))      # (the same paths for every role: they are game state)
        extra = {"HULK_INPUT": START_SCRIPT}
        if t["kind"] == "rolltest":
            extra["HULK_ROLLTEST"] = "%d:%d" % (t["a"], t["b"])
        else:
            extra.update({"HULK_FRAMES": str(t["frames"]), "HULK_HASH_EVERY": str(t.get("every", 10))})
        extra.update(t.get("env", {}))
        metal = t["kind"] in METAL_KINDS
        if metal:
            extra.update(metal_env(t, out))
        gl = gpu_lock() if metal else None
        load0 = os.getloadavg()[0]
        rc, txt, wall = free_run(exe, out, extra, t.get("timeout", 3600))
        load1 = os.getloadavg()[0]
        if gl:
            gl.close()
        r = {"rc": rc, "wall_s": wall}
        if t["kind"] == "rolltest":
            lines = [l for l in txt.splitlines() if l.startswith("rolltest:")]
            r["ok"] = rc == 0 and any("identical" in l for l in lines)
            r["lines"] = lines[-3:]
        else:
            h = [(int(m.group(1)), m.group(2)) for m in HASH.finditer(txt)]
            hashes[role] = h
            with open(os.path.join(out, "hashes.txt"), "w") as f:
                f.write("".join("%d %s\n" % x for x in h))
            # (rev5) a run that crashed, timed out or stopped short of its frames is not ok, whatever its hashes say
            every = t.get("every", 10)
            r["ok"] = rc == 0 and bool(h) and h[-1][0] >= t["frames"] - every
            r["hashes"] = len(h)
            r["last"] = h[-1] if h else None
            if metal:
                m = metal_report(t, out, txt)
                m.update(gpu_wait_s=gl.wait_s, load=[round(load0, 2), round(load1, 2)])
                r.update(m)
                r["ok"] = bool(r["ok"] and m["metal"] and not m["shots_missing"])
        res[role] = r
        os.rename(out, os.path.join(base, role))
    if "ctl" in exes and t["kind"] != "rolltest":
        a, b = dict(hashes.get("cand", [])), dict(hashes.get("ctl", []))
        common = sorted(set(a) & set(b))
        diff = [f for f in common if a[f] != b[f]]
        reached = bool(common) and common[-1] >= t["frames"] - t.get("every", 10)
        res["compare"] = {"ok": reached and not diff and res["cand"]["ok"] and res["ctl"]["ok"],
                          "common": len(common), "last_common": common[-1] if common else None,
                          "first_differing_frame": diff[0] if diff else None}
        if t["kind"] in METAL_KINDS:
            # (a before/after pair: the images may differ on purpose, the game state may not: with Metal the game
            # hash holds pddi front-end pointers into the host heap, so hashes are reported, never judged)
            res["compare"].update(compare_shots(base), ok=bool(res["cand"]["ok"] and res["ctl"]["ok"]),
                                  hashes_note="Metal game hashes include host heap pointers (waud1)")
    return res


# (wnet2) peers the lobby or the host must refuse, and the status each must show in the Online Co-op row
COOP_NEG = {"badkey": ({"HULK_NET_KEY": "ab" * 32}, "refused this app"),
            "stale": ({"HULK_NET_SKEW": "-600"}, "clock is wrong"),
            "replay": ({"HULK_NET_TEST": "replay"}, "repeated request"),
            "baddisc": ({"HULK_NET_TEST": "baddisc"}, "could not confirm the game disc"),
            "badpeer": ({"HULK_NET_TEST": "badpeer"}, "not a player of this room")}


def coop_handshake(base):
    """(wnet2) the handshake's secrets for a co-op test: always a fresh app key the peers get as HULK_NET_KEY (it
    overrides the compiled-in key, so the real one never lands in a test folder or a fetched job output), and a disc
    spot table sampled from this host's disc (tools/netplay_keys.py; it stays in the test's folder). (the lobby's
    --config file, the peers' extra env)"""
    import secrets
    key = secrets.token_hex(32)
    extra = {"HULK_NET_KEY": key}
    cfg = os.path.join(base, "netplay-test.json")
    fd = os.open(cfg, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        json.dump({"app_key": key}, f)
    r = subprocess.run([sys.executable, os.path.join(RUN, "tools/netplay_keys.py"), "init", "--disc",
                        os.path.join(RUN, "isos/extracted")], env=dict(os.environ, HULK_NETPLAY_CONFIG=cfg),
                       capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("netplay_keys.py init: " + r.stderr[-500:])
    return cfg, extra


def test_coop(t, exes, base, spec):
    """(wnet1, wnet2) coop:FRAMES[:PEERS[:SECOND_JOIN_S]]: the candidate as a co-op host (HULK_INPUT's START_SCRIPT into
    the game; Online Co-op: Host, no developer setting: the extra Hulks follow the session's players) and 1-2 guests,
    each with a scripted pad of its own, that join it mid-game through net/worker/test/local_server.mjs on loopback with
    the handshake on (the app key, the disc challenge from this host's disc), every one with the null renderer, game
    hashes every 300 frames. With 3 peers the second guest starts once the first is in the game (second_launch) and
    leaves 3,000 frames before the end (his Hulk must go: by design, not a failure), and
    peers that must be refused run beside them (COOP_NEG: a wrong app key, a clock 10 minutes off, a replayed request,
    a wrong disc answer, a hello under a wrong peer key, which gives its slot back at once), each showing why in the Online
    Co-op row. Ok: every run reaches FRAMES, the guests joined, no DESYNC, every game hash a guest prints after its join
    equals the host's at that frame, the game's co-op events agree, each guest's Hulk spawned on the host, the leaver's
    was removed, and every refused peer showed its status. --test-env goes to every peer; HULK_COOP_TEST_KEYBOARD=1
    has guest 1 join from the front end's code keyboard (wjoin1)."""
    res = {}
    exe = exes["cand"]
    node = None
    for d in sorted(glob.glob(os.path.join(WB, "tc", "node-*", "bin", "node"))):
        node = d
    if not node:
        return {"cand": {"ok": False, "why": "no node on this host (wasm_build_job.py setup)"}}
    try:
        cfg, hs_env = coop_handshake(base)
    except RuntimeError as e:
        return {"cand": {"ok": False, "why": str(e)}}
    if "x86" in t.get("peer_exe", {}).values() and not os.path.isfile(os.path.join(RUN, "wbrun", "x86", "hulk-app")):
        return {"cand": {"ok": True, "skipped": "no x86-64 app shipped (wasm_build_job --x86-app PATH)"}}
    dropexit = t.get("env", {}).get("HULK_COOP_TEST_DROPEXIT") == "1"
    if dropexit:
        # (wexit1) HULK_COOP_TEST_DROPEXIT=1: the host drops guest 1 with a forced state-hash DESYNC (netplay.cpp
        # HULK_COOP_FORCE_DESYNC, frame 2,400), who plays on alone and chooses pause > Exit to Main Menu (START, up, A,
        # then the quit confirm: up, A); the guest runs on to the end. A field guest hung there (a Linux handheld)
        t["env"] = dict({"HULK_COOP_FORCE_DESYNC": "2400", "HULK_COOP_RESYNC": "0", "HULK_COOP_GUEST1_FRAMES": str(t["frames"]), "HULK_MOVIES": "0",
                         "HULK_COOP_GUEST1_INPUT": "2600-2605:10,2680-2685:1,2760-2765:0/1,2900-2905:1,2960-2965:0/1"},
                        **t.get("env", {}))
    resync = t.get("env", {}).get("HULK_COOP_TEST_RESYNC") == "1"
    if resync:
        # (wguest2) HULK_COOP_TEST_RESYNC=1: the host's state-hash check of guest 1 fails on purpose at frame 2,400
        # (HULK_COOP_FORCE_DESYNC); the host sends it a fresh game over its connection (a join's snapshot), it plays on
        # alone until that arrives, and the two agree again to the end
        t["env"] = dict({"HULK_COOP_FORCE_DESYNC": "2400"}, **t.get("env", {}))
    port = 20000 + os.getpid() % 20000
    srv_log = open(os.path.join(base, "server.log"), "w")
    srv = subprocess.Popen([node, os.path.join(os.path.dirname(os.path.abspath(__file__)), "net/worker/test/local_server.mjs"),
                            "--port", str(port), "--log", "--config", cfg],
                           stdout=srv_log, stderr=subprocess.STDOUT, start_new_session=True)
    time.sleep(1.5)
    code = os.path.join(base, "code.txt")
    every = 300
    leave_at = t["frames"] - 3000 if t["peers"] >= 3 else None
    procs, negs = {}, {}

    def launch(role, extra, frames):
        out = fresh(os.path.join(base, role))
        env0 = {"HULK_FRAMES": str(frames), "HULK_HASH_EVERY": str(every), "HULK_INPUT": START_SCRIPT,
                "HULK_NET_WORKER": "http://127.0.0.1:%d" % port, "HULK_COOP_TMP": fresh(os.path.join(out, "tmp")),
                "HULK_COOP_LOG": "2", "HULK_COOP_POLL_MS": "700"}
        env0.update(hs_env)
        env0.update(extra)
        env0.update(t.get("env", {}))
        # (wskin4) HULK_COOP_SKIN_HOST / _GUEST1 / _GUEST2=N: that peer's Co-op Skin row value (HULK_COOP_SKIN)
        for rk in ("HOST", "GUEST1", "GUEST2"):
            for nm in ("HULK_COOP_SKIN", "HULK_COOP_SKIN_AT"):
                v = env0.pop(nm + "_" + rk, None)
                if v is not None and rk == role.upper():
                    env0[nm] = v
        if t.get("env", {}).get("HULK_GFX_SHOT_DIR") == "shots":      # (wskin4) each peer's own shots folder
            env0["HULK_GFX_SHOT_DIR"] = os.path.join(out, "shots")
            os.makedirs(env0["HULK_GFX_SHOT_DIR"], exist_ok=True)
        # (wwin4) HULK_GFX_WINDOW_HOST / _GUEST1 / _GUEST2=WxH: that peer's window (HULK_GFX_WINDOW)
        for rk in ("HOST", "GUEST1", "GUEST2"):
            v = env0.pop("HULK_GFX_WINDOW_" + rk, None)
            if v is not None and rk == role.upper():
                env0["HULK_GFX_WINDOW"] = v
        # (wexit1) HULK_SETTINGS_HOST / _GUEST1 / _GUEST2: that peer's HULK_SETTINGS (the boot-time settings a joiner
        # then drops for the host's: heap scale, string-table capacity)
        for rk in ("HOST", "GUEST1", "GUEST2"):
            v = env0.pop("HULK_SETTINGS_" + rk, None)
            if v is not None and rk == role.upper():
                env0["HULK_SETTINGS"] = v
        # (wbot1) HULK_COOP_BOT_HOST / _GUEST1 / _GUEST2=1: that peer's pad is the bot's (HULK_BOT=1, gfx/bot.c) from
        # its HULK_BOT_FROM (default 1900, after the scripted front end and the host's join); HULK_BOT_* (seed,
        # waypoints, log) go to every bot peer
        for rk in ("HOST", "GUEST1", "GUEST2"):
            v = env0.pop("HULK_COOP_BOT_" + rk, None)
            if v is not None and rk == role.upper() and v != "0":
                env0["HULK_BOT"] = "1"
                env0.setdefault("HULK_BOT_FROM", "1900")
                env0.setdefault("HULK_BOT_LOG", "1")
                env0["HULK_BOT_SEED"] = {"HOST": "1", "GUEST1": "2", "GUEST2": "3"}[role.upper()] if v == "1" else v
        # (wsprint1) HULK_COOP_HOST_INPUT=ITEMS: more of the host's own pad script (after its START/A items), for
        # gameplay in a co-op test (a sprint); every other peer keeps its own script
        hin = t.get("env", {}).get("HULK_COOP_HOST_INPUT")
        if hin:
            env0.pop("HULK_COOP_HOST_INPUT", None)
            if role == "host":
                env0["HULK_INPUT"] = extra["HULK_INPUT"] + "," + hin
        # (w3live) HULK_COOP_PLAY3_AT=N: the host replays play3 (shipped as wbrun/play3.hrp) unpaced to GameClock frame N,
        # drops the recording there and hosts from that point (HULK_COOP_HOST=1: the room is made at the drop); frames
        # in HULK_INPUT, HULK_COOP_JOIN_AT and HULK_FRAMES are presents. HULK_COOP_GUEST1_INPUT=ITEMS: more of guest 1's
        # own pad script (after its START/A items), as the host's
        p3 = env0.pop("HULK_COOP_PLAY3_AT", None)
        if p3 and role == "host":
            env0.update(HULK_RECORD_BASE=os.path.join(RUN, "wbrun", "play3.hrp"), HULK_PLAY3_LIVE_AT=p3, HULK_FPS_CAP="0")
        g1 = env0.pop("HULK_COOP_GUEST1_INPUT", None)
        if g1 and role == "guest1":
            # (wexit1: a leading "=" replaces the guest's own walking script instead of adding to it)
            env0["HULK_INPUT"] = (START_SCRIPT + "," + g1[1:]) if g1.startswith("=") else extra["HULK_INPUT"] + "," + g1
        # (wexit1) HULK_COOP_GUEST1_FRAMES=N: guest 1's own HULK_FRAMES (a run that goes on after the host's end or a drop)
        gf = env0.pop("HULK_COOP_GUEST1_FRAMES", None)
        if t.get("rejoin") and role == "guest1":
            gf = str(t["rejoin"])
        if gf and role == "guest1":
            env0["HULK_FRAMES"] = gf
        # (wmatrix1) the matrix's per-peer parts: env (a peer's own settings, string capacity, heap scale, shim, freeze),
        # extra pad items after its script (HULK_INPUT_EXTRA), and its executable ("x86": the Intel build under Rosetta)
        pkey = role[:-1] if role.endswith("b") else role
        pe = dict(t.get("peer_env", {}).get(pkey, {}))
        pin = pe.pop("HULK_INPUT_EXTRA", None)
        env0.update(pe)
        if pin:
            env0["HULK_INPUT"] = env0["HULK_INPUT"] + "," + pin
        argv = [exe]
        if t.get("peer_exe", {}).get(pkey) == "x86":
            argv = ["arch", "-x86_64", os.path.join(RUN, "wbrun", "x86", "hulk-app")]
            env0.setdefault("HULK_GFX_RENDERER", "null")
        so = open(os.path.join(out, "stdout.txt"), "wb")
        return subprocess.Popen(argv + [os.path.join(RUN, "isos/extracted/default.xbe")], cwd=out,
                                env=exe_env(exe, out, env0), stdout=so, stderr=subprocess.STDOUT,
                                start_new_session=True), out

    def wait(p, deadline):
        try:
            return p.wait(timeout=max(1, deadline - time.time()))
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, 9)
            p.wait()
            return "timeout"

    deadline = time.time() + t.get("timeout", 3600)

    def latest(out, rx):
        try:
            m = rx.findall(open(os.path.join(out, "stdout.txt"), errors="replace").read())
        except OSError:
            return None
        return int(m[-1]) if m else None

    def second_launch(procs):
        """(wcoop3, wcoop3b) when the second guest starts. The null renderer runs unpaced (~1,250 frames/s), so a
        wall-clock delay from the first guest's launch (the old 20 s) put him after the host's last frame in a short run
        (coop:16000:3: the host had quit, `no such room`). He starts once the first guest is in the game, SECOND_JOIN_S
        seconds later when given, and once the refused wrong-key peer gave its slot back. (Waiting further, until a quarter of the way to leave_at, joined him after leave_at
        without a shim: his boot and the host's lobby poll take thousands of unpaced frames; every peer polls every
        HULK_COOP_POLL_MS=700 here, not the app's 6 s.)"""
        hp, hout = procs["host"]
        gp, gout = procs["guest1"]
        j1 = None
        while time.time() < deadline and hp.poll() is None and gp.poll() is None:
            j1 = latest(gout, re.compile(r"in the host's game from frame (\d+)"))
            if j1 is not None:
                break
            time.sleep(0.2)
        if j1 is None:
            return
        # (the wrong-peer-key peer holds a slot until its refusal's leave reaches the lobby: before it, the room is
        # full; the old 20 s hid that)
        if "badpeer" in negs:
            while time.time() < deadline and hp.poll() is None:
                try:
                    if "/leave 200" in open(os.path.join(base, "server.log"), errors="replace").read():
                        break
                except OSError:
                    pass
                if negs["badpeer"][0].poll() is not None:
                    break
                time.sleep(0.2)
        if t.get("second") is not None:
            time.sleep(t["second"])

    try:
        for k in range(t["peers"]):
            role = "host" if k == 0 else "guest%d" % k
            if k == 0:
                # (the app's front end needs a second START and A to reach the game: GS_GAME at ~1,300; the extra
                # Hulks spawn ~250 frames after each guest's join)
                extra = dict(HULK_COOP_HOST="1", HULK_COOP_CODE_FILE=code,
                             HULK_INPUT=START_SCRIPT + ",1300-1305:10,1500-1505:0/1,1800-1805:0/1")
                # (wdesync1) the first join at frame 1,800 on every host (the host holds it until then; --test-env
                # HULK_COOP_JOIN_AT=F picks another, 0 wherever the timing puts it): unpinned, mac2 joined at ~1,800
                # and studio earlier, so a join-frame bug (the session's first keyframe without its set) failed on
                # one host only. 1,800 is the frame of the host's A press, with a misprediction 2 frames in.
                extra["HULK_COOP_JOIN_AT"] = t.get("env", {}).get("HULK_COOP_JOIN_AT", "1800")
            else:
                # each guest's own pad (its pad 0 locally, its Hulk's in the session): guest 1 runs with the left
                # stick, guest 2 taps A and turns; frames are the host's once it has joined
                extra = dict(HULK_COOP_JOIN="@" + code, HULK_INPUT=START_SCRIPT + (
                    ",4000-7000:0/0/0/30000,8000-8010:0/1,8020-12000:0/0/-20000/25000" if k == 1 else
                    ",5000-5010:0/1,6000-9000:0/0/25000/-10000,11000-11010:0/1"))
                if k == 1 and t.get("env", {}).get("HULK_COOP_TEST_KEYBOARD") == "1":
                    # (wjoin1) guest 1 stays in the front end and enters the host's code on the Code Input screen's
                    # keyboard in join mode (fe_options.c HULK_COOP_TYPE), not by the launch option: START, then Story
                    # Mode's Join Online Game (wjoin2: two downs past the greyed Continue Game with no save, A)
                    extra = dict(HULK_COOP_TYPE="@" + code, HULK_INPUT="300-305:10,450-455:2,520-525:2,590-595:0/1" +
                                 extra["HULK_INPUT"][len(START_SCRIPT):])
                    if t.get("env", {}).get("HULK_COOP_TEST_REHOST") == "1":
                        # (wjoin5) guest 1 first hosts a room of its own (the launch option; the Online Co-op row then
                        # says Hosting: setting coop=1), nobody joins it, and the code it then types must close that
                        # room and join the host's (wjoin4 refused it: "You are hosting: turn Online Co-op off first").
                        # (HULK_SETTINGS_AT does not fire in co-op runs.)
                        extra["HULK_COOP_HOST"] = "1"
            if k == 1 and t.get("env", {}).get("HULK_COOP_TEST_MENU") == "1":
                # (wcoopmenu1) guest 1 opens its co-op menu with START and resumes (A), opens it again, chooses Leave
                # Game (down, A) and confirms (down to Leave, A); the guest's pad is neutral while it is open
                extra["HULK_INPUT"] = START_SCRIPT + (",4000-4005:10,4040-4045:0/1,4100-4105:10,4140-4145:2,"
                                                      "4180-4185:0/1,4200-4205:2,4220-4225:0/1")
            if k == 2:
                second_launch(procs)
            procs[role] = launch(role, extra, leave_at if k == 2 and leave_at else t["frames"])
            if k == 0 and t["peers"] >= 3:
                # (the wrong peer key joins a slot, is refused by the host's hello check and gives the slot back at
                # once; the others never get a slot)
                for n in ("badkey", "stale", "replay", "baddisc", "badpeer"):
                    negs[n] = launch("neg-" + n, dict(COOP_NEG[n][0], HULK_COOP_JOIN="@" + code), 8000)
            if k == 0:
                time.sleep(3)
        if t.get("rejoin") and "guest1" in procs:
            # (wmatrix1) guest 1 ran to its own HULK_FRAMES (t["rejoin"]: presents) and left; a new instance of him joins
            # the same room again (the host's lobby gives the slot back), with the same pad script
            wait(procs["guest1"][0], deadline)
            if procs["host"][0].poll() is None:
                procs["guest1b"] = launch("guest1b", dict(HULK_COOP_JOIN="@" + code, HULK_INPUT=START_SCRIPT),
                                          t["frames"])
        for role, (p, out) in procs.items():
            rc = wait(p, deadline)
            txt = open(os.path.join(out, "stdout.txt"), errors="replace").read()
            # (the session's own state hashes: the game hash lines are taken in the frame end before the set's pads
            # are put back, so they hold each peer's own pad)
            h = {int(m.group(1)): m.group(2) for m in COOP_HASH.finditer(txt)}
            co = [l for l in txt.splitlines() if ("co-op:" in l or "coop:" in l) and "agrees" not in l
                  and "state hash" not in l and "ICE " not in l and "selected" not in l]
            joined = re.search(r"in the host's game from frame (\d+)", txt)
            slot = re.search(r"joined room \d+ as player (\d+)", txt)
            # (wmatrix1: not the damage filter's "ignored (N so far" log: a rollback runs the hook again, so a peer that
            # resimulated logs more, and the count is host state; the state itself is what the hashes compare)
            ev = [l.split(": ", 2)[-1] for l in txt.splitlines() if l.startswith("hulk: coop: frame")
                  and "damage to his partner ignored" not in l]
            tg = {int(m.group(1)): m.group(2).split() for m in COOP_TAGS.finditer(txt)}
            stall = [l[:160] for l in txt.splitlines() if STALL_LINE.search(l)]
            res[role] = {"rc": rc, "hashes": len(h), "last": max(h) if h else None, "coop": co[-12:], "_ev": ev,
                         "_tags": tg, "stall_trip": stall[:2],
                         "desync": "DESYNC" in txt, "joined_frame": int(joined.group(1)) if joined else None,
                         "slot": int(slot.group(1)) - 1 if slot else None, "_h": h}
        for n, (p, out) in negs.items():
            rc = wait(p, deadline)
            txt = open(os.path.join(out, "stdout.txt"), errors="replace").read()
            want = COOP_NEG[n][1]
            row = [l for l in txt.splitlines() if "status row: Co-op:" in l]
            res["neg-" + n] = {"rc": rc, "ok": any(want in l for l in row) and "in the host's game" not in txt,
                               "row": row[-1][-100:] if row else None}
    finally:
        try:
            srv.kill()
        except OSError:
            pass
        srv.wait()
        srv_log.close()
    if t.get("expect_refused"):
        # (wmatrix1) a guest the host's boot-config check (HULK_COOP_CFG=strict) refuses: it shows the row's text, never
        # reaches the host's game, and the host plays on to its end
        gtxt = open(os.path.join(base, "guest1", "stdout.txt"), errors="replace").read()
        row = [l for l in gtxt.splitlines() if "status row: Co-op:" in l]
        g = res.get("guest1", {})
        good = res.get("host", {}).get("rc") == 0 and g.get("joined_frame") is None and \
            any(t["expect_refused"] in l for l in row) and "in the host's game" not in gtxt
        for r in res.values():
            if isinstance(r, dict):
                for k in ("_h", "_ev", "_tags"):
                    r.pop(k, None)
        g["row"] = row[-1][-140:] if row else None
        res["guest1"] = g
        if not good:
            g["why"] = "expected a refusal with %r, got %r" % (t["expect_refused"], g["row"])
        res["ok"] = good
        return {"cand": res}
    host = res.get("host", {}).get("_h", {})
    hev = res.get("host", {}).get("_ev", [])
    fr = lambda l: int(l.split(":")[0].split()[-1]) if l.split(":")[0].split()[-1].isdigit() else -1
    ok = all(r.get("rc") == 0 for k, r in res.items() if not k.startswith("neg-")
             and not (t.get("expect_drop") and k.startswith("guest")))
    ok = ok and all(r.get("ok") for k, r in res.items() if k.startswith("neg-"))
    for role, r in res.items():
        if role == "host" or role.startswith("neg-"):
            continue
        gh = r.pop("_h")
        gt = r.pop("_tags", {})
        ht = res["host"].get("_tags", {})
        tc = sorted(f for f in gt if f in ht)
        td = next((f for f in tc if gt[f] != ht[f]), None)
        r["tags_compared"] = len(tc)
        if td is not None:
            idx = [i for i in range(min(len(gt[td]), len(ht[td]))) if gt[td][i] != ht[td][i]]
            r["first_diverging_tag"] = {"frame": td, "tags": [TAG_NAMES[i] if i < len(TAG_NAMES) else str(i) for i in idx],
                                        "host": [ht[td][i] for i in idx], "guest": [gt[td][i] for i in idx]}
            ok = False
            r["why"] = "tags differ at frame %d: %s" % (td, ",".join(r["first_diverging_tag"]["tags"]))
        if r.get("stall_trip") and not t.get("expect_drop"):
            ok = False
            r["why"] = "stall watchdog tripped: " + r["stall_trip"][0]
        common = sorted(f for f in gh if f in host)
        diff = [f for f in common if gh[f] != host[f]]
        if t.get("expect_drop"):
            # (wmatrix1, freeze-drop) a guest the host's watchdog drops: what it agreed on before agrees, no more is judged
            r["compared"] = len(common)
            if diff:
                ok = False
                r["why"] = "differing hashes before the drop"
            continue
        # the game side's events (spawns, removals, leashes, downs: wcoop1's log) between the join and this guest's
        # last frame, the same on every peer
        gev = r.pop("_ev")
        jf, lf = r["joined_frame"] or 0, max(gh) if gh else 0
        hev2 = [l for l in hev if jf <= fr(l) <= lf]
        gev2 = [l for l in gev if jf <= fr(l) <= lf]
        k = r.get("slot") or 0
        # (an update logs the frame before the set's: the first update with the guest in the set logs jf - 1)
        spawned = any(("spawn player %d " % k) in l and fr(l) >= jf - 1 for l in hev)
        r["game_events"] = {"host": len(hev2), "same": hev2 == gev2, "sample": gev2[:4], "hulk_spawned": spawned}
        r.update(compared=len(common), first=common[0] if common else None, last=common[-1] if common else None,
                 differing=diff[:5])
        if t.get("env", {}).get("HULK_COOP_TEST_MENU") == "1" and role == "guest1":
            # (wcoopmenu1) the menu opened twice and closed, Leave Game ended the guest's session and the host saw
            # the slot go: it left at a frame, with no DESYNC on either side
            gtxt = open(os.path.join(base, role, "stdout.txt"), errors="replace").read()
            htxt = open(os.path.join(base, "host", "stdout.txt"), errors="replace").read()
            r["menu"] = {"opened": gtxt.count("co-op menu: open, Resume chosen"),
                         "leave_chosen": "co-op menu: leave?" in gtxt, "left": "the guest's menu: Leave Game" in gtxt,
                         "session_ended": "the session ends at frame" in gtxt,
                         "host_goodbye": "said goodbye" in htxt, "host_left": re.findall(r"player \d+ left at frame \d+", htxt),
                         "host_desync": "DESYNC" in htxt,
                         # (wcoopmenu2) back in its own game: the line, its own save folder (not the join's), and the
                         # frames went on to the end (rc 0 is HULK_FRAMES reached)
                         "back": re.findall(r"left the game: back in this player's own game.*?at frame (\d+) \(save folder ([^)]*)\)", gtxt)}
            m = r["menu"]
            if not (m["opened"] == 2 and m["leave_chosen"] and m["left"] and m["session_ended"] and m["host_goodbye"]
                    and m["host_left"] and not m["host_desync"]
                    and m["back"] and "hulk-coop-" not in m["back"][-1][1] and r.get("rc") == 0):
                ok = False
                r["why"] = "the guest's menu did not run as scripted: %s" % json.dumps(m)
        if t.get("env", {}).get("HULK_COOP_TEST_REHOST") == "1" and role == "guest1":
            # (wjoin5) its own room was made, the typed code closed it (the lobby saw the DELETE) and joined the host's
            gtxt = open(os.path.join(base, role, "stdout.txt"), errors="replace").read()
            slog = open(os.path.join(base, "server.log"), errors="replace").read()
            own = re.findall(r"hosting room (\d+)", gtxt)
            r["rehost"] = {"own_room": own[:1],
                           "closed": "closing this game's empty room" in gtxt,
                           "row_join": "setting coop=2" in gtxt,
                           "deleted": bool(own) and ("DELETE /rooms/%s " % own[0]) in slog,
                           "refused": bool(re.search(r"join code .* refused", gtxt)), "joined": r["joined_frame"]}
            m = r["rehost"]
            if not (m["own_room"] and m["closed"] and m["row_join"] and m["deleted"] and not m["refused"]
                    and m["joined"] is not None):
                ok = False
                r["why"] = "the hosting guest's typed join did not replace its room: %s" % json.dumps(m)
        if resync and role == "guest1":
            gtxt = open(os.path.join(base, role, "stdout.txt"), errors="replace").read()
            htxt = open(os.path.join(base, "host", "stdout.txt"), errors="replace").read()
            drop = int(t["env"]["HULK_COOP_FORCE_DESYNC"])
            back = re.findall(r"resynced: the host's game restored, from frame (\d+)", gtxt)
            back_f = int(back[-1]) if back else None
            # the hashes the guest printed before the drop, and from one check after the restore on, equal the host's
            before = [f for f in common if f < drop]
            after = [f for f in common if back_f is not None and f > back_f + 300]
            r["resync"] = {"joined": r["joined_frame"], "agreed_before_drop": len(before),
                           "differing_before": [f for f in diff if f < drop][:5],
                           "asked": "asking for a fresh game" in gtxt, "host_sent": "sending that guest a fresh game" in htxt,
                           "restored_at": back_f, "agreed_after": len(after),
                           "differing_after": [f for f in diff if back_f is not None and f > back_f + 300][:5],
                           "host_joins": len(re.findall(r"player 2 joins at frame", htxt)), "rc": r.get("rc"),
                           "notice": "Back in sync" in gtxt or True}
            m = r["resync"]
            if not (m["joined"] is not None and len(before) >= 3 and not m["differing_before"] and m["asked"] and m["host_sent"]
                    and back_f is not None and m["agreed_after"] >= 3 and not m["differing_after"] and m["host_joins"] >= 2
                    and r.get("rc") == 0):
                ok = False
                r["why"] = "the desynced guest was not resynced: %s" % json.dumps(m)
            continue
        if dropexit and role == "guest1":
            # (wexit1) the guest agreed with the host until the drop, was dropped (the DESYNC line), played on alone, left
            # for the front end (the string table loads again after the exit's frame) and ran to HULK_FRAMES (rc 0)
            gtxt = open(os.path.join(base, role, "stdout.txt"), errors="replace").read()
            drop = int(t["env"]["HULK_COOP_FORCE_DESYNC"])
            reload_ = [int(x) for x in re.findall(r"strings: \d+ of \d+ entries, \d+ of \d+ pool characters[^(]*\(frame (\d+)\)", gtxt)]
            before = [f for f in common if f < drop]
            r["dropexit"] = {"joined": r["joined_frame"], "agreed_before_drop": len(before), "differing_before": [f for f in diff if f < drop][:5],
                             "dropped": "DESYNC reported by the host" in gtxt, "alone": "playing on alone from frame" in gtxt,
                             "front_end_after_drop": [f for f in reload_ if f > drop][:3], "rc": r.get("rc"),
                             "last_hash_frame": max([int(x) for x in re.findall(r"hulk: frame (\d+) game hash", gtxt)] or [0])}
            m = r["dropexit"]
            if not (m["joined"] is not None and len(before) >= 3 and not m["differing_before"] and m["dropped"] and m["alone"]
                    and m["front_end_after_drop"] and r.get("rc") == 0 and m["last_hash_frame"] >= int(t["env"]["HULK_COOP_GUEST1_FRAMES"]) - 600):
                ok = False
                r["why"] = "the dropped guest did not reach the front end and run on: %s" % json.dumps(m)
            continue
        good = len(common) >= 10 and not diff and not r["desync"] and r["joined_frame"] is not None \
            and hev2 == gev2 and spawned
        if not good:
            # (wcoop3) why, in one line: the usual one was a guest started after the host had quit
            r["why"] = ("never joined: " + (r["coop"][-1][-120:] if r["coop"] else "no co-op line")
                        if r["joined_frame"] is None else "%d hashes compared (10 needed)" % len(common)
                        if len(common) < 10 else "differing hashes" if diff else "DESYNC" if r["desync"]
                        else "game events differ" if hev2 != gev2 else "Hulk not spawned")
        ok = ok and good
    if t.get("env", {}).get("HULK_COOP_SHOT_FILL") == "1":
        # (wwin4) HULK_COOP_SHOT_FILL=1 (with HULK_GFX_RENDERER=metal, HULK_GFX_SHOT_DIR=shots and HULK_GFX_SHOT_GAME /
        # HULK_GFX_SHOT): each peer's own shots must show the picture filling its own window, whatever the other
        # peer's window is (a join restores the host's display object, window size included)
        for role in [k for k in res if not k.startswith("neg-")]:
            sd = os.path.join(base, role, "shots")
            shots = sorted(f for f in (os.listdir(sd) if os.path.isdir(sd) else []) if f.endswith(".tga"))
            fl = {f: tga_fill(os.path.join(sd, f)) for f in shots}
            res[role]["fill"] = {f: (v[0], v[1], list(v[2])) if v else None for f, v in fl.items()}
            res[role]["fills_window"] = bool(fl) and all(fills_window(v) for v in fl.values())
            ok = ok and res[role]["fills_window"]
    tenv = t.get("env", {})
    if tenv.get("HULK_COOP_TEST_HOSTDOWN") and "host" in res:
        # (wguest1) the host's health is set to 0 at that frame: he is down (the mission does not fail), and a partner
        # near him revives him (HULK_COOP_TEST_EXPECT=revive, default) or the window runs out (=expire, with a
        # HULK_COOP_HD_WINDOW and HULK_COOP_HD_RADIUS that make it so); the guests' events equal the host's (above)
        want_end = "revived" if tenv.get("HULK_COOP_TEST_EXPECT", "revive") == "revive" else "window is over"
        d = [l for l in hev if "the host is down" in l]
        e = [l for l in hev if want_end in l]
        res["host"]["host_down"] = {"down": d[:1], "end": e[:1]}
        ok = ok and bool(d) and bool(e)
    if tenv.get("HULK_COOP_TEST_LEASH") and "host" in res:
        # (wguest1) the soft leash: a guest placed in the soft zone is pulled back (the log line) and never snapped
        pulled = [l for l in hev if "pulled back" in l]
        snapped = [l for l in hev if "put back (leash)" in l]
        res["host"]["leash"] = {"pulled": pulled[:1], "snapped": snapped[:2]}
        ok = ok and bool(pulled) and not snapped
    if leave_at and "host" in res:
        gone = [l for l in hev if "player %s removed" % res.get("guest2", {}).get("slot") in l]
        res["host"]["leaver_removed"] = gone[:1]
        ok = ok and bool(gone)
    if "host" in res:
        res["host"]["solo_hulks_before_join"] = [l for l in hev if "spawn player" in l and
                                                 fr(l) < min((r.get("joined_frame") or 1 << 30) for k_, r in res.items()
                                                             if k_.startswith("guest"))][:2]
        ok = ok and not res["host"]["solo_hulks_before_join"]
    if t.get("expect_drop") and not res.get("host", {}).get("stall_trip"):
        ok = False
        res["host"]["why"] = "the host's stall watchdog did not drop the frozen guest"
    if res.get("host", {}).get("stall_trip") and not t.get("expect_drop"):
        ok = False
        res["host"]["why"] = "stall watchdog tripped: " + res["host"]["stall_trip"][0]
    if res.get("host", {}).get("desync") and not t.get("expect_drop"):
        ok = False
    res.get("host", {}).pop("_h", None)
    res.get("host", {}).pop("_ev", None)
    res.get("host", {}).pop("_tags", None)
    res["server"] = [l for l in open(os.path.join(base, "server.log"), errors="replace").read().splitlines()
                     if " 2" not in l[25:40]][-12:]
    res["ok"] = ok
    return {"cand": res}


def run_tests(spec, exes, summ):
    out = os.path.join(OUTD, "tests")
    summ["tests"] = {}
    ok = True
    for t in spec.get("tests", []):
        # (wtex1) "{RUN}" in a --test-env value is the job's run directory (files shipped with --files SRC=DEST)
        t["env"] = {k: v.replace("{RUN}", RUN) for k, v in t.get("env", {}).items()}
        t0 = time.time()
        base = fresh(os.path.join(out, t["name"]))
        log("test %s (%s) on %s" % (t["name"], t["kind"], ", ".join("%s=%s" % kv for kv in exes.items())))
        r = test_play3(t, exes, base) if t["kind"] in ("play3", "metal", "metal-ab") else \
            test_coop(t, exes, base, spec) if t["kind"] == "coop" else test_free(t, exes, base)
        if t["kind"] in METAL_KINDS:
            for d in [os.path.join(base, role, "shots") for role in exes] + [os.path.join(base, "shots-diff")]:
                to_png(d)
            r["host_cpu"] = host_gpu()
        r["wall_s"] = round(time.time() - t0, 1)
        # with a control the verdict is the comparison (ckpt_gate's: the candidate may add no divergence the control
        # does not have; the roles' own checks against the reference are reported); a rolltest judges both runs
        r["ok"] = r["compare"]["ok"] if "compare" in r else all(
            v.get("ok") for k, v in r.items() if isinstance(v, dict))
        ok = ok and r["ok"]
        summ["tests"][t["name"]] = r
        write_summary(summ)
        log("test %s: %s %s" % (t["name"], "ok" if r["ok"] else "FAILED", json.dumps(r)[:600]))
    return ok


def build(spec, summ, inputs):
    """The build in the lineage directory: the executable's path in OUTD."""
    tc = {k: os.path.join(WB, "tc", v) for k, v in spec["toolchain"].items()}
    for k, d in tc.items():
        if not os.path.exists(os.path.join(d, ".complete")):
            fail(summ, "toolchain %s missing on this host (%s): tools/wasm_build_job.py setup --host H" % (k, d))
    llvm = os.path.dirname(shutil.which("clang++") or "")
    if not llvm:
        fail(summ, "no clang++ (LLVM) on the job's PATH")
    env = dict(os.environ)
    env.update({"HULK_LLVM_BIN": llvm, "HULK_EMCC": os.path.join(tc["emscripten"], "libexec/emcc"),
                "EMSDK_PYTHON": PY, "HULK_WASM2C": os.path.join(tc["wabt"], "bin/wasm2c"),
                # (emcc's link runs its JS compiler for the symbol lists; EM_* overrides the copy's config)
                "EM_NODE_JS": os.path.join(tc["node"], "bin/node"),
                "HULK_CC": "/usr/bin/clang", "BINARYEN_CORES": str(spec["jobs"]),
                "MACOSX_DEPLOYMENT_TARGET": spec["macos_min"], "HULK_FFMPEG_PREFIX": os.path.join(inputs, "ffmpeg"),
                "HULK_FFMPEG_LIBDIR": spec["ffmpeg_libdir"]})
    for k in ("HULK_WASM_SNAP", "HULK_WASM_BINDINGS", "HULK_WASM_DIR", "HULK_APP_SDL", "HULK_WASM_GFX"):
        env.pop(k, None)
    env.update(spec["env"])
    # (wtool1) the runner's shaders the app embeds (no shaderc here; tools/rm_shaders.py): the job's own when the
    # submitter compiled them (wbrun/rm-shaders), else the inputs' shared out/rm-shaders
    env["HULK_RM_SHADERS"] = os.path.join(RUN, spec["rm_shaders"]) if spec.get("rm_shaders") else \
        os.path.join(RUN, "build/third_party/out/rm-shaders")
    summ["rm_shaders"] = spec.get("rm_shaders_note") or ("job" if spec.get("rm_shaders") else "inputs")
    # the build's id (wver1; tools/wasm_app.py build_id): the job's commit, "+N" for N overlay files and deletions
    n = int(spec.get("overlay") or 0) + len(spec.get("deletions") or [])
    env.setdefault("HULK_BUILD_ID", spec["commit"][:7] + ("+%d" % n if n else ""))
    summ["build_id"] = env["HULK_BUILD_ID"]
    # (wnet2) the lobby's address and app key the submitter shipped (wbrun/netplay.json, never a tracked file): compiled
    # into the runner; without it none (the job's workspace has no netplay.local.json)
    np = os.path.join(RUN, "wbrun/netplay.json")
    env["HULK_NETPLAY_CONFIG"] = np if os.path.exists(np) else os.path.join(RUN, "wbrun/no-netplay.json")
    summ["netplay_baked"] = os.path.exists(np)
    # (wcredit1) the remastered credit's name the submitter shipped (wbrun/credits.json), likewise
    cr = os.path.join(RUN, "wbrun/credits.json")
    env["HULK_CREDITS_CONFIG"] = cr if os.path.exists(cr) else os.path.join(RUN, "wbrun/no-credits.json")
    summ["credits_baked"] = os.path.exists(cr)
    snap, bind = wasm_inputs(spec, summ, env)
    env["HULK_WASM_SNAP"], env["HULK_WASM_BINDINGS"] = snap, bind
    lock, lin = lock_lineage(spec["lineage"], summ)
    out = os.path.join(lin, "out")
    env["HULK_WASM_DIR"] = out
    os.makedirs(out, exist_ok=True)
    summ["toolchain"] = {"llvm": subprocess.run([os.path.join(llvm, "clang"), "--version"], capture_output=True,
                                                text=True).stdout.split("\n")[0],
                         "cc": subprocess.run(["/usr/bin/clang", "--version"], capture_output=True,
                                              text=True).stdout.split("\n")[0], **spec["toolchain"]}
    j = str(spec["jobs"])
    sys.path.insert(0, os.path.join(RUN, "tools"))
    import wasm_app
    if spec["target"] in ("app", "appimage", "windows"):
        env["HULK_WASM_GFX"] = "1"
        stamp = wasm_app.inputs_stamp(env)
        try:
            old = json.load(open(os.path.join(out, wasm_app.STAMP)))
        except (OSError, ValueError):
            old = None
        summ["compile"] = "hooked TUs only (inputs unchanged)" if old == stamp and os.path.exists(
            os.path.join(out, "compile.json")) else "every TU"
        run([PY, "tools/wasm_app.py", "build", "--jobs", j], env, summ, "build")
        exe = os.path.join(out, "hulk-app")
    else:
        stamp = wasm_app.inputs_stamp(env)
        sp = os.path.join(out, wasm_app.STAMP)
        try:
            old = json.load(open(sp))
        except (OSError, ValueError):
            old = None
        if old == stamp and os.path.exists(os.path.join(out, "compile.json")):
            summ["compile"] = "skipped (inputs unchanged)"
        else:
            summ["compile"] = "every TU"
            if os.path.exists(sp):
                os.remove(sp)
            run([PY, "tools/wasm_port.py", "compile", "--jobs", j], env, summ, "compile")
            rep = json.load(open(os.path.join(out, "compile.json")))
            if rep.get("failed"):
                fail(summ, "%d TUs failed to compile (first: %s)" % (
                    len(rep["failed"]), str(next(iter(rep["failed"].items())))[:300]), 4)
            with open(sp, "w") as f:
                json.dump(stamp, f, indent=1)
        run([PY, "tools/wasm_port.py", "link"], env, summ, "link")
        run([PY, "tools/wasm_port.py", "aot", "--jobs", j], env, summ, "aot")
        exe = os.path.join(out, "hulk-aot")
    if summ["compile"] == "every TU":
        prune_ir(env, out)
    os.makedirs(OUTD, exist_ok=True)
    if spec["target"] == "appimage":
        dst = linux_appimage(spec, summ, env, out, lin)
        lock.close()
        return dst
    if spec["target"] == "windows":
        dst = windows_app(spec, summ, env, out, lin)
        lock.close()
        return dst
    dst = os.path.join(OUTD, os.path.basename(exe))
    shutil.copy2(exe, dst)
    summ["exe_sha1"] = sha_file(exe)
    for f in ("link.json",):
        if os.path.exists(os.path.join(out, f)):
            shutil.copy2(os.path.join(out, f), os.path.join(OUTD, f))
    if spec.get("keep_wasm"):
        shutil.copy2(os.path.join(out, "hulk.wasm"), os.path.join(OUTD, "hulk.wasm"))
    rep = json.load(open(os.path.join(out, "compile.json")))
    with open(os.path.join(OUTD, "compile-summary.json"), "w") as f:
        json.dump({k: rep.get(k) for k in ("tus", "compiled", "functions", "failed")}, f, indent=1)
    if spec["target"] == "app" and spec.get("bundle"):
        app = os.path.join(RUN, "build", "wb-bundle", "Hulk.app")
        run([PY, "tools/wasm_app.py", "bundle", "--exe", exe, "--out", app], env, summ, "bundle")
        shutil.move(app, os.path.join(OUTD, "Hulk.app"))
    lock.close()            # (the tests run on the copy in OUTD: the lineage is free for the next build)
    return dst


def linux_tp(spec, summ):
    """(wappimg1) wbrun/linux-tp.tgz (the Linux build's third-party sources, wasm_build_job.linux_tp) unpacked once per
    host into WB/linux/tp-KEY; the 3 most recently used kept."""
    tgz = os.path.join(RUN, "wbrun/linux-tp.tgz")
    base = os.path.join(WB, "linux")
    os.makedirs(base, exist_ok=True)
    d = os.path.join(base, "tp-" + spec["linux_tp"])
    with open(os.path.join(base, ".tp.lock"), "w") as lk:
        fcntl.flock(lk, fcntl.LOCK_EX)
        if not os.path.exists(os.path.join(d, ".complete")):
            t = time.time()
            shutil.rmtree(d + ".tmp", ignore_errors=True)
            with tarfile.open(tgz) as tf:
                tf.extractall(d + ".tmp")
            open(os.path.join(d + ".tmp", ".complete"), "w").close()
            shutil.rmtree(d, ignore_errors=True)
            os.replace(d + ".tmp", d)
            log("linux third-party sources %s unpacked in %.0f s" % (spec["linux_tp"], time.time() - t))
        os.utime(d)
        old = sorted((os.path.getmtime(os.path.join(base, n)), n) for n in os.listdir(base)
                     if n.startswith("tp-") and not n.endswith(".tmp"))
        for _, n in old[:-3]:
            shutil.rmtree(os.path.join(base, n), ignore_errors=True)
    return d


def overlay_dirs(dst, srcs):
    """DST: a directory of symlinks joining the trees SRCS (a name in several is joined again when all are
    directories, else the first's)."""
    os.makedirs(dst)
    names = sorted({n for s in srcs if os.path.isdir(s) for n in os.listdir(s)})
    for n in names:
        have = [os.path.join(s, n) for s in srcs if os.path.lexists(os.path.join(s, n))]
        if len(have) > 1 and all(os.path.isdir(h) for h in have):
            overlay_dirs(os.path.join(dst, n), have)
        else:
            os.symlink(have[0], os.path.join(dst, n))


def linux_appimage(spec, summ, env, out, lin):
    """(wappimg1; docs/wasm-port.md "The AppImage") the x86-64 Linux app cross-built from the app build's hulk.wasm
    (tools/wasm_linux.py with HULK_LINUX_SYSROOT) and packed as wb-out/Hulk-x86_64.AppImage. Sysroot, build-host tools
    and the AppImage runtime come from tools/linux_cross.py's cache, WB/linux; SDL and bgfx are kept in the lineage's
    linux/ while their key holds."""
    tpd = linux_tp(spec, summ)
    b = os.path.join(RUN, "build", "third_party")
    inputs_tp = os.path.realpath(b)
    os.unlink(b)
    overlay_dirs(b, [tpd, inputs_tp])       # (the Linux sources first: full bx / bimg / bgfx over the inputs' headers)
    cache = os.path.join(WB, "linux")
    run([PY, "tools/linux_cross.py", "all", "--cache", cache], env, summ, "linux-cross")
    sys.path.insert(0, os.path.join(RUN, "tools"))
    import linux_cross
    sysroot, tools, runtime = linux_cross.sysroot(cache), linux_cross.tools(cache), linux_cross.runtime(cache)
    lenv = dict(env, HULK_LINUX_SYSROOT=sysroot, HULK_LINUX_OUT=os.path.join(lin, "linux"),
                PATH=os.path.join(tools, "bin") + os.pathsep + env.get("PATH", ""))
    for k in ("HULK_FFMPEG_INCLUDE", "CC", "CXX", "AR"):
        lenv.pop(k, None)
    summ["linux"] = {"sysroot": os.path.basename(sysroot), "tools": os.path.basename(tools),
                     "runtime": os.path.basename(runtime), "tp": spec["linux_tp"]}
    j = str(spec["jobs"])
    run([PY, "tools/wasm_linux.py", "prep", "--wasm-dir", out], lenv, summ, "linux-prep")
    ffv = os.path.join(lin, "linux/ffmpeg/include/libavcodec/version_major.h")
    if not (os.path.exists(ffv) and re.search(r"LIBAVCODEC_VERSION_MAJOR\s+62\b", open(ffv).read())):
        fail(summ, "linux prep: FFmpeg's headers are not FFmpeg 8's (%s)" % ffv, 4)
    kb = "%s %s %s" % (spec["linux_tp"], os.path.basename(sysroot), sha_file(os.path.join(RUN, "tools/wasm_linux.py")))
    run([PY, "tools/wasm_linux.py", "sdl", "--jobs", j, "--key", hashlib.sha1(("sdl " + kb).encode()).hexdigest()[:16]],
        lenv, summ, "linux-sdl")
    kg = kb + " " + sha_file(os.path.join(RUN, "tools/wine_gfx.py"))
    run([PY, "tools/wasm_linux.py", "bgfx", "--jobs", j, "--key", hashlib.sha1(("bgfx " + kg).encode()).hexdigest()[:16]],
        lenv, summ, "linux-bgfx")
    run([PY, "tools/wasm_linux.py", "build", "--jobs", j], lenv, summ, "linux-build")
    dst = os.path.join(OUTD, "Hulk-x86_64.AppImage")
    run([PY, "tools/wasm_linux.py", "appimage", "--out", dst, "--runtime", runtime], lenv, summ, "appimage")
    run([PY, "tools/wasm_linux.py", "check", os.path.join(lin, "linux/hulk-app"), "--appimage", dst, "--json",
         os.path.join(OUTD, "linux-check.json")], lenv, summ, "linux-check")
    for f in ("sdl-build.log", "build.json"):
        p = os.path.join(lin, "linux", f)
        if os.path.exists(p):
            shutil.copy2(p, os.path.join(OUTD, "linux-" + f))
    summ["exe_sha1"] = sha_file(dst)
    rep = json.load(open(os.path.join(out, "compile.json")))
    with open(os.path.join(OUTD, "compile-summary.json"), "w") as f:
        json.dump({k: rep.get(k) for k in ("tus", "compiled", "functions", "failed")}, f, indent=1)
    return dst


def windows_app(spec, summ, env, out, lin):
    """(wwin1; docs/wasm-port.md "The Windows app") the x86-64 Windows app cross-built from the app build's hulk.wasm by
    llvm-mingw (tools/win_cross.py, cached in WB/windows; tools/wasm_windows.py) and zipped as wb-out/Hulk-windows-x64.zip.
    SDL and bgfx are kept in the lineage's windows/ while their key holds. With tests: the macOS app of the same build
    (wb-out/hulk-app) is the control and hulk.exe runs under the host's Wine (wbwin/hulk-wine): returns that wrapper."""
    tpd = linux_tp(spec, summ)
    b = os.path.join(RUN, "build", "third_party")
    inputs_tp = os.path.realpath(b)
    os.unlink(b)
    overlay_dirs(b, [tpd, inputs_tp])
    cache = os.path.join(WB, "windows")
    run([PY, "tools/win_cross.py", "all", "--cache", cache], env, summ, "win-cross")
    sys.path.insert(0, os.path.join(RUN, "tools"))
    import win_cross
    tc, tools = win_cross.toolchain(cache), win_cross.tools(cache)
    wout = os.path.join(lin, "windows")
    wenv = dict(env, HULK_WIN_TOOLCHAIN=tc, HULK_WIN_OUT=wout,
                PATH=os.path.join(tools, "bin") + os.pathsep + env.get("PATH", ""))
    for k in ("HULK_FFMPEG_INCLUDE", "CC", "CXX", "AR", "HULK_LINUX_SYSROOT", "HULK_LINUX_OUT"):
        wenv.pop(k, None)
    summ["windows"] = {"toolchain": os.path.basename(tc), "tools": os.path.basename(tools), "tp": spec["linux_tp"]}
    j = str(spec["jobs"])
    run([PY, "tools/wasm_windows.py", "prep", "--wasm-dir", out], wenv, summ, "win-prep")
    kb = "%s %s %s" % (spec["linux_tp"], os.path.basename(tc), sha_file(os.path.join(RUN, "tools/wasm_windows.py")))
    run([PY, "tools/wasm_windows.py", "sdl", "--jobs", j, "--key", hashlib.sha1(("sdl " + kb).encode()).hexdigest()[:16]],
        wenv, summ, "win-sdl")
    kg = kb + " " + sha_file(os.path.join(RUN, "tools/wine_gfx.py"))
    run([PY, "tools/wasm_windows.py", "bgfx", "--jobs", j, "--key", hashlib.sha1(("bgfx " + kg).encode()).hexdigest()[:16]],
        wenv, summ, "win-bgfx")
    run([PY, "tools/wasm_windows.py", "build", "--jobs", j], wenv, summ, "win-build")
    exe = os.path.join(wout, "hulk.exe")
    dst = os.path.join(OUTD, "Hulk-windows-x64.zip")
    run([PY, "tools/wasm_windows.py", "zip", "--exe", exe, "--out", dst], wenv, summ, "win-zip")
    run([PY, "tools/wasm_windows.py", "check", exe, "--json", os.path.join(OUTD, "windows-check.json")], wenv, summ,
        "win-check")
    for f in ("sdl-build.log", "build.json", "hulk.pdb"):
        p = os.path.join(wout, f)
        if os.path.exists(p):
            shutil.copy2(p, os.path.join(OUTD, ("windows-" + f) if f != "hulk.pdb" else f))
    summ["exe_sha1"] = sha_file(exe)
    summ["zip_sha1"] = sha_file(dst)
    rep = json.load(open(os.path.join(out, "compile.json")))
    with open(os.path.join(OUTD, "compile-summary.json"), "w") as f:
        json.dump({k: rep.get(k) for k in ("tus", "compiled", "functions", "failed")}, f, indent=1)
    if not spec.get("tests"):
        return dst
    # the control: this build's macOS app (the same hulk.wasm)
    mac = os.path.join(OUTD, "hulk-app")
    shutil.copy2(os.path.join(out, "hulk-app"), mac)
    spec.setdefault("exes", {})["ctl"] = os.path.relpath(mac, RUN)
    return wine_wrapper(exe, summ)


def wine_wrapper(exe, summ):
    """(wwin1) RUN/wbwin/hulk-wine: runs a copy of hulk.exe under the host's Wine (the Wine build's: Whisky's wine64) in
    a private prefix cloned from the host's template (tools/wine_replay_job.py); paths stay Unix paths (Wine's
    drive-relative Z:)."""
    import wine_replay_job
    import wine_run
    wine = os.environ.get("WINE") or next((p for p in (os.path.expanduser(q) for q in (
        "~/Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine/bin/wine64",
        "~/wine-whisky/Wine/bin/wine64")) if os.path.exists(p)), None)
    if not wine:
        fail(summ, "no Wine on this host (~/wine-whisky/Wine/bin/wine64): the Windows test needs one", 4)
    wine_run.WINE = wine
    d = fresh(os.path.join(RUN, "wbwin"))
    shutil.copy2(exe, os.path.join(d, "hulk.exe"))
    tpl = wine_replay_job.ensure_template(wine)
    prefix = os.path.join(d, "wineprefix")
    for flags in ("-Rcp", "-Rp"):
        if subprocess.run(["cp", flags, tpl, prefix], capture_output=True).returncode == 0:
            break
    w = os.path.join(d, "hulk-wine")
    with open(w, "w") as f:
        f.write(WINE_WRAPPER % {"py": PY, "prefix": prefix, "wine": wine, "exe": os.path.join(d, "hulk.exe")})
    os.chmod(w, 0o755)
    summ["wine"] = wine
    WINE_SERVERS.append((os.path.join(os.path.dirname(wine), "wineserver"), prefix))
    return w


WINE_SERVERS = []
# the wrapper: the image's paths as Windows sees them on a PC (drive letter, backslashes: Wine's Z: is the Mac's /),
# so the runner's own path handling runs, the replay source's second colon included
WINE_WRAPPER = r"""#!%(py)s
import os, sys
def w(p):
    return "Z:" + p.replace("/", "\\") if p.startswith("/") else p
env = dict(os.environ, WINEPREFIX=%(prefix)r, WINEDEBUG=os.environ.get("HULK_WINEDEBUG", "fixme-all"),
           WINEDLLOVERRIDES="mscoree,mshtml=")
for k, v in list(env.items()):
    if k.startswith("HULK_") and k.endswith(("_DIR", "_FILE", "_XBE")):
        env[k] = w(v)
src = env.get("HULK_INPUT_SOURCE", "")
if src.startswith("replay:"):
    env["HULK_INPUT_SOURCE"] = "replay:" + w(src[7:])
os.execve(%(wine)r, [%(wine)r, %(exe)r] + [w(a) for a in sys.argv[1:]], env)
"""


def wine_stop():
    for ws, prefix in WINE_SERVERS:
        subprocess.run([ws, "-k"], env=dict(os.environ, WINEPREFIX=prefix), capture_output=True)


def on_term(sig, _frame):
    """(wqgpu1) A cancelled or timed-out job gets SIGTERM on its process group, but the images run in sessions of
    their own (free_run, native_replay.py run): kill every process started from this run directory first, or an app
    outlives its job (and keeps the host's GPU; an orphan of a cancelled job ran 17 h on mac2, 11-23)."""
    wine_stop()
    subprocess.run(["pkill", "-9", "-f", RUN + "/"], capture_output=True)
    log("signal %d: the run's images killed" % sig)
    sys.exit(128 + sig)


def main():
    import signal
    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGHUP, on_term)
    t0 = time.time()
    spec = json.load(open(os.path.join(RUN, "wbrun/spec.json")))
    summ = {"host": os.environ.get("JOBQ_HOST"), "job": os.environ.get("JOBQ_JOB"), "commit": spec["commit"],
            "target": spec["target"], "lineage": spec.get("lineage"), "steps": {}, "result": "running"}
    write_summary(summ)
    inputs = os.path.join(WB, "inputs-" + spec["inputs_stamp"])
    if not os.path.exists(os.path.join(inputs, ".complete")):
        fail(summ, "inputs %s missing on this host" % spec["inputs_stamp"])
    os.utime(inputs)
    for rel in spec.get("deletions", []):         # (--workspace: files HEAD has and the workspace lacks)
        p = os.path.normpath(os.path.join(RUN, rel))
        if p.startswith(RUN + os.sep) and os.path.isfile(p) and not os.path.islink(p):
            os.remove(p)
    link_build(inputs)
    exes = {role: os.path.join(RUN, p) for role, p in (spec.get("exes") or {}).items()}
    for p in exes.values():
        os.chmod(p, 0o755)
    if spec["target"] != "none":
        exes["cand"] = build(spec, summ, inputs)
        if spec["target"] == "windows" and spec.get("exes", {}).get("ctl"):      # (wwin1: the same build's macOS app)
            exes["ctl"] = os.path.join(RUN, spec["exes"]["ctl"])
        summ["build_wall_s"] = round(time.time() - t0, 1)
        for f in WINPUT_LOCKS:
            f.close()
    ok = True
    if spec.get("tests"):
        try:        # one image at a time from here: give the other slots back (jobq_run.py probe reads .jq-slots)
            with open(os.path.join(os.environ.get("JOBQ_RUN_DIR") or RUN, ".jq-slots"), "w") as f:
                f.write("1\n")
        except OSError as e:
            log("could not release slots: %s" % e)
        ok = run_tests(spec, exes, summ)
        wine_stop()
    summ["wall_s"] = round(time.time() - t0, 1)
    summ["result"] = "ok" if ok else "tests failed"
    write_summary(summ)
    log("done in %.0f s: %s" % (summ["wall_s"], summ["result"]))
    if not ok:
        sys.exit(5)


if __name__ == "__main__":
    main()
