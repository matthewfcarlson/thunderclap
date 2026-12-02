#!/usr/bin/env python3
"""Shared job queue and scheduler: heavy compute spread over this machine and the remote Macs (docs/compute.md).

  jobq.py submit --name AGENT [--needs equiv|msvc|clang|wine|xemu|wasm|gpu|any] [--files PATH|SRC=DEST ...] [--dirty]
                 [--out PATH ...] [--limit S] [--slots N] [--attempts N] [--prio N] -- CMD...      prints the job id
  jobq.py submit-many FILE [same options]   FILE: jsonl ({"cmd": [...], "files": [...], "out": [...], ...}) or one
                                            shell command per line; prints one id per line
  jobq.py wait ID|A-B|--name AGENT [--timeout S]   exit 0 when all are done, 1 when any failed/gave up, 2 on timeout
  jobq.py status [--name AGENT] [--all]   |  result ID [--json]  |  cancel ID... | --name AGENT --all
  jobq.py hosts | daemon | ensure | gc | init-hosts

A job runs on a host with the needed capability in a fresh clone of "git archive HEAD tools include tests config src"
plus the job's overlay files (uncommitted sources; --dirty overlays every modified/untracked file of those
directories). build/, isos/, farm/, docs/ ... are symlinks to the host's own checkout. The command's
output, the --out paths and the exit code come back to build/jobs/out/ID/. State and hosts: build/jobs/.
"""
import argparse
import fcntl
import hashlib
import io
import json
import re
import os
import shlex
import shutil
import sqlite3
import subprocess
import sys
import tarfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
JOBS = os.environ.get("JOBQ_DIR") or os.path.join(ROOT, "build/jobs")
DB = os.path.join(JOBS, "queue.sqlite")
OUT = os.path.join(JOBS, "out")
STORE = os.path.join(JOBS, "store")
CACHE = os.path.join(JOBS, "cache")
LOCK = os.path.join(JOBS, "daemon.lock")
PIDF = os.path.join(JOBS, "daemon.pid")
DLOG = os.path.join(JOBS, "daemon.log")
HOSTS_STATE = os.path.join(JOBS, "hosts-state.json")
BASE_PATHS = ["tools", "include", "tests", "config", "src"]   # (bink2) src too: tools read src/platform/sdl/crt/*.h; the hosts' own src snapshots were stale or missing
NEEDS = ["any", "equiv", "msvc", "clang", "wine", "wine-gfx", "xemu", "linux-x64", "wasm", "gpu"]   # (linux-x64: x86-64 Linux hosts, native replays; flt1; wasm: wasm/app builds, tools/wasm_build_job.py, wbuild1; gpu: Metal app runs on a host's GPU, at most gpu_max (1) at a time per host, wqgpu1)
TERMINAL = ("done", "failed", "gaveup", "cancelled")
SSH = ["ssh", "-o", "ConnectTimeout=20", "-o", "ServerAliveInterval=20", "-o", "ServerAliveCountMax=3",
       "-o", "BatchMode=yes"]
RUNNER_SRC = os.path.join(ROOT, "tools/jobq_run.py")
IDLE_EXIT = int(os.environ.get("JOBQ_IDLE_EXIT", "900"))
KEEP_BASES = 4
BIG_SLOTS = 4       # a queued job this big reserves the hosts it could run on (dispatch), so small jobs cannot starve it
LEND_MAX_S = 1800  # a host held for a big job lends idle slots only to jobs with a limit this short
HOLD_AFTER_S = 900  # a queued multi-slot job below BIG_SLOTS holds its hosts too once it has waited this long (else a
                    # stream of 1-slot jobs takes every slot as it frees and a 2-slot job never finds two free together)
PER_NAME_HEAD = 400  # dispatch looks at each submitter's first N queued jobs (per name, so nobody is hidden behind a long queue)
SSH_SPACING = 0.3   # seconds between new ssh connections to one host (Host.ssh_gate)
FEATURES = ["prep", "affinity", "slots_now", "add_hosts"]   # what this daemon does (hosts-state.json: submitters check)
FORBIDDEN = ("drive-backup", "blockdev-backup", "blockdev-create", "drive-mirror", "Application Support/xemu")

SCHEMA = """
CREATE TABLE IF NOT EXISTS jobs (
  id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, cmd TEXT NOT NULL, needs TEXT NOT NULL DEFAULT 'any',
  files TEXT NOT NULL DEFAULT '{}', outs TEXT NOT NULL DEFAULT '[]', base_commit TEXT, base_paths TEXT,
  limit_s INTEGER NOT NULL DEFAULT 1800, slots INTEGER NOT NULL DEFAULT 1, prio INTEGER NOT NULL DEFAULT 0,
  attempts INTEGER NOT NULL DEFAULT 0, max_attempts INTEGER NOT NULL DEFAULT 3, state TEXT NOT NULL DEFAULT 'queued',
  host TEXT, tried TEXT NOT NULL DEFAULT '[]', submitted REAL, started REAL, finished REAL, exit_code INTEGER,
  reason TEXT, wall REAL, pin TEXT, cancel INTEGER NOT NULL DEFAULT 0, out_dir TEXT, log_path TEXT, prep TEXT,
  affinity TEXT, affinity_until REAL, slots_now INTEGER);
CREATE INDEX IF NOT EXISTS jobs_state ON jobs(state, id);
CREATE INDEX IF NOT EXISTS jobs_name ON jobs(name, id);
"""


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, file=sys.stderr, flush=True)


def conn():
    os.makedirs(JOBS, exist_ok=True)
    c = sqlite3.connect(DB, timeout=60)
    c.row_factory = sqlite3.Row
    c.execute("PRAGMA journal_mode=WAL")
    c.execute("PRAGMA synchronous=NORMAL")
    c.executescript(SCHEMA)
    for col in ("pin TEXT", "prep TEXT", "affinity TEXT", "affinity_until REAL", "slots_now INTEGER"):
        try:
            c.execute("ALTER TABLE jobs ADD COLUMN " + col)
        except sqlite3.OperationalError:
            pass
    return c


def jget(job, k, default=None):
    """A field of a job given as a dict or a sqlite3.Row (rows only carry the columns their query selected)."""
    try:
        v = job[k]
    except (KeyError, IndexError):
        return default
    return default if v is None else v


# ---------------------------------------------------------------------------------------------------- safety

INPUT_GUARD = re.compile(r"(tree_tu\.py\s+(verify|check)|x64_gate\.py\s+check)\b")


def guard(argv, needs="any"):
    """Reason to refuse a command, or None. xemu only ever runs with -snapshot, never on this machine, and never
    with an operation that writes the disk image or touches the user's xemu settings."""
    s = " ".join(argv).lower()
    for f in FORBIDDEN:
        if f.lower() in s:
            return "forbidden xemu operation %r" % f
    if needs == "xemu" or "xemu" in s:
        if "-snapshot" not in argv:
            return "xemu jobs must pass -snapshot as its own argument"
    return None


