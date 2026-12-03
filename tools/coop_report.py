#!/usr/bin/env python3
"""Fetch one co-op report from the netplay Worker (wlog1; docs/multiplayer.md 18.3).

  build/venv/bin/python tools/coop_report.py fetch ID [--out FILE] [--summary]

ID is the 12-character id the game showed ("report sent: ID") or logged. The request is signed with the app key like
every Worker request (docs/multiplayer.md 18.1) and, when netplay.local.json holds `report_read_key` (the Worker's secret
REPORT_READ_KEY; tools/netplay_keys.py init --report-key), carries it as X-Hulk-Admin. Config: netplay.local.json at the
checkout's root (worker_url, app_key, report_read_key), or HULK_NETPLAY_CONFIG. No key is ever printed. Reports are kept
14 days and cannot be listed: without the id there is nothing to ask for.

The report goes to --out, or to stdout. --summary prints the headline (build, platform, why, frames, the hash lines'
span) instead of the whole JSON.
"""
import argparse
import hashlib
import hmac
import json
import os
import re
import secrets
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import netplay_keys  # noqa: E402

ID_RE = re.compile(r"^[a-z2-7]{12}$")


def key_bytes(k):
    """The Worker's keyBytes: hex of at least 32 digits is bytes, anything else is its UTF-8."""
    if re.fullmatch(r"[0-9a-fA-F]+", k) and len(k) % 2 == 0 and len(k) >= 32:
        return bytes.fromhex(k)
    return k.encode()


def signed_get(url, app_key, admin=None, timeout=20):
    """GET URL with the handshake's headers (empty body). Returns (status, bytes)."""
    path = urllib.parse.urlsplit(url).path
    t = str(int(time.time()))
    nonce = secrets.token_hex(16)
    msg = "hulk-v1\nGET\n%s\n%s\n%s\n%s" % (path, t, nonce, hashlib.sha256(b"").hexdigest())
    sig = hmac.new(key_bytes(app_key), msg.encode(), hashlib.sha256).hexdigest()
    headers = {"X-Hulk-Time": t, "X-Hulk-Nonce": nonce, "X-Hulk-Sig": sig, "User-Agent": "hulk-coop-report/1"}
    if admin:
        headers["X-Hulk-Admin"] = admin
    req = urllib.request.Request(url, headers=headers, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def cmd_fetch(a):
    if not ID_RE.match(a.id):
        raise SystemExit("not a report id (12 characters, a-z and 2-7): %r" % a.id)
    cfg = netplay_keys.load()
    base = (a.worker or os.environ.get("HULK_NET_WORKER") or cfg.get("worker_url") or "").rstrip("/")
    if not base:
        raise SystemExit("no worker_url in %s (or --worker URL)" % netplay_keys.config_path())
    if not cfg.get("app_key"):
        raise SystemExit("no app_key in %s (netplay_keys.py init)" % netplay_keys.config_path())
    status, body = signed_get("%s/reports/%s" % (base, a.id), cfg["app_key"], cfg.get("report_read_key"))
    if status != 200:
        try:
            err = json.loads(body).get("error", "")
        except Exception:
            err = ""
        raise SystemExit("the Worker answered %d%s" % (status, ": " + err if err else ""))
    if a.summary:
        r = json.loads(body)
        hashes = r.get("hashes") or []
        print("report %s: %s" % (a.id, r.get("kind")))
        for k in ("why", "build", "platform", "arch", "role", "slot", "players", "proto"):
            if k in r:
                print("  %-9s %s" % (k, r[k]))
        print("  frames    %s" % json.dumps(r.get("frames")))
        print("  status    %s" % json.dumps(r.get("status")))
        print("  hashes    %d (frames %s..%s), log lines %d" % (
            len(hashes), hashes[0][0] if hashes else "-", hashes[-1][0] if hashes else "-", len(r.get("log") or [])))
        return 0
    if a.out:
        with open(a.out, "wb") as f:
            f.write(body)
        print("%s: %d bytes" % (a.out, len(body)))
    else:
        sys.stdout.write(body.decode("utf-8", "replace") + "\n")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    q = sub.add_parser("fetch")
    q.add_argument("id")
    q.add_argument("--out")
    q.add_argument("--worker", help="the Worker's URL (default: HULK_NET_WORKER, then worker_url in the config)")
    q.add_argument("--summary", action="store_true")
    q.set_defaults(fn=cmd_fetch)
    a = p.parse_args(argv)
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
