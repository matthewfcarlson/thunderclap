#!/usr/bin/env python3
"""The toolchain for building the x86-64 Windows app on a Mac (wwin1; docs/wasm-port.md "The Windows app"):
llvm-mingw (clang, lld, libc++, the mingw-w64 headers and import libraries, winpthreads, all open source), fetched by
pinned SHA-256 and kept in a cache directory, never installed on the host. No Microsoft SDK or CRT is downloaded: the
app links against the UCRT and system DLLs every Windows 10/11 has (api-ms-win-crt-*, kernel32, user32...).

  build/venv/bin/python tools/win_cross.py toolchain|tools|all [--cache DIR]   # prints the paths (JSON)

  toolchain  llvm-mingw RELEASE (UCRT, macOS universal: arm64 and x86-64 hosts), only its x86_64-w64-mingw32 target
             kept (the other targets' headers and libraries are removed after unpacking).
  tools      cmake and ninja (tools/linux_cross.py's pinned PyPI wheels; SDL's configure).

Cache: --cache, else HULK_WIN_CACHE, else build/win-cross (queue jobs: ~/hulk-jobs/wasm/windows). Each piece is
<cache>/<piece>-<key>/ with a .complete marker, made under a lock (two jobs on one host take turns).
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import linux_cross  # noqa: E402  (fetch, Piece, prune, key, the cmake / ninja wheels)

RELEASE = "20261202"
LLVM_MINGW = ("https://github.com/mstorsjo/llvm-mingw/releases/download/%s/llvm-mingw-%s-ucrt-macos-universal.tar.xz"
              % (RELEASE, RELEASE), "cbf33e0d169989c45f250c01e22f6db85471def1c53474a9b408419de2f2e4fa")
TRIPLE = "x86_64-w64-mingw32"


def cache_dir(a=None):
    d = (a and a.cache) or os.environ.get("HULK_WIN_CACHE") or os.path.join(ROOT, "build/win-cross")
    d = os.path.abspath(os.path.expanduser(d))
    os.makedirs(os.path.join(d, "dl"), exist_ok=True)
    return d


def toolchain(cache):
    """<piece>/bin/x86_64-w64-mingw32-clang ... (the llvm-mingw tree, x86-64 target only)"""
    k = linux_cross.key(LLVM_MINGW, TRIPLE, 1)
    with linux_cross.Piece(cache, "llvm-mingw", k) as pc:
        if pc.done():
            os.utime(pc.dir)
            return pc.dir
        t0 = time.time()
        tmp = pc.start()
        tarball = linux_cross.fetch(cache, LLVM_MINGW[0], LLVM_MINGW[1])
        # (bsdtar / GNU tar both read xz; the archive holds one top folder)
        subprocess.run(["tar", "-xf", tarball, "-C", tmp, "--strip-components", "1"], check=True)
        for n in os.listdir(tmp):       # the other targets' sysroots (aarch64, armv7, i686, arm64ec): ~60% of the tree
            p = os.path.join(tmp, n)
            if os.path.isdir(p) and n.endswith("-w64-mingw32") and n != TRIPLE and not n.startswith("generic"):
                shutil.rmtree(p)
        clang = os.path.join(tmp, "bin", TRIPLE + "-clang")
        ver = subprocess.run([clang, "--version"], capture_output=True, text=True).stdout.split("\n")[0]
        os.remove(tarball)              # (the tree is the cache; the 125 MB tarball is fetched again only for a new key)
        pc.finish({"release": RELEASE, "clang": ver})
        linux_cross.prune(cache, "llvm-mingw", 2)
        print("llvm-mingw %s (%s) in %.0f s -> %s" % (RELEASE, ver, time.time() - t0, pc.dir), file=sys.stderr)
        return pc.dir


def tools(cache):
    """cmake / ninja: linux_cross's wheels, unpacked here (a Windows build needs nothing else from the host)"""
    k = linux_cross.key({n: linux_cross.WHEELS[n] for n in ("cmake", "ninja")}, 1)
    with linux_cross.Piece(cache, "tools", k) as pc:
        if pc.done():
            os.utime(pc.dir)
            return pc.dir
        d = pc.start()
        b = os.path.join(d, "bin")
        os.makedirs(b)
        for n in ("cmake", "ninja"):
            u, sha = linux_cross.WHEELS[n]
            linux_cross.unzip_wheel(linux_cross.fetch(cache, u, sha), os.path.join(d, "whl", n))
        os.symlink(os.path.relpath(linux_cross.find_file(os.path.join(d, "whl/cmake"), "/bin/cmake"), b),
                   os.path.join(b, "cmake"))
        os.symlink(os.path.relpath(linux_cross.find_file(os.path.join(d, "whl/ninja"), "/scripts/ninja"), b),
                   os.path.join(b, "ninja"))
        pc.finish({"wheels": ["cmake", "ninja"]})
        linux_cross.prune(cache, "tools", 2)
        return pc.dir


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=("toolchain", "tools", "all"))
    ap.add_argument("--cache")
    a = ap.parse_args(argv)
    c = cache_dir(a)
    out = {}
    if a.what in ("toolchain", "all"):
        out["toolchain"] = toolchain(c)
    if a.what in ("tools", "all"):
        out["tools"] = tools(c)
    print(json.dumps(out, indent=1))


if __name__ == "__main__":
    main()