# ---------------------------------------------------------------------------------------------------- overlay files

def _walk(path):
    if os.path.isdir(path):
        for d, dirs, fs in os.walk(path):
            dirs[:] = [x for x in dirs if x not in ("__pycache__", ".git")]
            for f in fs:
                if f != ".DS_Store" and not f.endswith(".pyc"):
                    yield os.path.join(d, f)
    elif os.path.exists(path):
        yield path


def store_file(src):
    h = hashlib.sha1()
    with open(src, "rb") as f:
        data = f.read()
    h.update(data)
    sha = h.hexdigest()
    os.makedirs(STORE, exist_ok=True)
    dst = os.path.join(STORE, sha)
    if not os.path.exists(dst):
        tmp = "%s.%d" % (dst, os.getpid())
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, dst)
    return sha


def collect_files(specs, dirty=False, base_paths=BASE_PATHS):
    """Snapshot working-tree files into the content store: {dest relative to the workspace: [sha, mode]}."""
    files = {}
    for sp in specs or []:
        src, _, dest = sp.partition("=")
        srcp = src if os.path.isabs(src) else os.path.join(os.getcwd(), src)
        if not os.path.exists(srcp):
            srcp = os.path.join(ROOT, src)
        if not os.path.exists(srcp):
            raise SystemExit("--files: %s does not exist" % src)
        for f in _walk(srcp):
            if dest:
                rel = dest if not os.path.isdir(srcp) else os.path.join(dest, os.path.relpath(f, srcp))
            else:
                rel = os.path.relpath(os.path.realpath(f) if not f.startswith(ROOT) else f, ROOT)
                if rel.startswith(".."):
                    raise SystemExit("--files: %s is outside the checkout (use SRC=DEST)" % f)
            files[rel] = [store_file(f), os.stat(f).st_mode & 0o777]
    if dirty:
        out = subprocess.run(["git", "status", "--porcelain", "-uall", "--"] + base_paths, cwd=ROOT,
                             capture_output=True, text=True).stdout
        for l in out.splitlines():
            st, path = l[:2], l[3:].split(" -> ")[-1].strip('"')
            if "D" in st or path.endswith(".pyc") or "__pycache__" in path:
                continue
            f = os.path.join(ROOT, path)
            if os.path.isfile(f) and os.path.getsize(f) <= 8 << 20:
                files[path] = [store_file(f), os.stat(f).st_mode & 0o777]
    return files


def payload_tar(files):
    """Overlay files as an uncompressed tar (empty bytes when there are none)."""
    if not files:
        return b""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as t:
        for rel, (sha, mode) in sorted(files.items()):
            p = os.path.join(STORE, sha)
            ti = tarfile.TarInfo(rel)
            ti.size, ti.mode, ti.mtime = os.path.getsize(p), mode or 0o644, 0
            with open(p, "rb") as f:
                t.addfile(ti, f)
    return buf.getvalue()


def base_key(commit, paths):
    out = subprocess.run(["git", "ls-tree", commit, "--"] + list(paths), cwd=ROOT, capture_output=True, text=True,
                         check=True).stdout
    return hashlib.sha1(out.encode()).hexdigest()[:16]


def base_tar(commit, paths, key):
    p = os.path.join(CACHE, "base-%s.tgz" % key)
    if not os.path.exists(p):
        os.makedirs(CACHE, exist_ok=True)
        tmp = p + ".%d" % os.getpid()
        # no shell pipe: `git archive | gzip` reported gzip's status, so a git archive that died part-way left a
        # truncated base (mac2 11-10: config/ and include/ only, tools/ and src/ symlinked to the host's old checkout)
        with open(tmp, "wb") as f:
            ga = subprocess.Popen(["git", "archive", commit, "--"] + list(paths), cwd=ROOT, stdout=subprocess.PIPE)
            gz = subprocess.run(["gzip", "-1"], stdin=ga.stdout, stdout=f)
            ga.stdout.close()
            if ga.wait() or gz.returncode:
                os.unlink(tmp)
                raise Infra("git archive of the base tree failed (git %s, gzip %s)" % (ga.returncode, gz.returncode))
        with tarfile.open(tmp, "r:gz") as tf:
            tops = {m.name.split("/", 1)[0] for m in tf}
        if not set(paths) <= tops:
            os.unlink(tmp)
            raise Infra("base tree %s lacks %s" % (key, sorted(set(paths) - tops)))
        os.replace(tmp, p)
        old = sorted((os.path.join(CACHE, n) for n in os.listdir(CACHE) if n.startswith("base-")),
                     key=os.path.getmtime, reverse=True)
        for o in old[KEEP_BASES:]:
            try:
                os.unlink(o)
            except OSError:
                pass
    os.utime(p)
    return p


# ---------------------------------------------------------------------------------------------------- submit & CLI

def head_commit():
    head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True,
                          check=True).stdout.strip()
    # Lanes push side-ref commits to origin/main, so the shared checkout's main can lag it; a job based on a stale HEAD
    # runs old tools and TUs (11-19: equiv.py without the D153 guard). Warn (from the last fetch; no network here).
    p = subprocess.run(["git", "rev-list", "--count", "HEAD..origin/main"], cwd=ROOT, capture_output=True, text=True)
    if p.returncode == 0 and p.stdout.strip() not in ("", "0"):
        sys.stderr.write("jobq: warning: local main is %s commit(s) behind origin/main; the job is based on %s. "
                         "Run `build/venv/bin/python tools/sync_main.py` first.\n" % (p.stdout.strip(), head[:9]))
    return head


def make_job(name, cmd, needs="any", files=None, outs=None, limit=1800, slots=1, attempts=3, prio=0,
             commit=None, paths=None, pin=None, prep=None, affinity=None, affinity_wait=0):
    """PIN: the only host the job may run on. PREP: argv run on this machine by the daemon before each attempt, "{host}"
    replaced by the chosen host's name (it puts host-specific inputs there: `wine_build_job.py prep`); a non-zero exit
    is an infrastructure failure (the attempt is retried, preferably elsewhere). AFFINITY: the host the job would rather
    run on (where its state is); for AFFINITY_WAIT seconds after submission no other host takes it, after that any
    host may, the affinity host still first when it has room."""
    if needs not in NEEDS:
        raise SystemExit("--needs must be one of %s" % ", ".join(NEEDS))
    if not cmd:
        raise SystemExit("no command")
    why = guard(cmd, needs)
    if why:
        raise SystemExit("refused: " + why)
    if INPUT_GUARD.search(" ".join(cmd)):
        # (tool2, D10) a tree_tu.py verify / check or x64_gate.py check job must ship the local edits it reads, or
        # say --head-only; the job gets the local digests to print against its own (tree_tu.submit_guard)
        import tree_tu
        extra = tree_tu.submit_guard(cmd, files or {}, commit or head_commit())
        if extra:
            files = dict(files or {}, **extra)
    xb_ = os.path.join(ROOT, "build", "xbsymbols.txt")
    if os.path.exists(xb_) and ".inputs/xbsymbols.txt" not in (files or {}):
        # (integ2, D101) every job gets the laptop's XDK symbol list (a local input made from the player's XBE, as the
        # Wine build ships it): equiv.py binds XDK names with it and refuses to run without it
        files = dict(files or {}, **{".inputs/xbsymbols.txt": [store_file(xb_), 0o644]})
    return dict(name=name, cmd=json.dumps(cmd), needs=needs, files=json.dumps(files or {}),
                outs=json.dumps(outs or []), limit_s=int(limit), slots=max(1, int(slots)),
                max_attempts=max(1, int(attempts)), prio=int(prio), base_commit=commit,
                base_paths=json.dumps(paths or BASE_PATHS), submitted=time.time(), pin=pin,
                prep=json.dumps(prep) if prep else None, affinity=affinity,
                affinity_until=(time.time() + affinity_wait) if affinity else None)


