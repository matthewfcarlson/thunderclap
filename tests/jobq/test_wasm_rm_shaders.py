"""The runner's shaders of wasm app jobs (wtool1): tools/rm_shaders.py's output root and source key, and
tools/wasm_build_job.py's choice of the shaders and the runner a job ships. No hosts, shaderc or game data needed.

  build/venv/bin/python -m unittest tests.jobq.test_wasm_rm_shaders     (from the repo root)
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

TMP = tempfile.mkdtemp(prefix="wbrm-test-")
os.environ["JOBQ_DIR"] = TMP
os.environ["JOBQ_NO_DAEMON"] = "1"
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../tools"))
import rm_shaders  # noqa: E402
import wasm_build_job as wbj  # noqa: E402

SRC, VP = rm_shaders.SRC_REL, rm_shaders.VP_REL


def write(root, rel, text):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(text)
    return p


class Key(unittest.TestCase):
    def test_sources(self):
        self.assertTrue(rm_shaders.is_source(SRC + "/fs_px.sc"))
        self.assertTrue(rm_shaders.is_source(SRC + "/rm_city.sh"))
        self.assertTrue(rm_shaders.is_source(VP + "/fs_vp_stage.sh"))
        self.assertTrue(rm_shaders.is_source(VP + "/combiners.txt"))
        self.assertFalse(rm_shaders.is_source(VP + "/fs_vp.sc"))       # (faithful programs: wine_gfx's)
        self.assertFalse(rm_shaders.is_source(SRC + "/README.md"))
        self.assertFalse(rm_shaders.is_source(SRC + "/sub/x.sc"))

    def test_key(self):
        a = {SRC + "/a.sc": b"x", VP + "/b.sh": b"y"}
        self.assertEqual(rm_shaders.source_key(a), rm_shaders.source_key(dict(reversed(list(a.items())))))
        self.assertNotEqual(rm_shaders.source_key(a), rm_shaders.source_key(dict(a, **{SRC + "/a.sc": b"z"})))
        self.assertNotEqual(rm_shaders.source_key(a), rm_shaders.source_key({SRC + "/a.sc": b"x"}))

    def test_tree_key_is_this_trees(self):
        # the key of the checkout's tree is the key of HEAD's blobs plus no overlay when the shaders are clean
        root = rm_shaders.ROOT
        dirty = subprocess.run(["git", "status", "--porcelain", "--", SRC, VP], cwd=root, capture_output=True,
                               text=True).stdout.strip()
        if dirty:
            self.skipTest("uncommitted shader edits here")
        head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=root, capture_output=True, text=True).stdout.strip()
        self.assertEqual(rm_shaders.source_key(wbj.job_shader_blobs(head, {}, [])), rm_shaders.tree_key(root))


class OutRoot(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(dir=TMP)
        self.env = mock.patch.dict(os.environ)
        self.env.start()
        os.environ.pop("HULK_RM_SHADERS", None)
        os.environ.pop("HULK_TP_OUT", None)

    def tearDown(self):
        self.env.stop()
        shutil.rmtree(self.d, ignore_errors=True)

    def roots(self, tp):
        ws = os.path.join(self.d, "ws")
        os.makedirs(ws, exist_ok=True)
        t = tp(ws)
        return mock.patch.multiple(rm_shaders, ROOT=ws), mock.patch.multiple(
            rm_shaders.wine_gfx, TP=t, OUT=os.path.join(t, "out"))

    def test_checkout_owns_build(self):
        def tp(ws):
            os.makedirs(os.path.join(ws, "build/third_party"), exist_ok=True)
            return os.path.join(ws, "build/third_party")
        a, b = self.roots(tp)
        with a, b:
            self.assertEqual(rm_shaders.out_root(), os.path.join(rm_shaders.wine_gfx.OUT, "rm-shaders"))

    def test_workspace_linked_build(self):
        shared = os.path.join(self.d, "checkout/build")
        os.makedirs(os.path.join(shared, "third_party"))

        def tp(ws):
            os.symlink(shared, os.path.join(ws, "build"))
            return os.path.join(ws, "build/third_party")
        a, b = self.roots(tp)
        with a, b:
            self.assertEqual(rm_shaders.out_root(), os.path.join(rm_shaders.ROOT, ".rm-shaders"))
            self.assertEqual(rm_shaders.out_root("x"), os.path.abspath("x"))
            os.environ["HULK_RM_SHADERS"] = "/a/b"
            self.assertEqual(rm_shaders.out_root(), "/a/b")
            del os.environ["HULK_RM_SHADERS"]
            os.environ["HULK_TP_OUT"] = "/p/out"      # (a private third-party output: as before)
            self.assertEqual(rm_shaders.out_root(), os.path.join(rm_shaders.wine_gfx.OUT, "rm-shaders"))


class Prebuilt(unittest.TestCase):
    def test_refuses_another_trees(self):
        d = tempfile.mkdtemp(dir=TMP)
        tree, out = os.path.join(d, "t"), os.path.join(d, "o")
        write(tree, SRC + "/vs_a.sc", "a")
        write(tree, VP + "/combiners.txt", "# none\n")
        write(out, "metal/vs_a.bin", "bin")
        with mock.patch.object(rm_shaders.wine_gfx, "TP", d):        # (no shaderc there)
            rm_shaders.build(os.path.join(d, "gen"), ("metal",), tree, out)            # no key: a note
            self.assertTrue(os.path.exists(os.path.join(d, "gen/rm_shaders.h")))
            write(out, "metal/" + rm_shaders.KEY, json.dumps({"sources": rm_shaders.tree_key(tree)}))
            rm_shaders.build(os.path.join(d, "gen"), ("metal",), tree, out)
            write(out, "metal/" + rm_shaders.KEY, json.dumps({"sources": "0" * 16}))
            with self.assertRaises(SystemExit):
                rm_shaders.build(os.path.join(d, "gen"), ("metal",), tree, out)


class Job(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(dir=TMP)
        self.head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=wbj.ROOT, capture_output=True,
                                   text=True).stdout.strip()
        self.blobs = wbj.job_shader_blobs(self.head, {}, [])
        self.shared = os.path.join(self.d, "shared")
        self.tp = mock.patch.object(wbj, "tp", lambda *p: os.path.join(self.shared, *p[1:]) if p[0] == "out/rm-shaders"
                                    else os.path.join(self.d, *p))
        self.tp.start()

    def tearDown(self):
        self.tp.stop()
        shutil.rmtree(self.d, ignore_errors=True)

    def a(self, **k):
        return types.SimpleNamespace(**dict({"rm_shaders": None}, **k))

    def test_overlay(self):
        rel = sorted(r for r in self.blobs if r.startswith(SRC + "/"))[0]
        p = write(self.d, "x.sc", "changed")
        b = wbj.job_shader_blobs(self.head, {rel: p, "src/other.c": p}, [VP + "/combiners.txt"])
        self.assertEqual(b[rel], b"changed")
        self.assertNotIn(VP + "/combiners.txt", b)
        self.assertNotIn("src/other.c", b)

    def test_shared_matches(self):
        key = rm_shaders.source_key(self.blobs)
        write(self.shared, "metal/" + rm_shaders.KEY, json.dumps({"sources": key}))
        with mock.patch.object(rm_shaders, "build") as b:
            d, note = wbj.job_rm_shaders(self.a(), self.head, {}, [])
        self.assertIsNone(d)
        b.assert_not_called()

    def test_own_compile(self):
        write(self.shared, "metal/" + rm_shaders.KEY, json.dumps({"sources": "leaked"}))
        rel = sorted(r for r in self.blobs if r.startswith(SRC + "/"))[0]
        p = write(self.d, "x.sc", "changed")
        seen = {}

        def fake(gen, profiles, src_root, out):
            seen["src"] = open(os.path.join(src_root, rel)).read()
            seen["key"] = rm_shaders.tree_key(src_root)
            write(out, "metal/" + rm_shaders.KEY, json.dumps({"sources": seen["key"]}))
            write(out, "metal/vs_a.bin", "bin")
        with mock.patch.object(rm_shaders, "build", side_effect=fake) as b:
            d, note = wbj.job_rm_shaders(self.a(), self.head, {rel: p}, [])
            want = rm_shaders.source_key(wbj.job_shader_blobs(self.head, {rel: p}, []))
            self.assertEqual((seen["src"], seen["key"]), ("changed", want))
            self.assertEqual(d, os.path.join(wbj.RM_CACHE, want))
            d2, _ = wbj.job_rm_shaders(self.a(), self.head, {rel: p}, [])     # cached by key
            self.assertEqual((d2, b.call_count), (d, 1))
        self.assertEqual(open(os.path.join(self.shared, "metal", rm_shaders.KEY)).read(),
                         json.dumps({"sources": "leaked"}))      # the shared directory is never written

    def test_given_dir(self):
        g = os.path.join(self.d, "mine")
        with self.assertRaises(SystemExit):
            wbj.job_rm_shaders(self.a(rm_shaders=g), self.head, {}, [])        # no key
        write(g, "metal/" + rm_shaders.KEY, json.dumps({"sources": "other"}))
        with self.assertRaises(SystemExit):
            wbj.job_rm_shaders(self.a(rm_shaders=g), self.head, {}, [])        # another tree's
        write(g, "metal/" + rm_shaders.KEY, json.dumps({"sources": rm_shaders.source_key(self.blobs)}))
        self.assertEqual(wbj.job_rm_shaders(self.a(rm_shaders=g), self.head, {}, [])[0], g)


if __name__ == "__main__":
    unittest.main()
