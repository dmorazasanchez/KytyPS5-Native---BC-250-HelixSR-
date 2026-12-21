"""MAKO FG's own program (mako-fg-host) as the Decky plugin's backend downloads it (main.py): the pinned files, the
sub-folder, the executable bit, the notices kept with it, a bad file changes nothing, remove. No network: a stand-in
for _get.

    python3 -m unittest discover -s decky-plugin/tests"""
import hashlib
import os
import shutil
import stat
import unittest

from test_trophies import main

DATA = {
    "runtime/x64/bin/mako-fg-host": b"\x7fELF-host",
    "runtime/THIRD_PARTY_NOTICES": b"ncnn, glslang",
    "LICENSE": b"MAKO FG runtime terms",
    "model/weights.bin": b"MFGTVQ-weights",
    "model/transport.spv": b"\x03\x02\x23\x07" * 8,
}


def name_of(src):
    return "mako-fg-host" if src.endswith("/mako-fg-host") else src.split("runtime/", 1)[-1]


class MakoProgram(unittest.TestCase):
    def setUp(self):
        self.files, self.ids = main.MAKO_PROGRAM_FILES, main._ids
        main.MAKO_PROGRAM_FILES = {k: (name_of(k), len(v), hashlib.sha256(v).hexdigest()) for k, v in DATA.items()}
        main._ids = lambda: (os.getuid(), os.getgid())
        shutil.rmtree(os.path.dirname(main._mako_program_dir()), ignore_errors=True)
        self.urls = []

    def tearDown(self):
        main.MAKO_PROGRAM_FILES, main._ids = self.files, self.ids
        shutil.rmtree(os.path.dirname(main._mako_program_dir()), ignore_errors=True)

    def get(self, bad=None):
        def g(url, path):
            self.urls.append(url)
            src = url.split("/resolve/" + main.MAKO_PROGRAM_COMMIT + "/", 1)[1]
            with open(path, "wb") as f:
                f.write(b"changed" if src == bad else DATA[src])
        return g

    def test_pinned_files(self):
        """The program, the licence and the third-party notices its terms ask to keep with it, and its four model files."""
        names = sorted(n for n, _, _ in self.files.values())
        self.assertEqual(names, ["LICENSE", "RUNTIME.json", "THIRD_PARTY_NOTICES", "mako-fg-host", "model/mixture.spv",
                                 "model/ops.spv", "model/transport.spv", "model/weights.bin"])
        self.assertTrue(all(len(h) == 64 for _, _, h in self.files.values()))
        self.assertEqual(len(main.MAKO_PROGRAM_COMMIT), 40)
        # the two files Kyty's own runtime reads are the same in both downloads
        model = {n: h for n, _, h in main.MAKO_FILES.values()}
        for n, _, h in self.files.values():
            if n in ("model/weights.bin", "model/transport.spv"):
                self.assertEqual(h, model[os.path.basename(n)])

    def test_nothing_before_the_download(self):
        m = main._mako_program()
        self.assertFalse(m["installed"] or m["ok"])
        self.assertIn(main.MAKO_PROGRAM_COMMIT, m["license_url"])

    def test_download_checks_and_installs(self):
        m = main._mako_program_install(self.get())
        self.assertTrue(m["installed"] and m["ok"])
        self.assertEqual(len(self.urls), len(DATA))
        self.assertTrue(all(u.startswith(main.MAKO_REPO + "/resolve/" + main.MAKO_PROGRAM_COMMIT + "/") for u in self.urls))
        host = os.path.join(m["path"], "mako-fg-host")
        self.assertTrue(os.stat(host).st_mode & stat.S_IXUSR)
        self.assertFalse(os.stat(os.path.join(m["path"], "LICENSE")).st_mode & stat.S_IXUSR)
        self.assertTrue(os.path.isfile(os.path.join(m["path"], "model", "weights.bin")))
        self.assertTrue(os.path.isfile(os.path.join(m["path"], "THIRD_PARTY_NOTICES")))
        with open(os.path.join(m["path"], "SOURCE.txt")) as f:
            text = f.read()
        self.assertIn("non-commercial", text)
        self.assertIn("unmodified", text)
        self.assertFalse(os.path.exists(m["path"] + ".new"))
        # the model download is a separate folder and is not touched
        self.assertFalse(main._mako_model()["installed"])

    def test_bad_program_changes_nothing(self):
        main._mako_program_install(self.get())
        with self.assertRaises(ValueError):
            main._mako_program_install(self.get(bad="runtime/x64/bin/mako-fg-host"))
        m = main._mako_program()
        self.assertTrue(m["installed"] and m["ok"])
        self.assertFalse(os.path.exists(m["path"] + ".new") or os.path.exists(m["path"] + ".old"))

    def test_bad_file_first_time_leaves_nothing(self):
        with self.assertRaises(ValueError):
            main._mako_program_install(self.get(bad="model/weights.bin"))
        self.assertFalse(main._mako_program()["installed"])

    def test_changed_program_is_reported(self):
        m = main._mako_program_install(self.get())
        with open(os.path.join(m["path"], "mako-fg-host"), "ab") as f:
            f.write(b"x")
        self.assertFalse(main._mako_program()["ok"])

    def test_remove(self):
        main._mako_program_install(self.get())
        m = main._mako_program_remove()
        self.assertFalse(m["installed"])


if __name__ == "__main__":
    unittest.main()
