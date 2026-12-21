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
                         ("default", "title", 0, {}))  # 0: the screen's rate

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
        # An env file line of a name the menu file holds: the menu file wins, nothing to say.
        self.put("env/PPSA00001", "KYTY_FLIP_RATE=0 # mine\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["upscaler"], s["flip_rate"], s["env_sets"], s["env_starts"]), ("game", "title", {}, {}))
        # Pinned (KYTYPS5_PIN): the env file's value wins and the row says so.
        self.put("env/PPSA00001", "KYTY_FLIP_RATE=0 # mine\nKYTYPS5_PIN=KYTY_FLIP_RATE\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["flip_rate"], s["env_sets"], s["env_starts"]), ("title", {"KYTY_FLIP_RATE": "0"}, {}))
        # Not pinned and no menu line: what the game starts with.
        self.put("menu/PPSA00001", "KYTY_UPSCALER=game\n")
        self.put("env/PPSA00001", "KYTY_FLIP_RATE=0\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["env_sets"], s["env_starts"]), ({}, {"KYTY_FLIP_RATE": "0"}))

    def test_postfx(self):
        lut = os.path.join(self.root, "lut")
        saved, main.LUT_DIR = main.LUT_DIR, lut
        self.addCleanup(setattr, main, "LUT_DIR", saved)
        running, main._game_running = main._game_running, lambda: False
        self.addCleanup(setattr, main, "_game_running", running)
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        self.assertFalse(main._launch_settings("PPSA00001", "01.002.001")["postfx_supported"])  # older wrapper
        self.put("kyty/kytyps5-run.sh", "or k.startswith('KYTY_POSTFX_')) and v and not E.get(k):")
        menu = os.path.join(main.MENU_DIR, "PPSA00001")
        with open(menu, "w") as f:
            f.write("KYTY_UPSCALER=fsr4\n# kept\n")
        self.put("env/PPSA00001", "KYTY_POSTFX_GAMMA=120\n")
        p = main.Plugin()
        ok = lambda *a: asyncio.run(p.set_postfx("PPSA00001", *a))["ok"]
        self.assertTrue(ok("KYTY_POSTFX_SHARPEN", 40))
        self.assertTrue(ok("KYTY_POSTFX_VIBRANCE", -30))
        self.assertTrue(ok("KYTY_POSTFX_SATURATION", 100))  # neutral: no line
        for bad in (("KYTY_POSTFX_SHARPEN", 110), ("KYTY_POSTFX_CONTRAST", 40), ("KYTY_POSTFX_DEBAND", "2"),
                    ("KYTY_POSTFX_DEBAND", True), ("KYTY_POSTFX_LUT", 1), ("KYTY_POSTFX_LUT_MIX", 50)):  # no LUT file
            self.assertFalse(ok(*bad), bad)
        os.makedirs(lut)
        open(os.path.join(lut, "PPSA00001.cube"), "w").close()
        self.assertTrue(ok("KYTY_POSTFX_LUT_MIX", 100))  # written whenever there is a LUT file
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["postfx_supported"], s["postfx"], s["postfx_env"], s["postfx_lut"]),
                         (True, {"KYTY_POSTFX_SHARPEN": "40", "KYTY_POSTFX_VIBRANCE": "-30", "KYTY_POSTFX_LUT_MIX": "100"},
                          {"KYTY_POSTFX_GAMMA": "120"}, True))
        self.assertTrue(ok("KYTY_POSTFX_SHARPEN", 0))  # back to neutral: line removed
        self.assertNotIn("KYTY_POSTFX_SHARPEN", main._keys_read(menu))
        main._game_running = lambda: True
        self.assertFalse(ok("KYTY_POSTFX_SHARPEN", 50))
        main._game_running = lambda: False
        self.assertTrue(ok(None, None))  # reset
        with open(menu) as f:
            self.assertEqual(f.read(), "KYTY_UPSCALER=fsr4\n# kept\n")

    def test_graphics(self):
        cfg = os.path.join(self.root, "cfg")
        os.makedirs(cfg)
        saved = (main.CONFIG_DIR, main.GFX_DIR, main._emulator, main._game_running, main._ids)
        self.addCleanup(lambda: setattr(main, "CONFIG_DIR", saved[0]) or setattr(main, "GFX_DIR", saved[1]) or
                        setattr(main, "_emulator", saved[2]) or setattr(main, "_game_running", saved[3]) or
                        setattr(main, "_ids", saved[4]))
        main.CONFIG_DIR, main.GFX_DIR = self.root, os.path.join(self.root, "graphics")
        emu = os.path.join(cfg, "kyty_emulator")
        with open(emu, "wb") as f:
            f.write(b"old\0")
        main._emulator, main._game_running, main._ids = (lambda: emu), (lambda: False), (lambda: (os.getuid(), os.getgid()))
        p = main.Plugin()
        T = "PPSA38500"
        self.assertFalse(main._launch_settings(T, "01.002.001")["graphics_supported"])
        with open(emu, "ab") as f:
            f.write(b"kyty-graphics-settings-v1\0")
        os.utime(emu, ns=(1, 2))
        self.assertTrue(main._launch_settings(T, "01.002.001")["graphics_supported"])
        self.assertFalse(main._launch_settings("PPSA00001", "01.002.001")["graphics_supported"])
        self.put("env/" + T, "KYTY_GRAPHICS_SETTINGS=0\n")  # turned off in the env file, as Kyty reads it
        self.assertFalse(asyncio.run(p.get_graphics(T))["on"])
        self.assertFalse(asyncio.run(p.set_graphics_value(T, "motion_blur", False))["ok"])
        self.put("env/" + T, "KYTY_OTHER=1\n")  # no line: on, with Kyty's default file
        path = os.path.join(main.GFX_DIR, T + ".graphics.json")
        self.assertEqual(asyncio.run(p.get_graphics(T))["path"], path)
        ok = lambda k, v: asyncio.run(p.set_graphics_value(T, k, v))["ok"]
        self.assertTrue(ok("motion_blur", False))
        self.assertTrue(ok("directional_shadow_map", 3))
        self.assertTrue(ok("lod_scale", 1.25))
        for bad in (("motion_blur", 0), ("directional_shadow_map", 4), ("lod_scale", 1.27), ("lod_scale", True),
                    ("tex_lod_scale", "1.0"), ("unknown", 1)):
            self.assertFalse(ok(*bad), bad)
        with open(path) as f:
            doc = json.load(f)
        doc["values"]["someone_elses"] = 7
        with open(path, "w") as f:
            json.dump(doc, f)
        with open(path + ".status.json", "w") as f:
            json.dump({"settings": {"motion_blur": {"mode": "live", "original": "On", "effective": "Off"}}}, f)
        g = asyncio.run(p.get_graphics(T))
        self.assertEqual((g["on"], g["outside"], g["values"], g["status"]["motion_blur"]["original"], len(g["catalog"])),
                         (True, False, {"motion_blur": False, "directional_shadow_map": 3, "lod_scale": 1.25}, "On", 31))
        self.assertTrue(ok("lod_scale", None))
        self.assertTrue(asyncio.run(p.set_graphics_value(T, None, None))["ok"])  # reset keeps unknown ids
        with open(path) as f:
            self.assertEqual(json.load(f)["values"], {"someone_elses": 7})
        main._game_running = lambda: True
        self.assertFalse(ok("motion_blur", True))
        main._game_running = lambda: False
        # A file named outside the config: not read, not written.
        self.put("env/" + T, "KYTY_GRAPHICS_SETTINGS=/etc/passwd\n")
        self.assertTrue(asyncio.run(p.get_graphics(T))["outside"])
        self.assertFalse(ok("motion_blur", True))
        self.put("env/" + T, "KYTY_GRAPHICS_SETTINGS=Off\n")
        self.assertFalse(asyncio.run(p.get_graphics(T))["on"])

    def test_upscaler_kind(self):
        saved = main.CONFIG_DIR
        main.CONFIG_DIR = self.root
        self.addCleanup(setattr, main, "CONFIG_DIR", saved)
        def prof(name, tid, version, adapter):
            self.put("kyty/title-profiles/" + name, {"schema": "kyty-upscaler-profile",
                                                     "game": {"title_id": tid, "version": version},
                                                     "runtime": {"adapter": adapter} if adapter else None})
        prof("A-01.json", "PPSA00001", "01.000.000", "taa_static_v1")
        prof("B-01.json", "PPSA00002", "01.000.000", "ffx_agc_fsr3upscaler_v1")
        prof("C-01.json", "PPSA00003", "01.000.000", None)
        prof("D-01.json", "PPSA00004", "01.000.000", "taa_paths_v1")
        prof("D-02.json", "PPSA00004", "01.000.000", "ffx_agc_fsr3upscaler_v1")  # two that disagree
        self.put("kyty/title-profiles/A-01.calibration.json", {"schema": "kyty-upscaler-profile",
                                                               "game": {"title_id": "PPSA00001", "version": "01.000.000"},
                                                               "runtime": {"adapter": "ffx_agc_fsr3upscaler_v1"}})
        k = main._upscaler_kind
        self.assertEqual((k("PPSA00001", "01.000.000"), k("PPSA00001", "01.001.000"), k("PPSA00002", "01.000.000"),
                          k("PPSA00003", "01.000.000"), k("PPSA00004", "01.000.000"), k("PPSA26344", "x"),
                          k("PPSA09999", "01.000.000")), ("TAA", "", "FSR3", "", "", "FSR3", ""))
        self.assertEqual(main._launch_settings("PPSA00002", "01.000.000")["upscaler_game_kind"], "FSR3")
        # The env file's profile in the config wins; one outside it is not read.
        os.makedirs(os.path.join(self.root, "upscaler-profiles"))
        self.put("upscaler-profiles/mine.json", {"runtime": {"adapter": "taa_paths_v1"}})
        self.put("env/PPSA00002", "KYTY_UPSCALER_PROFILE=" + os.path.join(self.root, "upscaler-profiles/mine.json") + "\n")
        self.assertEqual(k("PPSA00002", "01.000.000"), "TAA")
        self.put("env/PPSA00002", "KYTY_UPSCALER_PROFILE=/etc/passwd\n")
        self.assertEqual(k("PPSA00002", "01.000.000"), "FSR3")

    def test_resolution_pair(self):
        six = "fixed = ('dlaa', 'ultra_quality', 'quality', 'balanced', 'performance', 'ultra_performance')\n"
        self.put("kyty/kytyps5-run.sh", "if k in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_FLIP_RATE', 'KYTY_UPSCALE_PRESET')\n" + six)
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["output_supported"], s["outputs_hlx"], s["output"]), (False, [], "default"))  # older wrapper
        self.put("kyty/kytyps5-run.sh", six + "export('KYTY_MENU_OUTPUT_HLX', '1800,1440')\n")
        # A profile with render patches for two presets next to it.
        self.put("kyty/title-profiles/P-01.json", {"schema": "kyty-upscaler-profile",
                                                   "game": {"title_id": "PPSA00001", "version": "01.002.001"},
                                                   "runtime": {"adapter": "taa_static_v1", "taa": {"startup_render_presets": {
                                                       "patch": "P-render-<preset>.json"}}}})
        for p in ("dlaa", "balanced"):
            self.put("kyty/title-profiles/P-render-%s.json" % p, {})
        s = main._launch_settings("PPSA00001", "01.002.001")
        # (no HLX output sizes with startup render patches and no final composite in the profile)
        self.assertEqual((s["preset_supported"], s["presets"], s["outputs_hlx"], s["outputs_game"]),
                         (True, ["dlaa", "balanced"], [], []))
        # With the profile's final composite (PPSA38500): HLX output sizes only with a wrapper that sizes them there.
        gp = {"schema": "kyty-upscaler-profile", "game": {"title_id": "PPSA00001", "version": "01.002.001"},
              "runtime": {"adapter": "taa_static_v1", "taa": {"startup_render_presets": {"patch": "P-render-<preset>.json"},
                                                              "upscale_composite": {"shader_hash": "ff9ad6962ce37a33"}}}}
        self.put("kyty/title-profiles/P-01.json", gp)
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["outputs_hlx"], [])
        self.put("kyty/kytyps5-run.sh", six + "export('KYTY_MENU_OUTPUT_HLX', '1800,1440')\nhlx_comp = bool(x)\n")
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["outputs_hlx"], ["1800", "1440"])
        self.put("kyty/kytyps5-run.sh", six + "export('KYTY_MENU_OUTPUT_HLX', '1800,1440')\n")
        # A profile with neither render patches nor a mapped table (Wolverine): no HLX output sizes.
        q = {"schema": "kyty-upscaler-profile", "game": {"title_id": "PPSA00003", "version": "01.000.000"},
             "runtime": {"adapter": "taa_paths_v1", "taa": {}}}
        self.put("kyty/title-profiles/Q-01.json", q)
        s = main._launch_settings("PPSA00003", "01.000.000")
        self.assertEqual((s["preset_supported"], s["outputs_hlx"]), (False, []))
        # A profile that maps a dynamic-resolution table: HLX's output sizes.
        q["runtime"]["resolution_controller"] = {"kind": "level_table_override"}
        self.put("kyty/title-profiles/Q-01.json", q)
        self.assertEqual(main._launch_settings("PPSA00003", "01.000.000")["outputs_hlx"], ["1800", "1440"])
        # title-defaults' "resolution" wins; output_game keeps 1080 only.
        self.put("kyty/title-defaults/PPSA00001.json", {"resolution": {"presets": ["quality", "performance", "native"],
                                                                       "output_game": [2160, 1080]}})
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["presets"], s["outputs_game"]), (["quality", "performance"], ["1080"]))
        # No profile, no title-defaults: no render row, the output row with nothing beyond 4K.
        s = main._launch_settings("PPSA00002", "01.000.000")
        self.assertEqual((s["preset_supported"], s["presets"], s["output_supported"], s["outputs_hlx"], s["outputs_game"]),
                         (False, [], True, [], []))
        # Ghost of Yotei: its own scaling and every preset, HLX outputs without a profile file.
        s = main._launch_settings("PPSA26344", "01.000.000")
        self.assertEqual((s["presets"][:2], len(s["presets"]), s["outputs_hlx"]), (["dynamic", "dlaa"], 7, ["1800", "1440"]))
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        p = main.Plugin()
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALE_OUTPUT", "1440"))["ok"])
        self.assertTrue(asyncio.run(p.set_upscale_preset("PPSA26344", "dynamic"))["ok"])
        self.assertFalse(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALE_OUTPUT", "2160"))["ok"])
        self.assertFalse(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALE_OUTPUT", "720"))["ok"])
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["output"], "1440")
        self.assertEqual(main._launch_settings("PPSA26344", "01.000.000")["preset"], "dynamic")
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALE_OUTPUT", "default"))["ok"])
        self.assertFalse(os.path.exists(os.path.join(main.MENU_DIR, "PPSA00001")))

    def test_fsr3(self):
        cfg = os.path.join(self.root, "bin")
        os.makedirs(cfg)
        emu = os.path.join(cfg, "kyty_emulator")
        with open(emu, "wb") as f:
            f.write(b"old\0")
        saved, main._emulator = main._emulator, (lambda: emu)
        self.addCleanup(setattr, main, "_emulator", saved)
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["fsr3_supported"], s["sharpness_supported"], s["sharpness"]), (False, False, "default"))
        p = main.Plugin()
        self.assertFalse(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALER", "fsr3"))["ok"])  # older Kyty
        with open(emu, "ab") as f:
            f.write(b"fsr3_context\0")
        os.utime(emu, ns=(1, 2))
        self.put("kyty/kytyps5-run.sh", "if k in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_FLIP_RATE', 'KYTY_UPSCALE_PRESET', 'KYTY_UPSCALER_SHARPNESS')")
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALER", "fsr3"))["ok"])
        main._keys_write(os.path.join(main.MENU_DIR, "PPSA00001"), "KYTY_UPSCALER_SHARPNESS", "0.3")  # (a former line)
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["fsr3_supported"], s["sharpness_supported"], s["upscaler"], s["sharpness"]), (True, True, "fsr3", "0.3"))
        self.put("menu/PPSA00001", "KYTY_UPSCALER_SHARPNESS=1.5\n")
        self.assertEqual(main._launch_settings("PPSA00001", "")["sharpness"], "default")
        self.assertEqual((main.SHARPNESS[0], main.SHARPNESS[1], main.SHARPNESS[-1]), ("off", "0.0", "1.0"))

    def test_despeckle(self):
        # Offered for a title whose profile names its final composite, with a wrapper that passes the menu line.
        gp = {"schema": "kyty-upscaler-profile", "game": {"title_id": "PPSA00001", "version": "01.002.001"},
              "runtime": {"adapter": "taa_static_v1", "taa": {"upscale_composite": {"shader_hash": "ff9ad6962ce37a33"}}}}
        self.put("kyty/title-profiles/P-01.json", gp)
        self.put("kyty/kytyps5-run.sh", "'KYTY_UPSCALER_SHARPNESS', 'KYTY_HLX_BACKEND', 'KYTY_RENDER_RESOLUTION')\n")
        s = main._launch_settings("PPSA00001", "01.002.001")
        self.assertEqual((s["despeckle_supported"], s["despeckle"]), (False, "default"))  # older wrapper
        self.put("kyty/kytyps5-run.sh", "'KYTY_UPSCALER_FIT', 'KYTY_HLX_DESPECKLE') or k.startswith('KYTY_POSTFX_')\n")
        self.assertTrue(main._launch_settings("PPSA00001", "01.002.001")["despeckle_supported"])
        self.assertFalse(main._launch_settings("PPSA00001", "01.003.000")["despeckle_supported"])  # no profile
        gp["runtime"]["taa"] = {}
        self.put("kyty/title-profiles/P-01.json", gp)
        self.assertFalse(main._launch_settings("PPSA00001", "01.002.001")["despeckle_supported"])  # no composite
        # Written in the Home menu's key; 1 and "default" remove the line (Kyty's default).
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        p = main.Plugin()
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_HLX_DESPECKLE", "0"))["ok"])
        self.assertEqual(main._keys_read(os.path.join(self.root, "menu/PPSA00001")).get("KYTY_HLX_DESPECKLE"), "0")
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["despeckle"], "0")
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_HLX_DESPECKLE", "2"))["ok"])
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["despeckle"], "2")
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_HLX_DESPECKLE", "default"))["ok"])
        self.assertNotIn("KYTY_HLX_DESPECKLE", main._keys_read(os.path.join(self.root, "menu/PPSA00001")))
        for bad in ("3", "on", ""):
            self.assertFalse(asyncio.run(p.set_image_option("PPSA00001", "KYTY_HLX_DESPECKLE", bad))["ok"], bad)
        self.put("menu/PPSA00001", "KYTY_HLX_DESPECKLE=7\n")
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["despeckle"], "default")
        self.put("env/PPSA00001", "KYTY_HLX_DESPECKLE=0\nKYTYPS5_PIN=all\n")
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["env_sets"], {"KYTY_HLX_DESPECKLE": "0"})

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
        p = main.Plugin()
        self.assertFalse(main._launch_settings("PPSA00001", "")["hlx_full_supported"])
        self.assertFalse(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALER", "hlx_fsr4_full"))["ok"])  # older Kyty and wrapper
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
        self.assertTrue(asyncio.run(p.set_image_option("PPSA00001", "KYTY_UPSCALER", "hlx_fsr4_full"))["ok"])
        self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, "PPSA00001")), {"KYTY_UPSCALER": "hlx_fsr4_full"})
        s = main._launch_settings("PPSA00001", "")
        self.assertEqual((s["hlx_full_supported"], s["upscaler"]), (True, "hlx_fsr4_full"))
        os.remove(os.path.join(self.root, "kyty", "helixsr", "HelixSR-3.4.1.zip"))
        self.assertFalse(main._hlx_full_supported())
        os.makedirs(os.path.dirname(main.HLX_FULL_DLL))
        with open(main.HLX_FULL_DLL, "wb") as f:
            f.write(b"x")
        self.assertTrue(main._hlx_full_supported())  # unpacked by an earlier start

    def test_hlx_skip(self):
        hlx = os.path.join(self.root, "share", "hlx")
        saved = main.HLX_SKIP_FILE, main.HLX_D3D12CORE, main.ENV_DEFAULT, main._game_running
        self.addCleanup(lambda: setattr(main, "HLX_SKIP_FILE", saved[0]) or setattr(main, "HLX_D3D12CORE", saved[1]) or
                        setattr(main, "ENV_DEFAULT", saved[2]) or setattr(main, "_game_running", saved[3]))
        main.HLX_SKIP_FILE = os.path.join(hlx, "dlls", "hlx", "HLX_FSR_skip.txt")
        main.HLX_D3D12CORE = os.path.join(hlx, "wine-prefix", "drive_c", "windows", "system32", "d3d12core.dll")
        main.ENV_DEFAULT = os.path.join(self.root, "env-default")
        main._game_running = lambda: False
        os.makedirs(os.path.dirname(main.HLX_SKIP_FILE))
        os.makedirs(os.path.dirname(main.HLX_D3D12CORE))
        p = main.Plugin()
        run = asyncio.run
        # An older wrapper: no row, no switch, clearing refused even with a list there.
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\n")
        s = main._hlx_skip()
        self.assertEqual((s["supported"], s["exists"], s["tiers"]), (False, True, [0]))
        self.assertFalse(main._flags("")["supports"]["hlx_skip_guard"])
        self.assertFalse(run(p.hlx_skip_clear())["ok"])
        self.assertTrue(os.path.exists(main.HLX_SKIP_FILE))
        # A wrapper with the guard.
        self.put("kyty/kytyps5-run.sh", "def hlx_skip_guard(home):\n    if E.get('KYTY_HLX_SKIP_GUARD') == '1': pass\n")
        self.assertTrue(main._flags("")["supports"]["hlx_skip_guard"])
        self.assertFalse(main._flags("")["supports"]["hlx_skip_retry"])
        self.put("kyty/kytyps5-run.sh", "def hlx_skip_retry(home, skip, note, current, read, entry):\n    pass\n"
                 "def hlx_skip_guard(home):\n    if E.get('KYTY_HLX_SKIP_GUARD') == '1': pass\n")
        self.assertTrue(main._flags("")["supports"]["hlx_skip_retry"])
        with open(main.HLX_D3D12CORE, "wb") as f:
            f.write(b"\0" * 4321)
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\ntier 8 d3d12core 6533134\ntier 2 d3d12core 4321\nsomething else\n")
        with open(main.HLX_SKIP_FILE) as f:
            original = f.read()
        self.assertEqual(main._flags("PPSA00001")["hlx_skip"],
                         {"supported": True, "exists": True, "tiers": [0, 2, 8], "stale": [0, 8], "d3d12core": 4321})
        # Refused while a game runs: the file stays.
        main._game_running = lambda: True
        r = run(p.hlx_skip_clear())
        self.assertFalse(r["ok"])
        self.assertIn("a game is running", r["log"])
        self.assertEqual(os.listdir(os.path.dirname(main.HLX_SKIP_FILE)), ["HLX_FSR_skip.txt"])
        # Cleared: moved to a dated backup, unchanged.
        main._game_running = lambda: False
        r = run(p.hlx_skip_clear())
        self.assertTrue(r["ok"], r)
        self.assertFalse(os.path.exists(main.HLX_SKIP_FILE))
        baks = [n for n in os.listdir(os.path.dirname(main.HLX_SKIP_FILE)) if main.HLX_SKIP_BACKUP.fullmatch(n)]
        self.assertEqual(len(baks), 1)
        self.assertIn(baks[0], r["log"])
        with open(os.path.join(os.path.dirname(main.HLX_SKIP_FILE), baks[0])) as f:
            self.assertEqual(f.read(), original)
        s = main._hlx_skip()
        self.assertEqual((s["exists"], s["tiers"], s["stale"]), (False, [], []))
        # Nothing to clear.
        r = run(p.hlx_skip_clear())
        self.assertEqual((r["ok"], r["log"]), (True, "no skip list"))
        # Backups bounded: the newest 3 of the dated ones; one named by hand stays.
        folder = os.path.dirname(main.HLX_SKIP_FILE)
        for n in os.listdir(folder):
            os.remove(os.path.join(folder, n))
        for d in ("20261201-000000", "20261202-000000", "20261203-000000"):
            with open(os.path.join(folder, "HLX_FSR_skip.txt.bak-" + d), "w") as f:
                f.write("old\n")
        with open(os.path.join(folder, "HLX_FSR_skip.txt.bak-removed-1212"), "w") as f:
            f.write("mine\n")
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 4321\n")
        self.assertTrue(run(p.hlx_skip_clear())["ok"])
        left = sorted(os.listdir(folder))
        self.assertEqual(len([n for n in left if main.HLX_SKIP_BACKUP.fullmatch(n)]), 3)
        self.assertNotIn("HLX_FSR_skip.txt.bak-20261201-000000", left)
        self.assertIn("HLX_FSR_skip.txt.bak-removed-1212", left)
        # No d3d12core.dll in the prefix: nothing is called stale.
        os.remove(main.HLX_D3D12CORE)
        with open(main.HLX_SKIP_FILE, "w") as f:
            f.write("tier 0 d3d12core 6533134\n")
        s = main._hlx_skip()
        self.assertEqual((s["tiers"], s["stale"], s["d3d12core"]), ([0], [], 0))
        # The switch is a flag like the others: for every game or per game.
        self.put("kyty/kytyps5-run.sh", "def hlx_skip_guard(home):\nopen(os.path.join(config, 'env-default'))\n")
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        self.assertTrue(run(p.set_flag("", "KYTY_HLX_SKIP_GUARD", "1"))["ok"])
        self.assertEqual(main._flags("")["global"], {"KYTY_HLX_SKIP_GUARD": "1"})
        self.assertTrue(run(p.set_flag("PPSA00001", "KYTY_HLX_SKIP_GUARD", "0"))["ok"])
        self.assertEqual(main._flags("PPSA00001")["game"], {"KYTY_HLX_SKIP_GUARD": "0"})

    def test_vblank_default_screen(self):
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        p = main.Plugin()
        path = main.VBLANK_DEFAULT
        self.assertTrue(asyncio.run(p.set_vblank_default("60"))["ok"])  # 60 is a choice now, written
        self.assertEqual(main._vblank_read(path), "60")
        self.assertEqual(main._launch_settings("PPSA00001", "")["refresh_hz"], 60)
        self.assertTrue(asyncio.run(p.set_vblank_default("screen"))["ok"])
        self.assertFalse(os.path.exists(path))
        self.assertEqual(main._launch_settings("PPSA00001", "")["refresh_hz"], 0)
        self.assertFalse(asyncio.run(p.set_vblank_default("75"))["ok"])

    def test_render_preset(self):
        taa = {"startup_render_presets": {"patch": "X-render-<preset>.json"}}
        self.put("kyty/title-profiles/A.json", {"schema": "kyty-upscaler-profile", "runtime": {"taa": taa},
                                                "game": {"title_id": "PPSA00001", "version": "01.002.001"}})
        self.put("kyty/title-profiles/B.json", {"schema": "kyty-upscaler-profile",
                                                "game": {"title_id": "PPSA00001", "version": "01.003.000"}})
        self.put("kyty/title-defaults/PPSA00001.json", {"upscaler": "game", "upscale_preset": "performance"})
        s = main._launch_settings("PPSA00001", "01.002.001")
        # An older wrapper does not read the preset from the menu file: not offered.
        self.assertEqual((s["preset"], s["preset_default"], s["preset_versions"], s["preset_supported"]),
                         ("default", "performance", ["01.002.001"], False))
        self.put("kyty/kytyps5-run.sh", "if k in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_FLIP_RATE', 'KYTY_UPSCALE_PRESET')")
        self.assertTrue(main._launch_settings("PPSA00001", "01.002.001")["preset_supported"])
        self.assertFalse(main._launch_settings("PPSA00001", "01.003.000")["preset_supported"])  # no presets there
        # That wrapper applies the base three only; one with all six offers them all.
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["presets"], ["quality", "balanced", "performance"])
        self.put("kyty/kytyps5-run.sh", "if k in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_FLIP_RATE', 'KYTY_UPSCALE_PRESET')\n"
                 "fixed = ('dlaa', 'ultra_quality', 'quality', 'balanced', 'performance', 'ultra_performance')")
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["presets"],
                         ["dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"])
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        p = main.Plugin()
        self.assertTrue(asyncio.run(p.set_upscale_preset("PPSA00001", "balanced"))["ok"])
        self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, "PPSA00001")), {"KYTY_UPSCALE_PRESET": "balanced"})
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["preset"], "balanced")
        self.assertTrue(asyncio.run(p.set_upscale_preset("PPSA00001", "ultra_performance"))["ok"])
        self.assertFalse(asyncio.run(p.set_upscale_preset("PPSA00001", "native"))["ok"])
        self.assertTrue(asyncio.run(p.set_upscale_preset("PPSA00001", "default"))["ok"])
        self.assertFalse(os.path.exists(os.path.join(main.MENU_DIR, "PPSA00001")))

    def test_render_resolution(self):
        emu = os.path.join(self.root, "kyty", "kyty_emulator")
        running, main._game_running = main._game_running, lambda: False
        self.addCleanup(setattr, main, "_game_running", running)
        ids, main._ids = main._ids, lambda: (os.getuid(), os.getgid())
        self.addCleanup(setattr, main, "_ids", ids)
        # PPSA38500 01.002.001 with its live render scale on (title defaults): the "live" backend; not with an older Kyty
        # or wrapper, nor with KYTY_LIVE_RENDER_SCALE=0 in the env file, nor for another version or title.
        self.put("kyty/title-defaults/PPSA38500.json", {"env": {"KYTY_LIVE_RENDER_SCALE": "menu"}})
        s = main._launch_settings("PPSA38500", "01.002.001")
        self.assertEqual((s["rr_backend"], s["rr_supported"], s["rr"]), ("live", False, "default"))
        with open(emu, "wb") as f:
            f.write(b"\0" + main.RENDER_RES_MARK + b"%s: %s\0")
        self.assertFalse(main._launch_settings("PPSA38500", "01.002.001")["rr_supported"])  # older wrapper
        self.put("kyty/kytyps5-run.sh", "'KYTY_UPSCALER_SHARPNESS', 'KYTY_HLX_BACKEND', 'KYTY_RENDER_RESOLUTION')\n")
        s = main._launch_settings("PPSA38500", "01.002.001")
        self.assertEqual((s["rr_supported"], s["rr_scales"][0], s["rr_scales"][-1], s["rr_heights"], s["rr_ps5"], s["rr_drs"]),
                         (True, 100, 50, [1440, 1296, 1080, 720], 1440, False))
        self.assertEqual(main._launch_settings("PPSA38500", "01.003.000")["rr_backend"], "")
        self.put("env/PPSA38500", "KYTY_LIVE_RENDER_SCALE=0\n")
        self.assertEqual(main._launch_settings("PPSA38500", "01.002.001")["rr_backend"], "")
        os.remove(os.path.join(self.root, "env/PPSA38500"))
        self.assertEqual(main._launch_settings("PPSA00001", "01.002.001")["rr_backend"], "")
        # Ghost of Yotei 02.002.000: the "table" backend, every height, an upper limit; with the game's own upscaler its
        # title-default preset does not run, so none is shown (gaps.md G14; YoteiDefaultTest).
        self.put("kyty/title-defaults/PPSA26344.json", {"upscale_preset": "quality"})
        s = main._launch_settings("PPSA26344", "02.002.000")
        self.assertEqual((s["rr_backend"], s["rr_supported"], s["rr_heights"][0], s["rr_ps5"], s["rr_drs"], s["rr_default"]),
                         ("table", True, 2160, 0, True, ""))
        self.assertEqual(main._launch_settings("PPSA26344", "02.001.000")["rr_backend"], "")
        # Written to the menu file in the Home menu's key, other lines kept; refused while a game runs.
        self.put("menu/PPSA26344", "KYTY_UPSCALER=hlx_fsr4\n")
        p = main.Plugin()
        run = asyncio.run
        for v in ("scale:75", "fixed:1440", "game"):
            self.assertTrue(run(p.set_render_resolution("PPSA26344", v))["ok"], v)
            self.assertEqual(main._launch_settings("PPSA26344", "02.002.000")["rr"], v)
        self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, "PPSA26344")),
                         {"KYTY_UPSCALER": "hlx_fsr4", "KYTY_RENDER_RESOLUTION": "game"})
        for bad in ("scale:74", "fixed:1441", "fixed:01440", "scale:", "Game", "fixed:1440\nKYTY_X=1", "1440"):
            self.assertFalse(run(p.set_render_resolution("PPSA26344", bad))["ok"], bad)
        self.assertFalse(run(p.set_render_resolution("../x", "game"))["ok"])
        main._game_running = lambda: True
        self.assertFalse(run(p.set_render_resolution("PPSA26344", "fixed:1080"))["ok"])
        main._game_running = lambda: False
        self.assertEqual(main._launch_settings("PPSA26344", "02.002.000")["rr"], "game")
        self.assertTrue(run(p.set_render_resolution("PPSA26344", "default"))["ok"])
        self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, "PPSA26344")), {"KYTY_UPSCALER": "hlx_fsr4"})
        # A line Kyty would not take reads as the default.
        self.put("menu/PPSA26344", "KYTY_RENDER_RESOLUTION=fixed:999\n")
        self.assertEqual(main._launch_settings("PPSA26344", "02.002.000")["rr"], "default")
        # The env file's line wins: shown as such.
        self.put("env/PPSA26344", "KYTY_RENDER_RESOLUTION=fixed:1080\nKYTYPS5_PIN=KYTY_RENDER_RESOLUTION\n")
        self.assertEqual(main._launch_settings("PPSA26344", "02.002.000")["env_sets"], {"KYTY_RENDER_RESOLUTION": "fixed:1080"})
        # Wolverine 01.001.005: the "step" backend, only with a Kyty that has it; its table's heights, upper limits;
        # its heights are valid values; KYTY_RENDER_STEP_TABLE=0 in the env file turns it off; another version: none.
        s = main._launch_settings("PPSA03671", "01.001.005")
        self.assertEqual((s["rr_backend"], s["rr_supported"]), ("step", False))
        with open(emu, "wb") as f:
            f.write(b"\0" + main.RENDER_RES_MARK + b"%s\0" + main.RENDER_RES_STEP_MARK + b" at 0x%llx\0")
        s = main._launch_settings("PPSA03671", "01.001.005")
        self.assertEqual((s["rr_supported"], s["rr_heights"][0], s["rr_heights"][-1], s["rr_ps5"], s["rr_drs"], s["rr_default"]),
                         (True, 1872, 936, 0, True, ""))
        for v in ("fixed:1008", "fixed:1872", "scale:75", "game"):
            self.assertTrue(run(p.set_render_resolution("PPSA03671", v))["ok"], v)
            self.assertEqual(main._launch_settings("PPSA03671", "01.001.005")["rr"], v)
        self.assertFalse(run(p.set_render_resolution("PPSA03671", "fixed:1000"))["ok"])
        self.assertEqual(main._launch_settings("PPSA03671", "01.001.004")["rr_backend"], "")
        self.put("env/PPSA03671", "KYTY_RENDER_STEP_TABLE=0\n")
        self.assertEqual(main._launch_settings("PPSA03671", "01.001.005")["rr_backend"], "")
        # Demon's Souls 01.007.000: the "mode" backend (at start), only with a Kyty that has it; every scale step and
        # the fixed heights, not upper limits; KYTY_RENDER_MODE_TABLE=0 turns it off; another version: none.
        s = main._launch_settings("PPSA01341", "01.007.000")
        self.assertEqual((s["rr_backend"], s["rr_supported"]), ("mode", False))
        with open(emu, "wb") as f:
            f.write(b"\0" + main.RENDER_RES_MARK + b"%s\0" + main.RENDER_RES_MODE_MARK + b"%s\n\0")
        s = main._launch_settings("PPSA01341", "01.007.000")
        self.assertEqual((s["rr_supported"], s["rr_scales"][0], s["rr_heights"], s["rr_ps5"], s["rr_drs"]),
                         (True, 150, [2160, 1800, 1656, 1440, 1296, 1080, 720], 1440, False))
        for v in ("fixed:1800", "scale:115", "game"):
            self.assertTrue(run(p.set_render_resolution("PPSA01341", v))["ok"], v)
            self.assertEqual(main._launch_settings("PPSA01341", "01.007.000")["rr"], v)
        self.assertEqual(main._launch_settings("PPSA01341", "01.006.000")["rr_backend"], "")
        self.put("env/PPSA01341", "KYTY_RENDER_MODE_TABLE=0\n")
        self.assertEqual(main._launch_settings("PPSA01341", "01.007.000")["rr_backend"], "")
        # GT7 01.710.000: the same backend; scale up to 100, its own 2160.
        s = main._launch_settings("PPSA01317", "01.710.000")
        self.assertEqual((s["rr_backend"], s["rr_supported"], s["rr_scales"][0], s["rr_ps5"], s["rr_drs"]), ("mode", True, 100, 2160, False))
        # Saros 01.005.002: "bounds", live, upper limits; only with a Kyty that has it.
        s = main._launch_settings("PPSA07631", "01.005.002")
        self.assertEqual((s["rr_backend"], s["rr_supported"]), ("bounds", False))
        # Astro Bot 01.019.000: "tier", Fixed only (no scales), its tiers; 1368 is a valid value.
        with open(emu, "wb") as f:
            f.write(b"\0" + main.RENDER_RES_MARK + b"%s\0" + main.RENDER_RES_BOUNDS_MARK + b", cvars\0" + main.RENDER_RES_TIER_MARK + b", x\0")
        s = main._launch_settings("PPSA07631", "01.005.002")
        self.assertEqual((s["rr_supported"], s["rr_scales"][0], s["rr_ps5"], s["rr_drs"]), (True, 150, 1296, True))
        # Saros's Lowest row: only with a Kyty that takes ",min:" (RENDER_RES_FLOOR_MARK); the value without it in "rr".
        self.assertEqual((s["rr_floor_supported"], s["rr_floor"], s["rr_game_floor"]), (False, 0, 900))
        self.assertEqual(s["rr_floors"], [1296, 1080, 900, 810, 720, 648, 540, 450])
        with open(emu, "ab") as f:
            f.write(b"\0render drs bounds: %s: %s, min %.3f " + main.RENDER_RES_FLOOR_MARK + b"%.0fx%.0f)\0")
        for v, rr, fl in (("scale:50,min:450", "scale:50", 450), ("game,min:720", "game", 720), ("fixed:1440,min:1080", "fixed:1440", 1080),
                          ("scale:75", "scale:75", 0)):
            self.assertTrue(run(p.set_render_resolution("PPSA07631", v))["ok"], v)
            s = main._launch_settings("PPSA07631", "01.005.002")
            self.assertEqual((s["rr_floor_supported"], s["rr"], s["rr_floor"]), (True, rr, fl), v)
        for bad in ("scale:50,min:451", "scale:50,min:", "scale:74,min:450", ",min:450", "game,min:450,min:450"):
            self.assertFalse(run(p.set_render_resolution("PPSA07631", bad))["ok"], bad)
        self.assertFalse(main._launch_settings("PPSA26344", "02.002.000")["rr_floor_supported"])
        s = main._launch_settings("PPSA21564", "01.019.000")
        self.assertEqual((s["rr_backend"], s["rr_supported"], s["rr_scales"], s["rr_heights"], s["rr_ps5"], s["rr_drs"]),
                         ("tier", True, [], [2160, 1872, 1368], 1368, False))
        self.assertTrue(run(p.set_render_resolution("PPSA21564", "fixed:1368"))["ok"])
        self.assertEqual(main._launch_settings("PPSA21564", "01.019.000")["rr"], "fixed:1368")
        # A Kyty that resizes tier 3 at start: the heights between the tiers too; 1440 is a valid value.
        with open(emu, "ab") as f:
            f.write(b"\0" + main.RENDER_RES_TIER_RESIZE_MARK + b" %dx%d\0")
        s = main._launch_settings("PPSA21564", "01.019.000")
        self.assertEqual(s["rr_heights"], [2160, 1872, 1800, 1656, 1440, 1368, 1296, 1080, 720])
        self.assertTrue(run(p.set_render_resolution("PPSA21564", "fixed:1440"))["ok"])
        self.assertEqual(main._launch_settings("PPSA21564", "01.019.000")["rr"], "fixed:1440")
        self.put("env/PPSA21564", "KYTY_RENDER_FIXED_TIER=0\n")
        self.assertEqual(main._launch_settings("PPSA21564", "01.019.000")["rr_backend"], "")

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


    def test_pad_glyphs_row_only_with_a_recipe(self):
        emu = os.path.join(self.root, "kyty", "kyty_emulator")
        os.makedirs(os.path.dirname(emu), exist_ok=True)
        saved, main._emulator = main._emulator, (lambda: emu)
        self.addCleanup(setattr, main, "_emulator", saved)
        with open(emu, "wb") as f:
            f.write(b"\0older kyty\0")
        self.assertFalse(main._flags("PPSA38500")["supports"]["pad_glyphs"])  # a Kyty without the switch
        with open(emu, "wb") as f:
            f.write(b"\0pad glyphs: KYTY_PAD_GLYPHS=\0 not understood\0")
        self.assertTrue(main._flags("PPSA38500")["supports"]["pad_glyphs"])  # PPSA38500: the recipe's title
        self.assertFalse(main._flags("PPSA00001")["supports"]["pad_glyphs"])  # another game
        self.assertFalse(main._flags("")["supports"]["pad_glyphs"])  # the page for every game

    def test_title_gates(self):
        """A title-gated row or value (FLAG_TITLES) is offered on its titles' pages, their other regions' IDs included,
        on no other game's page, and on the page for every game with its titles named (gaps.md G43)."""
        emu = os.path.join(self.root, "kyty", "kyty_emulator")
        saved, main._emulator = main._emulator, (lambda: emu)
        self.addCleanup(setattr, main, "_emulator", saved)
        with open(emu, "wb") as f:  # a Kyty with every switch the page asks about
            f.write(b"\0".join(v for k, v in vars(main).items() if k.endswith("_MARK") and isinstance(v, bytes)))
        regions = lambda t: [t] + [r for r, c in main.TITLE_REGION_OF.items() if c == t]
        everyone = main._flags("")
        for key, titles in main.FLAG_TITLES.items():
            for t in titles:
                for tid in regions(t):
                    self.assertTrue(main._flags(tid)["supports"][key], (key, tid))
            for tid in FlagTextTest.TITLES:
                if main._canon(tid) not in titles:
                    self.assertFalse(main._flags(tid)["supports"][key], (key, tid))
            self.assertFalse(main._flags("PPSA00001")["supports"][key], key)
            game_only = key in main.FLAG_TITLES_GAME_ONLY
            self.assertEqual(everyone["supports"][key], not game_only, key)
            self.assertEqual(everyone["flag_titles"].get(key), None if game_only else list(titles), key)
        self.assertNotIn("flag_titles", main._flags("PPSA38500"))
        # Without the switch in the Kyty in use the row stays hidden on its own title too.
        with open(emu, "wb") as f:
            f.write(b"\0older kyty\0")
        self.assertFalse(main._flags("PPSA38500")["supports"]["ppsa38500_temporal"])
        self.assertTrue(main._flags("PPSA07631")["supports"]["rr_bounds"])  # (a pure title gate)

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
            self.assertEqual(f["supports"], {"hlx_vulkan": False, "live_render_scale": False, "live_render_scale_sync": False, "stream_guards": False, "zar_dontneed": False, "ppsa38500_temporal": False, "fg_flow_direct": False, "amm_winmap": False, "dmem_winmap": False, "status_shm": False, "upscaler_fit": False, "hlx_defer_free": False, "rr_composite": False, "cinematic_scale": False, "present_direct_detile": False, "vrr_anchor": False, "present_tiled_import": False, "present_dcc_import": False, "present_import_gtt": False, "stop_skip_kfd": False, "menu_legacy": False, "hlx_skip_guard": False, "hlx_skip_retry": False, "oom_adj": False, "native_pssr": False, "pssr_base": False, "trinity": False, "mako_fg": False, "pad_glyphs": False, "pssr_live": False, "pssr_base_free": False, "pssr_live_fov": False, "pssr_cb_sil": False, "pssr_tonemap_bridge": False, "pssr_hlx": False, "rr_mode": False, "rr_step": False, "rr_bounds": False, "rr_tier": False, "dmem_range_1000000000": False, "dmem_range_8000000000": False})  # no helper or Kyty in the test's folder
            helper = os.path.join(self.root, "hlx-helper.so")
            with open(helper, "wb") as fh:
                fh.write(b"\0" * 100 + main.HLX_VULKAN_MARK + b" (HelixSR)\0")
            saved_helper, main.HLX_HELPER = main.HLX_HELPER, helper
            try:
                self.assertEqual(main._flags("")["supports"], {"hlx_vulkan": True, "live_render_scale": False, "live_render_scale_sync": False, "stream_guards": False, "zar_dontneed": False, "ppsa38500_temporal": False, "fg_flow_direct": False, "amm_winmap": False, "dmem_winmap": False, "status_shm": False, "upscaler_fit": False, "hlx_defer_free": False, "rr_composite": False, "cinematic_scale": False, "present_direct_detile": False, "vrr_anchor": False, "present_tiled_import": False, "present_dcc_import": False, "present_import_gtt": False, "stop_skip_kfd": False, "menu_legacy": False, "hlx_skip_guard": False, "hlx_skip_retry": False, "oom_adj": False, "native_pssr": False, "pssr_base": False, "trinity": False, "mako_fg": False, "pad_glyphs": False, "pssr_live": False, "pssr_base_free": False, "pssr_live_fov": False, "pssr_cb_sil": False, "pssr_tonemap_bridge": False, "pssr_hlx": True, "rr_mode": True, "rr_step": True, "rr_bounds": True, "rr_tier": True, "dmem_range_1000000000": True, "dmem_range_8000000000": True})
            finally:
                main.HLX_HELPER = saved_helper
            emu = os.path.join(self.root, "kyty_emulator")
            with open(emu, "wb") as fh:
                fh.write(b"\0" * 100 + b" (the game's; " + main.LIVE_SCALE_MARK + b" on)\0")
            saved_emu, main._emulator = main._emulator, lambda: emu
            try:
                self.assertTrue(main._flags("")["supports"]["live_render_scale"])
                self.assertFalse(main._flags("")["supports"]["amm_winmap"])
            finally:
                main._emulator = saved_emu
            emu_wm = os.path.join(self.root, "kyty_emulator_winmap")
            with open(emu_wm, "wb") as fh:
                fh.write(b"\0" * 100 + main.AMM_WINMAP_MARK + b"%u window(s) of up to\0")
            main._emulator = lambda: emu_wm
            try:
                self.assertTrue(main._flags("")["supports"]["amm_winmap"])
            finally:
                main._emulator = saved_emu
            emu_dw = os.path.join(self.root, "kyty_emulator_dmem_winmap")
            with open(emu_dw, "wb") as fh:
                fh.write(b"\0" * 100 + main.DMEM_WINMAP_MARK + b"%d): %d explicit range(s)\0")
            main._emulator = lambda: emu_dw
            try:
                self.assertTrue(main._flags("")["supports"]["dmem_winmap"])
                self.assertFalse(main._flags("")["supports"]["amm_winmap"])
            finally:
                main._emulator = saved_emu
            self.assertFalse(main._flags("")["supports"]["dmem_winmap"])  # no Kyty with the mark in the test's folder
            emu_ss = os.path.join(self.root, "kyty_emulator_status_shm")
            with open(emu_ss, "wb") as fh:
                fh.write(b"\0" * 100 + main.STATUS_SHM_MARK + b"%s\n\0")
            main._emulator = lambda: emu_ss
            try:
                self.assertTrue(main._flags("")["supports"]["status_shm"])
                self.assertFalse(main._flags("")["supports"]["amm_winmap"])
            finally:
                main._emulator = saved_emu
            emu_fit = os.path.join(self.root, "kyty_emulator_upscaler_fit")
            with open(emu_fit, "wb") as fh:
                fh.write(b"\0" * 100 + main.UPSCALER_FIT_MARK + b"\0")
            main._emulator = lambda: emu_fit
            try:
                self.assertTrue(main._flags("")["supports"]["upscaler_fit"])
                self.assertFalse(main._flags("")["supports"]["status_shm"])
            finally:
                main._emulator = saved_emu
            emu_new = os.path.join(self.root, "kyty_emulator_detile_vrr")
            with open(emu_new, "wb") as fh:
                fh.write(b"\0" * 100 + main.PRESENT_DIRECT_DETILE_MARK + b"\0" + main.VRR_ANCHOR_MARK + b"\0")
            main._emulator = lambda: emu_new
            try:
                s = main._flags("")["supports"]
                self.assertTrue(s["present_direct_detile"])
                self.assertTrue(s["vrr_anchor"])
                self.assertFalse(s["stop_skip_kfd"])
                self.assertFalse(s["menu_legacy"])
            finally:
                main._emulator = saved_emu
            # The PSSR route's colour copy switches: each row only with a Kyty that names its switch.
            emu_pssr = os.path.join(self.root, "kyty_emulator_pssr_pack")
            with open(emu_pssr, "wb") as fh:
                fh.write(b"\0" * 100 + main.NATIVE_PSSR_MARK + b"\0" + main.PSSR_CB_SIL_MARK + b"\0")
            main._emulator = lambda: emu_pssr
            try:
                s = main._flags("")["supports"]
                self.assertTrue(s["native_pssr"])
                self.assertTrue(s["pssr_cb_sil"])
                self.assertFalse(s["pssr_tonemap_bridge"])
                self.assertFalse(s["pssr_base"])
            finally:
                main._emulator = saved_emu
            emu_bridge = os.path.join(self.root, "kyty_emulator_pssr_bridge")
            with open(emu_bridge, "wb") as fh:
                fh.write(b"\0" * 100 + main.PSSR_TONEMAP_BRIDGE_MARK + b"\0")
            main._emulator = lambda: emu_bridge
            try:
                s = main._flags("")["supports"]
                self.assertTrue(s["pssr_tonemap_bridge"])
                self.assertFalse(s["pssr_cb_sil"])
            finally:
                main._emulator = saved_emu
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
            # KYTYPS5_OOM_ADJ: the one wrapper switch offered, per game and for every game; other KYTYPS5_ names are not.
            self.assertTrue(run(p.set_flag("PPSA00001", "KYTYPS5_OOM_ADJ", "-500"))["ok"])
            self.assertEqual(main._flags("PPSA00001")["game"], {"KYTYPS5_OOM_ADJ": "-500"})
            self.assertTrue(run(p.set_flag("", "KYTYPS5_OOM_ADJ", "-250"))["ok"])
            self.assertEqual(main._flags("")["global"]["KYTYPS5_OOM_ADJ"], "-250")
            self.assertTrue(run(p.set_flag("PPSA00001", "KYTYPS5_OOM_ADJ", None))["ok"])
            with open(os.path.join(self.root, "env/PPSA00001")) as fh:
                self.assertEqual(fh.read(), "DXVK_HUD=1\n")
            # KYTYPS5_TRINITY (PS5 Pro mode): per game only, never for every game.
            self.assertTrue(run(p.set_flag("PPSA00001", "KYTYPS5_TRINITY", "1"))["ok"])
            self.assertEqual(main._flags("PPSA00001")["game"], {"KYTYPS5_TRINITY": "1"})
            self.assertFalse(run(p.set_flag("", "KYTYPS5_TRINITY", "1"))["ok"])
            self.assertNotIn("KYTYPS5_TRINITY", main._flags("")["global"])
            self.assertTrue(run(p.set_flag("PPSA00001", "KYTYPS5_TRINITY", None))["ok"])
            for args in (("", "KYTYPS5_SWAP", "1"), ("PPSA00001", "KYTYPS5_LOG", "0"), ("", "KYTYPS5_OOM_ADJX", "1")):
                self.assertFalse(run(p.set_flag(*args))["ok"], args)
            os.makedirs(os.path.join(self.root, "kyty"), exist_ok=True)
            self.put("kyty/kytyps5-run.sh", "open(os.path.join(config, 'env-default'))\n")
            self.assertTrue(main._flags("")["global_supported"])
            self.assertFalse(main._flags("")["supports"]["oom_adj"])
            self.put("kyty/kytyps5-run.sh", "oom_adj() {\n\tlocal want=${KYTYPS5_OOM_ADJ:-}\n}\n")
            self.assertTrue(main._flags("")["supports"]["oom_adj"])
            self.assertFalse(main._flags("")["supports"]["trinity"])
            self.put("kyty/kytyps5-run.sh", "if [ \"${KYTYPS5_TRINITY:-0}\" = 1 ]; then EXTRA_ARGS+=(--trinity); fi\n")
            self.assertTrue(main._flags("")["supports"]["trinity"])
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


