#!/usr/bin/env python3
"""The pieces for building the x86-64 Linux app on an arm64 Mac (wappimg1; docs/wasm-port.md "The AppImage"): a
Debian 13 (trixie) amd64 sysroot, the build-host tools the Linux build and the AppImage need, and the AppImage
runtime. Everything is fetched by pinned SHA-256 and kept in a cache directory, never installed on the host.

  build/venv/bin/python tools/linux_cross.py sysroot|tools|runtime|all [--cache DIR]   # prints the paths (JSON)

  sysroot  Debian trixie's headers and link libraries for clang --target x86_64-linux-gnu --sysroot (the container
           build's packages: glibc 2.41, GCC 14's libstdc++ / libgcc, the -dev packages of X11, Wayland, libdecor,
           PulseAudio, PipeWire, ALSA, udev, D-Bus, Vulkan, EGL / GL / GLES, with the runtime libraries they point to,
           so SDL finds each back end's soname). The Packages index is pinned by SHA-256 (the one dists/trixie/Release
           of Debian 13.8 lists; fetched by hash from deb.debian.org or from snapshot.debian.org at SNAPSHOT); each
           .deb is checked against that index's SHA256. Nothing from the packages runs: data.tar is unpacked in
           Python, absolute symlinks are made relative.
  tools    (macOS hosts) cmake, ninja and pkgconf from their PyPI wheels (pinned), wayland-scanner (SDL's Wayland
           protocol code) built from Debian's wayland 1.23.1 source with the SDK's expat, mksquashfs / unsquashfs
           built from squashfs-tools 4.7.5 (gzip only, no xattrs). bin/ holds them (pkg-config -> pkgconf).
  runtime  the type-2 AppImage runtime for x86_64 (AppImage/type2-runtime release 20251108, static, FUSE 3
           built in; it needs only fusermount3 / fusermount on the Linux host).

Cache: --cache, else HULK_LINUX_CACHE, else build/linux-cross (queue jobs: ~/hulk-jobs/wasm/linux). Each piece is
<cache>/<piece>-<key>/ with a .complete marker, made under a lock (two jobs on one host take turns).
"""
import argparse
import fcntl
import hashlib
import io
import json
import lzma
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DEBIAN = "https://deb.debian.org/debian/"
SNAPSHOT = "https://snapshot.debian.org/archive/debian/20261201T000000Z/"
# dists/trixie/Release (Debian 13.8, 2026-11-21): main/binary-amd64/Packages.xz
PACKAGES_XZ = ("dists/trixie/main/binary-amd64/Packages.xz",
               "be3d7d96a040eda0505c1808cccc67f183bbc05dff0842c50f88e6c396557412")
# the container build's packages (docs/wasm-port.md "The Linux app"); the closure adds the -dev packages they depend
# on and, one level down, the runtime libraries (SDL's FindLibraryAndSONAME resolves libX.so to its soname)
ROOTS = ["libc6", "libc6-dev", "linux-libc-dev", "libgcc-s1", "libgcc-14-dev", "libstdc++6", "libstdc++-14-dev",
         "libx11-dev", "libxext-dev", "libxrandr-dev", "libxcursor-dev", "libxi-dev", "libxss-dev", "libxfixes-dev",
         "libxtst-dev", "libxkbcommon-dev", "libwayland-dev", "wayland-protocols", "libdecor-0-dev", "libpulse-dev",
         "libpipewire-0.3-dev", "libasound2-dev", "libudev-dev", "libdbus-1-dev", "libvulkan-dev", "libegl-dev",
         "libgl-dev", "libgles-dev"]
SKIP = re.compile(r"^lib(asan|tsan|hwasan|lsan|ubsan|itm|quadmath|gomp)\d")   # (GCC's runtimes: never linked)

