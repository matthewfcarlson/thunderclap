#!/usr/bin/env python3
"""texpack_switch.py: the wtex1 regression run. Texture packs (and Mipmaps / Anisotropic Filtering / Frame Rate) are
switched again and again in the middle of a play3 replay, at once and in both directions (a pack <-> none <-> another
pack, folder packs and one-file .hulkpacks, one shaped like an HD pack), with the remastered defaults on, through the settings' own path (HULK_SETTINGS_AT: hulk_setting_choose at a
frame's end, as the options menu does). Passes when the replay reaches its target frame and every switch was applied.

The packs are synthetic and made here from the player's own disc (isos/extracted): every texture's sink key with a solid
colour (red at twice the size, blue at the size, green every second key and hd every key at four times the size as
baked .hulkpacks). Before the fix the Metal app crashed at frame 3000 (hd -> Off) in bgfx's TextureMtl::commit: Lasting
Decals' copies drew the destroyed replacement. They are derived content: they
stay in OUT (under build/), never committed.

  build/venv/bin/python tests/wasm/texpack_switch.py packs OUT/mods         # the packs only (to ship to a queue job)
  build/venv/bin/python tests/wasm/texpack_switch.py env                    # the test's environment lines
  build/venv/bin/python tests/wasm/texpack_switch.py run EXE OUT [--frames N] [--renderer null|metal]

On the queue (Metal): ship the packs and point HULK_MODS_DIR at them ("{RUN}" is the job's run directory):
  wasm_build_job.py test --exe JOB --files OUT/mods=wbrun/mods --test sw=metal:14400 \\
      --test-env HULK_MODS_DIR={RUN}/wbrun/mods $(texpack_switch.py env | sed 's/^/--test-env /')
"""
import json
import os
import struct
import subprocess
import sys
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))


def name_hash(n):
    """texpack_name_hash: the Texture Pack setting's value for a pack (FNV-1a, 31 bits, never 0)"""
    h = 2166136261
    for c in n.encode():
        h = ((h ^ c) * 16777619) & 0xffffffff
    return (h & 0x7fffffff) or 1


RED, BLUE, GREEN, HD = name_hash("red"), name_hash("blue"), name_hash("green"), name_hash("hd")
# frame: changes (applied together at the frame's end). 3000 (hd -> Off) is where the old runner crashed on Metal.
SWITCHES = [
    (3000, "texture_pack=0"), (3600, "texture_pack=%d" % BLUE), (4000, "texture_pack=%d" % HD),
    (4600, "texture_pack=%d" % GREEN), (5200, "texture_pack=%d" % RED), (6000, "mipmaps=0"),
    (6400, "mipmaps=1+aniso=0"), (6800, "aniso=16+frame_rate=60"), (7400, "texture_pack=%d" % BLUE),
    (8000, "texture_pack=%d" % HD), (8600, "texture_pack=0"), (9200, "texture_pack=%d+frame_rate=120" % RED),
    (9800, "texture_pack=%d" % BLUE), (10400, "frame_rate=30+mipmaps=0"), (10401, "mipmaps=1"),
    (10402, "texture_pack=%d" % GREEN), (10403, "texture_pack=0"), (10404, "texture_pack=%d" % HD),
    (10405, "texture_pack=%d" % BLUE), (11000, "texture_pack=0+mipmaps=0+aniso=0"),
    (11600, "texture_pack=%d+mipmaps=1+aniso=16" % HD), (12200, "frame_rate=60+texture_pack=%d" % GREEN),
    (12800, "texture_pack=%d" % BLUE), (13400, "texture_pack=0"), (14000, "texture_pack=%d" % HD),
] + [(14200 + k, "texture_pack=%d" % (HD, 0, RED)[k % 3]) for k in range(30)]


# the remastered defaults (a replay pins faithful values for every row it does not name): Lasting Decals among them,
# whose kept copies drew a switched-away replacement's destroyed texture (wtex1)
REMASTERED = ("remastered=1,render_res=0,upscaler=1,render_scale=0,hud_res=1,move_prompts=1,fog=1,mipmaps=1,aniso=16,"
              "msaa=1,lighting=1,dyn_lights=1,char_light=1,contact=1,bounce=1,decals=1,hdr=1,hdr_out=2,motion_blur=1,ao=1,"
              "shadows=2,windows=1,reflections=1,night_lights=1,atmosphere=1,light_shafts=1,weather=1,grade=2,dof=1,"
              "lens_flare=1,aberration=1,particles=1,debris=1,water=1,grass=2,foliage_wind=1,far_field=1,aspect=43")


def env():
    return {"HULK_SETTINGS": "%s,texture_pack=%d" % (REMASTERED, HD),
            "HULK_SETTINGS_AT": ";".join("%d:%s" % s for s in SWITCHES), "HULK_TEXPACK_LOG": "1",
            "HULK_WEATHER_SEED": "1", "HULK_SEGV_BT": "1", "HULK_DECAL_LOG": "1"}