class WrapperOwnTest(unittest.TestCase):
    def test_matches_run_script(self):
        """The flag manager refuses for env-default exactly the names the run script does not take from it."""
        import ast
        import re
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "tools", "kytyps5-native", "kytyps5-run.sh"), encoding="utf-8") as f:
            m = re.search(r"^OWN = (\{[^}]*\})", f.read(), re.M)
        self.assertIsNotNone(m)
        self.assertEqual(main.FLAG_WRAPPER_OWN, ast.literal_eval(m.group(1)))


class YoteiDefaultTest(unittest.TestCase):
    """Ghost of Yotei's Render resolution default is the preset the start runs with (gaps.md G14)."""

    def rr(self, menu, env=None):
        tid, ver = main.RENDER_RES_TABLE
        return main._render_resolution(tid, ver, {"upscale_preset": "quality"}, menu, env or {})["rr_default"]

    def test_game_upscaler_no_line(self):
        self.assertEqual(self.rr({}), "")

    def test_kyty_upscaler(self):
        self.assertEqual(self.rr({"KYTY_UPSCALER": "fsr3"}), "quality")
        self.assertEqual(self.rr({"KYTY_UPSCALER": "hlx_fsr4"}), "quality")

    def test_players_line(self):
        self.assertEqual(self.rr({"KYTY_UPSCALE_PRESET": "balanced"}), "balanced")
        self.assertEqual(self.rr({"KYTY_UPSCALER": "fsr3"}, {"KYTY_UPSCALE_PRESET": "performance"}), "performance")