def insert_jobs(jobs):
    ids = []
    c = conn()
    with c:
        for j in jobs:
            cols = ",".join(j)
            cur = c.execute("INSERT INTO jobs (%s) VALUES (%s)" % (cols, ",".join("?" * len(j))), list(j.values()))
            ids.append(cur.lastrowid)
    c.close()
    return ids


def submit_jobs(jobs, ensure_daemon=True):
    ids = insert_jobs(jobs)
    if ensure_daemon and not os.environ.get("JOBQ_NO_DAEMON"):
        ensure()
    return ids


def split_dashdash(argv):
    if "--" in argv:
        i = argv.index("--")
        return argv[:i], argv[i + 1:]
    return argv, []


def add_job_opts(p):
    p.add_argument("--name", required=True, help="submitter (agent) name")
    p.add_argument("--needs", default="any", choices=NEEDS)
    p.add_argument("--files", nargs="*", default=[], help="working-tree files/dirs to overlay (PATH or SRC=DEST)")
    p.add_argument("--dirty", action="store_true", help="overlay every modified/untracked file under tools include tests config src")
    p.add_argument("--out", nargs="*", default=[], help="paths (relative to the workspace) to fetch")
    p.add_argument("--limit", type=int, default=1800, help="wall-clock seconds per attempt")
    p.add_argument("--slots", type=int, default=1, help="cpu slots the job uses on a host")
    p.add_argument("--attempts", type=int, default=3)
    p.add_argument("--prio", type=int, default=0)
    p.add_argument("--host", help="run only on this host (debugging)")
    p.add_argument("--affinity", help="prefer this host: only it may take the job for --affinity-wait seconds")
    p.add_argument("--affinity-wait", type=float, default=0)
    p.add_argument("--base", nargs="*", default=BASE_PATHS, help="tracked paths of the base workspace")


def cmd_submit(a, cmd):
    commit = head_commit()
    files = collect_files(a.files, a.dirty, a.base)
    j = make_job(a.name, cmd, a.needs, files, a.out, a.limit, a.slots, a.attempts, a.prio, commit, a.base, a.host,
                 affinity=a.affinity, affinity_wait=a.affinity_wait)
    print(submit_jobs([j])[0])
    return 0


def cmd_submit_many(a, _cmd):
    commit = head_commit()
    base_files = collect_files(a.files, a.dirty, a.base)
    jobs = []
    for l in open(a.file):
        l = l.strip()
        if not l or l.startswith("#"):
            continue
        if l.startswith("{"):
            d = json.loads(l)
            cmd = d["cmd"] if isinstance(d["cmd"], list) else shlex.split(d["cmd"])
            f = dict(base_files)
            f.update(collect_files(d.get("files"), False, a.base))
            jobs.append(make_job(d.get("name", a.name), cmd, d.get("needs", a.needs), f, d.get("out", a.out),
                                 d.get("limit", a.limit), d.get("slots", a.slots), d.get("attempts", a.attempts),
                                 d.get("prio", a.prio), commit, a.base))
        else:
            jobs.append(make_job(a.name, shlex.split(l), a.needs, base_files, a.out, a.limit, a.slots, a.attempts,
                                 a.prio, commit, a.base))
    for i in submit_jobs(jobs):
        print(i)
    return 0


def parse_ids(specs):
    ids = []
    for s in specs:
        for part in s.split(","):
            if "-" in part:
                lo, hi = part.split("-")
                ids += range(int(lo), int(hi) + 1)
            elif part:
                ids.append(int(part))
    return ids


def select_ids(c, a):
    ids = parse_ids(getattr(a, "ids", []) or [])
    if getattr(a, "name", None):
        ids += [r[0] for r in c.execute("SELECT id FROM jobs WHERE name=? AND state NOT IN %s" % str(TERMINAL), (a.name,))]
    return sorted(set(ids))


def cmd_wait(a, _c):
    c = conn()
    ids = select_ids(c, a)
    if not ids:
        print("nothing to wait for")
        return 0
    t0, pending, last, bad = time.time(), set(ids), 0, 0
    while pending:
        rows = c.execute("SELECT id,state,exit_code,host,reason FROM jobs WHERE id IN (%s)" % ",".join(map(str, sorted(pending)))).fetchall()
        for r in rows:
            if r["state"] in TERMINAL:
                pending.discard(r["id"])
                bad += r["state"] != "done"
                if not a.quiet:
                    print("%d %s exit=%s host=%s%s" % (r["id"], r["state"], r["exit_code"], r["host"],
                                                       " (%s)" % r["reason"] if r["reason"] else ""), flush=True)
        if not pending:
            break
        if a.timeout and time.time() - t0 > a.timeout:
            print("timeout, %d still pending" % len(pending), file=sys.stderr)
            return 2
        if not os.environ.get("JOBQ_NO_DAEMON") and time.time() - last > 30:
            ensure()
            last = time.time()
        time.sleep(1)
    return 1 if bad else 0


def fmt_age(t):
    return "-" if not t else "%ds" % (time.time() - t)


def cmd_status(a, _c):
    c = conn()
    q = "SELECT name,state,count(*) n FROM jobs %s GROUP BY name,state ORDER BY name"
    rows = c.execute(q % ("WHERE name=?" if a.name else ""), (a.name,) if a.name else ()).fetchall()
    by = {}
    for r in rows:
        by.setdefault(r["name"], {})[r["state"]] = r["n"]
    for n, d in by.items():
        if a.all or any(s not in TERMINAL for s in d):
            print("%-14s %s" % (n, "  ".join("%s=%d" % kv for kv in sorted(d.items()))))
    if not by:
        print("no jobs")
    run = c.execute("SELECT id,name,host,started,attempts,cmd,slots,slots_now,limit_s FROM jobs WHERE state='running'" +
                    (" AND name=?" if a.name else "") + " ORDER BY started LIMIT 40", (a.name,) if a.name else ()).fetchall()
    for r in run:
        sl = "%d slots" % r["slots"] if r["slots_now"] is None else "%d of %d slots" % (r["slots_now"], r["slots"])
        print("  running %d %s on %s for %s of %ds (attempt %d, %s): %s" % (
            r["id"], r["name"], r["host"], fmt_age(r["started"]), r["limit_s"], r["attempts"], sl,
            " ".join(json.loads(r["cmd"]))[:80]))
    print_hosts()
    return 0


