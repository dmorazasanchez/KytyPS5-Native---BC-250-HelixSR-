"""HLX DLSS's set-up from the Decky plugin's backend (main.py, gaps.md G65): the shared progress file, which run counts
as running (its pid file), what starts it (as the user, nice 19, its own session; never during a game) and what Cancel
stops. No set-up is
run: stand-ins for Popen, the script and kill.

    python3 -m unittest discover -s decky-plugin/tests"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

from test_trophies import main


class HlxDlss(unittest.TestCase):
    def setUp(self):
        self.ids, self.script, self.game = main._ids, main._hlx_dlss_script, main._game_running
        main._ids = lambda: (os.getuid(), os.getgid())
        main._game_running = lambda: False
        self.tmp = tempfile.mkdtemp()
        self.fake = os.path.join(self.tmp, "kytyps5-setup-helix-dlss.sh")
        with open(self.fake, "w") as f:
            f.write("#!/bin/sh\nexit 0\n")
        os.chmod(self.fake, 0o755)
        main._hlx_dlss_script = lambda: self.fake
        for p in (main.HLX_DLSS_STATUS, main.HLX_DLSS_STATUS + ".pid", main.HLX_DLSS_DLL, main.HLX_DLSS_HELPER):
            if os.path.exists(p):
                os.remove(p)
        os.makedirs(os.path.dirname(main.HLX_DLSS_HELPER), exist_ok=True)
        open(main.HLX_DLSS_HELPER, "w").close()

    def tearDown(self):
        main._ids, main._hlx_dlss_script, main._game_running = self.ids, self.script, self.game
        shutil.rmtree(self.tmp, ignore_errors=True)
        shutil.rmtree(os.path.join(main.SHARE, "hlx"), ignore_errors=True)
        for p in (main.HLX_DLSS_STATUS, main.HLX_DLSS_STATUS + ".pid"):
            if os.path.exists(p):
                os.remove(p)

    def write(self, text):
        os.makedirs(os.path.dirname(main.HLX_DLSS_STATUS), exist_ok=True)
        with open(main.HLX_DLSS_STATUS, "w") as f:
            f.write(text)

    def test_parse(self):
        p = main._hlx_dlss_parse("title=x\nstate=running\npercent=28\ntext=shaders 6/389\nnote=y\n")
        self.assertEqual(p, {"job": "running", "percent": 28, "text": "shaders 6/389"})
        self.assertEqual(main._hlx_dlss_parse("state=running\r\npercent=-1\r\n")["percent"], -1)
        self.assertEqual(main._hlx_dlss_parse("state=running\npercent=250\n")["percent"], -1)
        self.assertEqual(main._hlx_dlss_parse("state=what\n")["job"], "")
        self.assertEqual(main._hlx_dlss_parse("")["job"], "")
        self.assertEqual(main._hlx_dlss_parse("text=a=b\nstate=failed\n"), {"job": "failed", "percent": -1, "text": "a=b"})

    def test_running_without_a_live_set_up_is_stopped(self):
        self.write("state=running\npercent=40\ntext=shaders 9/389\n")
        s = main._hlx_dlss_status()
        self.assertEqual((s["job"], s["running"]), ("stopped", False))
        with open(main.HLX_DLSS_STATUS + ".pid", "w") as f:
            f.write("%d\n" % os.getpid())  # (a live pid, but not the set-up's)
        self.assertEqual(main._hlx_dlss_status()["job"], "stopped")

    def test_a_live_set_up_counts_from_its_pid_file(self):
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)", "kytyps5-setup-helix-dlss"])
        try:
            with open(main.HLX_DLSS_STATUS + ".pid", "w") as f:
                f.write("%d\n" % p.pid)
            self.write("state=running\npercent=40\ntext=shaders 9/389\n")
            s = main._hlx_dlss_status()
            self.assertEqual((s["job"], s["running"], s["percent"]), ("running", True, 40))
            self.assertFalse(main._hlx_dlss_start(popen=lambda *a, **k: self.fail("started twice"))["ok"])
        finally:
            p.kill()
            p.wait()

    def test_old_results_are_not_shown(self):
        self.write("state=failed\ntext=Could not set up HLX DLSS: no internet connection?\n")
        self.assertEqual(main._hlx_dlss_status()["job"], "failed")
        old = time.time() - 25 * 3600
        os.utime(main.HLX_DLSS_STATUS, (old, old))
        self.assertEqual(main._hlx_dlss_status()["job"], "")

    def test_not_available_before_hlx_is_set_up(self):
        os.remove(main.HLX_DLSS_HELPER)
        s = main._hlx_dlss_status()
        self.assertFalse(s["available"])
        r = main._hlx_dlss_start(popen=lambda *a, **k: self.fail("started"))
        self.assertFalse(r["ok"])
        self.assertIn("first game start", r["log"])

    def test_not_while_a_game_runs(self):
        main._game_running = lambda: True
        s = main._hlx_dlss_status()
        self.assertTrue(s["available"] and s["game_running"])
        r = main._hlx_dlss_start(popen=lambda *a, **k: self.fail("started during a game"))
        self.assertFalse(r["ok"])
        self.assertIn("close it first", r["log"])

    def test_start_runs_the_script_as_the_user(self):
        calls = []
        r = main._hlx_dlss_start(popen=lambda argv, **kw: calls.append((argv, kw)))
        self.assertTrue(r["ok"])
        argv, kw = calls[0]
        self.assertEqual(argv, ["nice", "-n", "19", self.fake, "--auto", "--status", main.HLX_DLSS_STATUS])
        self.assertEqual((kw["user"], kw["group"], kw["extra_groups"], kw["start_new_session"]), (os.getuid(), os.getgid(), [], True))
        self.assertEqual(kw["env"]["HOME"], main.HOME)
        self.assertNotIn("LD_PRELOAD", kw["env"])
        self.assertEqual(main._hlx_dlss_parse(main._read(main.HLX_DLSS_STATUS))["job"], "running")

    def test_cancel_stops_the_session(self):
        self.assertFalse(main._hlx_dlss_cancel()["ok"])
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)", "kytyps5-setup-helix-dlss"], start_new_session=True)
        try:
            with open(main.HLX_DLSS_STATUS + ".pid", "w") as f:
                f.write("%d\n" % p.pid)
            sent = []
            self.assertTrue(main._hlx_dlss_cancel(kill=lambda pid, sig: sent.append((pid, sig)))["ok"])
            self.assertIn((p.pid, signal.SIGTERM), sent)
        finally:
            p.kill()
            p.wait()
        for _ in range(50):
            if main._hlx_dlss_parse(main._read(main.HLX_DLSS_STATUS))["job"] == "cancelled":
                break
            time.sleep(0.1)
        self.assertEqual(main._hlx_dlss_parse(main._read(main.HLX_DLSS_STATUS))["job"], "cancelled")


if __name__ == "__main__":
    unittest.main()