def _ts_flags(path):
    """The flags of src/flagcatalog.ts as the page gets them: (name, label, def, desc, opts [(value, label, needs)],
    needs). A reader for the catalog's own few forms: f(...) calls, {...f(...), needs: "x"}, value lists, nums(...),
    ONOFF."""
    import re
    with open(path, encoding="utf-8") as fh:
        src = fh.read()
    toks = [t for t in re.findall(r'"(?:[^"\\]|\\.)*"|//[^\n]*|/\*.*?\*/|\.\.\.|[A-Za-z_]\w*|\S', src, re.S)
            if not t.startswith(("//", "/*"))]
    pos = 0

    def value():
        nonlocal pos
        t = toks[pos]
        pos += 1
        if t.startswith('"'):
            return json.loads(t)
        if t == "[":
            out = []
            while toks[pos] != "]":
                out.append(value())
                if toks[pos] == ",":
                    pos += 1
            pos += 1
            return out
        if t == "nums" and toks[pos] == "(":
            pos += 1
            out = []
            while toks[pos] != ")":
                v = value()
                out.append([v, v])
                if toks[pos] == ",":
                    pos += 1
            pos += 1
            return out
        if t == "ONOFF":
            return [["1", "On"], ["0", "Off"]]
        raise ValueError("flagcatalog.ts: cannot read %r near token %d" % (t, pos))

    flags = []
    i = 0
    while i < len(toks) - 1:
        if toks[i] == "f" and toks[i + 1] == "(" and toks[i - 1] != "=":
            pos = i + 2
            args = []
            while toks[pos] != ")":
                args.append(value())
                if toks[pos] == ",":
                    pos += 1
            needs = None
            if toks[i - 1] == "...":  # {...f(...), needs: "key"}
                j = pos
                while toks[j] != "}":
                    if toks[j] == "needs" and toks[j + 1] == ":":
                        needs = json.loads(toks[j + 2])
                    j += 1
            opts = args[4] if len(args) > 4 else [["1", "On"], ["0", "Off"]]
            flags.append((args[0], args[1], args[2], args[3], [tuple(o) + (None,) * (3 - len(o)) for o in opts], needs))
            i = pos
        i += 1
    return flags


