#!/usr/bin/env python3
"""The Windows app of the wasm2c build (wwin1; docs/wasm-port.md "The Windows app"): the macOS app's module and runner,
cross-compiled on a Mac for x86-64 Windows 10/11 by llvm-mingw (tools/win_cross.py) into one folder: hulk.exe (SDL3,
bgfx and libc++ static; it imports only system DLLs and the UCRT), the licences and a README. The game is never inside:
chosen at first launch, or game.hulkdisc beside hulk.exe.

  build/venv/bin/python tools/wasm_windows.py prep --wasm-dir D     # wasm2c + shaders -> <out> (as wasm_linux prep)
  build/venv/bin/python tools/wasm_windows.py sdl|bgfx [--jobs N] [--key K]
  build/venv/bin/python tools/wasm_windows.py build [--jobs N]      # -> <out>/hulk.exe
  build/venv/bin/python tools/wasm_windows.py zip --out Hulk-windows-x64.zip
  build/venv/bin/python tools/wasm_windows.py check <out>/hulk.exe [--json F]   # PE machine, subsystem, imports

The toolchain is HULK_WIN_TOOLCHAIN (an llvm-mingw tree: tools/win_cross.py toolchain), cmake / ninja on PATH (win_cross
tools). `wasm_build_job.py submit --target windows` runs it all on the queue.

The module is the macOS app's (HULK_WASM_GFX=1, `tools/wasm_app.py build`), so every runner runs the same hulk.wasm.
wasm2c's C is compiled at the other apps' flags (-O2, -fno-strict-aliasing, -ffp-contract=off) with explicit bounds
checks (WASM_RT_MEMCHECK_BOUNDS_CHECK: no guard pages, so no vectored exception handler and longjmp out of it) and no
call-depth counter (a 64 MB main-thread stack instead, as the other apps' 8 MB stacks plus their signal handlers). The
runner is run/native.c (HULK_APP), run/app/, the bgfx sink and bridge host half and platform_events.cpp, with
run/win/compat.c and run/win/hulk_win_compat.h force-included for the POSIX pieces mingw lacks. Renderer: Vulkan
(bgfx's, through the GPU driver's vulkan-1.dll); Direct3D 11 needs DXBC shaders, which no Mac tool here compiles yet
(docs/wasm-port.md "The Windows app").

Everything built here is the game built from the player's own XBE: it stays under build/ (or the player's own
machine), never committed or published.

Environment: HULK_WIN_OUT (default build/wwin1/windows), HULK_WIN_TOOLCHAIN.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
OUT = os.path.abspath(os.environ.get("HULK_WIN_OUT") or os.path.join(ROOT, "build/wwin1/windows"))
os.environ["HULK_LINUX_OUT"] = OUT          # (wasm_linux's prep writes the shared pieces into our <out>)
import wasm_linux as wl  # noqa: E402

TP = wl.TP
HOST = wl.HOST
SDLDIR = wl.SDLDIR
WIN = os.path.join(HOST, "run/win")
TRIPLE = "x86_64-w64-mingw32"
TC = os.environ.get("HULK_WIN_TOOLCHAIN") or ""
_bin = os.path.join(TC, "bin") if TC else ""
CC = [os.path.join(_bin, TRIPLE + "-clang")]
CXX = [os.path.join(_bin, TRIPLE + "-clang++")]
AR = os.path.join(_bin, "llvm-ar")
RANLIB = os.path.join(_bin, "llvm-ranlib")
WINDRES = os.path.join(_bin, TRIPLE + "-windres")
READOBJ = os.path.join(_bin, "llvm-readobj")
SDL_OUT = os.path.join(OUT, "sdl")
BGFX_OUT = os.path.join(OUT, "bgfx")
AOT, GEN, WABT, FFINC = wl.AOT, wl.GEN, wl.WABT, wl.FFINC
EXE = os.path.join(OUT, "hulk.exe")
RENDERER = os.environ.get("HULK_WIN_RENDERER") or "vulkan"      # the app's default HULK_GFX_RENDERER
RENDERER_DEFS = ["-msse4.2", "-DBGFX_CONFIG_RENDERER_VULKAN=1", "-DBGFX_CONFIG_RENDERER_DIRECT3D11=0",
                 "-DBGFX_CONFIG_RENDERER_DIRECT3D12=0", "-DBGFX_CONFIG_RENDERER_OPENGL=0",
                 "-DBGFX_CONFIG_RENDERER_OPENGLES=0", "-DBGFX_CONFIG_RENDERER_METAL=0"]
# wasm2c's runtime configuration: one for every unit that includes wasm-rt.h (the module's C, the runtime, the runner)
WASM_RT = ["-DWASM_RT_MEMCHECK_BOUNDS_CHECK=1", "-DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1"]
STACK = 64 << 20
# the POSIX pieces (run/win): the compat header force-included, <dlfcn.h> / <sys/uio.h> stand-ins on the path
COMPAT = ["-D_FILE_OFFSET_BITS=64", "-D_WIN32_WINNT=0x0A00", "-I" + os.path.join(WIN, "include"),
          "-include", os.path.join(WIN, "hulk_win_compat.h")]
SYSLIBS = ["-lws2_32", "-liphlpapi", "-lbcrypt", "-lwinhttp", "-lsetupapi", "-lwinmm", "-limm32", "-lversion",
           "-lole32", "-loleaut32", "-luuid", "-lgdi32", "-luser32", "-lshell32", "-lcfgmgr32", "-lhid", "-ladvapi32",
           "-ldbghelp", "-lpsapi", "-lpthread"]     # (winpthreads: disc.c, clock_gettime, sched_yield; static)
# what a Windows 10/11 installation always has (check: hulk.exe may import nothing else)
SYSTEM_DLLS = {"kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "ole32.dll", "oleaut32.dll", "advapi32.dll",
               "ws2_32.dll", "iphlpapi.dll", "bcrypt.dll", "winhttp.dll", "setupapi.dll", "winmm.dll", "imm32.dll",
               "version.dll", "cfgmgr32.dll", "hid.dll", "dbghelp.dll", "psapi.dll", "comdlg32.dll", "shlwapi.dll",
               "dwmapi.dll", "uxtheme.dll", "ucrtbase.dll", "dinput8.dll", "xinput1_4.dll", "dxgi.dll", "d3d11.dll"}


def need_toolchain():
    if not TC or not os.path.exists(CC[0]):
        raise SystemExit("HULK_WIN_TOOLCHAIN must name an llvm-mingw tree (tools/win_cross.py toolchain): %r" % TC)


# --------------------------------------------------------------------------------------------- prep (as Linux's)
def cmd_prep(a):
    """wasm_linux prep into <out>: wasm2c, the SPIR-V sink / runner shaders, the build id, FFmpeg 8's headers."""
    wl.cmd_prep(a)


