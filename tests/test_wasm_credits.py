"""tools/wasm_app.py's remastered credit (wcredit1): the name comes only from an untracked credits.local.json, goes
masked into the generated header, and without the file the header holds an empty name. A placeholder name only."""
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import wasm_app  # noqa: E402

PLACEHOLDER = "Example Name"


def unmask(h):
    b = [int(x, 16) for x in re.search(r"\{([^}]*)\}", open(h).read()).group(1).split(",")]
    return bytes(c ^ ((i * 131 + 71) & 0xff) for i, c in enumerate(b)).rstrip(b"\0").decode()


class Credits(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.old = os.environ.get("HULK_CREDITS_CONFIG")

    def tearDown(self):
        if self.old is None:
            os.environ.pop("HULK_CREDITS_CONFIG", None)
        else:
            os.environ["HULK_CREDITS_CONFIG"] = self.old
        self.tmp.cleanup()

    def config(self, cfg):
        p = os.path.join(self.tmp.name, "credits.json")
        with open(p, "w") as f:
            json.dump(cfg, f)
        os.environ["HULK_CREDITS_CONFIG"] = p

    def test_name_masked(self):
        self.config({"remastered_by": "  Example   Name "})
        wasm_app.write_credits_config(self.tmp.name)
        h = os.path.join(self.tmp.name, "hulk_credits_config.h")
        self.assertNotIn(PLACEHOLDER, open(h).read())
        self.assertEqual(unmask(h), PLACEHOLDER)

    def test_no_file(self):
        os.environ["HULK_CREDITS_CONFIG"] = os.path.join(self.tmp.name, "missing.json")
        wasm_app.write_credits_config(self.tmp.name)
        self.assertEqual(unmask(os.path.join(self.tmp.name, "hulk_credits_config.h")), "")

    def test_refused(self):
        for bad in ("x" * (wasm_app.CREDIT_MAX + 1), "Examplé Name"):
            self.config({"remastered_by": bad})
            with self.assertRaises(SystemExit):
                wasm_app.credits_baked()

    def test_ignored(self):
        r = subprocess.run(["git", "check-ignore", "-q", wasm_app.CREDITS_CONFIG], cwd=ROOT)
        self.assertEqual(r.returncode, 0, "credits.local.json must be gitignored")


if __name__ == "__main__":
    unittest.main()