class FlagTextTest(unittest.TestCase):
    """A game's flag page names no other game (gaps.md G43): rows and values that act on some titles only are offered
    on those titles' pages (FLAG_TITLES), and no label, value or description shown on a page names another title."""

    # Every title the plugin knows (title defaults, the image catalog, the profiles) with the names its texts could use.
    # IDs with the same names are one game (regions).
    TITLES = {
        "PPSA38500": ("PPSA38500",), "PPSA01547": ("PPSA38500",), "PPSA29660": ("PPSA38500",),
        "PPSA01341": ("Demon",), "PPSA01342": ("Demon",),
        "PPSA26344": ("Yotei", "Yōtei", "Ghost of"),
        "PPSA03671": ("Wolverine",),
        "PPSA21564": ("Astro", "ASTRO"), "PPSA21567": ("Astro", "ASTRO"),
        "PPSA07631": ("Saros", "SAROS"),
        "PPSA01317": ("GT7", "Gran Turismo"),
        "PPSA02712": ("Destruction AllStars",),
        "PPSA04264": (), "PPSA05684": (),
        "PPSA12544": ("Silksong",),
        "PPSA10112": ("Silent Hill", "Short Message"),
    }

    def setUp(self):
        here = os.path.dirname(os.path.abspath(__file__))
        self.src = os.path.join(here, "..", "src")
        self.flags = _ts_flags(os.path.join(self.src, "flagcatalog.ts"))

    def others(self, tid):
        """What may not show on `tid`'s page: other titles' names and IDs."""
        import re
        own = [tid] + [t for t, n in self.TITLES.items() if t != tid and n and n == self.TITLES.get(tid)]
        names = {n for t, ns in self.TITLES.items() if t not in own for n in ns}
        return re.compile("|".join([re.escape(n) for n in sorted(names)] + [r"PPSA(?!%s)\d{5}" % "|".join(x[4:] for x in own)]))

    def page(self, tid):
        """The texts of the rows and values `tid`'s page offers (every switch Kyty has, as on an up-to-date Kyty)."""
        on = lambda needs: needs not in main.FLAG_TITLES or main._canon(tid) in main.FLAG_TITLES[needs]
        out = []
        for name, label, default, desc, opts, needs in self.flags:
            offered = [o for o in opts if on(o[2])]
            if on(needs) and (offered or not opts):
                out.append((name, " | ".join([name, label, default, desc] + [o[1] for o in offered])))
        return out

    def test_catalog_read(self):
        names = [x[0] for x in self.flags]
        self.assertGreater(len(names), 150)
        self.assertEqual(len(names), len(set(names)))
        used = {x[5] for x in self.flags} | {o[2] for x in self.flags for o in x[4]}
        for key in main.FLAG_TITLES:  # every gate is used by a row or a value (no typo)
            self.assertIn(key, used, key)

    def test_no_other_title_on_a_game_page(self):
        for tid in list(self.TITLES) + ["PPSA00001"]:
            bad = self.others(tid)
            for name, text in self.page(tid):
                self.assertIsNone(bad.search(text), "%s's page, %s: %s" % (tid, name, text))

    def test_title_rows_on_their_titles(self):
        rows = lambda tid: {n for n, _ in self.page(tid)}
        for name in ("KYTY_PPSA38500_TEMPORAL", "KYTY_LIVE_RENDER_SCALE", "KYTY_PSSR_BASE", "KYTY_PAD_GLYPHS"):
            for tid in ("PPSA38500", "PPSA01547", "PPSA29660"):
                self.assertIn(name, rows(tid))
            if name != "KYTY_PSSR_BASE":
                self.assertNotIn(name, rows("PPSA07631"))
        # (the base-console PSSR path has a PPSA07631 01.005.002 entry since 2026-12-20; its live render size does not)
        self.assertIn("KYTY_PSSR_BASE", rows("PPSA07631"))
        self.assertIn("KYTY_PSSR_BASE_FREE", rows("PPSA07631"))
        self.assertNotIn("KYTY_PSSR_LIVE", rows("PPSA07631"))
        self.assertNotIn("KYTY_PSSR_BASE", rows("PPSA01342"))
        self.assertIn("KYTY_RENDER_DRS_BOUNDS", rows("PPSA07631"))
        self.assertNotIn("KYTY_RENDER_DRS_BOUNDS", rows("PPSA38500"))
        self.assertIn("KYTY_RENDER_MODE_TABLE", rows("PPSA01342"))
        self.assertIn("KYTY_RENDER_MODE_TABLE", rows("PPSA01317"))
        self.assertIn("KYTY_RENDER_SCALE_CINEMATIC", rows("PPSA01341"))
        self.assertNotIn("KYTY_RENDER_SCALE_CINEMATIC", rows("PPSA01317"))
        self.assertIn("KYTY_RENDER_STEP_TABLE", rows("PPSA03671"))
        self.assertIn("KYTY_RENDER_FIXED_TIER", rows("PPSA21564"))
        self.assertNotIn("KYTY_RENDER_FIXED_TIER", rows("PPSA21567"))  # (01.018: no backend)
        # Window ranges: each title its own; a game with none has no row.
        ranges = lambda tid: [t for n, t in self.page(tid) if n == "KYTY_DMEM_WINMAP_RANGES"]
        self.assertIn("0x1000000000 +192 GiB", ranges("PPSA07631")[0])
        self.assertNotIn("0x8000000000", ranges("PPSA07631")[0])
        self.assertIn("0x8000000000 +256 GiB", ranges("PPSA26344")[0])
        self.assertEqual(ranges("PPSA38500"), [])
        # Generic rows stay on every page.
        for tid in self.TITLES:
            self.assertIn("KYTY_DIRECT_MEMORY_SHRINK_MB", rows(tid))

    def test_values_plain(self):
        """Value labels are values, not a game's default: the page marks the title default itself."""
        for name, label, default, desc, opts, needs in self.flags:
            for value, text, _ in opts:
                self.assertNotIn("default)", text, name)

    def test_image_catalog_texts(self):
        """The image pipeline's rows (bundled imageOptions.json; the Home menu's Graphics tab and the game page show them
        on every game) name no title in their labels, descriptions and reasons."""
        with open(os.path.join(self.src, "imageOptions.json"), encoding="utf-8") as fh:
            cat = json.load(fh)
        bad = self.others("PPSA00001")
        texts = [r.get(k) or "" for r in cat["rows"] for k in ("label", "description")]
        texts += [o.get(k) or "" for r in cat["rows"] for o in r["options"] for k in ("label", "description")]
        texts += [r.get("text") or "" for r in cat["reasons"]] + [w.get("text") or "" for w in cat["when"]]
        for text in texts:
            self.assertIsNone(bad.search(text), text)

    def test_flags_page_texts(self):
        """The flag page's own texts (flags.tsx, comments left out) name no title."""
        import re
        with open(os.path.join(self.src, "flags.tsx"), encoding="utf-8") as fh:
            code = re.sub(r"//[^\n]*", "", fh.read())
        self.assertIsNone(self.others("PPSA00001").search(code))