# --------------------------------------------------------------------------------------------- sdl / bgfx
def cmd_sdl(a):
    """SDL3 static for Windows: video (Win32 windows, Vulkan surfaces), WASAPI / DirectSound audio, XInput, RawInput,
    Windows.Gaming.Input and HIDAPI gamepads, haptics, the file dialog (the first-launch chooser)."""
    need_toolchain()
    lib = os.path.join(SDL_OUT, "lib/libSDL3.a")
    if wl.reuse(SDL_OUT, a.key, lib):
        print("sdl: %s (kept: key %s)" % (lib, a.key))
        return
    bd = os.path.join(SDL_OUT, "cmake")
    shutil.rmtree(bd, ignore_errors=True)
    os.makedirs(bd, exist_ok=True)
    tcf = os.path.join(SDL_OUT, "toolchain.cmake")
    with open(tcf, "w") as f:
        f.write("\n".join([
            "set(CMAKE_SYSTEM_NAME Windows)", "set(CMAKE_SYSTEM_PROCESSOR x86_64)",
            "set(CMAKE_C_COMPILER %s)" % CC[0], "set(CMAKE_CXX_COMPILER %s)" % CXX[0],
            "set(CMAKE_RC_COMPILER %s)" % WINDRES, "set(CMAKE_AR %s)" % AR, "set(CMAKE_RANLIB %s)" % RANLIB,
            "set(CMAKE_FIND_ROOT_PATH %s)" % os.path.join(TC, TRIPLE),
            "set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)", "set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)",
            "set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)", "set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)", ""]))
    cfg = ["cmake", "-S", os.path.join(TP, "src/SDL"), "-B", bd, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
           "-DCMAKE_TOOLCHAIN_FILE=" + tcf, "-DCMAKE_INSTALL_PREFIX=" + SDL_OUT,
           "-DSDL_SHARED=OFF", "-DSDL_STATIC=ON", "-DSDL_TEST_LIBRARY=OFF", "-DSDL_TESTS=OFF", "-DSDL_EXAMPLES=OFF",
           "-DSDL_VIDEO=ON", "-DSDL_OPENGL=OFF", "-DSDL_OPENGLES=OFF", "-DSDL_VULKAN=ON", "-DSDL_GPU=OFF",
           "-DSDL_RENDER=OFF", "-DSDL_CAMERA=OFF", "-DSDL_DIALOG=ON", "-DSDL_TRAY=OFF", "-DSDL_POWER=ON",
           "-DSDL_SENSOR=ON", "-DSDL_AUDIO=ON", "-DSDL_JOYSTICK=ON", "-DSDL_HAPTIC=ON", "-DSDL_HIDAPI=ON",
           "-DSDL_XINPUT=ON", "-DSDL_WASAPI=ON", "-DSDL_DIRECTX=ON"]
    logp = os.path.join(OUT, "sdl-build.log")
    with open(logp, "w") as f:
        for cmd in (cfg, ["cmake", "--build", bd, "-j", str(a.jobs)], ["cmake", "--install", bd]):
            f.write("$ " + " ".join(cmd) + "\n")
            f.flush()
            if subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT).returncode:
                raise SystemExit("SDL3 failed at %s (log %s)" % (cmd[1], logp))
    log = open(logp).read()
    got = dict(re.findall(r"^--\s+SDL_(\w+)\s+\(Wanted: \w+\): (\w+)$", log, re.M))
    miss = [n for n in ("VULKAN", "HIDAPI", "XINPUT", "WASAPI", "DIALOG") if got.get(n) not in (None, "ON")]
    if miss:
        raise SystemExit("SDL3: configure left out %s (log %s)" % (", ".join(miss), logp))
    shutil.rmtree(bd, ignore_errors=True)
    wl.stamp(SDL_OUT, a.key)
    print("sdl: %s" % lib)