WHEELS = {   # PyPI, macOS (arm64 or universal2)
    "cmake": ("https://files.pythonhosted.org/packages/f2/d5/aff5921cd3d6aaedac40498690de967c324445c031084f4f0f3bd7acfc77/"
              "cmake-4.5.1-py3-none-macosx_10_10_universal2.whl",
              "0186dbbe478778bf84be5285ae3ed7efdf16cd7956aa10b150b52d3d3846c853"),
    "ninja": ("https://files.pythonhosted.org/packages/b5/b8/90a9518f2264637084d6199bc20c2f3fb97fefc4c474d277720150c3bd6d/"
              "ninja-1.13.2-py3-none-macosx_10_9_universal2.whl",
              "fd82e26c0706ad4ab88e5fdd26f3fab0a987a90f810160f6c322e752c6af298b"),
    "pkgconf": ("https://files.pythonhosted.org/packages/bf/67/fcd20a9e78fd6bba952e982a86e98e0240a95a216143eab389cbef045d43/"
                "pkgconf-3.0.7.post0-py3-none-macosx_11_0_arm64.whl",
                "47cbf6889d84297b9a4e1741ae016daa4e198f3ec8bab7ce74554cc50b77cce4"),
}
WAYLAND = ("pool/main/w/wayland/wayland_1.23.1.orig.tar.gz",
           "158ec49af498f2558c7fbf7e8b070d010d4e270cc6076003a18a6c813f87e244", "1.23.1")
SQUASHFS = ("https://github.com/plougher/squashfs-tools/releases/download/4.7.5/squashfs-tools-4.7.5.tar.gz",
            "547b7b7f4d2e44bf91b6fc554664850c69563701deab9fd9cd7e21f694c88ea6")
RUNTIME = ("https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64",
           "2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d")


def cache_dir(a=None):
    d = (a and a.cache) or os.environ.get("HULK_LINUX_CACHE") or os.path.join(ROOT, "build/linux-cross")
    d = os.path.abspath(os.path.expanduser(d))
    os.makedirs(os.path.join(d, "dl"), exist_ok=True)
    return d


def key(*parts):
    return hashlib.sha256(json.dumps(parts, sort_keys=True).encode()).hexdigest()[:12]


def fetch(cache, urls, sha, name=None):
    """A file by SHA-256 into <cache>/dl (the first URL that gives those bytes); its path."""
    if isinstance(urls, str):
        urls = [urls]
    dst = os.path.join(cache, "dl", name or os.path.basename(urls[0]))
    if os.path.exists(dst) and hashlib.sha256(open(dst, "rb").read()).hexdigest() == sha:
        return dst
    errs = []
    for u in urls:
        for attempt in range(3):
            try:
                req = urllib.request.Request(u, headers={"User-Agent": "linux-cross/1"})
                data = urllib.request.urlopen(req, timeout=120).read()
            except Exception as e:  # noqa: BLE001
                errs.append("%s: %s" % (u, e))
                time.sleep(2 * attempt)
                continue
            got = hashlib.sha256(data).hexdigest()
            if got != sha:
                errs.append("%s: SHA-256 %s, want %s" % (u, got, sha))
                break
            with open(dst + ".part", "wb") as f:
                f.write(data)
            os.replace(dst + ".part", dst)
            return dst
    raise SystemExit("fetch %s failed:\n  %s" % (os.path.basename(dst), "\n  ".join(errs[-4:])))


class Piece:
    """<cache>/<name>-<key>: made once under <cache>/.<name>.lock; .complete marks it whole."""
    def __init__(self, cache, name, k):
        self.dir = os.path.join(cache, "%s-%s" % (name, k))
        self.lockf = open(os.path.join(cache, ".%s.lock" % name), "w")

    def __enter__(self):
        fcntl.flock(self.lockf, fcntl.LOCK_EX)
        return self

    def done(self):
        return os.path.exists(os.path.join(self.dir, ".complete"))

    def start(self):
        shutil.rmtree(self.dir + ".tmp", ignore_errors=True)
        os.makedirs(self.dir + ".tmp")
        return self.dir + ".tmp"

    def finish(self, info):
        tmp = self.dir + ".tmp"
        with open(os.path.join(tmp, ".complete"), "w") as f:
            json.dump(info, f, indent=1)
        shutil.rmtree(self.dir, ignore_errors=True)
        os.replace(tmp, self.dir)

    def __exit__(self, *exc):
        self.lockf.close()