class RegionTest(unittest.TestCase):
    """Another region's ID gets the title's rows (gaps.md G17); the catalog, the run script and the plugin agree."""

    def test_tables_agree(self):
        import ast
        import re
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "beta", "image-options.json"), encoding="utf-8") as f:
            cat = {t["title"]: t["region_of"] for t in json.load(f)["titles"] if t.get("region_of")}
        with open(os.path.join(here, "..", "..", "tools", "kytyps5-native", "kytyps5-run.sh"), encoding="utf-8") as f:
            m = re.search(r"^REGION_OF = (\{[^}]*\})", f.read(), re.M)
        self.assertIsNotNone(m)
        self.assertEqual(main.TITLE_REGION_OF, cat)
        self.assertEqual(ast.literal_eval(m.group(1)), cat)

    def test_plan_steps(self):
        """The render rows' steps come from Kyty's plan file when it lists them for this backend (G27)."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        d = tmp.name
        saved, main.PLAN_DIR = main.PLAN_DIR, d
        self.addCleanup(setattr, main, "PLAN_DIR", saved)
        self.assertIsNone(main._plan_steps("PPSA07631", "bounds"))  # no plan file
        rows = [{"key": "render_value", "values": [{"value": "scale:100", "label": "x"}, {"value": "scale:75", "label": "x"},
                                                   {"value": "fixed:1440", "label": "x"}, {"value": "fixed:oops", "label": "x"}]},
                {"key": "lowest", "values": [{"value": "1080", "label": "1080p"}, {"value": "720", "label": "720p"}]}]
        with open(os.path.join(d, "PPSA07631.json"), "w", encoding="utf-8") as f:
            json.dump({"schema": "kyty-image-plan", "title": "PPSA07631", "backend": "bounds", "rows": rows}, f)
        self.assertEqual(main._plan_steps("PPSA07631", "bounds"), {"scales": [100, 75], "heights": [1440], "floors": [1080, 720]})
        self.assertIsNone(main._plan_steps("PPSA07631", "table"))  # another backend: Decky's own lists
        self.assertIsNone(main._plan_steps("PPSA00001", "bounds"))  # another title

    def test_plan_stale_and_fallbacks(self):
        """The game page marks a plan older than the menu file as stale and shows its fallbacks (G47)."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        for name in ("PLAN_DIR", "MENU_DIR", "ENV_DIR"):
            d = os.path.join(tmp.name, name)
            os.makedirs(d)
            saved = getattr(main, name)
            setattr(main, name, d)
            self.addCleanup(setattr, main, name, saved)
        tid = "PPSA38500"
        plan = os.path.join(main.PLAN_DIR, tid + ".json")
        with open(plan, "w", encoding="utf-8") as f:
            json.dump({"schema": "kyty-image-plan", "title": tid, "rows": [], "fallbacks": [{"row": "upscaler", "text": "asked a, running b: c"}]}, f)
        self.assertFalse(main._image_plan(tid)["stale"])
        menu = os.path.join(main.MENU_DIR, tid)
        with open(menu, "w", encoding="utf-8") as f:
            f.write("KYTY_UPSCALER=fsr3\n")
        os.utime(plan, (1000, 1000))
        info = main._image_plan(tid)
        self.assertTrue(info["stale"])
        self.assertEqual(info["plan"]["fallbacks"][0]["text"], "asked a, running b: c")
        here = os.path.dirname(os.path.abspath(__file__))
        page = open(os.path.join(here, "..", "src", "imagepipeline.tsx"), encoding="utf-8").read()
        self.assertIn("plan?.fallbacks", page)
        self.assertIn("info.stale", page)

    def test_upscaler_default_without_helper(self):
        """An HLX title default that Kyty's last start could not set up starts with the game's own (G47 G7)."""
        plan = lambda reason: {"rows": [{"key": "upscaler", "options": [{"value": "hlx_fsr4", "ok": not reason, "reason": reason}]}]}
        self.assertEqual(main._upscaler_default({"upscaler": "hlx_fsr4"}, plan("missing:proton")), "game")
        self.assertEqual(main._upscaler_default({"upscaler": "hlx_fsr4"}, plan("")), "hlx_fsr4")
        self.assertEqual(main._upscaler_default({"upscaler": "hlx_fsr4"}, plan("memory:+300")), "hlx_fsr4")
        self.assertEqual(main._upscaler_default({"upscaler": "hlx_fsr4"}), "hlx_fsr4")  # (no plan yet)
        self.assertEqual(main._upscaler_default({"upscaler": "fsr3"}, plan("missing:proton")), "fsr3")
        self.assertEqual(main._upscaler_default({}), "game")

    def test_old_setters_gone(self):
        """The image rows' former setters are gone (G26): set_image_option writes every row."""
        for n in ("set_upscaler", "set_upscale_output", "set_upscaler_sharpness", "set_despeckle", "set_flip_rate"):
            self.assertFalse(hasattr(main.Plugin, n), n)
        here = os.path.dirname(os.path.abspath(__file__))
        api = open(os.path.join(here, "..", "src", "api.ts"), encoding="utf-8").read()
        for n in ("set_upscaler", "set_upscale_output", "set_upscaler_sharpness", "set_despeckle", "set_flip_rate"):
            self.assertNotIn('("%s")' % n, api, n)

    def test_mako_licence_link(self):
        """The MAKO FG licence opens from a button (G25): api.ts's URL is main.py's, both pages use it."""
        here = os.path.dirname(os.path.abspath(__file__))
        src = lambda n: open(os.path.join(here, "..", "src", n), encoding="utf-8").read()
        self.assertIn('export const MAKO_LICENSE_URL = "%s";' % main.MAKO_LICENSE_URL, src("api.ts"))
        for page in ("imagepipeline.tsx", "setup.tsx"):
            self.assertIn("Navigation.NavigateToExternalWeb(", src(page), page)
            self.assertIn("MAKO_LICENSE_URL", src(page), page)

    def test_fallback_labels(self):
        """The run script's UPSCALER_LABEL (KYTY_FALLBACKS, G47) is the catalog's upscaler labels."""
        import ast
        import re
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "beta", "image-options.json"), encoding="utf-8") as f:
            row = [r for r in json.load(f)["rows"] if r["key"] == "upscaler"][0]
        with open(os.path.join(here, "..", "..", "tools", "kytyps5-native", "kytyps5-run.sh"), encoding="utf-8") as f:
            m = re.search(r"^UPSCALER_LABEL = (\{[^}]*\})", f.read(), re.M)
        self.assertIsNotNone(m)
        self.assertEqual(ast.literal_eval(m.group(1)), {o["value"]: o["label"] for o in row["options"]})

    def test_env_file_row_keys(self):
        """The run script's IMAGE_ROW_KEYS (KYTY_ENV_FILE_KEYS, G21) are the catalog's menu keys."""
        import ast
        import re
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "beta", "image-options.json"), encoding="utf-8") as f:
            cat = {r["menu_key"] for r in json.load(f)["rows"] if r.get("menu_key")}
        with open(os.path.join(here, "..", "..", "tools", "kytyps5-native", "kytyps5-run.sh"), encoding="utf-8") as f:
            m = re.search(r"^IMAGE_ROW_KEYS = (\([^)]*\))", f.read(), re.M)
        self.assertIsNotNone(m)
        self.assertEqual(set(ast.literal_eval(m.group(1))), cat)

    def test_preset_heights(self):
        """The run script's render preset heights (G39) are the catalog's."""
        import ast
        import re
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "beta", "image-options.json"), encoding="utf-8") as f:
            cat = {p["preset"]: p["height"] for p in json.load(f)["preset_heights"]}
        with open(os.path.join(here, "..", "..", "tools", "kytyps5-native", "kytyps5-run.sh"), encoding="utf-8") as f:
            m = re.search(r"^PRESET_HEIGHTS = (\{[^}]*\})", f.read(), re.M)
        self.assertIsNotNone(m)
        self.assertEqual(ast.literal_eval(m.group(1)), cat)

    def test_profiles_list_the_regions(self):
        """A profile shipped for a title lists its regions' IDs (PPSA38500): those are in the table."""
        here = os.path.dirname(os.path.abspath(__file__))
        d = os.path.join(here, "..", "..", "beta", "title-profiles")
        for name in os.listdir(d):
            if not name.endswith(".json"):
                continue
            with open(os.path.join(d, name), encoding="utf-8") as f:
                prof = json.load(f)
            g = prof.get("game") if isinstance(prof, dict) and prof.get("schema") == "kyty-upscaler-profile" else None
            for rid in (g or {}).get("title_ids") or []:
                if rid != g["title_id"]:
                    self.assertEqual(main.TITLE_REGION_OF.get(rid), g["title_id"], name)
            # The IDs it was not checked on (gaps.md G18, G29) are its own: the run script marks those starts untested.
            for rid in (g or {}).get("untested_title_ids") or []:
                self.assertIn(rid, [g["title_id"]] + list(g.get("title_ids") or []), name)

    def test_rows_of_a_regional_copy(self):
        self.assertEqual(main._render_resolution("PPSA01342", "01.007.000", {}, {}, {})["rr_backend"], "mode")
        self.assertEqual(main._render_resolution("PPSA01342", "01.007.000", {}, {}, {})["title_key"], "PPSA01341")
        self.assertEqual(main._render_resolution("PPSA01547", "01.002.001", {"env": {"KYTY_LIVE_RENDER_SCALE": "menu"}}, {}, {})["rr_backend"], "live")
        self.assertEqual(main._render_resolution("PPSA29660", "01.002.001", {}, {}, {})["title_key"], "PPSA38500")
        self.assertEqual(main._render_resolution("PPSA01342", "01.004.000", {}, {}, {})["rr_backend"], "")
        self.assertTrue(main._gfx_path("PPSA01547")[0].endswith("PPSA38500.graphics.json"))