def cmd_bgfx(a):
    need_toolchain()
    common, units = wl.prep_info()
    lib = os.path.join(BGFX_OUT, "lib/bgfx.a")
    if wl.reuse(BGFX_OUT, a.key, lib):
        print("bgfx: %s (kept: key %s)" % (os.path.dirname(lib), a.key))
        return
    os.makedirs(os.path.join(BGFX_OUT, "obj"), exist_ok=True)
    os.makedirs(os.path.join(BGFX_OUT, "lib"), exist_ok=True)
    # (Vulkan only: no DirectX headers. bx's file.cpp calls _wmkdir / _wrmdir but includes <direct.h> only for MSVC)
    mingw = ["-include", "direct.h", "-DBX_CONFIG_CRT_DIRECTORY_READER=0"]     # (and mingw's dirent has no d_type)
    cxx = CXX + ["-std=c++20", "-O2", "-fno-exceptions", "-fno-rtti", "-Wno-deprecated-declarations",
                 "-ffunction-sections", "-fdata-sections", "-D_WIN32_WINNT=0x0A00"] + common + RENDERER_DEFS + mingw + \
        ["-DHULK_VK_NO_TIMER_QUERY=1", "-DHULK_VK_PRECISE_OCCLUSION=1", "-DHULK_VK_SWAPCHAIN_MIN=1"]
    jobs, libs = [], {}
    for name, srcs in units.items():
        for src, extra in srcs:
            obj = os.path.join(BGFX_OUT, "obj", "%s-%s.o" % (name, os.path.splitext(os.path.basename(src))[0]))
            if os.path.exists(obj):
                os.remove(obj)
            jobs.append((cxx + extra + ["-c", src], obj))
            libs.setdefault(name, []).append(obj)
    t = time.time()
    wl.compile_all(jobs, a.jobs)
    for name, objs in libs.items():
        out = os.path.join(BGFX_OUT, "lib", name + ".a")
        if os.path.exists(out):
            os.remove(out)
        subprocess.run([AR, "rcs", out] + objs, check=True)
    shutil.rmtree(os.path.join(BGFX_OUT, "obj"), ignore_errors=True)
    wl.stamp(BGFX_OUT, a.key)
    print("bgfx windows-x64: %s in %.0f s" % (os.path.join(BGFX_OUT, "lib"), time.time() - t))


