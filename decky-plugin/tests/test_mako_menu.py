"""kytyps5_mako.py as Kyty's in-game menu runs it: the status file's progress lines, ok / error / cancelled, and the
constants Kyty's licence dialog repeats (makoModel.h). No network: a stand-in for fetch.

    python3 -m unittest discover -s decky-plugin/tests"""
import hashlib
import importlib.util
import os
import re
import shutil
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("kytyps5_mako", os.path.join(HERE, "..", "kytyps5_mako.py"))
mako = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mako)

DATA = {"model/transport.spv": b"\x03\x02\x23\x07" * 5000, "model/weights.bin": b"MFGTVQ-weights", "LICENSE": b"CC BY-NC 4.0"}


def entry(src, data):
    return (os.path.basename(src), len(data), hashlib.sha256(data).hexdigest())


class MenuDownload(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.dir = os.path.join(self.tmp, "mako-fg", "model")
        self.status = os.path.join(self.tmp, "mako-model.result")
        self.files = mako.FILES
        mako.FILES = {k: entry(k, v) for k, v in DATA.items()}
        self.lines = []
        write = mako.write_status

        def spy(path, line):
            self.lines.append(line)
            write(path, line)
        self.write, mako.write_status = write, spy

    def tearDown(self):
        mako.FILES, mako.write_status = self.files, self.write
        shutil.rmtree(self.tmp, ignore_errors=True)

    def fetch(self, bad=None, stop_at=None):
        def g(url, path, on_bytes=None):
            src = url.split("/resolve/" + mako.COMMIT + "/", 1)[1]
            if src == stop_at:
                raise KeyboardInterrupt
            data = b"changed" if src == bad else DATA[src]
            with open(path, "wb") as f:
                for i in range(0, len(data), 4096):  # (in pieces: progress lines in between)
                    f.write(data[i:i + 4096])
                    if on_bytes:
                        on_bytes(i + len(data[i:i + 4096]))
        return g

    def last(self):
        with open(self.status) as f:
            return f.read().strip()

    def test_progress_then_ok(self):
        self.assertEqual(mako.run_install(self.dir, self.status, "a test", get=self.fetch()), 0)
        self.assertTrue(self.last().startswith("ok MAKO FG " + mako.VERSION))
        total = mako.total_size()
        done = [int(l.split()[1]) for l in self.lines if l.startswith("running ")]
        self.assertEqual(done, sorted(done))  # never backwards
        self.assertEqual(done[-1], total)
        self.assertTrue(all(l.split()[2] == str(total) for l in self.lines if l.startswith("running ")))
        self.assertTrue(mako.status(self.dir)["ok"])
        with open(os.path.join(self.dir, "SOURCE.txt")) as f:
            self.assertIn("accepted in a test", f.read())

    def test_bad_file_is_an_error_and_keeps_the_old_model(self):
        mako.run_install(self.dir, self.status, "a test", get=self.fetch())
        self.assertEqual(mako.run_install(self.dir, self.status, "a test", get=self.fetch(bad="model/weights.bin")), 1)
        self.assertTrue(self.last().startswith("error weights.bin is not the expected file"))
        self.assertTrue(mako.status(self.dir)["ok"])
        self.assertFalse(os.path.exists(self.dir + ".new"))

    def test_cancel_changes_nothing(self):
        self.assertEqual(mako.run_install(self.dir, self.status, "a test", get=self.fetch(stop_at="model/weights.bin")), 1)
        self.assertEqual(self.last(), "error cancelled: nothing changed")
        self.assertFalse(os.path.exists(self.dir))
        self.assertFalse(os.path.exists(self.dir + ".new"))

    def test_status_file_is_one_line(self):
        mako.write_status(self.status, "error two\nlines")
        self.assertEqual(self.last(), "error two lines")


class KytyRepeatsTheConstants(unittest.TestCase):
    """Kyty's licence dialog (src/graphics/presentation/makoModel.h) names the version, source and size."""

    def test_same_as_the_helper(self):
        with open(os.path.join(HERE, "..", "..", "src", "graphics", "presentation", "makoModel.h"), encoding="utf-8") as f:
            h = f.read()
        self.assertIn('kVersion = "%s"' % mako.VERSION, h)
        self.assertIn('kSource  = "%s"' % mako.REPO.replace("https://", ""), h)
        self.assertEqual(int(re.search(r"kBytes\s*=\s*(\d+)", h).group(1)), mako.total_size())
        self.assertIn('kProgramVersion = "%s"' % mako.PROGRAM_VERSION, h)
        self.assertEqual(int(re.search(r"kProgramBytes\s*=\s*(\d+)", h).group(1)), mako.total_size(mako.PROGRAM_FILES))


if __name__ == "__main__":
    unittest.main()
