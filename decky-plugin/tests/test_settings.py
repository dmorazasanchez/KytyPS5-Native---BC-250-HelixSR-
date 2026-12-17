"""Per-game launch settings of the Decky plugin's backend (main.py): the files the launch wrapper reads.

    python3 -m unittest discover -s decky-plugin/tests"""
import asyncio
import json
import os
import tempfile
import unittest

from test_trophies import TMP, main


class Files(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(dir=TMP)
        self.ids = main._ids
        main._ids = lambda: (os.getuid(), os.getgid())

    def tearDown(self):
        main._ids = self.ids

    def test_present_override(self):
        old = main.PRESENT_DIR
        try:
            main.PRESENT_DIR = self.dir
            self.assertEqual(main._present_mode("PPSA38500"), "Fifo")
            self.assertEqual(main._present_mode("PPSA00001"), "Mailbox")
            main._present_mode_write("PPSA38500", "Mailbox")
            self.assertEqual(main._present_mode("PPSA38500"), "Mailbox")
            main._present_mode_write("PPSA38500", "Fifo")
            self.assertFalse(os.path.exists(os.path.join(self.dir, "PPSA38500")))
        finally:
            main.PRESENT_DIR = old

    def test_keys_write_keeps_other_lines(self):
        path = os.path.join(self.dir, "env", "PPSA00001")
        os.makedirs(os.path.dirname(path))
        with open(path, "w") as f:
            f.write("# mine\nKYTY_A=1\n  KYTY_NATIVE_RT=1  # by hand\n# KYTY_NATIVE_RT=5\nKYTY_B=x=y\n")
        main._keys_write(path, "KYTY_NATIVE_RT", "0")
        with open(path) as f:
            self.assertEqual(f.read(), "# mine\nKYTY_A=1\n# KYTY_NATIVE_RT=5\nKYTY_B=x=y\nKYTY_NATIVE_RT=0\n")
        self.assertEqual(main._keys_read(path), {"KYTY_A": "1", "KYTY_B": "x=y", "KYTY_NATIVE_RT": "0"})
        main._keys_write(path, "KYTY_NATIVE_RT", None)
        self.assertNotIn("KYTY_NATIVE_RT", main._keys_read(path))
        self.assertTrue(os.path.exists(path))

    def test_keys_write_removes_empty_file(self):
        path = os.path.join(self.dir, "menu", "PPSA00001")
        main._keys_write(path, "KYTY_UPSCALER", "hlx_fsr4")
        main._keys_write(path, "KYTY_FLIP_RATE", "0")
        self.assertEqual(main._keys_read(path), {"KYTY_UPSCALER": "hlx_fsr4", "KYTY_FLIP_RATE": "0"})
        main._keys_write(path, "KYTY_UPSCALER", None)
        main._keys_write(path, "KYTY_FLIP_RATE", None)
        self.assertFalse(os.path.exists(path))

    def test_keys_write_not_through_link(self):
        path = os.path.join(self.dir, "PPSA00001")
        target = os.path.join(self.dir, "elsewhere")
        os.symlink(target, path + ".tmp")
        main._keys_write(path, "K", "1")  # the stale .tmp link is removed, not followed
        self.assertFalse(os.path.exists(target))
        self.assertEqual(main._keys_read(path), {"K": "1"})


class Launch(unittest.TestCase):
    def setUp(self):
        root = tempfile.mkdtemp(dir=TMP)
        self.saved = (main.MENU_DIR, main.ENV_DIR, main.VBLANK_DIR, main.VBLANK_DEFAULT, main.PACKAGE_SHARE, main._kyty,
                      main.HDR_DIR, main.SDR_FLAG)
        main.HDR_DIR, main.SDR_FLAG = os.path.join(root, "hdr"), os.path.join(root, "sdr")
        main.MENU_DIR, main.ENV_DIR = os.path.join(root, "menu"), os.path.join(root, "env")
        main.VBLANK_DIR, main.VBLANK_DEFAULT = os.path.join(root, "vblank"), os.path.join(root, "vblank-default")
        main.PACKAGE_SHARE = os.path.join(root, "share")
        here = os.path.join(root, "kyty")
        main._kyty = lambda: {"dir": here, "emulator": os.path.join(here, "kyty_emulator")}
        for d in ("kyty/title-profiles", "kyty/title-defaults", "share/title-defaults", "menu", "env", "vblank", "hdr"):
            os.makedirs(os.path.join(root, d))
        self.root = root

    def tearDown(self):
        (main.MENU_DIR, main.ENV_DIR, main.VBLANK_DIR, main.VBLANK_DEFAULT, main.PACKAGE_SHARE, main._kyty,
         main.HDR_DIR, main.SDR_FLAG) = self.saved

    def put(self, rel, data):
        with open(os.path.join(self.root, rel), "w") as f:
            f.write(data if isinstance(data, str) else json.dumps(data))

    def test_nothing_set(self):
        s = main._launch_settings("PPSA00001", "01.000.000")
        self.assertEqual((s["upscaler"], s["upscaler_default"], s["upscaler_supported"]), ("default", "game", False))
        self.assertEqual((s["flip_rate"], s["flip_rate_default"], s["refresh_hz"], s["env_sets"]),
                         ("default", "title", 60, {}))

    def test_profile_defaults_menu_env(self):
        self.put("kyty/title-profiles/A.json", {"schema": "kyty-upscaler-profile",
                                                "game": {"title_id": "PPSA00002", "title_ids": ["PPSA00001"],
                                                         "version": "01.002.001"}})
        self.put("kyty/title-profiles/A.calibration.json", {"schema": "kyty-upscaler-profile",
                                                            "game": {"title_id": "PPSA00001", "version": "9"}})
        self.put("share/title-defaults/PPSA00001.json", {"upscaler": "hlx_fsr4", "env": {"KYTY_FLIP_RATE": "1"}})
        self.put("vblank-default", "120\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["upscaler_supported"], s["upscaler_versions"], s["upscaler_default"]),
                         (True, ["01.002.001"], "hlx_fsr4"))
        self.assertEqual((s["flip_rate_default"], s["refresh_hz"]), ("1", 120))
        self.assertFalse(main._launch_settings("PPSA00001", "01.000.000")["upscaler_supported"])
        self.put("menu/PPSA00001", "KYTY_UPSCALER=game\nKYTY_FRAMEGEN=off\nKYTY_FLIP_RATE=title\n")
        self.put("env/PPSA00001", "KYTY_FLIP_RATE=0 # mine\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["upscaler"], s["flip_rate"], s["env_sets"]), ("game", "title", {"KYTY_FLIP_RATE": "0"}))

    def test_hlx_skip(self):
        hlx = os.path.join(self.root, "share", "hlx")
        saved = (main.HLX_SKIP_FILE, main.HLX_D3D12CORE, main.ENV_DEFAULT, main._game_running, main._hlx_helper_running,
                 main._ids)

        def restore():
            (main.HLX_SKIP_FILE, main.HLX_D3D12CORE, main.ENV_DEFAULT, main._game_running, main._hlx_helper_running,
             main._ids) = saved
        self.addCleanup(restore)
        main.HLX_SKIP_FILE = os.path.join(hlx, "dlls", "hlx", "HLX_FSR_skip.txt")
        helper_dll = os.path.join(hlx, "helper", "d3d12core.dll")
        prefix_dll = os.path.join(hlx, "wine-prefix", "drive_c", "windows", "system32", "d3d12core.dll")
        main.HLX_D3D12CORE = (helper_dll, prefix_dll)
        main.ENV_DEFAULT = os.path.join(self.root, "env-default")
        main._game_running = lambda: False
        main._hlx_helper_running = lambda: False
        main._ids = lambda: (os.getuid(), os.getgid())
        folder = os.path.dirname(main.HLX_SKIP_FILE)
        for d in (folder, os.path.dirname(helper_dll), os.path.dirname(prefix_dll)):
            os.makedirs(d)
        p = main.Plugin()
        run = asyncio.run
        # An older wrapper: no row, clearing refused even with a list there.
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\n")
        s = main._hlx_skip()
        self.assertEqual((s["supported"], s["exists"], s["tiers"]), (False, True, [0]))
        self.assertFalse(run(p.hlx_skip_clear())["ok"])
        self.assertTrue(os.path.exists(main.HLX_SKIP_FILE))
        # A wrapper with the guard; only the prefix's d3d12core.dll.
        self.put("kyty/kytyps5-run.sh", "def hlx_skip_guard(home):\n    if E.get('KYTY_HLX_SKIP_GUARD') == '1': pass\n")
        with open(prefix_dll, "wb") as f:
            f.write(b"\0" * 4321)
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\ntier 8 d3d12core 6533134\ntier 2 d3d12core 4321\nsomething else\n")
        with open(main.HLX_SKIP_FILE) as f:
            original = f.read()
        self.assertEqual(main._flags("PPSA00001")["hlx_skip"],
                         {"supported": True, "exists": True, "tiers": [0, 2, 8], "stale": [0, 8], "d3d12core": 4321})
        # A dangling helper link counts as none; the helper's own d3d12core.dll wins over the prefix's (Wine loads it
        # first, the beta packaging links Proton's there).
        os.symlink(os.path.join(self.root, "missing.dll"), helper_dll)
        self.assertEqual(main._hlx_skip()["d3d12core"], 4321)
        os.remove(helper_dll)
        with open(helper_dll, "wb") as f:
            f.truncate(6533134)
        s = main._hlx_skip()
        self.assertEqual((s["d3d12core"], s["stale"]), (6533134, [2]))
        os.remove(helper_dll)
        # Refused while a game runs, or while an HLX helper is left running: the file stays.
        main._game_running = lambda: True
        r = run(p.hlx_skip_clear())
        self.assertFalse(r["ok"])
        self.assertIn("a game is running", r["log"])
        main._game_running = lambda: False
        main._hlx_helper_running = lambda: True
        r = run(p.hlx_skip_clear())
        self.assertFalse(r["ok"])
        self.assertIn("HLX helper is still running", r["log"])
        self.assertEqual(os.listdir(folder), ["HLX_FSR_skip.txt"])
        main._hlx_helper_running = lambda: False
        # Cleared: moved to a dated backup, unchanged.
        r = run(p.hlx_skip_clear())
        self.assertTrue(r["ok"], r)
        self.assertFalse(os.path.exists(main.HLX_SKIP_FILE))
        baks = os.listdir(folder)
        self.assertEqual(len(baks), 1)
        self.assertRegex(baks[0], r"^HLX_FSR_skip\.txt\.bak-\d{8}-\d{6}$")
        self.assertIn(baks[0], r["log"])
        with open(os.path.join(folder, baks[0])) as f:
            self.assertEqual(f.read(), original)
        s = main._hlx_skip()
        self.assertEqual((s["exists"], s["tiers"], s["stale"]), (False, [], []))
        # Nothing to clear.
        r = run(p.hlx_skip_clear())
        self.assertEqual((r["ok"], r["log"]), (True, "no skip list"))
        # Every backup kept: a name already taken gets -1, -2, ...; none is removed or overwritten.
        old = ("20261201-000000", "20261202-000000", "20261203-000000", "20261204-000000")
        for d in old:
            with open(os.path.join(folder, "HLX_FSR_skip.txt.bak-" + d), "w") as f:
                f.write("old\n")
        real = main.time.strftime
        main.time.strftime = lambda fmt, *a: "20261204-000000".join(fmt.split("%Y%m%d-%H%M%S"))
        try:
            with open(main.HLX_SKIP_FILE, "w") as f:
                f.write("tier 0 d3d12core 4321\n")
            r1 = run(p.hlx_skip_clear())
            with open(main.HLX_SKIP_FILE, "w") as f:
                f.write("tier 1 d3d12core 4321\n")
            r2 = run(p.hlx_skip_clear())
        finally:
            main.time.strftime = real
        self.assertTrue(r1["ok"] and r2["ok"], (r1, r2))
        self.assertIn("HLX_FSR_skip.txt.bak-20261204-000000-1", r1["log"])
        self.assertIn("HLX_FSR_skip.txt.bak-20261204-000000-2", r2["log"])
        self.assertEqual(len(os.listdir(folder)), 1 + len(old) + 2)
        for d in old:
            with open(os.path.join(folder, "HLX_FSR_skip.txt.bak-" + d)) as f:
                self.assertEqual(f.read(), "old\n")
        with open(os.path.join(folder, "HLX_FSR_skip.txt.bak-20261204-000000-2")) as f:
            self.assertEqual(f.read(), "tier 1 d3d12core 4321\n")
        # No d3d12core.dll at all: nothing is called stale.
        os.remove(prefix_dll)
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\n")
        s = main._hlx_skip()
        self.assertEqual((s["tiers"], s["stale"], s["d3d12core"]), ([0], [], 0))
        # The switch is a flag like the others: for every game or per game.
        self.put("kyty/kytyps5-run.sh", "def hlx_skip_guard(home):\nopen(os.path.join(config, 'env-default'))\n")
        self.assertTrue(run(p.set_flag("", "KYTY_HLX_SKIP_GUARD", "1"))["ok"])
        self.assertEqual(main._flags("")["global"], {"KYTY_HLX_SKIP_GUARD": "1"})
        self.assertTrue(run(p.set_flag("PPSA00001", "KYTY_HLX_SKIP_GUARD", "0"))["ok"])
        self.assertEqual(main._flags("PPSA00001")["game"], {"KYTY_HLX_SKIP_GUARD": "0"})

    def test_wrapper_dir_first(self):
        self.put("kyty/title-defaults/PPSA00001.json", {"upscaler": "game"})
        self.put("share/title-defaults/PPSA00001.json", {"upscaler": "hlx_fsr4"})
        self.assertEqual(main._launch_settings("PPSA00001", "")["upscaler_default"], "game")

    def test_native_rt(self):
        self.assertFalse(main._launch_settings("PPSA00001", "")["rt_available"])
        self.put("kyty/title-defaults/PPSA00001.json", {"nativeRt": "1"})
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["rt_available"], s["rt"]), (True, True))
        self.put("env/PPSA00001", "KYTY_NATIVE_RT=0\n")
        self.assertFalse(main._launch_settings("PPSA00001", "")["rt"])

    def test_hdr(self):
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["hdr"], s["hdr_all"], s["hdr_per_game"]), ("global", True, False))
        self.put("kyty/kytyps5-run.sh", 'case $(head -1 "$CONFIG/hdr/$TITLE" 2>/dev/null) in\n')
        self.put("sdr", "")
        self.put("hdr/PPSA00001", "on\n")
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["hdr"], s["hdr_all"], s["hdr_per_game"]), ("on", False, True))
        self.put("hdr/PPSA00001", "maybe\n")
        self.assertEqual(main._launch_settings("PPSA00001", "")["hdr"], "global")

    def test_ghost_built_in(self):
        self.assertTrue(main._launch_settings("PPSA26344", "02.002.000")["upscaler_supported"])

    def test_hlx_fsr4_full(self):
        import zipfile
        emu = os.path.join(self.root, "kyty", "kyty_emulator")
        with open(emu, "wb") as f:
            f.write(b"old\0")
        saved, main._emulator = main._emulator, (lambda: emu)
        self.addCleanup(setattr, main, "_emulator", saved)
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        dll, main.HLX_FULL_DLL = main.HLX_FULL_DLL, os.path.join(self.root, "share", "hlx-full", "amd_fidelityfx_upscaler_dx12.dll")
        self.addCleanup(setattr, main, "HLX_FULL_DLL", dll)
        system_zip_dir = main.HLX_SYSTEM_ZIP_DIR
        main.HLX_SYSTEM_ZIP_DIR = os.path.join(self.root, "system-helixsr")
        self.addCleanup(setattr, main, "HLX_SYSTEM_ZIP_DIR", system_zip_dir)
        p = main.Plugin()
        self.assertIn("hlx_fsr4_full", main.UPSCALERS)
        self.assertFalse(main._launch_settings("PPSA00001", "")["hlx_full_supported"])
        self.assertFalse(asyncio.run(p.set_upscaler("PPSA00001", "hlx_fsr4_full"))["ok"])  # older Kyty and wrapper
        with open(emu, "ab") as f:
            f.write(b"hlx_fsr4_full\0")
        os.utime(emu, ns=(1, 2))
        self.put("kyty/kytyps5-run.sh", "HLX_FULL = 'helixsr-scaler/OptiScaler/custom/HLX FSR 4 Full/ffx/'\n")
        self.assertFalse(main._hlx_full_supported())  # no HelixSR release here, nothing unpacked
        os.makedirs(os.path.join(self.root, "kyty", "helixsr"))
        with zipfile.ZipFile(os.path.join(self.root, "kyty", "helixsr", "HelixSR-3.1.0.zip"), "w") as z:
            z.writestr("HelixSR-3.1.0/HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll", b"x")
        self.assertFalse(main._hlx_full_supported())  # a release without it
        with zipfile.ZipFile(os.path.join(self.root, "kyty", "helixsr", "HelixSR-3.4.1.zip"), "w") as z:
            z.writestr("HelixSR-3.4.1/" + main.HLX_FULL_MEMBER, b"x")
        self.assertTrue(main._hlx_full_supported())  # the newest release has it
        self.assertTrue(asyncio.run(p.set_upscaler("PPSA00001", "hlx_fsr4_full"))["ok"])
        self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, "PPSA00001")), {"KYTY_UPSCALER": "hlx_fsr4_full"})
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["hlx_full_supported"], s["upscaler"]), (True, "hlx_fsr4_full"))
        os.remove(os.path.join(self.root, "kyty", "helixsr", "HelixSR-3.4.1.zip"))
        self.assertFalse(main._hlx_full_supported())
        os.makedirs(os.path.dirname(main.HLX_FULL_DLL))
        with open(main.HLX_FULL_DLL, "wb") as f:
            f.write(b"x")
        self.assertTrue(main._hlx_full_supported())  # unpacked by an earlier start


    def test_flags(self):
        saved = main.ENV_DEFAULT, main._ids
        main.ENV_DEFAULT = os.path.join(self.root, "env-default")
        main._ids = lambda: (os.getuid(), os.getgid())
        try:
            self.put("kyty/title-defaults/PPSA00001.json", {"env": {"KYTY_AMM_APR_ORDER": "0", "OTHER": "1"}})
            self.put("env/PPSA00001", "KYTY_SYNC_FASTPATH=1\nDXVK_HUD=1\n")
            f = main._flags("PPSA00001")
            self.assertEqual(f["global"], {})
            self.assertFalse(f["global_supported"])  # no wrapper script in the test's Kyty folder
            self.assertEqual(f["game"], {"KYTY_SYNC_FASTPATH": "1"})
            self.assertEqual(f["title_defaults"], {"KYTY_AMM_APR_ORDER": "0"})
            self.assertFalse(f["hlx_skip"]["supported"])  # nor one with the skip list's guard
            self.assertNotIn("game", main._flags(""))
            p = main.Plugin()
            run = asyncio.run
            self.assertTrue(run(p.set_flag("", "KYTY_AVPLAYER_THREADS", "2"))["ok"])
            self.assertEqual(main._flags("")["global"], {"KYTY_AVPLAYER_THREADS": "2"})
            self.assertTrue(run(p.set_flag("PPSA00001", "KYTY_SYNC_FASTPATH", None))["ok"])
            with open(os.path.join(self.root, "env/PPSA00001")) as fh:
                self.assertEqual(fh.read(), "DXVK_HUD=1\n")
            for args in (("", "KYTY_UPSCALER", "game"), ("", "LD_PRELOAD", "x"), ("", "KYTY_A", "1\nKYTY_B=2"),
                         ("", "KYTY_A", "$(x)"), ("../x", "KYTY_A", "1"), ("", "KYTY_A", "")):
                self.assertFalse(run(p.set_flag(*args))["ok"], args)
            os.makedirs(os.path.join(self.root, "kyty"), exist_ok=True)
            self.put("kyty/kytyps5-run.sh", "open(os.path.join(config, 'env-default'))\n")
            self.assertTrue(main._flags("")["global_supported"])
        finally:
            main.ENV_DEFAULT, main._ids = saved