# --------------------------------------------------------------------------------------------- build
MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="HulkUD.App" version="1.0.0.0" processorArchitecture="amd64"/>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
      <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>
    </windowsSettings>
  </application>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
    </application>
  </compatibility>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security><requestedPrivileges><requestedExecutionLevel level="asInvoker" uiAccess="false"/></requestedPrivileges></security>
  </trustInfo>
</assembly>
"""


def icon_ico():
    """The icon (wasm_linux's drawn H, no game art) as an .ico holding PNG images (Windows Vista and later)."""
    pngs = [wl.icon_png(n) for n in (256, 48, 32, 16)]
    hdr = struct.pack("<HHH", 0, 1, len(pngs))
    off = 6 + 16 * len(pngs)
    ents, body = b"", b""
    for n, p in zip((256, 48, 32, 16), pngs):
        ents += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(p), off + len(body))
        body += p
    return hdr + ents + body


def resources(od, bid):
    """the manifest (UTF-8 code page, per-monitor DPI, long paths), the icon and the version block -> a COFF object"""
    rd = os.path.join(od, "res")
    os.makedirs(rd, exist_ok=True)
    open(os.path.join(rd, "hulk.manifest"), "w").write(MANIFEST)
    open(os.path.join(rd, "hulk.ico"), "wb").write(icon_ico())
    safe = re.sub(r"[^A-Za-z0-9+._-]", "", bid)[:40] or "unknown"
    rc = "\n".join([
        '#include <winver.h>',
        '1 24 "hulk.manifest"',
        '1 ICON "hulk.ico"',
        'VS_VERSION_INFO VERSIONINFO', 'FILEVERSION 1,0,0,0', 'PRODUCTVERSION 1,0,0,0', 'FILEOS VOS_NT_WINDOWS32',
        'FILETYPE VFT_APP', 'BEGIN', ' BLOCK "StringFileInfo"', ' BEGIN', '  BLOCK "040904b0"', '  BEGIN',
        '   VALUE "FileDescription", "Hulk UD (the player\'s own game)"',
        '   VALUE "ProductName", "Hulk UD"', '   VALUE "ProductVersion", "%s"' % safe,
        '   VALUE "FileVersion", "%s"' % safe, '   VALUE "OriginalFilename", "hulk.exe"', '  END', ' END',
        ' BLOCK "VarFileInfo"', ' BEGIN', '  VALUE "Translation", 0x409, 1200', ' END', 'END', ""])
    open(os.path.join(rd, "hulk.rc"), "w").write(rc)
    obj = os.path.join(od, "hulk-res.o")
    r = subprocess.run([WINDRES, "-I", rd, os.path.join(rd, "hulk.rc"), "-O", "coff", "-o", obj], capture_output=True,
                       text=True)
    if r.returncode:
        raise SystemExit("windres: " + (r.stdout + r.stderr)[-2000:])
    return obj