def prune(cache, name, keep):
    """Older <name>-* directories beyond KEEP (by mtime)."""
    ds = sorted((os.path.getmtime(os.path.join(cache, n)), n) for n in os.listdir(cache)
                if n.startswith(name + "-") and not n.endswith(".tmp"))
    for _, n in ds[:-keep]:
        shutil.rmtree(os.path.join(cache, n), ignore_errors=True)


# --------------------------------------------------------------------------------------------- sysroot
def parse_packages(xz_path):
    pk = {}
    for st in lzma.open(xz_path).read().decode().split("\n\n"):
        f = {}
        for line in st.split("\n"):
            m = re.match(r"^([A-Za-z0-9-]+): (.*)$", line)
            if m:
                f[m.group(1)] = m.group(2)
        if "Package" in f:
            pk.setdefault(f["Package"], f)
    return pk


def closure(pk):
    """ROOTS, the -dev packages they depend on, and (one level) the runtime libraries those name."""
    prov = {}
    for n, f in pk.items():
        for p in (f.get("Provides") or "").split(","):
            p = p.strip().split(" ")[0]
            if p:
                prov.setdefault(p, n)

    def dev(n):
        return n.endswith("-dev") or n == "wayland-protocols"
    seen, todo = {}, [(r, True) for r in ROOTS]
    while todo:
        n, follow = todo.pop()
        n = n if n in pk else prov.get(n, n)
        if n in seen:
            continue
        if n not in pk:
            raise SystemExit("sysroot: no package %s in the pinned index" % n)
        seen[n] = pk[n]
        if not (follow or dev(n)):
            continue
        for alt in (pk[n].get("Depends", "") + "," + pk[n].get("Pre-Depends", "")).split(","):
            d = alt.split("|")[0].strip().split(" ")[0].split(":")[0]
            if d and not SKIP.match(d) and (dev(d) or (d.startswith("lib") and
                                                       not re.search(r"-(bin|data|common|doc|utils|tools)$", d))):
                todo.append((d, False))
    return seen


def ar_members(data):
    if data[:8] != b"!<arch>\n":
        raise SystemExit("not an ar archive")
    pos, out = 8, {}
    while pos + 60 <= len(data):
        hdr = data[pos:pos + 60]
        name = hdr[:16].decode().strip().rstrip("/")
        size = int(hdr[48:58].decode().strip())
        out[name] = data[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)
    return out


def unpack_deb(deb, root):
    m = ar_members(open(deb, "rb").read())
    name = next((n for n in m if n.startswith("data.tar")), None)
    if name is None or name.endswith(".zst"):
        raise SystemExit("%s: no data.tar this tool can read (%s)" % (deb, ", ".join(m)))
    with tarfile.open(fileobj=io.BytesIO(m[name]), mode="r:*") as tf:
        for ti in tf.getmembers():
            p = os.path.normpath(os.path.join(root, ti.name))
            if not (p == root or p.startswith(root + os.sep)):
                raise SystemExit("%s: member %s leaves the sysroot" % (deb, ti.name))
            if ti.isdir():
                os.makedirs(p, exist_ok=True)
            elif ti.issym() or ti.islnk():
                os.makedirs(os.path.dirname(p), exist_ok=True)
                if os.path.lexists(p):
                    os.remove(p)
                if ti.issym():
                    os.symlink(ti.linkname, p)
                else:
                    shutil.copy2(os.path.join(root, ti.linkname.lstrip("./")), p)
            elif ti.isfile():
                os.makedirs(os.path.dirname(p), exist_ok=True)
                if os.path.lexists(p):
                    os.remove(p)
                with open(p, "wb") as f:
                    f.write(tf.extractfile(ti).read())
                os.chmod(p, (ti.mode & 0o755) | 0o600)