class ShortcutGames(unittest.TestCase):
    """Games of Kyty shortcuts outside the games folder are listed with the folder's."""
    def game(self, folder, tid):
        os.makedirs(os.path.join(folder, "sce_sys"))
        with open(os.path.join(folder, "sce_sys", "param.json"), "w") as f:
            json.dump({"titleId": tid, "localizedParameters": {"defaultLanguage": "en-US",
                                                               "en-US": {"titleName": "Game " + tid}}}, f)
        return folder

    def test_games(self):
        root = tempfile.mkdtemp(dir=TMP)
        saved = main._load, main._save
        settings = {"games_dir": os.path.join(root, "Games"), "games": {}}
        main._load, main._save = (lambda: settings), (lambda s: None)
        try:
            self.game(os.path.join(root, "Games", "A"), "PPSA00001")
            other = self.game(os.path.join(root, "drive", "B"), "PPSA00002")
            dup = self.game(os.path.join(root, "drive", "A2"), "PPSA00001")
            mine = self.game(os.path.join(root, "old", "C"), "PPSA00003")
            settings["shortcut_games"] = [{"path": other, "appid": 11}, {"path": dup, "appid": 12},
                                          {"path": mine, "appid": 13},
                                          {"path": os.path.join(root, "Games", "A"), "appid": 14},
                                          {"path": os.path.join(root, "gone"), "appid": 15}]
            settings["games"] = {"PPSA00003": {"appid": 13}, "PPSA00002": {"appid": 11, "own": False}}
            games = main._games()
            self.assertEqual([(g["title_id"], g["path"], g["outside"]) for g in games],
                             [("PPSA00001", os.path.join(root, "Games", "A"), False), ("PPSA00002", other, True)])
            settings["games_dir"] = os.path.join(root, "missing")
            self.assertEqual([g["title_id"] for g in main._games()], ["PPSA00002", "PPSA00001"])
        finally:
            main._load, main._save = saved

    def test_set_shortcut_games(self):
        import asyncio
        saved = main._load, main._save
        settings = {}
        main._load, main._save = (lambda: settings), (lambda s: settings.update(s))
        try:
            r = asyncio.run(main.Plugin().set_shortcut_games(
                [{"path": "/a/b/", "appid": 1}, {"path": "/a//b", "appid": 2}, {"path": "rel", "appid": 3},
                 {"path": "/x\0y", "appid": 4}, {"path": "/c", "appid": "5"}, "junk"]))
            self.assertTrue(r["ok"])
            self.assertEqual(settings["shortcut_games"], [{"path": "/a/b", "appid": 1}])
            many = [{"path": "/g%d" % i, "appid": i} for i in range(300)]
            asyncio.run(main.Plugin().set_shortcut_games(many))
            self.assertEqual(len(settings["shortcut_games"]), main.SHORTCUT_GAMES_MAX)
        finally:
            main._load, main._save = saved