def print_hosts():
    try:
        st = json.load(open(HOSTS_STATE))
    except (OSError, ValueError):
        print("daemon: not running (no host state)")
        return
    age = time.time() - st["time"]
    print("daemon: %s" % ("running" if daemon_running() else "NOT running") + ", state %ds old" % age)
    for h in st["hosts"]:
        print("  %-8s %s/%s slots busy (config %s, load %.1f/%d cpu) done=%d failed=%d%s"
              % (h["name"], h["used"], h["cap"], h["cfg"], h["load"], h["ncpu"], h["ok"], h["bad"],
                 " DOWN" if h["down"] else ""))


def cmd_result(a, _c):
    c = conn()
    r = c.execute("SELECT * FROM jobs WHERE id=?", (a.id,)).fetchone()
    if not r:
        print("no such job", file=sys.stderr)
        return 3
    d = dict(r)
    od = os.path.join(OUT, str(r["id"]))
    d["outputs"] = sorted(os.path.relpath(os.path.join(dp, f), ROOT) for dp, _, fs in os.walk(od) for f in fs) if os.path.isdir(od) else []
    d["log"] = os.path.relpath(os.path.join(od, "log"), ROOT) if os.path.exists(os.path.join(od, "log")) else None
    if a.json:
        print(json.dumps(d))
    else:
        print("job %d %s exit=%s host=%s attempts=%d wall=%s%s" % (r["id"], r["state"], r["exit_code"], r["host"],
              r["attempts"], r["wall"], " reason=%s" % r["reason"] if r["reason"] else ""))
        print("log: %s" % d["log"])
        for o in d["outputs"]:
            if not o.endswith("/log"):
                print("output: %s" % o)
    return 0 if r["state"] == "done" else 1


def cmd_cancel(a, _c):
    if a.name and not a.all:
        # (D109) --name selects every unfinished job of that name: an agent meaning one batch lost its others
        print("cancel --name %s cancels ALL its unfinished jobs; pass --all to mean that, or cancel by id" % a.name)
        return 2
    c = conn()
    ids = select_ids(c, a)
    with c:
        for i in ids:
            c.execute("UPDATE jobs SET cancel=1 WHERE id=? AND state IN ('queued','running')", (i,))
            c.execute("UPDATE jobs SET state='cancelled', finished=?, reason='cancelled' WHERE id=? AND state='queued'",
                      (time.time(), i))
    print("cancelled %d job(s)" % len(ids))
    return 0


def cmd_gc(a, _c):
    c = conn()
    cutoff = time.time() - a.days * 86400
    rows = c.execute("SELECT id FROM jobs WHERE state IN %s AND finished<?" % str(TERMINAL), (cutoff,)).fetchall()
    for r in rows:
        shutil.rmtree(os.path.join(OUT, str(r["id"])), ignore_errors=True)
    used = set()
    for r in c.execute("SELECT files FROM jobs WHERE state IN ('queued','running') OR finished>=?", (cutoff,)):
        used |= {v[0] for v in json.loads(r["files"]).values()}
    n = 0
    if os.path.isdir(STORE):
        for f in os.listdir(STORE):
            if f not in used and os.path.getmtime(os.path.join(STORE, f)) < cutoff:
                os.unlink(os.path.join(STORE, f))
                n += 1
    with c:
        c.execute("DELETE FROM jobs WHERE state IN %s AND finished<?" % str(TERMINAL), (cutoff,))
    print("removed %d old job(s), %d stored file(s)" % (len(rows), n))
    return 0


# ---------------------------------------------------------------------------------------------------- hosts

def load_hosts():
    path = os.environ.get("JOBQ_HOSTS") or os.path.join(JOBS, "hosts.json")
    if not os.path.exists(path):
        src = os.path.join(ROOT, "build/agent-tools/hosts.json")
        hs = []
        if os.path.exists(src):
            for h in json.load(open(src))["hosts"]:
                h = dict(h)
                h.setdefault("caps", ["equiv", "msvc", "clang"])
                h.setdefault("pref", 0)
                h.setdefault("path", ["~/llvm/bin"])
                hs.append(h)
        hs.append({"name": "local", "local": True, "slots": 3, "pref": 90,
                   "caps": ["equiv", "msvc", "clang", "wine"], "path": [__import__("clang_probe").LLVM]})
        os.makedirs(JOBS, exist_ok=True)
        json.dump({"hosts": hs}, open(path, "w"), indent=1)
    return json.load(open(path))["hosts"]