def sysroot(cache):
    k = key(PACKAGES_XZ, ROOTS, SKIP.pattern, 2)
    with Piece(cache, "sysroot", k) as pc:
        if pc.done():
            os.utime(pc.dir)
            return pc.dir
        t0 = time.time()
        rel, sha = PACKAGES_XZ
        idx = fetch(cache, [DEBIAN + os.path.dirname(rel) + "/by-hash/SHA256/" + sha, SNAPSHOT + rel], sha,
                    "trixie-Packages-%s.xz" % sha[:12])
        pkgs = closure(parse_packages(idx))
        root = pc.start()
        for n in sorted(pkgs):
            f = pkgs[n]
            deb = fetch(cache, [DEBIAN + f["Filename"], SNAPSHOT + f["Filename"]], f["SHA256"])
            unpack_deb(deb, root)
        for d, dirs, files in os.walk(root):
            for n in dirs + files:
                p = os.path.join(d, n)
                if os.path.islink(p) and os.readlink(p).startswith("/"):
                    t = os.path.join(root, os.readlink(p).lstrip("/"))
                    os.unlink(p)
                    os.symlink(os.path.relpath(t, d), p)
        # usrmerge: /lib and /lib64 are /usr's (the dynamic loader's path and libc.so's GROUP() lines)
        for x in ("lib", "lib64"):
            if not os.path.lexists(os.path.join(root, x)):
                os.symlink("usr/" + x, os.path.join(root, x))
        os.makedirs(os.path.join(root, "usr/lib64"), exist_ok=True)
        if not os.path.lexists(os.path.join(root, "usr/lib64/ld-linux-x86-64.so.2")):
            os.symlink("../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", os.path.join(root, "usr/lib64/ld-linux-x86-64.so.2"))
        pc.finish({"packages": {n: pkgs[n]["Version"] for n in sorted(pkgs)}, "index": sha})
        prune(cache, "sysroot", 2)
        print("sysroot: %d packages in %.0f s -> %s" % (len(pkgs), time.time() - t0, pc.dir), file=sys.stderr)
        return pc.dir


# --------------------------------------------------------------------------------------------- tools
def unzip_wheel(whl, dest):
    with zipfile.ZipFile(whl) as z:
        for zi in z.infolist():
            p = os.path.normpath(os.path.join(dest, zi.filename))
            if not p.startswith(dest + os.sep):
                raise SystemExit("%s: member %s leaves %s" % (whl, zi.filename, dest))
            z.extract(zi, dest)
            if (zi.external_attr >> 16) & 0o111:
                os.chmod(p, 0o755)


def find_file(top, rel_end):
    for d, _, fs in os.walk(top):
        for f in fs:
            p = os.path.join(d, f)
            if p.endswith(rel_end):
                return p
    raise SystemExit("no %s under %s" % (rel_end, top))