class Addons(unittest.TestCase):
    """A first look at a game's add-ons keeps an add-on file the plugin did not write."""
    def setUp(self):
        self.dir = tempfile.mkdtemp(dir=TMP)
        self.saved = main.ADDCONT_DIR, main._load, main._save, main._find_addons, main._addon_key, main._ids
        self.settings = {}
        main.ADDCONT_DIR = self.dir
        main._load, main._save = (lambda: self.settings), (lambda s: None)
        main._find_addons = lambda path: ["GHOST2APP0000000", "GHOST2BASE000000", "GHOST2DLC0000001"]
        main._addon_key = lambda path: "k1"
        main._ids = lambda: (os.getuid(), os.getgid())

    def tearDown(self):
        main.ADDCONT_DIR, main._load, main._save, main._find_addons, main._addon_key, main._ids = self.saved

    def test_hand_file_kept(self):
        path = os.path.join(self.dir, "PPSA26344")
        text = "# Base game only\nGHOST2APP0000000\nGHOST2BASE000000\nMYLABEL000000001=/x\n"
        with open(path, "w") as f:
            f.write(text)
        self.assertEqual(main._addons_scan([{"title_id": "PPSA26344", "path": "/g"}]), 1)
        with open(path) as f:
            self.assertEqual(f.read(), text)
        e = self.settings["addcont"]["PPSA26344"]
        self.assertEqual((e["off"], e["extra"]), (["GHOST2DLC0000001"], ["MYLABEL000000001=/x"]))
        self.assertEqual(main._addons_scan([{"title_id": "PPSA26344", "path": "/g"}]), 0)  # same key: not again

    def test_no_file_all_on(self):
        main._addons_scan([{"title_id": "PPSA26344", "path": "/g"}])
        self.assertEqual(main._addcont_lines("PPSA26344"),
                         ["GHOST2APP0000000", "GHOST2BASE000000", "GHOST2DLC0000001"])
        self.assertFalse(main._addcont_foreign("PPSA26344"))