def cmd_build(a):
    need_toolchain()
    common, _ = wl.prep_info()
    import disc_pack
    for p in (os.path.join(AOT, "game-impl.h"), os.path.join(GEN, "pddi_shaders.h")):
        if not os.path.exists(p):
            raise SystemExit("no %s (wasm_windows.py prep)" % p)
    for p in (os.path.join(SDL_OUT, "lib/libSDL3.a"), os.path.join(BGFX_OUT, "lib/bgfx.a")):
        if not os.path.exists(p):
            raise SystemExit("no %s (wasm_windows.py sdl / bgfx)" % p)
    t = time.time()
    share, inc = os.path.join(WABT, "share"), os.path.join(WABT, "include")
    od = os.path.join(OUT, "obj")
    os.makedirs(od, exist_ok=True)
    gflags = [a.opt, "-I", AOT, "-I", share, "-I", inc, "-w", "-fno-strict-aliasing", "-ffp-contract=off"] + WASM_RT
    impl = open(os.path.join(AOT, "game-impl.h"), "rb").read()
    jobs = []
    srcs = [os.path.join(AOT, f) for f in sorted(os.listdir(AOT)) if f.endswith(".c")] + \
        [os.path.join(share, f) for f in ("wasm-rt-impl.c", "wasm-rt-mem-impl.c", "wasm-rt-exceptions-impl.c")]
    for src in srcs:
        cmd = CC + gflags + ["-c", src]
        jobs.append((cmd, os.path.join(od, "%s.%s.o" % (os.path.basename(src)[:-2],
                                                        wl.key(open(src, "rb").read(), impl, " ".join(cmd))))))
    ff = ["-DHULK_HAVE_FFMPEG=1", "-I" + FFINC, '-DHULK_FFMPEG_LIBDIR=""'] \
        if os.path.exists(os.path.join(FFINC, "libavformat/avformat.h")) else []
    if not ff:
        print("build: no FFmpeg headers at %s: the movies play black" % FFINC)
    run = os.path.join(HOST, "run")
    rdef = ['-DHULK_WIN_DEFAULT_RENDERER="%s"' % RENDERER]
    cxx = CXX + ["-std=c++20", "-O2", "-g", "-fno-exceptions", "-fno-rtti", "-Wall", "-Wno-unused-parameter",
                 "-Wno-unused-private-field", "-Wno-deprecated-declarations", "-I" + os.path.join(SDLDIR, "pddi"),
                 "-I" + GEN, "-I" + SDLDIR, "-I" + os.path.join(SDL_OUT, "include"), "-I" + AOT, "-I" + share,
                 "-I" + inc, "-I" + os.path.join(TP, "src/bx/include"), "-I" + os.path.join(TP, "src/bimg/include"),
                 "-I" + os.path.join(TP, "src/bgfx/include")] + \
        common + RENDERER_DEFS + COMPAT + WASM_RT + rdef
    cc = CC + ["-std=c11", "-O2", "-g", "-Wall", "-Wno-unused-parameter", "-I" + SDLDIR] + COMPAT + WASM_RT
    host = [(os.path.join(run, "native.c"), CC + gflags + COMPAT + ["-DHULK_APP=1"]),
            (os.path.join(run, "disc.c"), cc + disc_pack.zstd_flags()),
            (os.path.join(run, "zstd_dec.c"), cc + disc_pack.zstd_flags()),
            (os.path.join(WIN, "compat.c"), cc)]
    for f in sorted(os.listdir(os.path.join(run, "app"))):
        if f.endswith(".cpp"):
            host.append((os.path.join(run, "app", f), cxx))
        elif f.endswith(".c"):
            host.append((os.path.join(run, "app", f), cc + ["-I" + os.path.join(SDL_OUT, "include")] + ff))
    for f in ("bgfx_sink.cpp", "bgfx_bridge.cpp"):
        host.append((os.path.join(SDLDIR, "pddi", f), cxx + ["-DHULK_PDDI_HOST=1", "-DHULK_PDDI_EMBED_SHADERS=1",
                                                            "-DHULK_PDDI_BRIDGE_HOST=1", "-DHULK_SINK_OVERLAY=1"]))
    host.append((os.path.join(SDLDIR, "platform_events.cpp"), cxx + ["-DHULK_SDL_LINKED=1"]))
    hdrs = b"".join(open(os.path.join(dp, f), "rb").read()
                    for dp in (run, os.path.join(run, "app"), WIN, os.path.join(WIN, "include"),
                               os.path.join(WIN, "include/sys"), os.path.join(SDLDIR, "pddi"), GEN,
                               os.path.join(SDLDIR, "input"), os.path.join(SDLDIR, "movies"), os.path.join(SDLDIR, "audio"))
                    if os.path.isdir(dp) for f in sorted(os.listdir(dp))
                    if os.path.isfile(os.path.join(dp, f)))
    for src, flags in host:
        cmd = flags + ["-c", src]
        jobs.append((cmd, os.path.join(od, "%s.%s.o" % (os.path.basename(src).rsplit(".", 1)[0],
                                                        wl.key(open(src, "rb").read(), hdrs, impl, " ".join(cmd))))))
    wl.compile_all(jobs, a.jobs)
    keep = {j[1] for j in jobs}
    for f in os.listdir(od):
        p = os.path.join(od, f)
        if os.path.isfile(p) and p not in keep:
            os.remove(p)
    bid = json.load(open(os.path.join(OUT, "prep.json"))).get("build_id", "unknown")
    res = resources(od, bid)
    lib = os.path.join(BGFX_OUT, "lib")
    cmd = CXX + ["-o", EXE + ".tmp"] + [j[1] for j in jobs] + [res] + \
        [os.path.join(lib, n + ".a") for n in ("bgfx", "bimg", "bx")] + [os.path.join(SDL_OUT, "lib/libSDL3.a")] + \
        ["-static", "-mwindows", "-Wl,--stack,%d" % STACK, "-Wl,--gc-sections", "-Wl,--build-id", "-Wl,-s",
         "-Wl,--pdb=" + os.path.join(OUT, "hulk.pdb")] + SYSLIBS      # (-s: no COFF symbol table or DWARF after the image; the PDB keeps the symbols)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("link: " + r.stderr[-4000:])
    os.replace(EXE + ".tmp", EXE)
    json.dump({"link": " ".join(cmd), "renderer": RENDERER}, open(os.path.join(OUT, "build.json"), "w"), indent=1)
    print("hulk.exe: %s %d MB in %.0f s" % (EXE, os.path.getsize(EXE) >> 20, time.time() - t))