class ImagePipelineTest(unittest.TestCase):
    def catalog(self):
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "..", "beta", "image-options.json"), encoding="utf-8") as f:
            return json.load(f)

    def test_bundled_copy(self):
        """The plugin bundles src/imageOptions.json: the catalog's copy (gen_image_options.py writes it)."""
        here = os.path.dirname(os.path.abspath(__file__))
        with open(os.path.join(here, "..", "src", "imageOptions.json"), encoding="utf-8") as f:
            self.assertEqual(json.load(f), self.catalog())

    def test_keys_match_catalog(self):
        """Every catalog row with options writes a key the backend takes, with exactly the catalog's values."""
        for row in self.catalog()["rows"]:
            self.assertIn(row["menu_key"], main.IMAGE_KEYS, row["key"])
            if row["options"] and main.IMAGE_KEYS[row["menu_key"]] is not None:  # (None: its own setter)
                self.assertEqual(tuple(o["value"] for o in row["options"]), main.IMAGE_KEYS[row["menu_key"]], row["key"])

    def test_sharpen_start(self):
        """As ImagePipeline::StartSharpen (tests/ImagePipelineTests.cpp), with the PPSA38500 menu file of 2026-12-18."""
        menu = {"KYTY_UPSCALER": "game", "KYTY_FRAMEGEN": "off", "KYTY_FLIP_RATE": "0", "KYTY_UPSCALE_PRESET": "quality",
               "KYTY_HLX_BACKEND": "d3d12", "KYTY_RENDER_RESOLUTION": "scale:50", "KYTY_POSTFX_SHARPEN": "50"}
        self.assertEqual(main._sharpen_start(menu), "5")
        self.assertEqual(main._sharpen_start({"KYTY_UPSCALER": "fsr3", "KYTY_UPSCALER_SHARPNESS": "0.3", "KYTY_POSTFX_SHARPEN": "80"}), "3")
        self.assertEqual(main._sharpen_start({"KYTY_UPSCALER": "game", "KYTY_UPSCALER_SHARPNESS": "0.3", "KYTY_POSTFX_SHARPEN": "80"}), "8")
        self.assertEqual(main._sharpen_start({"KYTY_UPSCALER_SHARPNESS": "off"}), "off")
        self.assertEqual(main._sharpen_start({"KYTY_SHARPEN": "2", "KYTY_POSTFX_SHARPEN": "90"}), "2")
        self.assertEqual(main._sharpen_start({}), "game")

    def test_plan_file(self):
        tid = "PPSA38500"
        os.makedirs(main.PLAN_DIR, exist_ok=True)
        path = os.path.join(main.PLAN_DIR, tid + ".json")
        try:
            self.assertIsNone(main._image_plan(tid)["plan"])
            with open(path, "w", encoding="utf-8") as f:
                json.dump({"schema": "kyty-image-plan", "version": 1, "title": tid, "rows": []}, f)
            self.assertEqual(main._image_plan(tid)["plan"]["title"], tid)
            with open(path, "w", encoding="utf-8") as f:
                json.dump({"schema": "kyty-image-plan", "title": "PPSA00000"}, f)
            self.assertIsNone(main._image_plan(tid)["plan"])  # another game's
        finally:
            if os.path.exists(path):
                os.remove(path)

    def test_set_image_option(self):
        tid = "PPSA38500"
        main._title_ok, ok = (lambda t: True), main._title_ok
        main._ids, ids = (lambda: (os.getuid(), os.getgid())), main._ids
        try:
            run = asyncio.run
            p = main.Plugin()
            self.assertTrue(run(p.set_image_option(tid, "KYTY_SHARPEN", "7"))["ok"])
            self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, tid)).get("KYTY_SHARPEN"), "7")
            self.assertFalse(run(p.set_image_option(tid, "KYTY_SHARPEN", "11"))["ok"])
            self.assertFalse(run(p.set_image_option(tid, "KYTY_RENDER_RESOLUTION", "game"))["ok"])
            self.assertFalse(run(p.set_image_option(tid, "KYTY_NATIVE_RT", "0"))["ok"])
            self.assertTrue(run(p.set_image_option(tid, "KYTY_SHARPEN", "default"))["ok"])
            self.assertIsNone(main._keys_read(os.path.join(main.MENU_DIR, tid)).get("KYTY_SHARPEN"))
            # Output 4K is a 2160 line (over a title default's output, G41); "default" removes the line
            self.assertTrue(run(p.set_image_option(tid, "KYTY_UPSCALE_OUTPUT", ""))["ok"])
            self.assertEqual(main._keys_read(os.path.join(main.MENU_DIR, tid)).get("KYTY_UPSCALE_OUTPUT"), "2160")
            self.assertTrue(run(p.set_image_option(tid, "KYTY_UPSCALE_OUTPUT", "default"))["ok"])
            self.assertIsNone(main._keys_read(os.path.join(main.MENU_DIR, tid)).get("KYTY_UPSCALE_OUTPUT"))
        finally:
            main._title_ok = ok
            main._ids = ids


