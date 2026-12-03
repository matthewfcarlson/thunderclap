#!/usr/bin/env python3
"""Nightly-able co-op soak (wmatrix1; docs/multiplayer.md section 28): submits tools/coop_matrix.py's cells as queue jobs
on studio and mac2 (the cells split round-robin over the hosts, one `wasm_build_job.py test` job each, which runs every
cell with its own settings, executable and pad scripts, DESYNC / stall-watchdog / probe-tag checks), waits and prints one
table: a cell ok, FAILED with the first diverging tag, or SKIP (the x86 cells without --x86-app).

  build/venv/bin/python tools/coop_soak.py run --exe JOB|PATH [--cells all|quick|a,b] [--frames 9000]
        [--hosts studio,mac2] [--x86-app PATH] [--name wsoak] [--workspace DIR] [--test-env K=V ...] [--no-wait]
  build/venv/bin/python tools/coop_soak.py summarize JOB [JOB ...]       # the table of finished jobs
  # nightly: cron / the lead's loop runs `run --exe <the day's build job> --cells all`; exit status 1 when any cell failed

--exe is the candidate: a wasm build job's id (its wb-out, or where `fetch` moved it) or a hulk-app path."""
import argparse
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import coop_matrix  # noqa: E402
import jobq  # noqa: E402

PY = sys.executable


def submit(a, host, cells):
    cmd = [PY, os.path.join(ROOT, "tools/wasm_build_job.py"), "test", "--name", a.name, "--exe", a.exe, "--host", host,
           "--test", "coop-matrix:%d:%s" % (a.frames, ",".join(cells))]
    if a.x86_app:
        cmd += ["--x86-app", a.x86_app]
    if a.workspace:
        cmd += ["--workspace", a.workspace]
    for e in a.test_env or []:
        cmd += ["--test-env", e]
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=ROOT)
    if r.returncode:
        sys.exit("submit on %s failed:\n%s%s" % (host, r.stdout[-800:], r.stderr[-800:]))
    jid = r.stdout.strip().splitlines()[-1].strip()
    print("%s: %d cells, job %s" % (host, len(cells), jid), flush=True)
    return jid


def load(jid):
    p = os.path.join(jobq.OUT, str(jid), "wb-out", "summary.json")
    if not os.path.exists(p):
        try:
            p = os.path.join(json.load(open(os.path.join(jobq.JOBS, "wb-fetched.json")))[str(jid)], "summary.json")
        except (OSError, KeyError, ValueError):
            return None
    return json.load(open(p)) if os.path.exists(p) else None


def summarize(jids):
    """Print the table; return the number of failed cells."""
    bad = 0
    for jid in jids:
        s = load(jid)
        if not s:
            print("job %s: no summary (tools/jobq.py result %s)" % (jid, jid))
            bad += 1
            continue
        print("job %s on %s: %s" % (jid, s.get("host"), s.get("result")))
        for name, t in (s.get("tests") or {}).items():
            r = (t.get("cand") or {})
            if "host" not in r and "skipped" not in r:          # (a play3 or other test in the same job)
                print("  %-7s %-22s %s" % ("ok" if t.get("ok") else "FAILED", name, (r.get("run") or r.get("why") or "")[:90]))
                bad += 0 if t.get("ok") else 1
                continue
            if r.get("skipped"):
                print("  SKIP    %-22s %s" % (name, r["skipped"]))
                continue
            if r.get("ok") and isinstance(r.get("guest1"), dict) and r["guest1"].get("row"):
                print("  ok      %-22s refused: %s" % (name, r["guest1"]["row"][-70:]))
                continue
            if r.get("ok"):
                print("  ok      %-22s %s" % (name, " ".join("%s:%s" % (k, r[k].get("compared")) for k in sorted(r)
                                                           if k.startswith("guest") and isinstance(r[k], dict))
                                                + " hashes compared"))
                continue
            bad += 1
            why = [(k, r[k].get("why")) for k in sorted(r) if isinstance(r[k], dict) and r[k].get("why")]
            tag = next((r[k]["first_diverging_tag"] for k in sorted(r) if isinstance(r[k], dict)
                        and r[k].get("first_diverging_tag")), None)
            print("  FAILED  %-22s %s%s" % (name, "; ".join("%s: %s" % w for w in why) or r.get("why") or "see the job's summary",
                                            "" if not tag else "  [first diverging tag: frame %d %s host %s guest %s]" % (
                                                tag["frame"], "/".join(tag["tags"]), "/".join(tag["host"]), "/".join(tag["guest"]))))
    return bad


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    p = sp.add_parser("run")
    p.add_argument("--exe", required=True)
    p.add_argument("--cells", default="all")
    p.add_argument("--frames", type=int, default=9000)
    p.add_argument("--hosts", default="studio,mac2")
    p.add_argument("--x86-app")
    p.add_argument("--name", default="wsoak")
    p.add_argument("--workspace")
    p.add_argument("--test-env", action="append")
    p.add_argument("--no-wait", action="store_true")
    p = sp.add_parser("summarize")
    p.add_argument("jobs", nargs="+")
    a = ap.parse_args()
    if a.cmd == "summarize":
        return 1 if summarize(a.jobs) else 0
    names = [c["name"] for c in coop_matrix.select(a.cells)]
    hosts = [h for h in a.hosts.split(",") if h]
    jids = []
    for i, h in enumerate(hosts):
        mine = names[i::len(hosts)]
        if mine:
            jids.append(submit(a, h, mine))
    if a.no_wait:
        return 0
    for j in jids:
        subprocess.run([PY, os.path.join(ROOT, "tools/jobq.py"), "wait", j], capture_output=True)
    return 1 if summarize(jids) else 0


if __name__ == "__main__":
    sys.exit(main())