# --------------------------------------------------------------------------------------------- zip
README = """Hulk UD for Windows (x86-64, Windows 10 or 11)
================================================

Built from the decompilation's sources and the builder's own copy of the game: share it only privately.

The game itself is not in this folder. At first launch hulk.exe asks for your own copy of the disc: the
extracted disc folder, its default.xbe, an Xbox disc image (.iso) or a disc pack (.hulkdisc). The choice is
remembered. A game.hulkdisc (or game.iso) lying beside hulk.exe is used without asking. Start hulk.exe with
--choose-game to choose again.

Your saves, settings, texture packs (mods), photos and the last run's log (hulk.log) are in
%APPDATA%\\HulkUD.

Graphics: Vulkan (your GPU driver's). Controllers: any XInput pad (an Xbox controller, the ROG Ally's built-in
controls), DualShock / DualSense and others through SDL. Keyboard works too.

Movies (the cut-scenes) need FFmpeg 8's shared libraries (LGPL): put avutil-60.dll, avcodec-62.dll,
avformat-62.dll and swresample-6.dll (from any FFmpeg 8.x "shared" Windows build) in a folder named ffmpeg beside
hulk.exe, or beside hulk.exe itself. Without them the movies play black and can be skipped (hold B).

Licences of the parts compiled in are in the licenses folder.
"""


def cmd_zip(a):
    exe = a.exe or EXE
    if not os.path.exists(exe):
        raise SystemExit("no %s (wasm_windows.py build)" % exe)
    out = os.path.abspath(a.out)
    top = "HulkUD"
    when = time.localtime()[:6]     # (every member dated now: the job's third-party files carry mtime 0, before ZIP's 1980)

    def put(name, data, mode=0o644):
        zi = zipfile.ZipInfo(top + "/" + name, when)
        zi.compress_type = zipfile.ZIP_DEFLATED
        zi.external_attr = mode << 16
        z.writestr(zi, data, compresslevel=9)
    with zipfile.ZipFile(out + ".tmp", "w") as z:
        put("hulk.exe", open(exe, "rb").read(), 0o755)
        put("README.txt", README.replace("\n", "\r\n"))
        for f in ("LICENSES-SDL.txt", "LICENSES-FFMPEG.txt", "COPYING.LGPLv2.1-FFMPEG", "LICENSES.txt"):
            p = os.path.join(TP, "out", f)
            if os.path.exists(p):
                put("licenses/" + f, open(p, "rb").read())
        put("licenses/README.txt", (
            "Third-party code compiled into hulk.exe: SDL3 (zlib licence), bgfx / bx / bimg (BSD-2-Clause), zstd (BSD),\n"
            "wasm2c's runtime (Apache-2.0), libjuice (MPL-2.0), LLVM's libc++ / libunwind / compiler-rt (Apache-2.0 with\n"
            "LLVM exceptions) and mingw-w64's runtime and winpthreads (ZPL / MIT-style; see the mingw-w64 project).\n"
            "FFmpeg is not included (its libraries are loaded at run time when present).\n").replace("\n", "\r\n"))
    os.replace(out + ".tmp", out)
    print("zip: %s %d MB" % (out, os.path.getsize(out) >> 20))