class TrophiesSwitch(unittest.TestCase):
    def test_on_by_default(self):
        self.assertTrue(main._trophies_on({}))
        self.assertTrue(main._trophies_on({"trophies_in_steam": True}))
        self.assertFalse(main._trophies_on({"trophies_in_steam": False}))


if __name__ == "__main__":
    unittest.main()


class ParamFacts(unittest.TestCase):
    def test_facts(self):
        param = {
            "contentId": "EP1004-PPSA38500_00-GRANDTHEFTAUTO00",
            "localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": "X"}, "fr-FR": {"titleName": "X"}},
            "ageLevel": {"default": 21, "US": 17},
            "pubtools": {"creationDate": "2026-11-14 03:57:48"},
            "requiredSystemSoftwareVersion": "0x0950000000000000",
        }
        self.assertEqual(
            main._param_facts(param),
            {"content_id": "EP1004-PPSA38500_00-GRANDTHEFTAUTO00", "languages": 2, "age": "21", "created": "2026-11-14", "system": "9.50"},
        )

    def test_missing_or_odd(self):
        self.assertEqual(main._param_facts({}), {"content_id": "", "languages": 0, "age": "", "created": "", "system": ""})
        odd = {"localizedParameters": "x", "ageLevel": [], "pubtools": None, "requiredSystemSoftwareVersion": "12"}
        self.assertEqual(main._param_facts(odd)["system"], "")
        self.assertEqual(main._param_facts({"requiredSystemSoftwareVersion": "0x1200000000000000"})["system"], "12.00")