def sh(cmd, cwd=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("%s failed:\n%s" % (" ".join(cmd[:3]), (r.stdout + r.stderr)[-3000:]))
    return r.stdout


def tools(cache):
    if sys.platform != "darwin":
        raise SystemExit("tools: the build-host tools are for macOS hosts (a Linux host has its distribution's)")
    k = key(WHEELS, WAYLAND, SQUASHFS, 2)
    with Piece(cache, "tools", k) as pc:
        if pc.done():
            os.utime(pc.dir)
            return pc.dir
        t0 = time.time()
        d = pc.start()
        b = os.path.join(d, "bin")
        os.makedirs(b)
        for n, (u, sha) in WHEELS.items():
            w = os.path.join(d, "whl", n)
            unzip_wheel(fetch(cache, u, sha), w)
        os.symlink(os.path.relpath(find_file(os.path.join(d, "whl/cmake"), "/bin/cmake"), b), os.path.join(b, "cmake"))
        os.symlink(os.path.relpath(find_file(os.path.join(d, "whl/ninja"), "/scripts/ninja"), b), os.path.join(b, "ninja"))
        pkgconf = find_file(os.path.join(d, "whl/pkgconf"), "/.bin/pkgconf")
        for n in ("pkgconf", "pkg-config"):
            os.symlink(os.path.relpath(pkgconf, b), os.path.join(b, n))
        cc = "/usr/bin/clang"
        # wayland-scanner (a build-host program: SDL generates its Wayland protocol code with it)
        src = os.path.join(d, "src")
        os.makedirs(src)
        with tarfile.open(fetch(cache, [DEBIAN + WAYLAND[0], SNAPSHOT + WAYLAND[0]], WAYLAND[1])) as tf:
            tf.extractall(src, filter="data") if hasattr(tarfile, "data_filter") else tf.extractall(src)
        ws = os.path.join(src, "wayland-%s" % WAYLAND[2])
        maj, mnr, mic = WAYLAND[2].split(".")
        ver = open(os.path.join(ws, "src/wayland-version.h.in")).read()
        for k2, v in (("@WAYLAND_VERSION_MAJOR@", maj), ("@WAYLAND_VERSION_MINOR@", mnr),
                      ("@WAYLAND_VERSION_MICRO@", mic), ("@WAYLAND_VERSION@", WAYLAND[2])):
            ver = ver.replace(k2, v)
        open(os.path.join(ws, "src/wayland-version.h"), "w").write(ver)
        sh([cc, "-O2", "-w", "-DHAVE_LIBXML=0", "-I" + os.path.join(ws, "src"), "-o", os.path.join(b, "wayland-scanner"),
            os.path.join(ws, "src/scanner.c"), os.path.join(ws, "src/wayland-util.c"), "-lexpat"])
        # mksquashfs / unsquashfs (gzip; macOS calls st_atim st_atimespec)
        with tarfile.open(fetch(cache, SQUASHFS[0], SQUASHFS[1])) as tf:
            tf.extractall(src, filter="data") if hasattr(tarfile, "data_filter") else tf.extractall(src)
        sq = os.path.join(src, "squashfs-tools-4.7.5/squashfs-tools")
        sh(["make", "-j4", "CC=" + cc, "GZIP_SUPPORT=1", "XZ_SUPPORT=0", "LZO_SUPPORT=0", "LZ4_SUPPORT=0",
            "ZSTD_SUPPORT=0", "XATTR_SUPPORT=0", "EXTRA_CFLAGS=-Dst_atim=st_atimespec -w", "mksquashfs", "unsquashfs"],
           cwd=sq)
        for n in ("mksquashfs", "unsquashfs"):
            shutil.copy2(os.path.join(sq, n), os.path.join(b, n))
        shutil.rmtree(src)
        vers = {n: sh([os.path.join(b, n), "--version"]).strip().split("\n")[0]
                for n in ("cmake", "ninja", "pkg-config")}
        vers["wayland-scanner"] = subprocess.run([os.path.join(b, "wayland-scanner"), "--version"], capture_output=True,
                                                 text=True).stderr.strip()
        vers["mksquashfs"] = subprocess.run([os.path.join(b, "mksquashfs"), "-version"], capture_output=True,
                                            text=True).stdout.strip().split("\n")[0]
        pc.finish({"versions": vers})
        prune(cache, "tools", 2)
        print("tools: %s in %.0f s -> %s" % (vers, time.time() - t0, pc.dir), file=sys.stderr)
        return pc.dir


def runtime(cache):
    return fetch(cache, RUNTIME[0], RUNTIME[1], "appimage-runtime-x86_64-%s" % RUNTIME[1][:12])


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=("sysroot", "tools", "runtime", "all"))
    ap.add_argument("--cache")
    a = ap.parse_args(argv)
    c = cache_dir(a)
    out = {}
    if a.what in ("sysroot", "all"):
        out["sysroot"] = sysroot(c)
    if a.what in ("tools", "all"):
        out["tools"] = tools(c)
    if a.what in ("runtime", "all"):
        out["runtime"] = runtime(c)
    print(json.dumps(out, indent=1))


if __name__ == "__main__":
    main()
