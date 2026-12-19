"""MAKO FG model download of the Decky plugin's backend (main.py): hashes checked, the old folder kept on a bad file,
remove. No network: a stand-in for _get.

    python3 -m unittest discover -s decky-plugin/tests"""
import hashlib
import os
import shutil
import unittest

from test_trophies import main

DATA = {"model/transport.spv": b"\x03\x02\x23\x07" * 8, "model/weights.bin": b"MFGTVQ-weights", "LICENSE": b"CC BY-NC 4.0"}


def entry(src, data):
    return (os.path.basename(src), len(data), hashlib.sha256(data).hexdigest())


class MakoModel(unittest.TestCase):
    def setUp(self):
        self.files, self.ids = main.MAKO_FILES, main._ids
        main.MAKO_FILES = {k: entry(k, v) for k, v in DATA.items()}
        main._ids = lambda: (os.getuid(), os.getgid())
        shutil.rmtree(os.path.dirname(main._mako_dir()), ignore_errors=True)
        self.urls = []

    def tearDown(self):
        main.MAKO_FILES, main._ids = self.files, self.ids
        shutil.rmtree(os.path.dirname(main._mako_dir()), ignore_errors=True)

    def get(self, bad=None):
        def g(url, path):
            self.urls.append(url)
            src = url.split("/resolve/" + main.MAKO_COMMIT + "/", 1)[1]
            with open(path, "wb") as f:
                f.write(b"changed" if src == bad else DATA[src])
        return g

    def test_pinned_files_are_the_runtime_s_and_the_licence(self):
        self.assertEqual(sorted(n for n, _, _ in self.files.values()), ["LICENSE", "transport.spv", "weights.bin"])
        self.assertTrue(all(len(h) == 64 for _, _, h in self.files.values()))

    def test_nothing_before_the_download(self):
        m = main._mako_model()
        self.assertFalse(m["installed"])
        self.assertFalse(m["ok"])

    def test_download_checks_and_installs(self):
        m = main._mako_install(self.get())
        self.assertTrue(m["installed"] and m["ok"])
        self.assertEqual(len(self.urls), 3)
        self.assertTrue(all(u.startswith(main.MAKO_REPO + "/resolve/" + main.MAKO_COMMIT + "/") for u in self.urls))
        with open(os.path.join(m["path"], "SOURCE.txt")) as f:
            self.assertIn("licence was accepted", f.read())
        self.assertFalse(os.path.exists(m["path"] + ".new"))

    def test_bad_file_changes_nothing(self):
        main._mako_install(self.get())
        with self.assertRaises(ValueError):
            main._mako_install(self.get(bad="model/weights.bin"))
        m = main._mako_model()
        self.assertTrue(m["installed"] and m["ok"])
        self.assertFalse(os.path.exists(m["path"] + ".new"))
        self.assertFalse(os.path.exists(m["path"] + ".old"))

    def test_bad_file_first_time_leaves_nothing(self):
        with self.assertRaises(ValueError):
            main._mako_install(self.get(bad="model/transport.spv"))
        self.assertFalse(main._mako_model()["installed"])

    def test_changed_file_is_reported(self):
        m = main._mako_install(self.get())
        with open(os.path.join(m["path"], "weights.bin"), "ab") as f:
            f.write(b"x")
        self.assertFalse(main._mako_model()["ok"])

    def test_remove(self):
        main._mako_install(self.get())
        m = main._mako_remove()
        self.assertFalse(m["installed"])
        self.assertFalse(os.path.exists(os.path.dirname(m["path"])))


if __name__ == "__main__":
    unittest.main()