# --------------------------------------------------------------------------------------------- check
def pe_info(path):
    """machine, subsystem, image size and the DLLs a PE imports (parsed here: no Windows tools needed)"""
    d = open(path, "rb").read()
    if d[:2] != b"MZ":
        raise SystemExit("%s: not a PE" % path)
    pe, = struct.unpack_from("<I", d, 0x3c)
    if d[pe:pe + 4] != b"PE\0\0":
        raise SystemExit("%s: no PE header" % path)
    machine, nsec, _, _, _, optsz, chars = struct.unpack_from("<HHIIIHH", d, pe + 4)
    opt = pe + 24
    magic, = struct.unpack_from("<H", d, opt)
    subsystem, = struct.unpack_from("<H", d, opt + 68)
    stack_reserve, = struct.unpack_from("<Q", d, opt + 72)
    ndirs, = struct.unpack_from("<I", d, opt + 108)
    imp_rva, imp_size = struct.unpack_from("<II", d, opt + 112 + 8)
    secs = []
    so = opt + optsz
    end = 0
    for i in range(nsec):
        name, vsize, va, rsize, rptr = struct.unpack_from("<8sIIII", d, so + 40 * i)
        secs.append((name.rstrip(b"\0").decode(), va, vsize, rptr, rsize))
        end = max(end, rptr + rsize)

    def off(rva):
        for _n, va, vs, rp, rs in secs:
            if va <= rva < va + max(vs, rs):
                return rp + rva - va
        raise ValueError(rva)

    def cstr(o):
        return d[o:d.index(b"\0", o)].decode()
    dlls = []
    if imp_rva:
        o = off(imp_rva)
        while True:
            ilt, _, _, name_rva, iat = struct.unpack_from("<IIIII", d, o)
            if not name_rva:
                break
            dlls.append(cstr(off(name_rva)))
            o += 20
    return {"machine": {0x8664: "x86-64", 0x14c: "i386", 0xaa64: "arm64"}.get(machine, hex(machine)),
            "pe32plus": magic == 0x20b, "subsystem": {2: "windows (GUI)", 3: "console"}.get(subsystem, subsystem),
            "stack_reserve": stack_reserve, "sections": [s[0] for s in secs], "image_end": end, "size": len(d),
            "overlay": len(d) - end, "imports": dlls}


def cmd_check(a):
    rep = {}
    bad = []
    for exe in a.exe:
        info = pe_info(exe)
        sysd = [x for x in info["imports"] if x.lower() in SYSTEM_DLLS or x.lower().startswith("api-ms-win-")]
        info["other_imports"] = [x for x in info["imports"] if x not in sysd]
        rep[exe] = info
        if info["machine"] != "x86-64" or info["other_imports"]:
            bad.append(exe)
    js = json.dumps(rep, indent=1)
    if a.json:
        open(a.json, "w").write(js)
    print(js)
    if bad:
        raise SystemExit("check: %s: not x86-64, or imports beyond the system's" % ", ".join(bad))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    c = sp.add_parser("prep")
    c.add_argument("--wasm-dir", default=os.path.join(ROOT, "build/wasm-app"))
    c.add_argument("--outputs", type=int, default=32)
    for n in ("sdl", "bgfx"):
        c = sp.add_parser(n)
        c.add_argument("--jobs", type=int, default=4)
        c.add_argument("--key", help="keep an earlier output built with this key (sources and flags; queue jobs)")
    c = sp.add_parser("build")
    c.add_argument("--jobs", type=int, default=4)
    c.add_argument("--opt", default="-O2")
    c = sp.add_parser("zip")
    c.add_argument("--exe")
    c.add_argument("--out", required=True)
    c = sp.add_parser("check")
    c.add_argument("exe", nargs="+")
    c.add_argument("--json")
    a = ap.parse_args(argv)
    {"prep": cmd_prep, "sdl": cmd_sdl, "bgfx": cmd_bgfx, "build": cmd_build, "zip": cmd_zip, "check": cmd_check}[a.cmd](a)


if __name__ == "__main__":
    main()
