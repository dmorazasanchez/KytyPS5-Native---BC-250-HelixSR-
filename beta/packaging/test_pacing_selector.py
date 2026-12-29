"""The packaged selector forwards the presentation pacing A/B switches only when set and valid (dry run, no game)."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ANCHOR = "KYTY_VRR_ANCHOR"
DETILE = "KYTY_PRESENT_DIRECT_DETILE"
EARLY = "KYTY_FG_VRR_EARLY_REAL"
DEPTH = "KYTY_FLIP_SUBMIT_DEPTH"
FAST = "KYTY_NATIVE_GPU_TRANSLATE_FAST"
STREAM = {"KYTY_NATIVE_GPU_STREAM_REHEAD": "1", "KYTY_NATIVE_GPU_STREAM_SLOT_RELEASE": "1",
          "KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH": "2", "KYTY_PSSR_TRACKER_GO": "1",
          "KYTY_PSSR_FG_TRACKER_GO": "1", "KYTY_PSSR_MERGE_EOP": "1"}
IMPORTS = {"KYTY_PRESENT_TILED_IMPORT": "1", "KYTY_PRESENT_DCC_IMPORT": "2",
           "KYTY_PRESENT_DCC_COMPARE": "60", "KYTY_PRESENT_IMPORT_GTT": "1",
           "KYTY_LIVE_RENDER_SCALE_SYNC": "0", "KYTY_ZAR_DONTNEED": "0"}
COPY = "KYTY_NATIVE_GPU_DISPLAY_COPY"
SHRINK = "KYTY_DIRECT_MEMORY_SHRINK_MB"
NAMES = {*IMPORTS, COPY, SHRINK, ANCHOR, DETILE, EARLY, DEPTH, FAST, *STREAM}


class PacingSelectorTest(unittest.TestCase):
    def select(self, options, **route):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = shutil.copy(Path(__file__).with_name("selector-relocated.sh"), root)
            (root / "emulator").mkdir()
            # A fake reference backend and resolver, for the other-backend route.
            (root / "emulator/kyty_emulator_mastag_reference").touch(mode=0o700)
            (root / "runtime-implementation.py").write_text('print("")')
            env = dict(PATH=os.environ["PATH"], HOME=tmp, KYTYPS5_DATA_ROOT=tmp,
                       KYTY_EMULATOR_SELECTOR_DRY_RUN="1", KYTYPS5_ZSWAP_SHRINKER="auto",
                       **options, **route)
            result = subprocess.run(["bash", script], env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("Remaining Kyty/LSFG environment overrides:", result.stdout)
            got = {k: v for k, _, v in (line.partition("=") for line in result.stdout.splitlines()) if k in NAMES}
            reported = {k: v for k, _, v in (line.removeprefix("[runtime effective] ").partition("=")
                                             for line in result.stderr.splitlines()
                                             if line.startswith("[runtime effective] ")) if k in NAMES}
            self.assertEqual(got, reported, "every forwarded switch is reported")
            return got

    def test_import_controls(self):
        self.assertEqual(self.select(IMPORTS), IMPORTS)
        self.assertEqual(self.select(dict.fromkeys(IMPORTS, "01")), {})
        self.assertEqual(self.select({"KYTY_PRESENT_DCC_IMPORT": "3"}), {})
        self.assertEqual(self.select(IMPORTS, KYTYPS5_SAFE_LAUNCH="1"), {})
        self.assertEqual(self.select(IMPORTS, KYTYPS5_RUNTIME_BACKEND="mastag"), {})

    def test_title_defaults(self):
        for title, key in [("PPSA12544", COPY), ("PPSA36082", COPY), ("PPSA17599", SHRINK)]:
            import json
            env = json.loads((Path(__file__).resolve().parents[1] / "title-defaults" / (title + ".json")).read_text())["env"]
            self.assertEqual(self.select(env, KYTY_BC250_TITLE_ID=title), {key: env[key]})
            self.assertEqual(self.select(env, KYTY_BC250_TITLE_ID="PPSA00000"), {})

    def test_unset_stays_unset(self):
        # Nothing is turned on by default, the translator switch included (Safe Launch never sends =0).
        self.assertEqual(self.select({}), {})

    def test_stream_and_tracker_opt_in(self):
        self.assertEqual(self.select(STREAM), STREAM)
        self.assertEqual(self.select(dict.fromkeys(STREAM, "01")), {})
        self.assertEqual(self.select(dict.fromkeys(STREAM, "3")), {})
        self.assertEqual(self.select(STREAM, KYTYPS5_SAFE_LAUNCH="1"), {})
        self.assertEqual(self.select(STREAM, KYTYPS5_RUNTIME_BACKEND="mastag"), {})

    def test_explicit_values_forwarded(self):
        on = {ANCHOR: "1", DETILE: "1", EARLY: "1", DEPTH: "2"}
        self.assertEqual(self.select(on), on)
        off = {ANCHOR: "0", DETILE: "0", EARLY: "0", DEPTH: "0"}
        self.assertEqual(self.select(off), off)
        self.assertEqual(self.select({DEPTH: "16"}), {DEPTH: "16"})

    def test_malformed_dropped(self):
        for bad in ["2", "yes", "1 ", "", "01", "$(id)", "1\nKYTY_VRR=1"]:
            with self.subTest(bad=bad):
                self.assertEqual(self.select({ANCHOR: bad, DETILE: bad, EARLY: bad}), {})
        for bad in ["1", "17", "-1", "2x", "64"]:
            with self.subTest(depth=bad):
                self.assertEqual(self.select({DEPTH: bad}), {})

    def test_safe_launch_and_other_backends_drop_them(self):
        on = {ANCHOR: "1", DETILE: "1", EARLY: "1", DEPTH: "2", FAST: "1"}
        for route in [dict(KYTYPS5_SAFE_LAUNCH="1"), dict(KYTYPS5_RUNTIME_BACKEND="mastag")]:
            with self.subTest(route=route):
                self.assertEqual(self.select(on, **route), {})


if __name__ == "__main__":
    unittest.main()