if __name__ == "__main__":
    unittest.main()


class ReleaseTag(unittest.TestCase):
    def test_release_tags(self):
        for tag in ("KytyPS5-Native-2026-12-06-3c09c3f", "nightly-2026-12-09-abc1234"):
            self.assertTrue(main._release_tag(tag), tag)
        for tag in ("trophies-526b73d98", "trophies-flags-wip", "KytyPS5-Native-", "", "local"):
            self.assertFalse(main._release_tag(tag), tag)


class KytyBuild(unittest.TestCase):
    def test_label(self):
        d = tempfile.mkdtemp(dir=TMP)
        p = os.path.join(d, "kyty_emulator")
        for data, want in ((b"\x00" * (5 << 20) + b"Source build fee2c8b-dirty\x00rest", ("fee2c8b", True, "")),
                           (b"xx\x00Official build KytyPS5-Native-2026-12-06-3c09c3f\x00", ("", False, "KytyPS5-Native-2026-12-06-3c09c3f")),
                           (b"Fork build someone/repo abc1234\x00", ("abc1234", False, "")),
                           (b"no label here", None)):
            with open(p, "wb") as f:
                f.write(data)
            os.utime(p, ns=(len(data) * 1000, len(data) * 1000))  # a new key for the cache
            b = main._kyty_build(p)
            self.assertEqual(b and (b["hash"], b["dirty"], b["tag"]), want, data[-60:])
        self.assertIsNone(main._kyty_build(os.path.join(d, "missing")))


class DumpFormat(unittest.TestCase):
    def test_formats(self):
        d = tempfile.mkdtemp(dir=TMP)
        self.assertEqual(main._dump_format(d), "folder")
        for tail, want in ((b"\x61\xbf\x3a\x01\x16\x9f\x52\xd6", "zar"), (b"KYL4\x16\x9f\x52\xd6", "kyl4"),
                           (b"ABCD\x16\x9f\x52\xd6", "zar?"), (b"\x61\xbf\x3a\x01xxxx", "zar?"), (b"\x16", "zar?")):
            p = os.path.join(d, "G.zar")
            with open(p, "wb") as f:
                f.write(b"data" * 10 + tail if len(tail) == 8 else tail)
            self.assertEqual(main._dump_format(p), want, tail)
        self.assertEqual(main._dump_format(os.path.join(d, "missing.zar")), "zar?")


class ParamFacts(unittest.TestCase):
    def test_facts(self):
        param = {
            "contentId": "EP1004-PPSA38500_00-TITLEID000000000",
            "localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": "X"}, "fr-FR": {"titleName": "X"}},
            "ageLevel": {"default": 21, "US": 17},
            "pubtools": {"creationDate": "2026-11-14 03:57:48"},
            "requiredSystemSoftwareVersion": "0x0950000000000000",
        }
        self.assertEqual(
            main._param_facts(param),
            {"content_id": "EP1004-PPSA38500_00-TITLEID000000000", "languages": 2, "age": "21", "created": "2026-11-14", "system": "9.50"},
        )

    def test_missing_or_odd(self):
        self.assertEqual(main._param_facts({}), {"content_id": "", "languages": 0, "age": "", "created": "", "system": ""})
        odd = {"localizedParameters": "x", "ageLevel": [], "pubtools": None, "requiredSystemSoftwareVersion": "12"}
        self.assertEqual(main._param_facts(odd)["system"], "")
        self.assertEqual(main._param_facts({"requiredSystemSoftwareVersion": "0x1200000000000000"})["system"], "12.00")


