"""The packaged selector forwards the PPSA38500 live render / Helix image A/B switches only when set and valid (dry run)."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


INPLACE = "KYTY_GTA_LIVE_INPLACE"
PROBE = "KYTY_GTA_IMAGE_PROBE"
TRANSFER = "KYTY_HLX_COLOR_TRANSFER"
PSSR = "KYTY_NATIVE_PSSR"
TEMPORAL = "KYTY_GTA_TEMPORAL"
NAMES = {INPLACE, PROBE, TRANSFER, PSSR, TEMPORAL}


class HelixImageSelectorTest(unittest.TestCase):
    def select(self, options, **route):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = shutil.copy(Path(__file__).with_name("selector-relocated.sh"), root)
            (root / "emulator").mkdir()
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

    def test_unset_stays_unset(self):
        self.assertEqual(self.select({}), {})

    def test_explicit_values_forwarded(self):
        on = {INPLACE: "1", PROBE: "1", TEMPORAL: "1", TRANSFER: "srgb"}
        self.assertEqual(self.select(on), on)
        off = {INPLACE: "0", PROBE: "0"}
        self.assertEqual(self.select(off), off)

    def test_malformed_dropped(self):
        for bad in ["2", "yes", "1 ", "", "01", "$(id)", "1\nKYTY_VRR=1"]:
            with self.subTest(bad=bad):
                self.assertEqual(self.select({INPLACE: bad, PROBE: bad, TEMPORAL: bad}), {})
        for bad in ["SRGB", "pq", "linear", "srgb ", "1", "$(id)"]:
            with self.subTest(transfer=bad):
                self.assertEqual(self.select({TRANSFER: bad}), {})

    def test_native_pssr(self):
        for value in ["probe", "linear", "hlx-hdr"]:
            with self.subTest(value=value):
                self.assertEqual(self.select({PSSR: value}), {PSSR: value})
        for bad in ["hlx", "1", "on", "Probe", "linear ", "", "$(id)", "probe\nKYTY_VRR=1"]:
            with self.subTest(bad=bad):
                self.assertEqual(self.select({PSSR: bad}), {})

    def select_gta(self, options, cpus=None, profile_name="PPSA38500-01.002.001-f32c890c6adf.tested.json", files=(),
                   title="PPSA38500", without=()):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in files:
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).touch()
            script = shutil.copy(Path(__file__).with_name("selector-relocated.sh"), root)
            (root / "emulator").mkdir()
            for name in ("kyty_emulator_gta_vi", "kyty_emulator_native", "kyty_emulator_taa"):
                binary = root / "emulator" / name
                binary.write_text("#!/bin/sh\nexit 0\n")
                binary.chmod(0o700)
            (root / "tools/upscaler-scan").mkdir(parents=True)
            profile = root / profile_name
            profile.write_text('{"capabilities":{"upscaler":{"state":"available"},"frame_generation":{"state":"available"}},"runtime":{"adapter":"taa_static_v1"}}')
            (root / "tools/upscaler-scan/kyty-upscaler-scan").write_text(f'import sys\nprint("{profile}")\n')
            (root / "prepare-runtime.py").write_text(
                f'import sys\n'
                f'if "--title" in sys.argv: print("{title}")\n'
                f'elif "--zswap-policy" in sys.argv: print("auto")\n'
                f'elif "--gta-profile" in sys.argv: print("{profile}")\n'
                f'elif "--archive-codec" in sys.argv: print("zar")\n'
            )
            hlx = root / "upscalers"
            (hlx / "title-profiles").mkdir(parents=True)
            for name in ("gta-render-preset.py", "ppsa03671-render-preset.py"):
                if name not in without:
                    shutil.copy(Path(__file__).resolve().parent / "taa-core/title-profiles" / name, hlx / "title-profiles")
            (hlx / "proton/bin").mkdir(parents=True)
            wine = hlx / "proton/bin/wine"
            wine.write_text("#!/bin/sh\nexit 0\n")
            wine.chmod(0o700)
            (hlx / "helper").mkdir(parents=True)
            (hlx / "helper/hlx_server.exe.so").touch()
            (hlx / "dlls/hlx").mkdir(parents=True)
            (hlx / "dlls/hlx/amd_fidelityfx_upscaler_dx12.dll").touch()
            (hlx / "dlls/hlx/amd_fidelityfx_upscaler_vk.dll").touch()
            (hlx / "dlls/hlx-dlss").mkdir(parents=True)
            (hlx / "dlls/hlx-dlss/helixsr.dll").touch()
            env = dict(PATH=os.environ["PATH"], HOME=tmp, KYTYPS5_DATA_ROOT=tmp,
                       KYTY_EMULATOR_SELECTOR_DRY_RUN="1", KYTYPS5_ZSWAP_SHRINKER="auto",
                       KYTY_NATIVE_UPSCALER_BUILD="1", KYTY_UPSCALER="hlx_dlss_e",
                       KYTY_UPSCALE_PRESET="performance")
            if cpus is not None:
                nproc = root / "nproc"
                nproc.write_text(f"#!/bin/sh\necho {cpus}\n")
                nproc.chmod(0o700)
                env["PATH"] = str(root) + os.pathsep + env["PATH"]
            env.update(options)
            result = subprocess.run(["bash", script, "--game", "/fake/gta"], env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.last = result
            self.last_root = root
            self.core = next((line.rsplit("/", 1)[-1] for line in result.stdout.splitlines() if "/emulator/kyty_emulator_" in line), None)
            self.last_plan = None
            for line in result.stdout.splitlines():
                if line.startswith("KYTY_RENDER_PRESET_PATCH=") and Path(line.partition("=")[2]).is_file():
                    self.last_plan = json.loads(Path(line.partition("=")[2]).read_text())
            return {k: v for k, _, v in (line.partition("=") for line in result.stdout.splitlines())
                    if k.startswith(("KYTY_", "VICE_SUITE_"))}

    def test_title_presentation(self):
        # PPSA38500 stays on 0.1.9's core with its settings; the newer frame generation methods take the main core.
        for inputs, fg, core, lines, present in (("auto", "fsr3", "kyty_emulator_taa", "1440", None), ("taa", "fsr3", "kyty_emulator_taa", None, None),
                                                 ("auto", "mako", "kyty_emulator_gta_vi", "1440", "1")):
            opts = {PSSR: inputs, "KYTY_FRAMEGEN": fg}
            base = self.select_gta(opts)
            self.assertEqual(self.core, core)
            self.assertEqual(base.get("KYTY_FRAMEGEN_LIVE_LINES"), lines)
            self.assertEqual(base.get("KYTY_PRESENT_TILED_IMPORT"), present)
            self.assertEqual(base.get("KYTY_FRAMEGEN_RECONSTRUCT"), present)
            self.assertEqual(base.get("KYTY_PRESENT_DCC_IMPORT", "0"), "0")
            self.assertNotIn("KYTY_VRR", base)
            for vrr in ("0", "1"):
                alt = self.select_gta(dict(opts, KYTY_VRR=vrr, KYTY_PRESENT_TILED_IMPORT="0",
                                           KYTY_FRAMEGEN_LIVE_LINES="2160", KYTY_FRAMEGEN_RECONSTRUCT="0"))
                self.assertEqual(alt.get("KYTY_VRR"), vrr)
                self.assertEqual(alt.get("KYTY_PRESENT_TILED_IMPORT"), "0") # an explicit choice always arrives
                self.assertEqual(alt.get("KYTY_FRAMEGEN_LIVE_LINES"), "2160")
                self.assertNotIn("KYTY_FRAMEGEN_RECONSTRUCT", alt)

    def test_pssr_import_is_independent(self):
        options = {"KYTY_PRESENT_DCC_IMPORT":"1", "KYTY_PRESENT_IMPORT_GTT":"1",
                   "KYTY_ZAR_DONTNEED":"0", "KYTY_LIVE_RENDER_SCALE_SYNC":"0"}
        base, tuned = self.select_gta({}), self.select_gta(options)
        self.assertEqual({k:tuned.get(k) for k in options}, options)
        self.assertEqual(base["KYTY_ZAR_DONTNEED"], "1")
        for key in ("KYTY_NATIVE_PSSR", "KYTY_PSSR_LIVE", "KYTY_FRAMEGEN", "KYTY_FRAMEGEN_LIVE",
                    "KYTY_GTA_LIVE_RENDER", "KYTY_VRR_ANCHOR", "KYTY_NATIVE_GPU_STREAM_LIVE_FLUSH"):
            self.assertEqual(tuned.get(key), base.get(key), key)

    def test_audit_arms(self):
        fast = "KYTY_NATIVE_GPU_TRANSLATE_FAST"
        ahead = "KYTY_NATIVE_GPU_LABEL_AHEAD"
        layout = "KYTY_THREAD_LAYOUT"
        audio = "KYTY_GUEST_CPU_THREADS"
        blocked = ("KYTY_PRESENT_DIRECT_DETILE", "KYTY_AMM_WINMAP", "KYTY_DMEM_WINMAP")
        # Hostile inherited settings must be gone even on retry / safe launch.
        audit = dict.fromkeys(blocked, "1")
        audit.update(KYTYPS5_UPSTREAM_AUDIT="1", KYTY_DMEM_WINMAP_RANGES="0x10000+0x20000", KYTY_AMM_WINMAP_BATCH="1")
        for arm in ({}, {fast: "1"}, {ahead: "1"}, {layout: "1"}, {fast: "0", ahead: "0", layout: "host"},
                    {fast: "1", ahead: "1", layout: "1"}, {layout: "0", audio: "AjmWorker"},
                    {fast: "01", ahead: "1 "}, {fast: "1", ahead: "1", "KYTYPS5_SAFE_LAUNCH": "1"}):
            with self.subTest(arm=arm):
                got = self.select_gta({**audit, **arm}, cpus=16)
                for key in blocked:
                    self.assertEqual(got.get(key), "0")
                self.assertNotIn("KYTY_AMM_WINMAP_BATCH", got)
                self.assertNotIn("KYTY_DMEM_WINMAP_RANGES", got)
                for key in (fast, ahead):
                    value = arm.get(key)
                    self.assertEqual(got.get(key), value if value in ("0", "1") and "KYTYPS5_SAFE_LAUNCH" not in arm else None)
                if "KYTYPS5_SAFE_LAUNCH" not in arm:
                    self.assertEqual(got.get(layout), arm.get(layout, "host"))
                    self.assertEqual(got.get(audio), arm.get(audio, ""))
        small = self.select_gta({"KYTYPS5_UPSTREAM_AUDIT": "1"}, cpus=12)
        for key in (fast, ahead, layout, audio):
            self.assertNotIn(key, small)
        self.assertEqual(self.select_gta({layout: "1", audio: "AjmWorker"}, cpus=12).get(audio), "AjmWorker")

    def test_live_profile_is_executable_specific(self):
        for profile in ("PPSA38500-01.002.001-4a8b2d1dc72d.tested.json", "PPSA38500-01.002.002-f32c890c6adf.tested.json"):
            with self.subTest(profile=profile):
                got = self.select_gta({"KYTYPS5_UPSTREAM_AUDIT": "1"}, profile_name=profile)
                for key in ("KYTY_PSSR_LIVE", "KYTY_GTA_LIVE_RENDER", "KYTY_FRAMEGEN_LIVE"):
                    self.assertNotIn(key, got)

    def test_gta_temporal_defaults_and_overrides(self):
        base = self.select_gta({})
        self.assertEqual(base.get("KYTY_GTA_TAA_MASK"), "1")
        self.assertEqual(base.get("KYTY_HLX_DESPECKLE"), "1")
        self.assertNotIn(TEMPORAL, base)

        strict = self.select_gta({TEMPORAL: "1"})
        self.assertEqual(strict.get(TEMPORAL), "1")
        self.assertEqual(strict.get("KYTY_GTA_TAA_MASK"), "1")
        self.assertEqual(strict.get("KYTY_HLX_DESPECKLE"), "0")

        override = self.select_gta({TEMPORAL: "1", "KYTY_GTA_TAA_MASK": "0", "KYTY_HLX_DESPECKLE": "1"})
        self.assertEqual(override.get("KYTY_GTA_TAA_MASK"), "0")
        self.assertEqual(override.get("KYTY_HLX_DESPECKLE"), "1")

        glint = self.select_gta({TEMPORAL: "1", "KYTY_HLX_DESPECKLE": "2"})
        self.assertEqual(glint.get("KYTY_HLX_DESPECKLE"), "2")

    def test_gta_eu_103_build(self):
        # PPSA01547 01.003.001 (EU): the PSSR route, live PSSR and FG on its own tested profile, and its own startup
        # preset (the setter at 0x61f98e0). The integrated trainer, Vice Suite and the TAA live render stay with
        # PPSA38500 01.002.001.
        name = "PPSA01547-01.003.001-c6ffaa504ac5.tested.json"
        opts = {"KYTY_DIRECT_MEMORY_MB": "12800", "KYTY_FRAMEGEN": "fsr3", "KYTYPS5_VICE_SUITE": "1",
                "KYTYPS5_VICE_SUITE_DIR": "/nonexistent"}
        got = self.select_gta(opts, profile_name=name, title="PPSA01547")
        self.assertEqual(got.get(PSSR), "hlx-hdr")
        self.assertEqual(got.get("KYTY_GTA_PSSR_BASE"), "hlx-hdr")
        self.assertEqual(got.get("KYTY_PSSR_LIVE"), "1")
        self.assertEqual(got.get("KYTY_PSSR_FRAMEGEN"), "1")
        self.assertEqual(got.get("KYTY_FRAMEGEN_REQUIRE_HUDLESS"), "1")
        self.assertNotIn("KYTY_GTA_LIVE_RENDER", got)
        self.assertNotIn("VICE_SUITE_ELF", got)
        self.assertTrue(got.get("KYTY_RENDER_PRESET_PATCH", "").endswith("/PPSA01547-render-performance-2160p-j1.json"))
        self.assertEqual(self.last_plan["id"], "PPSA01547")
        self.assertEqual(self.last_plan["version"], "01.003.001")
        self.assertEqual(self.last_plan["mods"][0]["memory"][0]["offset"], "61f98e0")
        self.assertEqual(self.last_plan["mods"][0]["memory"][0]["off"], "c4e27918051b099e03c5f8138790000000c3")
        self.assertEqual([m["offset"] for m in self.last_plan["mods"][1]["memory"]], ["61f6bbf", "61f9785"])  # jitter
        self.assertIn("Vice Suite not available", self.last.stderr)
        # The original build is unchanged: its own preset file, offset and the PSSR route.
        old = self.select_gta(dict(opts, KYTYPS5_VICE_SUITE="0"))
        self.assertEqual(old.get("KYTY_GTA_PSSR_BASE"), "hlx-hdr")
        self.assertTrue(old.get("KYTY_RENDER_PRESET_PATCH", "").endswith("/PPSA38500-render-performance-2160p-j1.json"))
        self.assertEqual(self.last_plan["mods"][0]["memory"][0]["offset"], "62eadc0")
        # A bound profile of an executable outside the core's table (PPSA38500's other dump) never gets the PSSR route,
        # whose install gate would refuse and stop the launch: it keeps the TAA route.
        other = self.select_gta(opts, profile_name="PPSA38500-01.002.001-4a8b2d1dc72d.tested.json")
        self.assertNotIn("KYTY_GTA_PSSR_BASE", other)
        self.assertNotIn("KYTY_PSSR_LIVE", other)

    def test_base_pssr_titles(self):
        # Ghost of Yotei and Marvel's Wolverine: the base-mode PSSR unlock (basePssr.h) and the live FG options.
        yotei, wolverine = "PPSA26344", "PPSA03671"

        def pick(title, options=(), without=()):
            return self.select_gta({"KYTY_UPSCALE_PRESET": "", **dict(options)}, title=title,
                                   profile_name=f"{title}-tested.json", without=without)

        for title, options, unlocked in ((yotei, {}, True), (yotei, {PSSR: "taa"}, False), (wolverine, {}, False),
                                         (wolverine, {PSSR: "taa"}, False), (wolverine, {PSSR: "hlx-hdr"}, True),
                                         (wolverine, {"KYTYPS5_PSSR_UNLOCK": "1"}, True),
                                         (yotei, {"KYTYPS5_SAFE_LAUNCH": "1"}, False),
                                         (wolverine, {PSSR: "hlx-hdr", "KYTYPS5_SAFE_LAUNCH": "1"}, False)):
            with self.subTest(title=title, options=options):
                got = pick(title, options)
                self.assertEqual(got.get("KYTY_PSSR_UNLOCK"), "1" if unlocked else None)
                self.assertNotIn("KYTY_GTA_PSSR_BASE", got)
                if unlocked:
                    self.assertEqual(got.get(PSSR), "hlx-hdr")
                    self.assertEqual(got.get("KYTY_PSSR_FRAMEGEN"), "1")
                    self.assertEqual(got.get("KYTY_HLX_EARLY_START"), "0")
        for title in (yotei, wolverine):
            for backend in ("fsr3", "mako", "mako_dynamic", "lsfg"):
                with self.subTest(title=title, backend=backend):
                    got = pick(title, {PSSR: "hlx-hdr", "KYTY_FRAMEGEN": backend})
                    self.assertEqual(got.get("KYTY_FRAMEGEN"), backend)
                    self.assertEqual(got.get("KYTY_FRAMEGEN_LIVE"), "1")
        # Any smaller direct memory stops both titles at startup.
        shrink = "KYTY_DIRECT_MEMORY_SHRINK_MB"
        self.assertEqual(pick(yotei, {shrink: "0"}).get(shrink), "0")
        self.assertNotIn(shrink, pick(yotei, {shrink: "512"}))
        self.assertNotIn(shrink, pick(wolverine, {shrink: "1536"}))
        # Frame generation "Auto" is native motion for Wolverine only. It needs the PSSR inputs: on the TAA core it is FSR 3.
        self.assertEqual(pick(wolverine, {PSSR: 'hlx-hdr', 'KYTY_FRAMEGEN': 'auto'}).get('KYTY_FRAMEGEN_BACKEND'), 'native-motion')
        self.assertEqual(self.core, 'kyty_emulator_native')
        for title in (yotei, wolverine):
            for asked, backend in (('auto', None), ('fsr3', 'native-motion'), ('mako', None), ('mako_dynamic', None), ('lsfg', None)):
                with self.subTest(title=title, asked=asked, backend=backend):
                    got = pick(title, {PSSR: 'taa', 'KYTY_FRAMEGEN': asked, **({'KYTY_FRAMEGEN_BACKEND': backend} if backend else {})})
                    self.assertEqual(self.core, 'kyty_emulator_taa')
                    self.assertEqual(got.get('KYTY_FRAMEGEN'), 'auto' if asked == 'auto' else 'fsr3')
                    self.assertNotIn('KYTY_FRAMEGEN_BACKEND', got)
        # The game's own upscaler: the main core, and automatic frame generation stays off with it.
        for asked, fg, core in (('auto', 'off', 'kyty_emulator_native'), ('off', 'off', 'kyty_emulator_native'), ('fsr3', 'fsr3', 'kyty_emulator_taa')):
            got = pick(yotei, {PSSR: 'taa', 'KYTY_UPSCALER': 'game', 'KYTY_FRAMEGEN': asked})
            self.assertEqual((got.get('KYTY_FRAMEGEN'), self.core), (fg, core))
        self.assertNotIn('KYTY_FRAMEGEN_BACKEND', pick(wolverine, {'KYTY_FRAMEGEN': 'fsr3'}))
        # On the PSSR route Wolverine's preset is held at run time (live in the PS menu) under a ceiling in the game's table;
        # the TAA route keeps the one-size patch. With neither the game climbs to 1872 lines (18-28 fps, 2026-12-22).
        held, patch = 'KYTY_RENDER_RESOLUTION', 'KYTY_RENDER_PRESET_PATCH'
        for preset, lines in (('ultra_quality', 1584), ('quality', 1440), ('balanced', 1296), ('performance', 1152)):
            got = pick(wolverine, {PSSR: 'hlx-hdr', 'KYTY_UPSCALE_PRESET': preset})
            self.assertEqual(got.get(held), f'fixed:{lines}')
            self.assertTrue(got.get(patch, '').endswith(f'/PPSA03671-render-{preset}-live.json'), got.get(patch))
            rows = [struct.unpack('<II', bytes.fromhex(m['on'])[:8]) for m in self.last_plan['mods'][0]['memory']]
            most = max(lines, 1440)
            self.assertEqual(set(rows), {(most * 16 // 9, most)}) # only the larger steps, all cut to the ceiling
            self.assertEqual(len(rows), {1584: 4, 1440: 5}[most])
        got = pick(wolverine, {PSSR: 'hlx-hdr', 'KYTY_UPSCALE_PRESET': 'quality'}, without=('ppsa03671-render-preset.py',))
        self.assertEqual((got.get(held), patch in got), ('fixed:1440', False)) # no ceiling, still held
        got = pick(wolverine, {PSSR: 'hlx-hdr', 'KYTY_UPSCALE_PRESET': 'dynamic'})
        self.assertFalse(held in got or patch in got)
        got = pick(wolverine, {PSSR: 'taa', 'KYTY_UPSCALE_PRESET': 'quality'})
        self.assertNotIn(held, got)
        self.assertNotIn('-live', got.get(patch, ''))
        self.assertNotIn(held, pick(yotei, {'KYTY_UPSCALE_PRESET': 'quality'}))
        # The GPU frame pacer is left out on Marvel's Wolverine only, unless kept by hand.
        pacer = "KYTY_NATIVE_GPU_SPIN_PACER"
        self.assertEqual(pick(wolverine).get(pacer), "skip")
        self.assertEqual(pick(wolverine, {pacer: "keep"}).get(pacer), "keep")
        self.assertNotIn(pacer, pick(yotei))

    def test_gta_pssr_inputs_default(self):
        # v0.1.9: the PSSR inputs are the PPSA38500 default where the loader's install gate can accept them. The 12800 MiB
        # budget is only exported on a BC-250 with enough GTT, so the expected route follows the host.
        base = self.select_gta({})
        if base.get("KYTY_DIRECT_MEMORY_MB") == "12800":
            self.assertEqual(base.get(PSSR), "hlx-hdr")
            self.assertEqual(base.get("KYTY_GTA_PSSR_BASE"), "hlx-hdr")
            self.assertEqual(base.get("KYTY_HLX_MEMORY_GUARD"), "1")
            self.assertEqual(base.get("KYTY_HLX_EARLY_GUIDES"), "0")
            # Validated with the original Helix hand-off: the later early start/release default must not override it.
            self.assertEqual(base.get("KYTY_HLX_EARLY_START"), "0")
            self.assertEqual(base.get("KYTY_HLX_EARLY_RELEASE"), "0")
            self.assertEqual(base.get("KYTY_FRAMEGEN"), "off")
            self.assertNotIn("KYTY_GTA_LIVE_RENDER", base)
            self.assertEqual(base.get("KYTY_PSSR_LIVE"), "1")
            self.assertEqual(base.get("KYTY_FRAMEGEN_LIVE"), "1")
            self.assertEqual(base.get("KYTY_PSSR_FRAMEGEN"), "1")
            # Live FG quality is output-relative and chosen by the core (2160p full output by default, 1440p in the
            # PS menu): no fixed 720p working or guide planes are exported.
            self.assertNotIn("KYTY_FRAMEGEN_WORKING_HEIGHT", base)
            self.assertNotIn("KYTY_FRAMEGEN_GUIDE_HEIGHT", base)
            self.assertNotIn("KYTY_FRAMEGEN_LIVE_LINES", base)
            self.assertEqual(base.get("KYTY_FRAMEGEN_REQUIRE_HUDLESS"), "1")
            fg = self.select_gta({"KYTY_FRAMEGEN": "fsr3"})
            self.assertEqual(fg.get(PSSR), "hlx-hdr")
            self.assertEqual(fg.get("KYTY_FRAMEGEN"), "fsr3")
            self.assertEqual(fg.get("KYTY_PSSR_LIVE"), "1")
            self.assertEqual(fg.get("KYTY_FRAMEGEN_LIVE"), "1")
            self.assertEqual(fg.get("KYTY_PSSR_FRAMEGEN"), "1")
            self.assertNotIn("KYTY_FRAMEGEN_WORKING_HEIGHT", fg)
            self.assertNotIn("KYTY_FRAMEGEN_GUIDE_HEIGHT", fg)
            self.assertEqual(fg.get("KYTY_HLX_EARLY_START"), "0")
            # MAKO FG (2x, dynamic) and LSFG take the same route and its guides; their switches survive the KYTY_* strip.
            for backend in ("mako", "mako_dynamic", "lsfg"):
                with self.subTest(backend=backend):
                    other = self.select_gta({"KYTY_FRAMEGEN": backend, "KYTY_MAKO_FG_VARIANT": "flow",
                                             "KYTY_MAKO_FG_PACKAGE": "/tmp/mako/model", "KYTY_LSFG_LIB": "/tmp/libkyty-lsfg.so"})
                    self.assertEqual(other.get(PSSR), "hlx-hdr")
                    self.assertEqual(other.get("KYTY_FRAMEGEN"), backend)
                    self.assertEqual(other.get("KYTY_PSSR_LIVE"), "1")
                    self.assertEqual(other.get("KYTY_PSSR_FRAMEGEN"), "1")
                    self.assertEqual(other.get("KYTY_MAKO_FG_VARIANT"), "flow")
                    self.assertEqual(other.get("KYTY_MAKO_FG_PACKAGE"), "/tmp/mako/model")
                    self.assertEqual(other.get("KYTY_LSFG_LIB"), "/tmp/libkyty-lsfg.so")
            self.assertNotIn("KYTY_MAKO_FG_VARIANT", self.select_gta({"KYTY_MAKO_FG_VARIANT": "bogus"}))
            # An A/B arm may preselect an offered height; invalid requests leave FG off.
            for lines in ("2160", "1440"):
                with self.subTest(lines=lines):
                    self.assertEqual(self.select_gta({"KYTY_FRAMEGEN_LIVE_LINES": lines}).get("KYTY_FRAMEGEN_LIVE_LINES"), lines)
            for bad in ("720", "720/", "0", "1296", "2160 ", "full", "$(id)", "1440\nKYTY_VRR=1"):
                with self.subTest(bad=bad):
                    refused = self.select_gta({"KYTY_FRAMEGEN_LIVE_LINES": bad, "KYTY_FRAMEGEN": "fsr3"})
                    self.assertNotIn("KYTY_FRAMEGEN_LIVE_LINES", refused)
                    self.assertEqual(refused.get("KYTY_FRAMEGEN"), "off")
            # Explicit live opt-out keeps the static v0.1.9 PSSR environment cleanly separated.
            static_off = self.select_gta({"KYTY_GTA_LIVE_RENDER": "0"})
            self.assertEqual(static_off.get("KYTY_GTA_PSSR_BASE"), "hlx-hdr")
            self.assertNotIn("KYTY_PSSR_LIVE", static_off)
            self.assertNotIn("KYTY_FRAMEGEN_LIVE", static_off)
            self.assertNotIn("KYTY_PSSR_FRAMEGEN", static_off)
            self.assertNotIn("KYTY_FRAMEGEN_WORKING_HEIGHT", static_off)
            static_fg = self.select_gta({"KYTY_GTA_LIVE_RENDER": "0", "KYTY_FRAMEGEN": "fsr3"})
            self.assertEqual(static_fg.get("KYTY_GTA_PSSR_BASE"), "hlx-hdr")
            self.assertEqual(static_fg.get("KYTY_PSSR_FRAMEGEN"), "1")
            self.assertNotIn("KYTY_FRAMEGEN_WORKING_HEIGHT", static_fg)
            self.assertNotIn("KYTY_FRAMEGEN_GUIDE_HEIGHT", static_fg)
            self.assertNotIn("KYTY_PSSR_LIVE", static_fg)
            self.assertNotIn("KYTY_FRAMEGEN_LIVE", static_fg)
        else:
            self.assertNotIn("KYTY_GTA_PSSR_BASE", base)
            self.assertNotIn("KYTY_PSSR_LIVE", base)
        # The v0.1.8 TAA inputs: chosen explicitly, or whenever the PSSR gate could not accept the launch.
        for opts in ({PSSR: "taa"}, {"KYTY_UPSCALER": "hlx_fsr4"}, {"KYTY_UPSCALE_PRESET": "quality"},
                     {TEMPORAL: "1"}, {"KYTY_UPSCALE_OUTPUT": "1440"}, {"KYTYPS5_SAFE_LAUNCH": "1"}):
            with self.subTest(opts=opts):
                got = self.select_gta(opts)
                self.assertNotIn("KYTY_GTA_PSSR_BASE", got)
                self.assertNotIn("KYTY_PSSR_FRAMEGEN", got)
                self.assertNotIn("KYTY_PSSR_LIVE", got)
                self.assertNotEqual(got.get(PSSR), "hlx-hdr")
                self.assertEqual(got.get("KYTY_HLX_EARLY_START"), "1")

    def test_gta_fg_matrix(self):
        for output, allowed in (("2160", {"2160", "1440"}), ("1440", {"1440", "1080"}), ("1080", {"1080"})):
            for lines in ("", "2160", "1440", "1080", "720", "1440junk"):
                with self.subTest(output=output, lines=lines):
                    got = self.select_gta({PSSR: "taa", "KYTY_UPSCALE_OUTPUT": output, "KYTY_FRAMEGEN": "fsr3",
                                           "KYTY_FRAMEGEN_LIVE_LINES": lines, "KYTY_FRAMEGEN_WORKING_HEIGHT": "720",
                                           "KYTY_FRAMEGEN_GUIDE_HEIGHT": "720"})
                    self.assertEqual(got.get("KYTY_FRAMEGEN_LIVE"), "1")
                    self.assertIn(f"-{output}p", got["KYTY_RENDER_PRESET_PATCH"])
                    self.assertEqual(got.get("KYTY_FRAMEGEN"), "fsr3" if not lines or lines in allowed else "off")
                    self.assertEqual(got.get("KYTY_FRAMEGEN_LIVE_LINES"), lines if lines in allowed else None)
                    self.assertEqual(self.core, "kyty_emulator_taa")
                    self.assertNotIn("KYTY_FRAMEGEN_WORKING_HEIGHT", got)
                    self.assertNotIn("KYTY_FRAMEGEN_GUIDE_HEIGHT", got)
                    self.assertEqual(got.get("KYTY_FRAMEGEN_REQUIRE_HUDLESS"), "1")
                    self.assertEqual(got.get("KYTY_FRAMEGEN_RGBA8_HUD_GUARD"), "1")
                    if output != "2160":
                        self.assertEqual(got.get("KYTY_UPSCALE_OUTPUT"), output)
                        self.assertNotIn("KYTY_GTA_LIVE_RENDER", got)
                        self.assertNotIn("KYTY_PSSR_LIVE", got)
            off = self.select_gta({PSSR: "taa", "KYTY_UPSCALE_OUTPUT": output, "KYTY_FRAMEGEN": "off"})
            self.assertEqual(off.get("KYTY_FRAMEGEN_LIVE"), "1")
            self.assertEqual(off.get("KYTY_FRAMEGEN"), "off")
        unsupported = self.select_gta({"KYTY_UPSCALE_OUTPUT": "720", "KYTY_FRAMEGEN": "fsr3"})
        self.assertEqual(unsupported.get("KYTY_FRAMEGEN"), "off")
        for options in ({"KYTY_GTA_LIVE_RENDER": "0"}, {"KYTY_UPSCALE_OUTPUT": "1800"},
                        {"KYTYPS5_SAFE_LAUNCH": "1"}, {"KYTY_UPSCALER": "game"}):
            got = self.select_gta({"KYTY_FRAMEGEN": "fsr3", "KYTY_FRAMEGEN_LIVE_LINES": "1440", **options})
            self.assertNotIn("KYTY_FRAMEGEN_LIVE_LINES", got)
            self.assertNotIn("KYTY_FRAMEGEN_LIVE", got)
            if options.get("KYTY_UPSCALE_OUTPUT") == "1800" or options.get("KYTY_GTA_LIVE_RENDER") == "0":
                self.assertEqual(got.get("KYTY_FRAMEGEN"), "off")

    def test_safe_launch_and_other_backends_drop_them(self):
        on = {INPLACE: "1", PROBE: "1", TEMPORAL: "1", TRANSFER: "srgb", PSSR: "linear"}
        for route in [dict(KYTYPS5_SAFE_LAUNCH="1"), dict(KYTYPS5_RUNTIME_BACKEND="mastag")]:
            with self.subTest(route=route):
                self.assertEqual(self.select(on, **route), {})


    def test_vice_suite_external_menu(self):
        def preload():
            lines = [l for l in self.last.stdout.splitlines() if l.startswith("Vice Suite preload: ")]
            return lines[0].split(": ", 1)[1] if lines else None
        with tempfile.TemporaryDirectory() as vice:
            for name in ("vice_suite.elf", "libvs-kyty.so", "vs-overlay"):
                (Path(vice) / name).touch()
            (Path(vice) / "vs-overlay").chmod(0o700)
            on = {"KYTYPS5_VICE_SUITE": "1", "KYTYPS5_VICE_SUITE_DIR": vice, "DISPLAY": ":0",
                  "VICE_SUITE_ALLOW_MAIN_SAVE": "1", "VICE_SUITE_SHM": "/tmp/stray"}
            off = self.select_gta({"VICE_SUITE_ELF": "/stray.elf"})
            self.assertFalse([k for k in off if k.startswith("VICE_SUITE_")], "off: nothing, strays removed")
            self.assertIsNone(preload())
            got = self.select_gta(dict(on, KYTYPS5_BASIC_MENU="1"), files=["kerosene/libkerosene_probe.so"])
            self.assertEqual(got.get("VICE_SUITE_ELF"), vice + "/vice_suite.elf")
            self.assertTrue(got.get("VICE_SUITE_DATA", "").endswith("/vice-suite"))
            self.assertEqual(got.get("VICE_SUITE_DELAY"), "20")
            self.assertNotIn("VICE_SUITE_OVERLAY", got, "the presenter shows the menu: no window")
            self.assertEqual(got.get("VICE_SUITE_SHM"), f"/dev/shm/vice-suite-overlay-{os.getuid()}")
            self.assertEqual(got.get("KYTY_EXTERNAL_OVERLAY_SHM"), got.get("VICE_SUITE_SHM"))
            self.assertNotIn("VICE_SUITE_ALLOW_MAIN_SAVE", got)
            self.assertEqual(preload(), vice + "/libvs-kyty.so")
            self.assertNotIn("KYTY_KEROSENE_PROBE_PATH", got, "the integrated trainer stays out")
            self.assertIn("Vice Suite replaces the integrated trainer", self.last.stderr)
            window = self.select_gta(dict(on, KYTYPS5_VICE_SUITE_OVERLAY="window"))
            self.assertEqual(window.get("VICE_SUITE_OVERLAY"), vice + "/vs-overlay")
            self.assertNotIn("KYTY_EXTERNAL_OVERLAY_SHM", window)
            kerosene = self.select_gta({"KYTYPS5_BASIC_MENU": "1"}, files=["kerosene/libkerosene_probe.so"])
            self.assertIn("KYTY_KEROSENE_PROBE_PATH", kerosene, "the integrated trainer alone still loads")
            for delay, want in (("0", "0"), ("600", "600"), ("601", "20"), ("abc", "20"), ("-1", "20")):
                with self.subTest(delay=delay):
                    self.assertEqual(self.select_gta(dict(on, KYTYPS5_VICE_SUITE_DELAY=delay)).get("VICE_SUITE_DELAY"), want)
            no_display = dict(on, KYTYPS5_VICE_SUITE_OVERLAY="window"); no_display.pop("DISPLAY")
            self.assertNotIn("VICE_SUITE_OVERLAY", self.select_gta(no_display))
            self.assertNotIn("KYTY_EXTERNAL_OVERLAY_SHM", self.select_gta({"KYTY_EXTERNAL_OVERLAY_SHM": "/dev/shm/x"}),
                             "no stray presenter overlay without Vice Suite")
            for name, opts, kw in (("safe launch", dict(on, KYTYPS5_SAFE_LAUNCH="1"), {}),
                                   ("untested profile", on, {"profile_name": "PPSA38500-01.002.001-other.json"}),
                                   ("relative folder", dict(on, KYTYPS5_VICE_SUITE_DIR="vice"), {}),
                                   ("no menu", dict(on, KYTYPS5_VICE_SUITE_DIR=vice + "/missing"), {})):
                with self.subTest(name):
                    got = self.select_gta(opts, **kw)
                    self.assertFalse([k for k in got if k.startswith("VICE_SUITE_")])
                    self.assertIsNone(preload())
                    self.assertIn("Vice Suite not available", self.last.stderr)

    def test_vice_suite_eu_01003001_build(self):
        """GTA VI EU 01.003.001 loads its own Vice Suite build; the other version's folder is never used for it."""
        def preload():
            lines = [l for l in self.last.stdout.splitlines() if l.startswith("Vice Suite preload: ")]
            return lines[0].split(": ", 1)[1] if lines else None
        eu_profile = "PPSA01547-01.003.001-c6ffaa504ac5.tested.json"
        with tempfile.TemporaryDirectory() as old, tempfile.TemporaryDirectory() as eu:
            for d in (old, eu):
                for name in ("vice_suite.elf", "libvs-kyty.so"):
                    (Path(d) / name).touch()
            on = {"KYTYPS5_VICE_SUITE": "1", "KYTYPS5_VICE_SUITE_DIR": old, "KYTYPS5_VICE_SUITE_DIR_01547": eu}
            for title in ("PPSA01547", "PPSA38500"):   # the title may be aliased to PPSA38500 for tuning
                with self.subTest(title=title):
                    got = self.select_gta(on, profile_name=eu_profile, title=title)
                    self.assertEqual(got.get("VICE_SUITE_ELF"), eu + "/vice_suite.elf")
                    self.assertEqual(preload(), eu + "/libvs-kyty.so")
            got = self.select_gta(on)
            self.assertEqual(got.get("VICE_SUITE_ELF"), old + "/vice_suite.elf", "01.002.001 keeps its own build")
            missing = dict(on, KYTYPS5_VICE_SUITE_DIR_01547=eu + "/missing")
            got = self.select_gta(missing, profile_name=eu_profile, title="PPSA01547")
            self.assertFalse([k for k in got if k.startswith("VICE_SUITE_")], "never the 01.002.001 build on 01.003.001")
            self.assertIsNone(preload())
            self.assertIn("Vice Suite not available", self.last.stderr)
            # The GAMESCOPE entries ask for it by their own switch: this build of the game only, not in a safe launch.
            # (2026-12-21: it was added to the installed script only, and the next copy of this one removed it.)
            entry = {"KYTYPS5_LIMINE_GTA_VICE_SUITE": "1", "KYTYPS5_VICE_SUITE_DIR": old, "KYTYPS5_VICE_SUITE_DIR_01547": eu}
            self.select_gta(entry, profile_name=eu_profile, title="PPSA01547")
            self.assertEqual(preload(), eu + "/libvs-kyty.so")
            self.select_gta(dict(entry, KYTYPS5_SAFE_LAUNCH="1"), profile_name=eu_profile, title="PPSA01547")
            self.assertIsNone(preload())
            self.select_gta(entry)
            self.assertIsNone(preload(), "01.002.001 keeps asking for it by itself")
            self.assertEqual(self.select_gta({"KYTY_CHEAT_SMOKE_TEST": "1"}).get("KYTY_CHEAT_SMOKE_TEST"), "1")


if __name__ == "__main__":
    unittest.main()
