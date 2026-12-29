"""main-core-env.py: the launcher's settings in the main core's names (no game, no core started)."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
BETA = HERE.parent
spec = importlib.util.spec_from_file_location("main_core_env", HERE / "main-core-env.py")
core = importlib.util.module_from_spec(spec)
spec.loader.exec_module(core)

GTA = {"KYTY_UPSCALER": "hlx_dlss_e", "KYTY_UPSCALE_PRESET": "performance", "KYTY_FRAMEGEN": "fsr3", "KYTY_FLIP_RATE": "1",
       "KYTY_NATIVE_PSSR": "hlx-hdr", "KYTY_GTA_PSSR_BASE": "hlx-hdr", "KYTY_PSSR_LIVE": "1", "KYTY_PSSR_FRAMEGEN": "1",
       "KYTY_FRAMEGEN_LIVE": "1", "KYTY_FRAMEGEN_LIVE_LINES": "1440"}


class MainCoreEnvTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.menu = self.root / "menu"
        self.menu.mkdir()
        self.json = self.root / "game.json.menu.json"
        self.addCleanup(self.tmp.cleanup)

    def run_step(self, env, title="PPSA01547", version="01.003.001", pssr=True, dry_run=False, hdr=False):
        self.err = io.StringIO()
        with contextlib.redirect_stderr(self.err):
            out = core.translate(dict(env), title, version, pssr, str(BETA / "title-profiles"), str(BETA / "title-defaults"),
                                 str(self.menu), str(self.json), dry_run, hdr)
        merged = {k: v for k, v in env.items()} | out
        return {k: v for k, v in merged.items() if v is not None}

    def lines(self, title, text):
        (self.menu / title).write_text(text)

    def test_regions_are_the_catalogs(self):
        catalog = json.loads((BETA / "image-options.json").read_text())
        found = {}
        def walk(x):
            if isinstance(x, dict):
                if "region_of" in x:
                    found[x["title"]] = x["region_of"]
                x = list(x.values())
            if isinstance(x, list):
                for v in x:
                    walk(v)
        walk(catalog)
        self.assertEqual(core.REGION_OF, found)

    def test_gta_route_in_the_cores_names(self):
        profile = self.root / "PPSA01547-01.003.001-c6ffaa504ac5.tested.json"
        profile.write_text((HERE / "taa-core/title-profiles/PPSA01547-01.003.001-c6ffaa504ac5.json").read_text())
        got = self.run_step(GTA | {"KYTY_UPSCALER_PROFILE": str(profile)})
        self.assertEqual((got["KYTY_PSSR_BASE"], got["KYTY_NATIVE_PSSR"], got["KYTY_LIVE_RENDER_SCALE"]), ("1", "hlx-hdr", "menu"))
        self.assertEqual(got["KYTY_FRAMEGEN_WORKING_HEIGHT"], "1440")
        for gone in ("KYTY_GTA_PSSR_BASE", "KYTY_PSSR_FRAMEGEN", "KYTY_FRAMEGEN_LIVE", "KYTY_FRAMEGEN_LIVE_LINES"):
            self.assertNotIn(gone, got)
        used = json.loads(Path(got["KYTY_UPSCALER_PROFILE"]).read_text())
        self.assertIn("PPSA01547", used["game"]["title_ids"])
        self.assertTrue(used["runtime"]["pssr"]["scene_pass"]["shader_hash"])
        self.assertEqual(Path(got["KYTY_RENDER_PRESET_PATCH"]).name, "PPSA38500-01.003.001-render-performance.json")
        self.assertEqual(Path(got["KYTY_MENU_SETTINGS"]).name, "PPSA01547")
        self.assertEqual(got["KYTY_LAUNCHER_MENU"], str(self.json))

    def test_yotei_and_wolverine_route(self):
        for title, version in (("PPSA26344", "02.002.000"), ("PPSA03671", "01.001.005")):
            env = {"KYTY_UPSCALER": "hlx_fsr4", "KYTY_PSSR_UNLOCK": "1", "KYTY_NATIVE_PSSR": "hlx-hdr", "KYTY_FRAMEGEN": "fsr3",
                   "KYTY_FRAMEGEN_BACKEND": "native-motion", "KYTY_RENDER_RESOLUTION": "fixed:1440", "KYTY_RENDER_PRESET_PATCH": "/live.json"}
            got = self.run_step(env, title, version)
            self.assertEqual((got["KYTY_PSSR_BASE"], got["KYTY_FRAMEGEN"]), ("1", "native_motion"), title)
            self.assertNotIn("KYTY_FRAMEGEN_BACKEND", got)
            self.assertNotIn("KYTY_LIVE_RENDER_SCALE", got)
            self.assertEqual((got["KYTY_RENDER_RESOLUTION"], got["KYTY_RENDER_PRESET_PATCH"]), ("fixed:1440", "/live.json"))

    def test_unknown_version_keeps_the_games_inputs(self):
        got = self.run_step(GTA, version="09.000.000")
        self.assertNotIn("KYTY_PSSR_BASE", got)
        self.assertNotIn("KYTY_NATIVE_PSSR", got)
        self.assertIn("no PSSR route file", self.err.getvalue())

    def test_frame_generators(self):
        for asked, wanted in (({"KYTY_FRAMEGEN": "lsfg"}, "fsr3"), ({"KYTY_FRAMEGEN": "mako_dynamic"}, "mako_dynamic"),
                              ({"KYTY_FRAMEGEN": "off"}, "off"), ({"KYTY_FRAMEGEN": "off", "KYTY_FRAMEGEN_BACKEND": "native-motion"}, "off"),
                              ({"KYTY_FRAMEGEN": "native_motion"}, "native_motion")):
            self.assertEqual(self.run_step(GTA | asked)["KYTY_FRAMEGEN"], wanted)
        got = self.run_step(GTA | {"KYTY_FRAMEGEN": "mako", "KYTY_MAKO_FG_VARIANT": "program"})
        self.assertEqual((got["KYTY_FRAMEGEN"], got["KYTY_MAKO_FG_VARIANT"]), ("mako", "flow"))

    def test_native_motion_is_for_sdr(self):
        native = GTA | {"KYTY_FRAMEGEN_BACKEND": "native-motion"}
        self.assertEqual(self.run_step(native)["KYTY_FRAMEGEN"], "native_motion")
        self.assertEqual(self.run_step(native, hdr=True)["KYTY_FRAMEGEN"], "fsr3")
        self.assertIn("SDR", self.err.getvalue())
        self.assertEqual(self.run_step(native | {"KYTY_FRAMEGEN": "off"}, hdr=True)["KYTY_FRAMEGEN"], "off")

    def test_render_plan_is_for_helixsr(self):
        profile = self.root / "PPSA01547-01.003.001-c6ffaa504ac5.tested.json"
        profile.write_text((HERE / "taa-core/title-profiles/PPSA01547-01.003.001-c6ffaa504ac5.json").read_text())
        got = self.run_step(GTA | {"KYTY_UPSCALER": "game", "KYTY_UPSCALER_PROFILE": str(profile)}, pssr=False)
        self.assertNotIn("KYTY_RENDER_PRESET_PATCH", got)

    def test_menu_lines_apply(self):
        self.lines("PPSA01547", "KYTY_UPSCALE_PRESET=quality\nKYTY_UPSCALE_OUTPUT=1440\nKYTY_SHARPEN=5\nKYTY_POSTFX_GAMMA=3\nKYTY_EVIL=1\nKYTY_PAD_GLYPHS=$(id)\n")
        got = self.run_step(GTA)
        self.assertEqual((got["KYTY_UPSCALE_PRESET"], got["KYTY_UPSCALE_OUTPUT"], got["KYTY_SHARPEN"], got["KYTY_POSTFX_GAMMA"]),
                         ("quality", "1440", "5", "3"))
        self.assertNotIn("KYTY_EVIL", got)
        self.assertNotIn("KYTY_PAD_GLYPHS", got)

    def test_newer_launcher_choice_wins(self):
        self.run_step(GTA)
        self.lines("PPSA01547", "KYTY_UPSCALE_PRESET=quality\nKYTY_SHARPEN=5\n")
        self.assertEqual(self.run_step(GTA)["KYTY_UPSCALE_PRESET"], "quality")
        changed = GTA | {"KYTY_UPSCALE_PRESET": "balanced"}
        self.assertEqual(self.run_step(changed)["KYTY_UPSCALE_PRESET"], "balanced")
        self.assertEqual((self.menu / "PPSA01547").read_text(), "KYTY_SHARPEN=5\n")
        self.assertEqual(self.run_step(changed)["KYTY_UPSCALE_PRESET"], "balanced")

    def test_upscaler_and_framegen_are_the_launchers(self):
        self.lines("PPSA01547", "KYTY_UPSCALER=hlx_fsr4\nKYTY_FRAMEGEN=off\n")
        got = self.run_step(GTA)
        self.assertEqual((got["KYTY_UPSCALER"], got["KYTY_FRAMEGEN"]), ("hlx_dlss_e", "fsr3"))
        self.lines("PPSA01547", "KYTY_UPSCALER=fsr3\n")
        self.assertEqual(self.run_step(GTA)["KYTY_UPSCALER"], "hlx_dlss_e")
        self.json.write_text('{"upscaler":"fsr3"}')
        self.assertEqual(self.run_step(GTA)["KYTY_UPSCALER"], "fsr3")

    def test_standard_source(self):
        self.lines("PPSA01547", "KYTY_IMAGE_SOURCE=standard\n")
        got = self.run_step(GTA)
        self.assertNotIn("KYTY_PSSR_BASE", got)
        self.assertNotIn("KYTY_NATIVE_PSSR", got)

    def test_dry_run_writes_nothing(self):
        self.lines("PPSA01547", "KYTY_UPSCALE_PRESET=quality\n")
        self.run_step(GTA, dry_run=True)
        self.assertEqual(sorted(p.name for p in self.menu.iterdir()), ["PPSA01547"])

    def test_qssr_route_and_render_plan(self):
        profile = self.root / "PPSA01547-01.003.001-c6ffaa504ac5.tested.json"
        profile.write_text((HERE / "taa-core/title-profiles/PPSA01547-01.003.001-c6ffaa504ac5.json").read_text())
        got = self.run_step(GTA | {"KYTY_UPSCALER": "qssr", "KYTY_UPSCALER_PROFILE": str(profile)})
        self.assertEqual((got["KYTY_UPSCALER"], got["KYTY_PSSR_BASE"], got["KYTY_NATIVE_PSSR"], got["KYTY_IMAGE_SOURCE"]),
                         ("qssr", "1", "hlx-hdr", "pssr"))
        self.assertEqual(Path(got["KYTY_RENDER_PRESET_PATCH"]).name, "PPSA38500-01.003.001-render-performance.json")


if __name__ == "__main__":
    unittest.main()
