"""Exercise the packaged selector with no emulator, user runtime or game."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


AMM = "KYTY_AMM_WINMAP"
BATCH = "KYTY_AMM_WINMAP_BATCH"
DMEM = "KYTY_DMEM_WINMAP"
RANGES = "KYTY_DMEM_WINMAP_RANGES"
OPTIONS = {AMM: "2", BATCH: "0", DMEM: "1", RANGES: "0x1000000000+192G, 0x8000000000+256GiB"}


class WinMapSelectorTest(unittest.TestCase):
    def select(self, options, **route):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = shutil.copy(Path(__file__).with_name("selector-relocated.sh"), root)
            # Fake the reference backend and resolver for the dry run.
            (root / "emulator").mkdir()
            ref = root / "emulator/kyty_emulator_mastag_reference"
            ref.touch(mode=0o700)
            (root / "runtime-implementation.py").write_text('print("KYTY_AMM_WINMAP=1")')
            env = dict(PATH=os.environ["PATH"], HOME=tmp, KYTYPS5_DATA_ROOT=tmp,
                       KYTY_EMULATOR_SELECTOR_DRY_RUN="1", KYTYPS5_ZSWAP_SHRINKER="auto",
                       **options, **route)
            result = subprocess.run(["bash", script], env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("Remaining Kyty/LSFG environment overrides:", result.stdout)
            return {k: v for k, _, v in (line.partition("=") for line in result.stdout.splitlines()) if k in OPTIONS}

    def test_explicit_only(self):
        self.assertEqual(self.select({}), {})
        self.assertEqual(self.select(OPTIONS), OPTIONS)
        self.assertEqual(self.select(OPTIONS, KYTYPS5_ARCHIVE_READER="compatibility"), OPTIONS)
        self.assertEqual(self.select({DMEM: "0", BATCH: "1", RANGES: "64K+64K"}), {DMEM: "0"})
        self.assertEqual(self.select({AMM: "1x", DMEM: "3", BATCH: "2"}), {})
        self.assertEqual(self.select({DMEM: "2", BATCH: "1"}), {DMEM: "2", BATCH: "1"})

    def test_other_routes(self):
        for route in [dict(KYTYPS5_SAFE_LAUNCH="1"), dict(KYTY_NATIVE_GPU_PM4_MODE="fast"),
                      dict(KYTYPS5_RUNTIME_BACKEND="mastag")]:
            with self.subTest(route=route):
                self.assertEqual(self.select(OPTIONS, **route), {})

    def test_range_validation(self):
        for bad in ["0+64K", "64K+0", "1+2G", "1T+64K", "64K+65537", "64K+64K,",
                    "64K+64K\nKYTY_AMM_WINMAP=1", "64K+$(id)", "0xffffffffffff0000+64K",
                    ",".join(["64K+64K"] * 9), "64K+" + "9" * 512]:
            with self.subTest(bad=bad):
                self.assertEqual(self.select({DMEM: "1", RANGES: bad}), {DMEM: "1"})


if __name__ == "__main__":
    unittest.main()