class Host:
    def __init__(self, cfg):
        self.cfg = cfg
        self.name = cfg["name"]
        self.local = bool(cfg.get("local"))
        self.caps = set(cfg.get("caps", []))
        self.pref = cfg.get("pref", 90 if self.local else 0)
        self.weight = float(cfg.get("weight", 1.0))   # share of the work among equal prefs: studio 2 takes about twice mac2's load
        self.slots_cfg = cfg.get("slots", 3 if self.local else 8)
        self.min_slots = 1 if self.local else 2
        self.xemu_max = cfg.get("xemu_max", 1) if "xemu" in self.caps else 0
        self.gpu_max = cfg.get("gpu_max", 1) if "gpu" in self.caps else 0      # (wqgpu1) GPU jobs at a time
        self.take_any = cfg.get("any", True)         # false: only jobs that name one of its caps (a host without MSVC)
        self.dir = cfg.get("dir", "hulk-permute")
        self.paths = cfg.get("path", [])
        self.python = cfg.get("python", "python3")   # the host's interpreter for jobq_run.py (stdlib only, 3.9+)
        self.run_slots = {}                          # run id -> slots its job declared it still uses (probe)
        self.on_slots = None                         # Daemon.apply_slots
        self.route = None
        self.cap = self.slots_cfg
        self.used = 0
        self.xemu_used = 0
        self.gpu_used = 0
        self.load, self.ncpu = 0.0, 1
        self.lend_budget = 0
        self.fails = 0
        self.down_until = 0
        self.ok = self.bad = 0
        self.bases = set()
        self.lock = threading.Lock()      # serialises shipping a base tree
        self.gate_lock = threading.Lock()  # ssh_gate
        self.last_ssh = 0.0
        self.next_probe = 0
        self.ready = False

    @property
    def home(self):
        return ROOT if self.local else "~/" + self.dir

    def argv(self, args, route=None):
        """Command line that runs jobq_run.py with ARGS on this host."""
        if self.local:
            return [sys.executable, RUNNER_SRC] + args
        remote = '%s "$HOME/hulk-jobs/jobq_run.py" ' % self.python + " ".join(shlex.quote(x) for x in args)
        return SSH + (route or self.route) + [remote]

    def ssh_gate(self):
        """Space new ssh connections to this host SSH_SPACING apart. sshd drops connections beyond MaxStartups (10
        unauthenticated by default) with "Connection reset by peer", which bursts of dispatches (slot lending) hit."""
        if self.local:
            return
        with self.gate_lock:
            wait = self.last_ssh + SSH_SPACING - time.time()
            if wait > 0:
                time.sleep(wait)
            self.last_ssh = time.time()

    def call(self, args, stdin=None, timeout=120, route=None):
        self.ssh_gate()
        return subprocess.run(self.argv(args, route), input=stdin, capture_output=True, timeout=timeout)

    def connect(self):
        """Pick a working route, install the runner, read the load. False when unreachable."""
        if self.local:
            self.route = []
        else:
            src = open(RUNNER_SRC, "rb").read()
            for r in self.cfg["routes"]:
                try:
                    p = subprocess.run(SSH + r + ['mkdir -p "$HOME/hulk-jobs" && cat > "$HOME/hulk-jobs/jobq_run.py.new" && '
                                                  'mv "$HOME/hulk-jobs/jobq_run.py.new" "$HOME/hulk-jobs/jobq_run.py"'],
                                       input=src, capture_output=True, timeout=90)
                except subprocess.TimeoutExpired:
                    continue
                if p.returncode == 0:
                    self.route = r
                    break
            else:
                return False
        return self.probe()

    def probe(self):
        try:
            p = self.call(["probe", "slots"], timeout=60)
        except subprocess.TimeoutExpired:
            return False
        if p.returncode:
            return False
        lines = p.stdout.decode().splitlines()
        load, ncpu = lines[0].split()
        self.load, self.ncpu = float(load), int(ncpu)
        # "slots RUNID N": a running job says it now needs only N slots (wine_build_run.py before its replay)
        self.run_slots = {x.split()[1]: int(x.split()[2]) for x in lines[1:] if x.startswith("slots ") and len(x.split()) == 3}
        if self.on_slots:
            self.on_slots(self)
        foreign = max(0.0, self.load - 0.9 * self.used)
        self.cap = max(self.min_slots, min(self.slots_cfg, int(self.ncpu - foreign) + 2))
        # Idle reserved slots: a big job (a Wine build reserves 8) spends long phases on one core. While the load shows
        # reserved slots sitting idle, 1-slot jobs may borrow them, at most until the real load would reach the core count.
        self.lend_budget = 0 if self.local else max(0, min(int(self.used - self.load) - 1, self.ncpu - 1 - int(self.load)))
        self.next_probe = time.time() + 30
        self.ready = True
        return True

    def eligible(self, job, now, capacity=True, lend_only=False):
        if now < self.down_until or not self.ready:
            return False
        needs = job["needs"]
        if jget(job, "pin") and job["pin"] != self.name:
            return False
        aff = jget(job, "affinity")
        if aff and aff != self.name and now < jget(job, "affinity_until", 0):
            return False
        if needs != "any" and needs not in self.caps:
            return False
        if needs == "any" and not self.take_any:
            return False
        if needs == "xemu" or "xemu" in job["cmd"].lower():
            if self.local or self.xemu_used >= self.xemu_max:
                return False
        if needs == "gpu" and self.gpu_used >= self.gpu_max:
            return False
        if not capacity:
            return self.cap >= job["slots"] or (self.cap > 0 and (not self.local or needs == "wine-gfx"))
        if lend_only:                                         # held for a big job: only idle reserved slots are lent, and
            return (job["slots"] == 1 and self.lend_budget >= 1      # only to short jobs (long idle-looking ones
                    and jget(job, "limit_s", 1800) <= LEND_MAX_S)    # refill every freed slot and it never starts)
        if self.cap - self.used >= job["slots"]:
            return True
        if job["slots"] == 1 and self.lend_budget >= 1:      # borrow an idle reserved slot (probe)
            return True
        # an idle remote may take a job bigger than its load-sized cap (it would starve otherwise); the laptop never
        # does, except for what only it can run: it also hosts the interactive work and native gfx runs
        return self.used == 0 and self.cap > 0 and (not self.local or needs == "wine-gfx")


def holds(job, now):
    """Whether a queued job that does not fit yet reserves the hosts it could run on (dispatch's `blocked`)."""
    if job["slots"] >= BIG_SLOTS:
        return True
    return job["slots"] > 1 and now - (jget(job, "submitted", now) or now) >= HOLD_AFTER_S


def choose_host(job, hosts, now=None, blocked=()):
    """The host a queued job should go to, or None: untried hosts first, then lowest preference value (remotes before
    the laptop), then the least loaded in proportion to its slots. BLOCKED: names of hosts held for a bigger job; they
    only lend idle reserved slots (a borrowed 1-slot job is short, and lending stops once the reserved slots get busy)."""
    now = now or time.time()
    tried = json.loads(job["tried"]) if isinstance(job["tried"], str) else job["tried"]
    best, bk = None, None
    for h in hosts:
        if h.eligible(job, now, lend_only=h.name in blocked):
            k = (h.name in tried, h.name != jget(job, "affinity", h.name), h.pref, h.used / (max(1, h.cap) * h.weight))
            if bk is None or k < bk:
                best, bk = h, k
    return best


# ---------------------------------------------------------------------------------------------------- daemon

class Infra(Exception):
    """The attempt failed for a reason that is not the command's (ssh drop, timeout, missing tools): retry elsewhere."""