class ThisPc(unittest.TestCase):
    """The checklist read from a fake /sys and /proc; set-up and undo with the system calls stubbed."""

    def setUp(self):
        self.root = tempfile.mkdtemp(dir=TMP)
        self.saved = {k: getattr(main, k) for k in (
            "SYSFS", "PROC", "SYSCTL_CONF", "ZSWAP_CONF", "_run", "_kernel_status", "_in_group", "_helper_files",
            "_load", "_save", "_pc_helper", "_game_running", "_read")}
        sysfs, proc = os.path.join(self.root, "sys"), os.path.join(self.root, "proc")
        def put(p, v):
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as f:
                f.write(v)
        self.put = put
        dev = os.path.join(sysfs, "class/drm/card0/device")
        put(os.path.join(dev, "vendor"), "0x1002\n")
        put(os.path.join(dev, "device"), "0x13fe\n")
        put(os.path.join(dev, "mem_info_vram_total"), str(512 << 20))
        put(os.path.join(sysfs, "class/kfd/kfd/topology/nodes/1/properties"), "simd_count 80\nsimd_per_cu 2\n")
        put(os.path.join(sysfs, "module/zswap/parameters/enabled"), "Y\n")
        put(os.path.join(sysfs, "module/zswap/parameters/shrinker_enabled"), "Y\n")
        put(os.path.join(sysfs, "module/amdgpu/parameters/bc250_prt_remainder"), "Y\n")
        put(os.path.join(proc, "sys/vm/max_map_count"), "65530\n")
        put(os.path.join(proc, "sys/kernel/osrelease"), "7.4.0-1-cachyos-bc250\n")
        main.SYSFS, main.PROC = sysfs, proc
        main.SYSCTL_CONF = os.path.join(self.root, "sysctl.conf")
        main.ZSWAP_CONF = os.path.join(self.root, "zswap.conf")
        self.calls = []
        main._run = lambda *cmd: (self.calls.append(cmd), (0 if cmd[0] in ("usermod", "gpasswd", "sysctl") else 1, ""))[1]
        self.kernel = {"all_ok": True, "reboot": False, "method": "grub", "ours": False}
        main._kernel_status = lambda: self.kernel
        self.member = False
        main._in_group = lambda user, group: self.member
        main._helper_files = lambda: ""
        self.settings = {}
        main._load = lambda: dict(self.settings)
        main._save = lambda s: self.settings.update(s) or [self.settings.pop(k) for k in set(self.settings) - set(s)]
        main._game_running = lambda: False
        read = self.saved["_read"]
        main._read = lambda p: "boot-1" if p == "/proc/sys/kernel/random/boot_id" else read(p)

    def tearDown(self):
        for k, v in self.saved.items():
            setattr(main, k, v)

    def states(self):
        return {c["key"]: (c["state"], c["fix"]) for c in main._pc_checks()}

    def test_checks(self):
        s = self.states()
        self.assertEqual(s["gpu"], ("ok", ""))
        self.assertEqual(s["vram"], ("ok", ""))
        self.assertEqual(s["cus"], ("ok", ""))
        self.assertEqual(s["governor"], ("warn", "hand"))
        self.assertEqual(s["kernel"], ("ok", ""))
        self.assertEqual(s["zswap"], ("warn", "auto"))
        self.assertEqual(s["max_map_count"], ("warn", "auto"))
        self.assertEqual(s["render"], ("fail", "auto"))
        self.assertEqual(s["helper"], ("warn", "hand"))  # no copy of the helper with this Kyty

    def test_setup_and_undo_only_own(self):
        p = main.Plugin()
        r = asyncio.run(p.pc_setup())
        self.assertTrue(r["ok"], r["log"])
        self.assertEqual(self.settings["pc_changes"], ["max_map_count", "render", "zswap"])
        self.assertEqual(self.settings["pc_group_boot"], "boot-1")
        self.assertTrue(os.path.exists(main.SYSCTL_CONF) and os.path.exists(main.ZSWAP_CONF))
        self.assertIn(("usermod", "-aG", "render", main.USER), self.calls)
        self.assertTrue(asyncio.run(p.get_pc())["reboot"])  # the group applies to new logins
        r = asyncio.run(p.pc_undo())
        self.assertTrue(r["ok"], r["log"])
        self.assertFalse(os.path.exists(main.SYSCTL_CONF) or os.path.exists(main.ZSWAP_CONF))
        self.assertIn(("gpasswd", "-d", main.USER, "render"), self.calls)
        self.assertEqual(self.settings["pc_changes"], [])

    def test_zswap_file_of_the_appimage_is_kept(self):
        self.put(main.ZSWAP_CONF, "w x - - - - N\n")
        self.member = True
        asyncio.run(main.Plugin().pc_setup())
        self.assertNotIn("zswap", self.settings["pc_changes"])


class Controllers(unittest.TestCase):
    """Controller profiles: only the plugin's keys change, every other line stays, nothing while a game runs."""

    def setUp(self):
        self.saved = (main.PAD_DIR, main._ids, main._game_running)
        main.PAD_DIR = tempfile.mkdtemp(dir=TMP)
        main._ids = lambda: (os.getuid(), os.getgid())
        self.running = False
        main._game_running = lambda: self.running

    def tearDown(self):
        main.PAD_DIR, main._ids, main._game_running = self.saved

    def test_keeps_other_lines(self):
        path = os.path.join(main.PAD_DIR, "steam")
        with open(path, "w") as f:
            f.write("# KytyPS5-Native controller profile for Steam Controllers\nvibration=30\nmap.LeftPaddle1=L2\n"
                    "PPSA07631.map.LeftTrigger=L2@128\nsomething_new=5\n")
        p = main.Plugin()
        self.assertTrue(asyncio.run(p.set_controller("steam", "vibration", "50"))["ok"])
        self.assertTrue(asyncio.run(p.set_controller("steam", "grip_speaker", "1"))["ok"])
        with open(path) as f:
            lines = f.read().splitlines()
        self.assertEqual(lines, ["# KytyPS5-Native controller profile for Steam Controllers", "map.LeftPaddle1=L2",
                                 "PPSA07631.map.LeftTrigger=L2@128", "something_new=5", "vibration=50", "grip_speaker=1"])
        r = asyncio.run(p.get_controllers())
        steam = next(x for x in r["profiles"] if x["kind"] == "steam")
        self.assertEqual((steam["values"], steam["mappings"]), ({"vibration": "50", "grip_speaker": "1"}, 2))
        self.assertTrue(asyncio.run(p.set_controller("steam", "vibration", None))["ok"])
        with open(path) as f:
            self.assertNotIn("vibration=50", f.read())

    def test_refused(self):
        p = main.Plugin()
        for kind, key, value in (("steam", "vibration", "101"), ("dualsense", "speaker_volume", "201"),
                                 ("steam", "grip_speaker", "2"), ("../x", "vibration", "5"), ("steam", "map.A", "B"),
                                 ("usb-12-34", "vibration", "5")):
            self.assertFalse(asyncio.run(p.set_controller(kind, key, value))["ok"], (kind, key, value))
        self.assertTrue(asyncio.run(p.set_controller("usb-045e-028e", "vibration", "40"))["ok"])
        self.assertIn("usb-045e-028e", [x["kind"] for x in asyncio.run(p.get_controllers())["profiles"]])
        self.running = True
        self.assertFalse(asyncio.run(p.set_controller("dualsense", "speaker_volume", "150"))["ok"])
        self.assertFalse(os.path.exists(os.path.join(main.PAD_DIR, "dualsense")))

    def test_game_mappings(self):
        path = os.path.join(main.PAD_DIR, "steam")
        with open(path, "w") as f:
            f.write("# header\nvibration=30\nmap.LeftPaddle1=Cross\nPPSA07631.map.LeftTrigger=L2@128\n"
                    "PPSA00002.map.South=Circle\n")
        td = main._title_defaults
        main._title_defaults = lambda tid: {"controllers": {"steam": {"LeftPaddle1": "L2", "Bogus": "X"}}}
        self.addCleanup(setattr, main, "_title_defaults", td)
        p = main.Plugin()
        steam = asyncio.run(p.get_game_controllers("PPSA07631"))["profiles"][0]
        self.assertEqual((steam["kind"], steam["game"], steam["every"], steam["shipped"], steam["values"]),
                         ("steam", {"LeftTrigger": "L2@128"}, {"LeftPaddle1": "Cross"}, {"LeftPaddle1": "L2"},
                          {"vibration": "30"}))
        self.assertTrue(asyncio.run(p.set_game_mapping("PPSA07631", "steam", "LeftPaddle1", "Disabled"))["ok"])
        self.assertTrue(asyncio.run(p.set_game_mapping("PPSA07631", "steam", "RightTrigger", "R2@64"))["ok"])
        for bad in (("PPSA07631", "steam", "Bogus", "L2"), ("PPSA07631", "steam", "South", "L2@256"),
                    ("PPSA07631", "steam", "South", "rm -rf"), ("../x", "steam", "South", "L2"),
                    ("PPSA07631", "steam", None, "L2")):
            self.assertFalse(asyncio.run(p.set_game_mapping(*bad))["ok"], bad)
        with open(path) as f:
            text = f.read()
        self.assertIn("PPSA07631.map.LeftPaddle1=Disabled", text)
        self.assertIn("PPSA00002.map.South=Circle", text)  # another game's line stays
        self.assertTrue(asyncio.run(p.set_game_mapping("PPSA07631", "steam", None, None))["ok"])  # reset
        with open(path) as f:
            self.assertEqual(f.read(), "# header\nvibration=30\nmap.LeftPaddle1=Cross\nPPSA00002.map.South=Circle\n")
        # All games: "map.<source>=", its own reset leaves the game lines alone.
        self.assertTrue(asyncio.run(p.set_game_mapping("", "steam", "South", "Cross"))["ok"])
        self.assertTrue(asyncio.run(p.set_game_mapping("", "steam", None, None))["ok"])
        with open(path) as f:
            self.assertEqual(f.read(), "# header\nvibration=30\nPPSA00002.map.South=Circle\n")
        self.assertFalse(asyncio.run(p.get_game_controllers("PPSA07631"))["game_strengths"])
        self.running = True
        self.assertFalse(asyncio.run(p.set_game_mapping("PPSA07631", "steam", "South", "L2"))["ok"])

    def test_game_strengths(self):
        path = os.path.join(main.PAD_DIR, "dualsense")
        with open(path, "w") as f:
            f.write("vibration=50\nPPSA00002.vibration=10\nPPSA07631.map.South=Circle\n")
        emu = os.path.join(main.PAD_DIR, "kyty_emulator")
        with open(emu, "wb") as f:
            f.write(b"\0" * 100 + b"old build\0")
        saved = main._emulator
        main._emulator = lambda: emu
        self.addCleanup(setattr, main, "_emulator", saved)
        p = main.Plugin()
        r = asyncio.run(p.get_game_controllers("PPSA07631"))
        self.assertFalse(r["game_strengths"])
        self.assertFalse(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "vibration", "30"))["ok"])  # old Kyty
        with open(emu, "ab") as f:
            f.write(b"pad: %s: " + main.PAD_GAME_STRENGTHS + b" %s: %d line(s)\n\0")
        os.utime(emu, ns=(1, 2))  # another size and time: read again
        r = asyncio.run(p.get_game_controllers("PPSA07631"))
        self.assertTrue(r["game_strengths"])
        self.assertTrue(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "vibration", "30"))["ok"])
        self.assertTrue(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "trigger_effects", "0"))["ok"])
        self.assertFalse(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "speaker_volume", "201"))["ok"])
        self.assertFalse(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "map.South", "1"))["ok"])
        ds = next(x for x in asyncio.run(p.get_game_controllers("PPSA07631"))["profiles"] if x["kind"] == "dualsense")
        self.assertEqual((ds["values"], ds["game_values"], ds["game"]),
                         ({"vibration": "50"}, {"vibration": "30", "trigger_effects": "0"}, {"South": "Circle"}))
        self.assertTrue(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "vibration", None))["ok"])
        with open(path) as f:
            self.assertEqual(f.read(), "vibration=50\nPPSA00002.vibration=10\nPPSA07631.map.South=Circle\n"
                                       "PPSA07631.trigger_effects=0\n")
        self.running = True
        self.assertFalse(asyncio.run(p.set_game_strength("PPSA07631", "dualsense", "vibration", "5"))["ok"])
