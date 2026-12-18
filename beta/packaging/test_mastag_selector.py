"""Check the real packaged title defaults on the merged backend without a game."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class MergedSelectorTest(unittest.TestCase):
    def select(self, title="PPSA38500", **overrides):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            packaging = Path(__file__).resolve().parent
            script = shutil.copy(packaging / "selector-relocated.sh", root)
            shutil.copytree(packaging.parent / "title-defaults", root / "title-defaults")
            env = dict(PATH=os.environ["PATH"], HOME=tmp, KYTYPS5_DATA_ROOT=tmp,
                       KYTY_BC250_TITLE_ID=title, KYTY_EMULATOR_SELECTOR_DRY_RUN="1",
                       KYTYPS5_ZSWAP_SHRINKER="auto", **overrides)
            result = subprocess.run(["bash", script], env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return dict(line.split("=", 1) for line in result.stdout.splitlines()
                        if line.startswith("KYTY_") and "=" in line)

    def test_title_performance_defaults(self):
        for title in ("PPSA38500", "PPSA01547", "PPSA29660"):
            with self.subTest(title=title):
                got = self.select(title)
                self.assertEqual(got["KYTY_FRAMEPOOL_GROW"], "1")
                self.assertEqual(got["KYTY_GUEST_MUTEX_FAST"], "1")
                self.assertEqual(got["KYTY_NATIVE_GPU_LABEL_AHEAD"], "1")
                self.assertEqual(got["KYTY_APR_FADVISE"], "normal")
                self.assertEqual(got["KYTY_AMM_WINMAP"], "1")
                self.assertNotIn("KYTY_UPSCALER_KEEP_TAA_HASHES", got)
                params = Path("/sys/module/amdgpu/parameters")
                stock = params.is_dir() and not (params / "bc250_va_defer_tlb_flush").exists()
                self.assertEqual(got["KYTY_NATIVE_GPU_VA_DEFER"], "0" if stock else "1")
                if len(os.sched_getaffinity(0)) >= 16:
                    self.assertEqual(got["KYTY_THREAD_LAYOUT"], "1")
                    self.assertEqual(got["KYTY_GUEST_CPU_THREADS"], "")

    def test_explicit_choices(self):
        choices = dict(KYTY_FRAMEPOOL_GROW="0", KYTY_GUEST_MUTEX_FAST="0",
                       KYTY_NATIVE_GPU_VA_DEFER="0", KYTY_AMM_WINMAP="0",
                       KYTY_THREAD_LAYOUT="host", KYTY_GUEST_CPU_THREADS="6")
        got = self.select(**choices)
        self.assertEqual({key: got.get(key) for key in choices}, choices)
        self.assertEqual(self.select(KYTY_FRAMEPOOL_GROW="invalid")["KYTY_FRAMEPOOL_GROW"], "1")

    def test_isolation(self):
        for opts in (dict(title="PPSA00000"), dict(KYTYPS5_SAFE_LAUNCH="1"),
                     dict(KYTYPS5_UPSTREAM_AUDIT="1")):
            with self.subTest(opts=opts):
                self.assertNotIn("KYTY_FRAMEPOOL_GROW", self.select(**opts))


if __name__ == "__main__":
    unittest.main()