class Daemon:
    def __init__(self, hosts, only=None):
        self.hosts = hosts
        self.only = only         # daemon --only: hosts.json entries outside it are never added
        self.live = {}           # job id -> cancel Event
        self.cur = {}            # job id -> (host, slots it holds now): a job may lower its slots while it runs
        for h in hosts:
            h.on_slots = self.apply_slots
        self.lock = threading.Lock()
        self.idle_since = time.time()
        self.last_gc = 0
        self.last_reload, self.hosts_mtime = 0, None

    # --- state transitions (DB) ---
    def claim(self, c, job, h):
        with c:
            tried = json.loads(job["tried"]) + [h.name]
            cur = c.execute("UPDATE jobs SET state='running', host=?, attempts=attempts+1, started=?, tried=?, reason=NULL, slots_now=NULL "
                            "WHERE id=? AND state='queued'", (h.name, time.time(), json.dumps(tried), job["id"]))
        return cur.rowcount == 1

    def finish(self, jid, state, code, wall, reason, host):
        c = conn()
        with c:
            c.execute("UPDATE jobs SET state=?, exit_code=?, wall=?, reason=?, finished=?, host=? WHERE id=?",
                      (state, code, wall, reason, time.time(), host, jid))
        c.close()

    def requeue_or_giveup(self, jid, reason):
        c = conn()
        with c:
            r = c.execute("SELECT attempts,max_attempts FROM jobs WHERE id=?", (jid,)).fetchone()
            if r["attempts"] >= r["max_attempts"]:
                c.execute("UPDATE jobs SET state='gaveup', reason=?, finished=? WHERE id=?", (reason, time.time(), jid))
            else:
                c.execute("UPDATE jobs SET state='queued', reason=? WHERE id=?", (reason, jid))
        c.close()

    def apply_slots(self, h):
        """Running jobs on H that declared fewer slots (probe) give the rest back. Only ever lowered."""
        changed = []
        with self.lock:
            for runid, n in h.run_slots.items():
                try:
                    jid = int(runid.split("-a")[0])
                except ValueError:
                    continue
                cur = self.cur.get(jid)
                if cur and cur[0] is h and 1 <= n < cur[1]:
                    h.used -= cur[1] - n
                    self.cur[jid] = (h, n)
                    changed.append((jid, n, cur[1]))
        if changed:
            c = conn()
            with c:
                for jid, n, old in changed:
                    c.execute("UPDATE jobs SET slots_now=? WHERE id=?", (n, jid))
            c.close()
            for jid, n, old in changed:
                log("%s: job %d now holds %d slots (was %d)" % (h.name, jid, n, old))

    def run_prep(self, h, job):
        """The job's PREP command (host-specific inputs) for host H, on this machine."""
        argv = [h.name if x == "{host}" else x for x in json.loads(job["prep"])]
        if argv[0] in ("python", "python3"):
            argv[0] = sys.executable
        t0 = time.time()
        try:
            p = subprocess.run(argv, cwd=ROOT, capture_output=True, timeout=3600)
        except subprocess.TimeoutExpired:
            raise Infra("prep for %s timed out" % h.name)
        if p.returncode:
            raise Infra("prep for %s exit %d: %s" % (h.name, p.returncode, (p.stderr or p.stdout).decode(errors="replace")[-200:].strip()))
        if time.time() - t0 > 5:
            log("%s: job %d prep took %.0f s" % (h.name, job["id"], time.time() - t0))

    # --- one attempt ---
    def ensure_base(self, h, commit, paths, key):
        with h.lock:
            if key in h.bases:
                return
            p = h.call(["has", key], timeout=60)
            if p.returncode == 0 and b"ready" in p.stdout:
                h.bases.add(key)
                return
            tgz = base_tar(commit, paths, key)
            with open(tgz, "rb") as f:
                p = h.call(["unpack", key, h.home], stdin=f.read(), timeout=600)
            if p.returncode:
                raise Infra("shipping the base tree failed: " + p.stderr.decode()[-200:])
            h.bases.add(key)
            log("%s: base tree %s installed" % (h.name, key))

    def attempt(self, h, job, cancel):
        jid, att = job["id"], job["attempts"] + 1
        runid = "%d-a%d" % (jid, att)
        od = os.path.join(OUT, str(jid))
        os.makedirs(od, exist_ok=True)
        cmd, outs = json.loads(job["cmd"]), json.loads(job["outs"])
        why = guard(cmd, job["needs"])
        if why or ((job["needs"] == "xemu" or "xemu" in " ".join(cmd).lower()) and h.local):
            return "failed", 98, 0, why or "xemu never runs on the laptop"
        if jget(job, "prep"):
            self.run_prep(h, job)
        paths = json.loads(job["base_paths"] or "null") or BASE_PATHS
        commit = job["base_commit"] or head_commit()
        key = base_key(commit, paths)
        payload = payload_tar(json.loads(job["files"]))
        args = ["run", runid, key, h.home, str(job["limit_s"]), json.dumps(outs), str(att), h.name, str(jid),
                json.dumps(h.paths), "--"] + cmd
        res = os.path.join(od, ".result.tar")
        for rnd in range(3):
            self.ensure_base(h, commit, paths, key)
            t0 = time.time()
            with open(res, "wb") as rf:
                h.ssh_gate()
                pr = subprocess.Popen(h.argv(args), stdin=subprocess.PIPE, stdout=rf, stderr=subprocess.PIPE)
                err = b""
                first = True
                try:
                    while True:
                        try:
                            _, err = pr.communicate(payload if first else None, timeout=2)
                            break
                        except subprocess.TimeoutExpired:
                            first = False
                            if cancel.is_set():
                                pr.kill()
                                pr.wait()
                                self.remote_kill(h, runid)
                                return "cancelled", None, time.time() - t0, "cancelled"
                            if time.time() - t0 > job["limit_s"] + 120:
                                pr.kill()
                                pr.wait()
                                raise Infra("no answer %ds after the limit" % 120)
                except BaseException:
                    if pr.poll() is None:
                        pr.kill()
                    raise
            if pr.returncode == 97:
                h.bases.discard(key)
                continue
            break
        else:
            raise Infra("base tree keeps disappearing")
        if pr.returncode == 98:
            return "failed", 98, 0, "guard: " + err.decode()[-100:].strip()
        meta = self.unpack_result(res, od, att)
        if meta is None:
            raise Infra("ssh/remote exit %d: %s" % (pr.returncode, err.decode(errors="replace")[-150:].strip()))
        if meta["timed_out"]:
            raise Infra("wall-clock limit %ds" % job["limit_s"])
        return ("done" if meta["code"] == 0 else "failed"), meta["code"], meta["wall"], None

    def unpack_result(self, res, od, att):
        try:
            with tarfile.open(res, "r:") as tf:
                names = tf.getnames()
                if ".jq/exit.json" not in names:
                    return None
                meta = json.load(tf.extractfile(".jq/exit.json"))
                for m in tf.getmembers():
                    n = os.path.normpath(m.name)
                    if n.startswith("/") or n.startswith("..") or n == ".jq/exit.json" or m.islnk():
                        continue
                    if n == ".jq/log":
                        with open(os.path.join(od, "log"), "wb") as f:
                            shutil.copyfileobj(tf.extractfile(m), f)
                        if meta["timed_out"]:
                            shutil.copyfile(os.path.join(od, "log"), os.path.join(od, "log.a%d" % att))
                        continue
                    try:
                        tf.extract(m, od, filter="data")
                    except TypeError:
                        tf.extract(m, od)
            os.unlink(res)
            return meta
        except (tarfile.TarError, EOFError, OSError, ValueError, KeyError):
            return None

    def remote_kill(self, h, runid):
        try:
            h.call(["kill", runid], timeout=60)
        except Exception:
            pass

    def run_job(self, h, job):
        jid = job["id"]
        cancel = self.live[jid]
        runid = "%d-a%d" % (jid, job["attempts"] + 1)
        t0 = time.time()
        try:
            state, code, wall, reason = self.attempt(h, job, cancel)
        except Infra as e:
            self.remote_kill(h, runid)
            reason = str(e)
            log("%s: job %d attempt failed (%s)" % (h.name, jid, reason))
            h.bad += 1
            if "ssh" in reason or "no answer" in reason or "shipping" in reason:
                h.fails += 1
                if h.fails >= 3:
                    h.down_until = time.time() + 120
                    h.fails, h.ready = 0, False
                    log("%s: marked down for 120s" % h.name)
            self.requeue_or_giveup(jid, reason)
        except Exception as e:      # a bug or an odd failure must not lose the job
            self.remote_kill(h, runid)
            log("%s: job %d internal error %r" % (h.name, jid, e))
            self.requeue_or_giveup(jid, "internal error %r" % (e,))
        else:
            h.fails = 0
            if state == "cancelled":
                self.finish(jid, "cancelled", None, wall, reason, h.name)
            else:
                h.ok += 1
                self.finish(jid, state, code, wall, reason, h.name)
        finally:
            with self.lock:
                h.used -= self.cur.pop(jid, (h, job["slots"]))[1]
                if job["needs"] == "xemu" or "xemu" in job["cmd"].lower():
                    h.xemu_used -= 1
                if job["needs"] == "gpu":
                    h.gpu_used -= 1
                self.live.pop(jid, None)

    # --- main loop ---
    def dispatch(self, c):
        now = time.time()
        # Each submitter's own head of the queue, so a submitter with thousands of queued jobs can't hide everyone
        # who queued after it (a global LIMIT did: later submitters' jobs were never considered).
        names = [r["name"] for r in c.execute("SELECT DISTINCT name FROM jobs WHERE state='queued'")]
        rows = []
        for nm in names:
            rows += c.execute("SELECT id,name,needs,slots,prio,tried,cmd,pin,affinity,affinity_until,limit_s,submitted FROM jobs WHERE state='queued' AND name=? "
                              "ORDER BY prio DESC, id LIMIT ?", (nm, PER_NAME_HEAD)).fetchall()
        if not rows:
            return 0
        running = {}          # slots held per submitter
        for r in c.execute("SELECT name,sum(coalesce(slots_now,slots)) n FROM jobs WHERE state='running' GROUP BY name"):
            running[r["name"]] = r["n"] or 0
        # Fair share: while more than one submitter is waiting, none may hold more than its share of the total slots.
        # A second pass then hands out whatever the share left idle, so capacity is never wasted.
        share = max(1, sum(h.cap for h in self.hosts) // max(1, len(names)))
        n = 0
        for capped in (len(names) > 1, False):
            # hosts held for a queued job of BIG_SLOTS or more that does not fit yet (else 1-slot jobs starve it). Fresh
            # each pass: a big job held back only by its share in the capped pass must not hold its hosts in the uncapped
            # pass, or it and every other big job find them held and an idle host takes nothing (studio idle 11-19).
            blocked = set()
            # fairness: the submitter holding the fewest slots goes first, then the queue order
            order = sorted(range(len(rows)), key=lambda i: (-rows[i]["prio"], running.get(rows[i]["name"], 0), rows[i]["id"]))
            n += self.dispatch_pass(c, rows, order, running, blocked, now, share if capped else None)
            rows = [r for r in rows if r["id"] not in self.live]
            if all(x.cap - x.used <= 0 or now < x.down_until for x in self.hosts):
                break
        return n

    def dispatch_pass(self, c, rows, order, running, blocked, now, share):
        n = 0
        for i in order:
            r = rows[i]
            if share is not None and running.get(r["name"], 0) + r["slots"] > share and running.get(r["name"], 0) > 0:
                if holds(r, now):               # over its share this pass, but still holds its hosts against small jobs
                    blocked |= {x.name for x in self.hosts if x.eligible(r, now, capacity=False)}
                continue
            if r["id"] in self.live:
                continue
            h = choose_host(r, self.hosts, now, blocked)
            if h is None:
                if holds(r, now):
                    blocked |= {x.name for x in self.hosts if x.eligible(r, now, capacity=False)}
                if all(x.cap - x.used <= 0 or now < x.down_until for x in self.hosts):
                    break
                continue
            job = c.execute("SELECT * FROM jobs WHERE id=?", (r["id"],)).fetchone()
            if not self.claim(c, job, h):
                continue
            job = dict(job)
            with self.lock:
                if h.cap - h.used < job["slots"]:        # beyond the cap: it borrowed an idle reserved slot
                    h.lend_budget -= job["slots"]
                h.used += job["slots"]
                self.cur[job["id"]] = (h, job["slots"])
                if job["needs"] == "xemu" or "xemu" in job["cmd"].lower():
                    h.xemu_used += 1
                if job["needs"] == "gpu":
                    h.gpu_used += 1
                self.live[job["id"]] = threading.Event()
            running[r["name"]] = running.get(r["name"], 0) + job["slots"]
            threading.Thread(target=self.run_job, args=(h, job), daemon=True).start()
            n += 1
        return n

    def write_state(self):
        st = {"time": time.time(), "features": FEATURES, "hosts": [dict(name=h.name, used=h.used, cap=h.cap, cfg=h.slots_cfg, load=h.load,
              ncpu=h.ncpu, ok=h.ok, bad=h.bad, down=time.time() < h.down_until or not h.ready) for h in self.hosts]}
        tmp = HOSTS_STATE + ".tmp"
        with open(tmp, "w") as f:
            json.dump(st, f)
        os.replace(tmp, HOSTS_STATE)

    def reload_caps(self):
        """hosts.json edits to a known host's caps / xemu_max / gpu_max / slots / python take effect without a restart (running jobs
        keep going), and a host added to hosts.json joins (it is connected on the next loop). Removing one needs a restart."""
        path = os.environ.get("JOBQ_HOSTS") or os.path.join(JOBS, "hosts.json")
        try:
            m = os.path.getmtime(path)
            if m == self.hosts_mtime:
                return
            self.hosts_mtime = m
            cfgs = {h["name"]: h for h in json.load(open(path))["hosts"]}
        except (OSError, ValueError):
            return
        known = {h.name for h in self.hosts}
        for name, cfg in cfgs.items():
            if name not in known and (not self.only or name in self.only) and (cfg.get("local") or cfg.get("routes")):
                h = Host(cfg)
                h.on_slots = self.apply_slots
                h.down_until = 1          # the loop connects it (installs the runner, probes)
                self.hosts.append(h)
                log("%s: new host in hosts.json (caps %s)" % (name, ",".join(sorted(h.caps))))
        for h in self.hosts:
            cfg = cfgs.get(h.name)
            if cfg is not None and set(cfg.get("caps", [])) != h.caps:
                h.caps = set(cfg.get("caps", []))
                h.xemu_max = cfg.get("xemu_max", 1) if "xemu" in h.caps else 0
                log("%s: caps now %s" % (h.name, ",".join(sorted(h.caps))))
            if cfg is not None and float(cfg.get("weight", h.weight)) != h.weight:
                h.weight = float(cfg["weight"])
                log("%s: weight now %s" % (h.name, h.weight))
            if cfg is not None and cfg.get("pref", h.pref) != h.pref:     # (a lower value is chosen first: studio -1)
                h.pref = cfg["pref"]
                log("%s: preference now %s" % (h.name, h.pref))
            if cfg is not None:
                gm = cfg.get("gpu_max", 1) if "gpu" in h.caps else 0
                if gm != h.gpu_max:
                    h.gpu_max = gm
                    log("%s: gpu_max now %d" % (h.name, gm))
            if cfg is not None and cfg.get("any", True) != h.take_any:
                h.take_any = cfg.get("any", True)
                log("%s: needs=any jobs %s" % (h.name, "taken" if h.take_any else "refused"))
            if cfg is not None and cfg.get("python", "python3") != h.python:
                h.python = cfg.get("python", "python3")
                log("%s: runner interpreter now %s" % (h.name, h.python))
            if cfg is not None and cfg.get("slots", h.slots_cfg) != h.slots_cfg:
                h.slots_cfg = cfg["slots"]
                log("%s: configured slots now %d" % (h.name, h.slots_cfg))

    def recover(self, c):
        """Jobs left 'running' by a dead daemon go back to the queue; their remote leftovers are killed."""
        rows = c.execute("SELECT id,host,attempts FROM jobs WHERE state='running'").fetchall()
        for r in rows:
            h = next((x for x in self.hosts if x.name == r["host"]), None)
            if h and h.ready:
                self.remote_kill(h, "%d-a%d" % (r["id"], r["attempts"]))
            self.requeue_or_giveup(r["id"], "daemon restarted")
        if rows:
            log("recovered %d running job(s)" % len(rows))

    def loop(self):
        c = conn()
        for h in self.hosts:
            if not h.connect():
                h.down_until = time.time() + 60
                log("%s: unreachable" % h.name)
            else:
                log("%s: %d slots (config %d, load %.1f on %d cpus)" % (h.name, h.cap, h.slots_cfg, h.load, h.ncpu))
        self.recover(c)
        last_state = 0
        while True:
            now = time.time()
            for h in self.hosts:
                if h.down_until and now >= h.down_until:
                    h.down_until = 0
                    if not h.connect():
                        h.down_until = now + 120
                elif h.ready and now >= h.next_probe:
                    if not h.probe():
                        h.down_until = now + 60
                        h.ready = False
            for r in c.execute("SELECT id FROM jobs WHERE cancel=1 AND state='running'").fetchall():
                ev = self.live.get(r["id"])
                if ev:
                    ev.set()
            self.dispatch(c)
            if now - last_state > 5:
                self.write_state()
                last_state = now
            n = c.execute("SELECT count(*) FROM jobs WHERE state IN ('queued','running')").fetchone()[0]
            if n or self.live:
                self.idle_since = now
            elif now - self.idle_since > IDLE_EXIT:
                log("idle for %ds, exiting" % IDLE_EXIT)
                return
            if now - self.last_reload > 30:
                self.last_reload = now
                self.reload_caps()
            if now - self.last_gc > 3600:
                self.last_gc = now
                for h in self.hosts:
                    if h.ready:
                        try:
                            h.call(["gc", str(KEEP_BASES)], timeout=120)
                        except Exception:
                            pass
            time.sleep(1)


def daemon_features():
    """FEATURES of the daemon that is running now ([] for an older daemon, None when none runs or its state is stale)."""
    try:
        st = json.load(open(HOSTS_STATE))
    except (OSError, ValueError):
        return None
    if not daemon_running() or time.time() - st.get("time", 0) > 120:
        return None
    return st.get("features", [])


def daemon_running():
    try:
        fd = os.open(LOCK, os.O_RDWR | os.O_CREAT)
    except OSError:
        return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(fd, fcntl.LOCK_UN)
        return False
    except OSError:
        return True
    finally:
        os.close(fd)


def ensure():
    if daemon_running():
        return False
    os.makedirs(JOBS, exist_ok=True)
    lf = open(DLOG, "ab")
    subprocess.Popen([sys.executable, os.path.abspath(__file__), "daemon"], stdin=subprocess.DEVNULL, stdout=lf, stderr=lf,
                     start_new_session=True, cwd=ROOT)
    for _ in range(50):
        time.sleep(0.1)
        if daemon_running():
            break
    return True


def cmd_daemon(a, _c):
    os.makedirs(JOBS, exist_ok=True)
    fd = os.open(LOCK, os.O_RDWR | os.O_CREAT)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        print("daemon already running")
        return 0
    open(PIDF, "w").write(str(os.getpid()))
    log("daemon started, pid %d" % os.getpid())
    hosts = [Host(h) for h in load_hosts() if not a.only or h["name"] in a.only.split(",")]
    Daemon(hosts, a.only.split(",") if a.only else None).loop()
    return 0


def cmd_ensure(a, _c):
    print("started" if ensure() else "already running")
    return 0


def cmd_hosts(a, _c):
    print_hosts()
    return 0


def main():
    argv, cmd = split_dashdash(sys.argv[1:])
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="c", required=True)
    s = sub.add_parser("submit")
    add_job_opts(s)
    s = sub.add_parser("submit-many")
    s.add_argument("file")
    add_job_opts(s)
    s = sub.add_parser("wait")
    s.add_argument("ids", nargs="*")
    s.add_argument("--name")
    s.add_argument("--timeout", type=float)
    s.add_argument("--quiet", action="store_true")
    s = sub.add_parser("status")
    s.add_argument("--name")
    s.add_argument("--all", action="store_true")
    s = sub.add_parser("result")
    s.add_argument("id", type=int)
    s.add_argument("--json", action="store_true")
    s = sub.add_parser("cancel")
    s.add_argument("ids", nargs="*")
    s.add_argument("--name")
    s.add_argument("--all", action="store_true", help="with --name: cancel every unfinished job of that name (D109)")
    s = sub.add_parser("gc")
    s.add_argument("--days", type=float, default=14)
    s = sub.add_parser("daemon")
    s.add_argument("--only")
    sub.add_parser("ensure")
    sub.add_parser("hosts")
    sub.add_parser("init-hosts")
    a = p.parse_args(argv)
    fn = {"submit": cmd_submit, "submit-many": cmd_submit_many, "wait": cmd_wait, "status": cmd_status,
          "result": cmd_result, "cancel": cmd_cancel, "gc": cmd_gc, "daemon": cmd_daemon, "ensure": cmd_ensure,
          "hosts": cmd_hosts, "init-hosts": lambda a, c: (load_hosts() and 0)}[a.c]
    return fn(a, cmd) or 0


if __name__ == "__main__":
    sys.exit(main())