def png(w, h, rgb, noise=False):
    row = b"\x00" + bytes(list(rgb) + [255]) * w
    rows = b"".join(b"\x00" + os.urandom(4 * w) for _ in range(h)) if noise else row * h
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def make_pack(xbox, out, name, rgb, scale, every=1, noisy=0, cap=2048):
    import texpack_convert as tc
    tex = os.path.join(out, name, "textures")
    os.makedirs(tex, exist_ok=True)
    seen, idx = set(), []
    for _a, _p, _t, blob in tc.xbox_textures(xbox):
        u = tc.sink_upload(blob)
        if not u:
            continue
        k = tc.sink_key(*u)
        if k in seen:
            continue
        seen.add(k)
        if len(seen) % every:
            continue
        w, h = min(cap, max(4, int(u[1] * scale))), min(cap, max(4, int(u[2] * scale)))
        f = "tex-%s.png" % k
        with open(os.path.join(tex, f), "wb") as fo:
            fo.write(png(w, h, rgb, len(idx) < noisy))
        idx.append("tex-%s %s\n" % (k, f))
    with open(os.path.join(tex, "index.txt"), "w") as fo:
        fo.write("".join(idx))
    return len(idx)


def bundle(xbox, src, out):
    subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools/texpack_convert.py"), "bundle", src, xbox, out],
                   check=True)


def packs(mods):
    xbox = os.path.join(ROOT, "isos/extracted")
    os.makedirs(mods, exist_ok=True)
    src = os.path.join(os.path.dirname(os.path.abspath(mods)), "packs-src")
    print("red: %d textures" % make_pack(xbox, mods, "red", (220, 40, 40), 2))
    print("blue: %d textures" % make_pack(xbox, mods, "blue", (40, 40, 220), 1))
    # one-file packs (baked): disc.c never mounts a file under 1 MB as an image, so some textures are noise
    print("green: %d textures" % make_pack(xbox, src, "green", (40, 220, 40), 1, every=2, noisy=600))
    bundle(xbox, os.path.join(src, "green"), os.path.join(mods, "green.hulkpack"))
    # an HD pack's shape: every texture at four times its size (to 4096), baked, one file
    print("hd: %d textures" % make_pack(xbox, src, "hd", (200, 200, 60), 4, noisy=600, cap=4096))
    bundle(xbox, os.path.join(src, "hd"), os.path.join(mods, "hd.hulkpack"))
    subprocess.run(["rm", "-rf", src], check=True)


def check(stdout, last, frames):
    applied = stdout.count("HULK_SETTINGS_AT ")
    want = sum(len(c.split("+")) for f, c in SWITCHES if f < frames)
    switched = stdout.count("hulk-app: texture pack: ")
    problems = []
    if last < frames:
        problems.append("last frame %d < %d" % (last, frames))
    if applied < want:
        problems.append("%d of %d settings applied" % (applied, want))
    if "no such row" in stdout:
        problems.append("a setting row is missing")
    if "hulk-app: signal" in stdout or "trap:" in stdout:
        problems.append("crashed (stdout.txt has the native stack)")
    return problems, applied, switched


def run(exe, out, frames, renderer):
    mods = os.path.join(out, "mods")
    if not os.path.exists(os.path.join(mods, "green.hulkpack")):
        packs(mods)
    run_dir = os.path.join(out, "run")
    os.makedirs(os.path.join(run_dir, "appdir"), exist_ok=True)
    e = dict(env(), HULK_MODS_DIR=os.path.abspath(mods), HULK_APP_DIR=os.path.abspath(os.path.join(run_dir, "appdir")),
             HULK_NO_UI="1", HULK_GFX_RENDERER=renderer)
    argv = [sys.executable, os.path.join(ROOT, "tools/native_replay.py"), "run", "--exe", exe, "--out", run_dir,
            "--frames", str(frames), "--timeout", "3600", "--no-check"]
    for k, v in e.items():
        argv += ["--env", "%s=%s" % (k, v)]
    argv += ["--", os.path.join(ROOT, "isos/extracted/default.xbe")]
    subprocess.run(argv, cwd=ROOT)
    so = open(os.path.join(run_dir, "stdout.txt"), errors="replace").read()
    last = (json.load(open(os.path.join(run_dir, "result.json"))).get("last_frame") or 0)
    problems, applied, switched = check(so, last, frames)
    if problems:
        print("FAIL: " + "; ".join(problems))
        return 1
    print("ok: last frame %d, %d settings applied, %d pack switches" % (last, applied, switched))
    return 0


def main():
    a = sys.argv[1:]
    if a[:1] == ["packs"] and len(a) == 2:
        packs(a[1])
    elif a[:1] == ["env"]:
        for k, v in env().items():
            print("%s=%s" % (k, v))
    elif a[:1] == ["run"] and len(a) >= 3:
        frames = int(a[a.index("--frames") + 1]) if "--frames" in a else 14400
        renderer = a[a.index("--renderer") + 1] if "--renderer" in a else "null"
        sys.exit(run(a[1], a[2], frames, renderer))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
