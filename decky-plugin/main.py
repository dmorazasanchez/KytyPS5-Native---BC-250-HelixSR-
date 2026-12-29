# KytyPS5-Native Decky plugin, the root side: kernel settings, KytyPS5-Native and plugin updates from
# GitHub releases, the games folder. Steam shortcuts are made by the frontend
# (SteamClient lives there); this side remembers which shortcut belongs to which game.
import asyncio
import base64
import collections
import contextlib
import glob
import fcntl
import hashlib
import http.client
import importlib.util
import json
import os
import re
import shutil
import signal
import ssl
import subprocess
import tarfile
import tempfile
import threading
import time
import unicodedata
import urllib.request
import zipfile

import decky

# Decky points LD_LIBRARY_PATH at its bundled libraries, older than the system's on some
# distributions: a system program started from here would load them and fail before it runs.
_original_library_path = os.environ.pop("LD_LIBRARY_PATH_ORIG", None)
if _original_library_path:
    os.environ["LD_LIBRARY_PATH"] = _original_library_path
else:
    os.environ.pop("LD_LIBRARY_PATH", None)

REPO = "superkeka/KytyPS5-Native"
USER = decky.DECKY_USER
HOME = decky.DECKY_USER_HOME
SHARE = os.path.join(HOME, ".local/share/KytyPS5-Native")
KYTY_DIR = os.path.join(SHARE, "kyty")
CONFIG_DIR = os.path.join(HOME, ".config/KytyPS5-Native")
SETTINGS = os.path.join(decky.DECKY_PLUGIN_SETTINGS_DIR, "settings.json")
ART_CACHE = os.path.join(decky.DECKY_PLUGIN_RUNTIME_DIR, "art")
# The release channels: stable (the latest release, from main) and nightly (prereleases from dev,
# tagged nightly-YYYY-MM-DD-<sha>). Kyty and the plugin update from the channel set in the settings.
CHANNELS = ("stable", "nightly")
NIGHTLY_PREFIX = "nightly-"
# A stable release's tag (the nightly ones start with NIGHTLY_PREFIX).
STABLE_PREFIX = "KytyPS5-Native-"
# The Kyty an install replaced, one copy: rollback_kyty swaps it back.
KYTY_PREV = KYTY_DIR + ".prev"
# Where the BC-250 AppImage copies its program and runs it from (packaging/appimage/AppRun), refreshed
# by the AppImage when its version changes. Used when the plugin has not installed a Kyty of its own.
APPIMAGE_DIR = os.path.join(SHARE, "appimage")
# The HLX helper kytyps5-run.sh starts (KYTY_HLX_HOME), and a log line only its Vulkan backend has.
HLX_HELPER = os.path.join(SHARE, "hlx/helper/hlx_server.exe.so")
HLX_VULKAN_MARK = b"HLX_SERVER backend vulkan"
# A kyty_emulator whose KYTY_LIVE_RENDER_SCALE takes "menu" (PPSA38500's backend of the Home menu's Render resolution rows)
# logs this.
LIVE_SCALE_MARK = b"live render scale: menu row"
# A kyty_emulator whose live render scale hands its requests to the render loop's frame check (KYTY_LIVE_RENDER_SCALE_SYNC)
# names the switch's off value in a log line.
LIVE_SCALE_SYNC_MARK = b"KYTY_LIVE_RENDER_SCALE_SYNC=0"
# A kyty_emulator with the stream guards (KYTY_NATIVE_GPU_STREAM_GUARDS) and the .zar page-cache drop (KYTY_ZAR_DONTNEED)
# names them.
STREAM_GUARDS_MARK = b"KYTY_NATIVE_GPU_STREAM_GUARDS"
ZAR_DONTNEED_MARK = b"KYTY_ZAR_DONTNEED"
# A kyty_emulator that hands on what a game's TAA reads beside its images (KYTY_UPSCALER_EXACT_INPUTS) names the switch.
EXACT_INPUTS_MARK = b"KYTY_UPSCALER_EXACT_INPUTS"
FG_FLOW_DIRECT_MARK = b"KYTY_FRAMEGEN_FLOW_DIRECT"
# A kyty_emulator that handles PSSR packets on the native GPU path (KYTY_NATIVE_PSSR) names the switch.
NATIVE_PSSR_MARK = b"KYTY_NATIVE_PSSR"
# A kyty_emulator with the base-console PSSR path (KYTY_PSSR_BASE, loader/pssrUnlock.h) names the switch.
PSSR_BASE_MARK = b"KYTY_PSSR_BASE"
PSSR_LIVE_MARK = b"live render scale: KYTY_PSSR_LIVE=%s: off"  # builds where the switch is on by default (2026-12-18)
PSSR_BASE_FREE_MARK = b"KYTY_PSSR_BASE_FREE=%s: off"  # builds where the switch is on by default (2026-12-18)
PSSR_LIVE_FOV_MARK = b"KYTY_PSSR_FG_LIVE_FOV set: off"  # builds where the switch is on by default (2026-12-18)
# A kyty_emulator with the PSSR route's checkerboard shadow edge repair (KYTY_PSSR_CB_SIL, pssr_pack.s) names the switch.
PSSR_CB_SIL_MARK = b"KYTY_PSSR_CB_SIL"
# A kyty_emulator with the PSSR route's reversible tonemap bridge for HLX DLSS (KYTY_PSSR_TONEMAP_BRIDGE) names the switch.
PSSR_TONEMAP_BRIDGE_MARK = b"KYTY_PSSR_TONEMAP_BRIDGE"
# The Render resolution rows (Game / Scale / Fixed), here and in the Home menu: KYTY_RENDER_RESOLUTION in the menu file,
# "game", "scale:<percent>" or "fixed:<height>"; no line: the title default. A kyty_emulator that reads it logs the first
# bytes; a wrapper that passes it on from the menu file names the second among the menu file's keys. Backends: PPSA38500
# 01.002.001 with its live render scale on (the game's own TAA), a title whose upscaler profile maps its table of sizes
# (PPSA26344), PPSA03671 01.001.005 (its own fixed path on its resolution table: a Kyty with that backend logs RENDER_RES_STEP_MARK).
RENDER_RES_MARK = b"render resolution: KYTY_RENDER_RESOLUTION="
RENDER_RES_WRAPPER_MARK = "'KYTY_RENDER_RESOLUTION'"
RENDER_RES_SCALES = (150, 115, 100, 90, 85, 80, 75, 67, 60, 50)
RENDER_RES_HEIGHTS = (2160, 1800, 1656, 1440, 1296, 1080, 720)
# Wolverine's table heights (loader/renderResolution.h kStepHeights); its two graphics modes reach steps 0..8 (1872 ..
# 936) and 3..8 (1440 .. 936). Without the game running the mode is not known: all of 1872 .. 936 are offered, each an
# upper limit (the mode's nearest height not above it).
RENDER_RES_STEP = ("PPSA03671", "01.001.005")
RENDER_RES_STEP_MARK = b"render step table: fixed path"
RENDER_RES_STEP_HEIGHTS = (2160, 2016, 1872, 1728, 1584, 1440, 1296, 1152, 1080, 1008, 936)
RENDER_RES_STEP_OFFERED = RENDER_RES_STEP_HEIGHTS[2:]
# A render size written at start (loader/renderModeTable.h; a Kyty with it logs RENDER_RES_MODE_MARK), no dynamic
# resolution: Demon's Souls 01.007.000's display-mode table (Scale of its Performance mode's 1440p, every step: 150 and
# 115 too, its own Cinematic mode renders 4K) and Gran Turismo 7 01.710.000's render-size immediates (Scale of 2160p, up
# to 100: above 2160 is its 8K path). Fixed every RENDER_RES_HEIGHTS. Value: (the game's own height, the largest Scale,
# whether it has a Cinematic mode, which Scale leaves alone).
RENDER_RES_MODE = {("PPSA01341", "01.007.000"): (1440, 150, True), ("PPSA01317", "01.710.000"): (2160, 100, False)}
RENDER_RES_MODE_MARK = b"render mode table: %s, KYTY_RENDER_RESOLUTION="
# Saros 01.005.002: Unreal Engine's dynamic-resolution bounds, live (loader/renderDrsBounds.h), the game's 900p..1296p:
# Scale and Fixed set the upper bound (2160 .. 720). A Kyty with RENDER_RES_FLOOR_MARK also takes the lower bound, the
# Lowest row: ",min:<height>" after the value ("scale:75,min:540", "game,min:720"), one of RENDER_RES_FLOOR_HEIGHTS;
# none: the game's 900p (capped at the upper bound). Before that Kyty, Scale scaled both bounds.
RENDER_RES_BOUNDS = ("PPSA07631", "01.005.002")
RENDER_RES_BOUNDS_MARK = b"Saros 01.005.002"  # (the title's label in kTitles; older builds: inside their log line)
# Every title of that backend (renderDrsBounds.cpp kTitles): the binary's mark, the game's own upper limit and lower
# limit as heights at the 4K output. PPSA10112 01.000.001: dynamic 1296p..2160p.
# PPSA13195 01.014.001: 1080p..1440p in its Balanced mode (4K output).
RR_UPSCALE_TARGET_MARK = b"render drs bounds: upscale target"  # renderDrsBounds.cpp: the Upscale to row on its titles
RENDER_RES_BOUNDS_ALL = {
    RENDER_RES_BOUNDS: (RENDER_RES_BOUNDS_MARK, 1296, 900),
    ("PPSA10112", "01.000.001"): (b"PPSA10112 01.000.001", 2160, 1296),
    ("PPSA13195", "01.014.001"): (b"PPSA13195 01.014.001", 1440, 1080),
}
RENDER_RES_FLOOR_MARK = b"max %.3f %% (%.0fp to "
RENDER_RES_FLOOR_HEIGHTS = (1296, 1080, 900, 810, 720, 648, 540, 450)
RENDER_RES_GAME_FLOOR = 900
# Astro Bot 01.019.000: its own Fixed Resolution setting holds one of its tiers, live (loader/renderFixedTier.h);
# Fixed only, 2160 / 1872 / 1368 (the PS5's gameplay cap). A Kyty with the resize mark also offers the heights between
# them (tier 3 resized at start), RENDER_RES_TIER_OFFERED.
RENDER_RES_TIER = ("PPSA21564", "01.019.000")
RENDER_RES_TIER_MARK = b"render fixed tier: Astro Bot 01.019.000"
RENDER_RES_TIER_HEIGHTS = (2160, 1872, 1368)
# A kyty_emulator that reads KYTY_AMM_WINMAP (the BC-250 window map) has this log line.
AMM_WINMAP_MARK = b"[amm-winmap] on: "
# A kyty_emulator that reads KYTY_DMEM_WINMAP / KYTY_DMEM_WINMAP_RANGES (windows over direct memory below the AMM
# range) has this log line.
DMEM_WINMAP_MARK = b"[dmem-winmap] on (mode "
# A kyty_emulator that writes KYTY_STATUS_SHM (flip intervals for the USB status panel) has this log line.
STATUS_SHM_MARK = b"status shm: flip intervals in "
RR_COMPOSITE_MARK = b"the render mode table wrote no render size"
CINEMATIC_SCALE_MARK = b"would scale it too"
# Rows of switches newer than a Kyty may be: a log format each brings.
VRR_ANCHOR_MARK = b"counted from their due time (KYTY_VRR_ANCHOR="
VRR_TELL_MARK = b"KYTY_VRR_TELL_TITLE=1: the title is told"
# What amdgpu says of each connector's variable refresh range (its debug files, which root may read).
VRR_RANGE_FILES = "/sys/kernel/debug/dri/*/*/vrr_range"
VBLANK_FOLLOW_MARK = b"KYTY_VBLANK_FOLLOW"
DISPLAY_PACE_MARK = b"KYTY_DISPLAY_PACE"
PRESENT_TILED_IMPORT_MARK = b"presenter: KYTY_PRESENT_TILED_IMPORT: "
PRESENT_IMPORT_GTT_MARK = b"presenter: KYTY_PRESENT_IMPORT_GTT=1: "
# KYTY_FRAMEGEN=mako (makoSwitches.h): MAKO FG by Eugenio Segala in its own program; its rows need that Kyty.
MAKO_FG_MARK = b"[MAKO FG] context "
FG_PACE_MARK = b"KYTY_FRAMEGEN_PACE"  # (one that knows only the former names paces MAKO FG alone)
# The DCC import row needs a Kyty whose carve waits for a driver that offers the modifier (8123a3af8): older
# builds carve the DCC buffers on any driver.
PRESENT_DCC_IMPORT_MARK = b"the presenter's driver does not offer the DCC import modifier"
STOP_SKIP_KFD_MARK = b"stop: KFD queues left to process exit"
# Builds where fallbacks are ticked without an overlay unless KYTY_FALLBACK_TICK=0 (gameMenu.cpp GameMenuIdleTick).
FALLBACK_TICK_MARK = b"game menu: KYTY_FALLBACK_TICK=0: "
# A kyty_emulator with the controller-glyph switch (KYTY_PAD_GLYPHS, loader/padGlyphs.h) names it in a log line. It acts
# only for a title with a recipe there (Ppsa38500V01002001 in padGlyphs.cpp); the row is shown only for those titles.
PAD_GLYPHS_MARK = b"KYTY_PAD_GLYPHS="
PAD_GLYPHS_TITLES = ("PPSA38500",)
RENDER_RES_TIER_RESIZE_MARK = b"render fixed tier: tier 3 resized to"
RENDER_RES_TIER_OFFERED = (2160, 1872, 1800, 1656, 1440, 1368, 1296, 1080, 720)
# MastaG's kytyps5-native-git package (pacman, bc250-emulators): the program in /usr/lib/kytyps5-native,
# run through /usr/bin/kytyps5-run, which copies it to ~/.local/share/KytyPS5-Native/package and runs it
# there. pacman updates it.
PACKAGE_DIR = "/usr/lib/kytyps5-native"
PACKAGE_RUNNER = "/usr/bin/kytyps5-run"
PACKAGE_COPY = os.path.join(SHARE, "package")
# Present (holding the release tag) while a newer release is out: the launch wrapper has Kyty say so
# when a game starts.
UPDATE_FLAG = os.path.join(CONFIG_DIR, "update-available")
# Present while games run in SDR (the HDR toggle off). Absent, as by default, the launch wrapper passes
# --hdr when gamescope outputs HDR (Steam's display setting).
SDR_FLAG = os.path.join(CONFIG_DIR, "sdr")
# The PS5 user name games see (the launch wrapper's --user-name): USER_NAME_FILE holds a name typed in the row (its first
# line); without it USER_NAME_STEAM (empty) takes the Steam name. Neither: Kyty's own name. USER_NAME_OFF is the
# hand-typed file set aside while another choice is made, so the row never deletes it.
USER_NAME_FILE = os.path.join(CONFIG_DIR, "user-name")
USER_NAME_STEAM = os.path.join(CONFIG_DIR, "user-name-steam")
USER_NAME_OFF = os.path.join(CONFIG_DIR, "user-name.off")
USER_NAME_MODES = ("kyty", "steam", "custom")
# Before HDR became the default, the toggle turned it on with this flag; it is removed when the toggle
# is used and does nothing any more.
OLD_HDR_FLAG = os.path.join(CONFIG_DIR, "hdr")
# A game's add-ons (DLC and licences), a file per title id with a label on each line: the launch
# wrapper tells Kyty the game has them. A game can wait forever for one it was sold with.
ADDCONT_DIR = os.path.join(CONFIG_DIR, "addcont")
ADDCONT_HEAD = "# Add-ons Kyty tells this game it has. Switch them in the Decky plugin: Games, the game's menu.\n"
# A game's patches (cheats), a file per title id that the launch wrapper gives Kyty with --game-patch:
# there while any of them is switched on. They come from a public collection, a file per game version.
PATCHES_DIR = os.path.join(CONFIG_DIR, "patches")
# A game's present mode, a file per title id holding the one word, there only while the game does not
# use Kyty's default: the launch wrapper gives it to Kyty with --present-mode. The first is the default;
# the wrapper also takes Immediate, written by hand.
PRESENT_DIR = os.path.join(CONFIG_DIR, "present-mode")
PRESENT_MODES = ("Mailbox", "Fifo")
# While a game runs the wrapper turns Decky's plugins off (kytyps5-decky.py). The names of the ones to leave on, a
# line each (a * line: all of them); this plugin is always left on.
KEEP_PLUGINS = os.path.join(CONFIG_DIR, "keep-plugins")
# The refresh rate Kyty gives the games, in Hz (--vblank-frequency): vblank-default for every game and, for
# a game, vblank/<title id>, which wins. Without either Kyty follows the screen (since dev 735a1ab09: gamescope's
# rate, 119 Hz or more = 120, else 60; an older Kyty then runs 60). A game gets 120 only when it asks for the
# PS5's 120 Hz output mode itself.
VBLANK_DEFAULT = os.path.join(CONFIG_DIR, "vblank-default")
VBLANK_DIR = os.path.join(CONFIG_DIR, "vblank")
VBLANK_RATES = ("60", "90", "120")
# The audio output's channels (KYTY_AUDIO_CHANNELS): 2, 6, 8 or auto, in audio-default and, for a game, in
# audio/<title id>, which wins.
AUDIO_DEFAULT = os.path.join(CONFIG_DIR, "audio-default")
# Kyty's switches for every game (the flag manager); the wrapper reads it below a game's own env file, the
# in-game menu and the title's defaults.
ENV_DEFAULT = os.path.join(CONFIG_DIR, "env-default")
# Controller profiles, one file per kind of controller (Kyty's src/libs/padProfiles.h has the format; the in-game Home
# menu writes them). The plugin sets only the strengths and switches below, keeps every other line (mappings, lines of
# other games, comments) and writes only while no game runs.
PAD_DIR = os.path.join(CONFIG_DIR, "controllers")
PAD_KINDS = ("steam", "dualsense", "xbox")
PAD_KIND = re.compile(r"steam|dualsense|xbox|headset|usb-[0-9a-f]{4}-[0-9a-f]{4}")
PAD_PERCENT = {"vibration": (0, 100), "trigger_effects": (0, 100), "speaker_volume": (0, 200), "trackpad_click": (0, 200),
               "light_brightness": (10, 100), "stick_dead_zone": (0, 30), "trigger_start": (0, 50),
               "trigger_end": (50, 100)}  # key: least, most
PAD_SWITCHES = ("grip_speaker", "receiver_mono")
# Mappings (padProfiles.cpp kSources / kTargets): "map.<source>=<target>" for every game, "<title id>.map.<source>="
# for one game, over the every-game line and over the shipped title-defaults' "controllers" block.
TITLE_ID = re.compile(r"[A-Z]{4}[0-9]{5}")
PAD_SOURCES = ("South", "East", "West", "North", "LeftShoulder", "RightShoulder", "LeftTrigger", "RightTrigger",
               "LeftStick", "RightStick", "LeftPaddle1", "RightPaddle1", "LeftPaddle2", "RightPaddle2", "DpadUp",
               "DpadDown", "DpadLeft", "DpadRight", "Back", "Start", "Touchpad", "Misc1")
PAD_TARGET = re.compile(r"Disabled|Cross|Circle|Square|Triangle|L1|R1|L3|R3|Options|TouchPad|GyroToggle|Up|Down|Left|Right|"
                        r"[LR]2(?:@(?:25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9]))?")


def _pad_kinds():
    """steam, dualsense, xbox, a headset's controllers with KytyLink on, then the other files there are (at most 32)."""
    try:
        found = sorted(n for n in os.listdir(PAD_DIR) if PAD_KIND.fullmatch(n) and n not in PAD_KINDS)
    except OSError:
        found = []
    if _kytylink_on() and "headset" not in found:
        found.insert(0, "headset")
    return list(PAD_KINDS) + found[:32]


# Kyty that reads "<title id>.<key>=" strength and switch lines (pad session, branch pad-game-strengths) logs this.
PAD_GAME_STRENGTHS = b"per-game strengths and switches for"
# Kyty that knows the light brightness and the dead zones has their keys; an older one would ignore the lines.
PAD_SHAPING = b"stick_dead_zone"
PAD_SHAPING_KEYS = ("light_brightness", "stick_dead_zone", "trigger_start", "trigger_end")


def _pad_value_refused(key, value):
    """Why a strength or switch cannot be set to this value (None: no line); "" when it can."""
    if key in PAD_PERCENT:
        least, most = PAD_PERCENT[key]
        ok = value is None or (isinstance(value, str) and value.isdecimal() and least <= int(value) <= most)
    else:
        ok = key in PAD_SWITCHES and value in (None, "0", "1")
    if not ok:
        return "not a value for that setting"
    if key in PAD_SHAPING_KEYS and not _binary_has(_emulator(), PAD_SHAPING):
        return "the Kyty in use does not have this setting"
    return ""


def _pad_game_values(path, tid):
    """This game's strength and switch lines of a profile: {key: value}."""
    out = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read(1 << 20)
    except OSError:
        return out
    for line in text.splitlines():
        line = line.rstrip("\r ")
        key, eq, value = line.partition("=")
        if eq and key.startswith(tid + ".") and key[len(tid) + 1:] in (*PAD_PERCENT, *PAD_SWITCHES):
            out[key[len(tid) + 1:]] = value
    return out


def _pad_maps(path, tid):
    """The every-game and this game's mapping lines of a profile: ({source: target}, {source: target})."""
    every, game = {}, {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read(1 << 20)
    except OSError:
        return every, game
    for line in text.splitlines():
        line = line.rstrip("\r ")
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        if key.startswith("map.") and value:
            every[key[4:]] = value
        elif tid and key.startswith(tid + ".map.") and value:
            game[key[len(tid) + 5:]] = value
    return every, game
# Kyty's switches, and the two switches of the launch wrapper the flag manager offers: KYTYPS5_OOM_ADJ (kytyps5-run.sh
# oom_adj, the OOM killer's oom_score_adj for Kyty) and KYTYPS5_TRINITY (PS5 Pro mode, --trinity; per game only); the
# wrapper's other KYTYPS5_ names stay with the env file.
FLAG_NAME = re.compile(r"KYTY_[A-Z0-9_]{1,64}|KYTYPS5_OOM_ADJ|KYTYPS5_TRINITY")
OOM_ADJ_WRAPPER_MARK = "oom_adj() {"
TRINITY_WRAPPER_MARK = "KYTYPS5_TRINITY"
FLAG_VALUE = re.compile(r"[A-Za-z0-9_.,:/+-]{1,128}")
# Switches that were called something else: a file may still hold the former name, which Kyty takes where the new one is not set. Read as the new
# one. When that is written the former line goes, in a game's menu file only after one more release (set_image_option).
FLAG_FORMER = {"KYTY_UPSCALER_EXACT_INPUTS": "KYTY_PPSA38500_TEMPORAL", "KYTY_FRAMEGEN_PACE": "KYTY_MAKO_FG_PACE",
               "KYTY_FRAMEGEN_PACE_LEAD": "KYTY_MAKO_FG_PACE_LEAD", "KYTY_FRAMEGEN_DRAW_AHEAD": "KYTY_MAKO_FG_DRAW_AHEAD",
               "KYTY_FRAMEGEN_PACE_LOG": "KYTY_MAKO_FG_PACE_LOG"}
# Names the wrapper sets itself and does not take from env-default.
# (The run script's OWN set; tests/test_settings.py WrapperOwnTest checks that the two agree.)
FLAG_WRAPPER_OWN = {"KYTY_UPSCALER", "KYTY_UPSCALE_PRESET", "KYTY_UPSCALE_OUTPUT", "KYTY_UPSCALER_PROFILE", "KYTY_FRAMEGEN",
                    "KYTY_FLIP_RATE", "KYTY_MENU_SETTINGS", "KYTY_RENDER_PRESET_PATCH",
                    "KYTY_RENDER_RESOLUTION", "KYTYPS5_TRINITY"}
AUDIO_DIR = os.path.join(CONFIG_DIR, "audio")
# The console language a game runs in, by its code (one of TROPHY_LOCALES, Kyty's console languages): the game's own
# file, and the one for every game. Without either the wrapper takes Steam's language from the shortcut.
LANGUAGE_DIR = os.path.join(CONFIG_DIR, "language")
LANGUAGE_DEFAULT = os.path.join(CONFIG_DIR, "language-default")
# Whether a game finds a VR headset when one comes (the wrapper's --vr and KYTY_VR_LINK), vr/<title id>: "automatic" or
# "off"; no file is automatic for a game that supports VR, "on" is what automatic was called before. The Home menu's
# "VR headset" row writes it too.
VR_DIR = os.path.join(CONFIG_DIR, "vr")
VR_MODES = ("off", "automatic")
# KytyLink, for the whole system: "on", or no file for off. Until there is a service the wrapper opens the link with a game
# whose VR headset row is not off.
KYTYLINK = os.path.join(CONFIG_DIR, "kytylink")
KYTYLINK_LIBRARY = "libpyrowave-shared.so.1"  # the codec of its pictures, not in every Kyty (docs/VR.md)
# The in-game menu's choices, ~/.config/KytyPS5-Native/menu/<title id>: KYTY_UPSCALER, KYTY_FRAMEGEN and
# KYTY_FLIP_RATE lines Kyty writes when they are switched on its Upscaling page; the launch wrapper reads
# them at the next start, over the game's title-defaults and under its env file. The game page sets the
# upscaler and the flip rate cap there as well, so the last change, here or in the game, wins.
MENU_DIR = os.path.join(CONFIG_DIR, "menu")
LUT_DIR = os.path.join(CONFIG_DIR, "lut")
# Post-processing per game (Kyty's Home menu "Picture" page), in the game's menu file: (lowest, highest, step,
# neutral). A neutral value is the stage off and gets no line; LUT_MIX gets one whenever the game has a LUT file
# (lut/<title id>.cube, which the wrapper passes as KYTY_POSTFX_LUT), 100 when it has none.
POSTFX = {
    "KYTY_POSTFX_SHARPEN": (0, 100, 10, 0),
    "KYTY_POSTFX_DEBAND": (0, 3, 1, 0),
    "KYTY_POSTFX_SATURATION": (0, 200, 10, 100),
    "KYTY_POSTFX_VIBRANCE": (-100, 100, 10, 0),
    "KYTY_POSTFX_CONTRAST": (50, 150, 5, 100),
    "KYTY_POSTFX_GAMMA": (50, 200, 5, 100),
    "KYTY_POSTFX_BRIGHTNESS": (50, 200, 5, 100),
    "KYTY_POSTFX_LUT_MIX": (0, 100, 25, 100),
}
# PPSA38500 graphics settings (David Mora Sanchez's (dmorazasanchez) engine, fork commit e1dbd8364, ported to Kyty):
# on for PPSA38500 01.002.001, reading graphics/<title id>.graphics.json (Kyty makes it as {} when missing) or the file
# KYTY_GRAPHICS_SETTINGS in the game's env file names; KYTY_GRAPHICS_SETTINGS=0 (or off) turns it off. The file holds
# {"schema": "kyty-graphics-settings-v1", "title_id", "version", "values": {id: bool|number}}; a missing id is the
# game's own value. Kyty writes <file>.status.json while the game runs, for a file the env file names only. A Kyty
# with the engine holds the schema name.
GFX_TITLE, GFX_VERSIONS = "PPSA38500", ("01.002.001", "01.003.001")  # (graphicsSettings.cpp Builds(), runtimeLinker.cpp kLiveSites)
# Another region's ID of a title whose Kyty features are keyed by one ID (beta/image-options.json "region_of"; the run
# script's REGION_OF; tests compare all three): its rows and files are that title's (gaps.md G17). Kyty checks the
# version and the executable's bytes itself; the plan file then says what works.
TITLE_REGION_OF = {"PPSA01547": "PPSA38500", "PPSA29660": "PPSA38500", "PPSA01342": "PPSA01341"}


def _canon(tid):
    return TITLE_REGION_OF.get(tid, tid)


# The flag manager's rows and values that act only on some titles (gaps.md G43): their "supports" key (`needs` of a row
# or a value in src/flagcatalog.ts) and the title IDs they act on. A game's page offers them only for those titles (a
# region's ID counts as its title); the page for every game offers them and names the titles once ("Applies to",
# get_flags' "flag_titles"), except the keys in FLAG_TITLES_GAME_ONLY. A key Kyty itself must have (a log format in the
# binary) stays false where it lacks it. Kyty checks the version itself. tests/test_settings.py FlagTextTest checks
# that no other title's name shows on a game's page.
FLAG_TITLES = {
    "pad_glyphs": PAD_GLYPHS_TITLES,  # KYTY_PAD_GLYPHS: titles with a recipe
    "live_render_scale": (GFX_TITLE,),  # KYTY_LIVE_RENDER_SCALE (loader/liveRenderScale.h)
    "live_render_scale_sync": (GFX_TITLE,),
    "exact_inputs": (GFX_TITLE,),  # KYTY_UPSCALER_EXACT_INPUTS: titles whose upscaler profile has taa.exact_inputs
    "pssr_hlx": (GFX_TITLE,),  # KYTY_NATIVE_PSSR=hlx-hdr: titles with a PSSR recipe
    "pssr_live_fov": (GFX_TITLE,),  # KYTY_PSSR_FG_LIVE_FOV: acts only with KYTY_PSSR_BASE
    "pssr_cb_sil": (GFX_TITLE,),  # KYTY_PSSR_CB_SIL: its PSSR route (pssr_pack.s)
    "pssr_tonemap_bridge": (GFX_TITLE,),  # KYTY_PSSR_TONEMAP_BRIDGE: its PSSR route
    "rr_mode": tuple(t for t, _ in RENDER_RES_MODE),  # KYTY_RENDER_MODE_TABLE (loader/renderModeTable.cpp)
    "rr_composite": tuple(t for t, _ in RENDER_RES_MODE),  # KYTY_UPSCALER_RR_COMPOSITE: needs the mode table's size
    "cinematic_scale": ("PPSA01341",),  # KYTY_RENDER_SCALE_CINEMATIC: the mode table's Cinematic stubs
    "rr_step": (RENDER_RES_STEP[0],),  # KYTY_RENDER_STEP_TABLE
    "rr_bounds": tuple(t for t, _ in RENDER_RES_BOUNDS_ALL),  # KYTY_RENDER_DRS_BOUNDS, KYTY_RENDER_DRS_LOCK
    "rr_upsampling": ("PPSA10112",),  # KYTY_RENDER_DRS_UPSAMPLING (renderDrsBounds.cpp kTitles upsample_obj)
    "rr_tier": (RENDER_RES_TIER[0],),  # KYTY_RENDER_FIXED_TIER
    # KYTY_DMEM_WINMAP_RANGES: the range traced for each title (default-candidates.md, 2026-12-12)
    "dmem_range_1000000000": (RENDER_RES_BOUNDS[0],),
    "dmem_range_8000000000": ("PPSA26344",),
    "dmem_range_2000000000": ("PPSA34056",),
    "dmem_range_2000000000_one": ("PPSA13195",),
}
# Those of KYTY_PSSR_BASE come from the files of the Kyty in use instead (_flag_titles): its switches, and the one that acts only where Kyty
# sets the render size there.
FLAG_TITLES_PSSR, FLAG_TITLES_PSSR_SCALE = ("pssr_base", "pssr_base_free"), ("pssr_live",)
FLAG_TITLES_GAME_ONLY = ("pad_glyphs",)  # per game only (applies at game start)
GFX_SCHEMA = "kyty-graphics-settings-v1"
GFX_DIR = os.path.join(CONFIG_DIR, "graphics")
_TIERS = ("Low", "Medium", "High", "Ultra")


def _gfx(id_, group, label, desc, kind, lo, hi, step, unit="", restart=False, choices=None):
    return {"id": id_, "group": group, "label": label, "desc": desc, "kind": kind, "lo": lo, "hi": hi, "step": step,
            "unit": unit, "restart": restart, "choices": list(choices or ())}


# graphicsSettings.cpp Catalog(): ids, kinds, ranges, steps, units, which need a restart.
GFX = [
    _gfx("lod_scale", "LOD & Draw Distance", "Geometry LOD scale", "World geometry LOD switch distance", "float", 0.5, 1.5, 0.05, "x"),
    _gfx("small_cull_threshold", "LOD & Draw Distance", "Small object cull threshold", "Screen-size cull threshold for small objects; higher culls sooner", "float", 0.5, 3.0, 0.1, "x"),
    _gfx("vehicle_lod_bias", "LOD & Draw Distance", "Vehicle LOD bias", "Vehicle mesh LOD bias", "float", -1.0, 2.0, 0.1),
    _gfx("lod_fade_distance", "LOD & Draw Distance", "LOD fade distance", "Scales the 7 LOD fade bands from the game's values; shown as the first band", "float", 5.0, 40.0, 2.5, "m"),
    _gfx("light_cutoff_distance", "LOD & Draw Distance", "Local light draw distance", "Local light and light shadow cutoff", "float", 200.0, 1500.0, 50.0, "m"),
    _gfx("lod_lock", "LOD & Draw Distance", "Lock timecycle LOD multipliers (1.0x)", "Area and timecycle LOD multipliers read 1.0 instead", "toggle", 0, 1, 1, restart=True),
    _gfx("tex_lod_scale", "Texture Streaming", "Texture LOD distance scale", "Scales the 13 texture LOD bands from the game's values", "float", 0.5, 1.5, 0.1, "x"),
    _gfx("max_tex_upgrades", "Texture Streaming", "Max texture upgrades per frame", "Streaming mip upgrades per frame", "int", 1, 16, 1),
    _gfx("directional_shadow_map", "Shadows", "Directional shadow map size", "More GPU memory at higher sizes", "selector", 0, 3, 1, restart=True, choices=("1280", "1536", "2048", "4096")),
    _gfx("soft_shadow_filter", "Shadows", "Soft shadow filter", "Soft shadow filter kernel", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("world_height_shadows", "Shadows", "World height shadows", "Cascade count 1-8 and distance 50-400 m together", "float", 0.0, 1.0, 0.25),
    _gfx("shadow_particle", "Shadows", "Particle shadows", "Particles cast shadows", "toggle", 0, 1, 1),
    _gfx("shadow_alpha_tinted", "Shadows", "Alpha-tinted shadows", "Alpha-tinted shadow rendering", "toggle", 0, 1, 1),
    _gfx("reflection_map_size", "Reflections & Volumetrics", "Environment reflection map", "Reflection cubemap size", "selector", 0, 1, 1, restart=True, choices=("128", "256")),
    _gfx("reflection_tree_clip", "Reflections & Volumetrics", "Reflection tree clip distance", "Trees beyond this are clipped in reflections", "float", 0.5, 10.0, 0.5, "m"),
    _gfx("volumetrics_raymarch", "Reflections & Volumetrics", "Volumetrics raymarch quality", "Volumetric fog and cloud raymarch tier", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("volumetrics_lighting", "Reflections & Volumetrics", "Volumetrics lighting quality", "Volumetric lighting tier", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("tree_tessellation", "Vegetation, Terrain & Hair", "Tree tessellation", "Tree trunk and branch tessellation", "toggle", 0, 1, 1),
    _gfx("terrain_quality", "Vegetation, Terrain & Hair", "Terrain quality", "Terrain detail tier", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("tessellation_scale", "Vegetation, Terrain & Hair", "Tessellation scale", "Tessellation factor scale", "float", 0.0, 1.5, 0.25, "x"),
    _gfx("ped_fur_lod_dist", "Vegetation, Terrain & Hair", "Character fur/hair LOD distance", "Distance at which character fur and hair simplify", "float", 5.0, 40.0, 2.5, "m"),
    _gfx("hair_sim_quality", "Vegetation, Terrain & Hair", "Hair simulation quality", "Hair simulation tier", "selector", 0, 3, 1, restart=True, choices=_TIERS),
    _gfx("decal_quality", "Vegetation, Terrain & Hair", "Decal quality", "Surface decal tier", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("ambient_lighting_quality", "Vegetation, Terrain & Hair", "Ambient lighting quality", "Ambient lighting tier", "selector", 0, 3, 1, choices=_TIERS),
    _gfx("bvh_quality", "Ray Tracing", "RT BVH geometry quality", "Ray tracing BVH quality tier", "selector", 0, 3, 1, restart=True, choices=_TIERS),
    _gfx("rt_dynamic_shadows", "Ray Tracing", "RT dynamic shadows", "Ray traced dynamic shadows", "toggle", 0, 1, 1),
    _gfx("rt_lod_light_shadows", "Ray Tracing", "RT LOD light shadows", "Ray traced shadows on distant LOD lights", "toggle", 0, 1, 1, restart=True),
    _gfx("motion_blur", "Post-Processing", "Motion blur", "Motion blur on or off", "toggle", 0, 1, 1),
    _gfx("motion_blur_scale", "Post-Processing", "Motion blur strength", "Motion blur scale", "float", 0.0, 1.5, 0.1, "x"),
    _gfx("sharpen_enabled", "Post-Processing", "In-game sharpening", "The game's sharpening pass; the game can undo this when it applies its settings, and the pass also needs its strength above 0", "toggle", 0, 1, 1),
    _gfx("sharpen_intensity", "Post-Processing", "Sharpening multiplier", "Multiplies the game's sharpening strength, so it does nothing while that is 0", "float", 0.0, 1.0, 0.05),
]
GFX_BY_ID = {g["id"]: g for g in GFX}


def _gfx_value_ok(g, value):
    """Whether `value` is one the engine takes for `g` as the plugin writes it: a bool for a switch, an integer
    index or count, a number on the step for the sliders; within the range."""
    if g["kind"] == "toggle":
        return isinstance(value, bool)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not g["lo"] <= value <= g["hi"]:
        return False
    if g["kind"] in ("selector", "int"):
        return float(value).is_integer()
    return abs((value - g["lo"]) / g["step"] - round((value - g["lo"]) / g["step"])) < 1e-6


def _json_read(path):
    try:
        with open(path, encoding="utf-8") as f:
            doc = json.loads(f.read(1 << 20))
    except (OSError, ValueError):
        return None
    return doc if isinstance(doc, dict) else None


def _json_write_user(path, doc):
    """Writes `doc` to a file in the user's config as the user, through a new file and a rename."""
    _write_file(path, json.dumps(doc, indent=2) + "\n")


def _gfx_path(tid):
    """The settings file Kyty reads for the game (the one its env file names, else Kyty's default file) and whether
    the engine is on: off only when the env file sets KYTY_GRAPHICS_SETTINGS=0 or off (graphicsSettings.cpp)."""
    named = _keys_read(os.path.join(ENV_DIR, tid)).get("KYTY_GRAPHICS_SETTINGS", "")
    default = os.path.join(GFX_DIR, _canon(tid) + ".graphics.json")  # (Kyty's file: graphicsSettings.cpp kTitleId)
    if named.strip().lower() in ("0", "off"):
        return default, False
    return (named or default), True


def _in_config(path):
    """Whether `path` is a file in the user's Kyty config: the only place the plugin (root) reads or writes a
    settings file an env file names."""
    base = os.path.realpath(CONFIG_DIR)
    return os.path.isabs(path) and os.path.realpath(os.path.dirname(path)).startswith(base + os.sep)


# The wrapper reads KYTY_POSTFX_* from the menu file since the postfx change; an older one ignores them there.
POSTFX_MARKER = "k.startswith('KYTY_POSTFX_')"
# The image pipeline's rows (beta/image-options.json, bundled into the game page): the menu-file key of each and its values, "" for one that has no line.
# BEGIN image-options: written by tools/image-options/gen_image_options.py from beta/image-options.json
IMAGE_ROWS = {
    "KYTY_RENDER_RESOLUTION": ("game", "scale", "fixed"),
    "KYTY_UPSCALER": ("game", "fsr3", "qssr", "hlx_fsr4", "hlx_fsr4_full", "hlx_dlss_e"),
    "KYTY_IMAGE_SOURCE": ("standard", "pssr"),
    "KYTY_SHARPEN": ("game", "off", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10"),
    "KYTY_HLX_DESPECKLE": ("0", "1", "2"),
    "KYTY_FRAMEGEN": ("off", "fsr3", "fsr3_dynamic", "mako", "mako_dynamic", "native_motion"),
    "KYTY_UPSCALE_OUTPUT": ("1080", "1440", "1800", ""),
    "KYTY_FLIP_RATE": ("title", "0", "40", "1", "2"),
    "KYTY_HLX_BACKEND": ("d3d12", "vulkan"),
    "KYTY_MAKO_FG_VARIANT": ("flow", "game", "program"),
    "KYTY_FRAMEGEN_DRAW_AHEAD": ("1", "0"),
    "KYTY_MAKO_FG_HUD_MASK": ("1", "0"),
    "KYTY_FRAMEGEN_PACE_LEAD": ("1", "0"),
    "KYTYPS5_TRINITY": ("0", "1"),
}
# END image-options
# Of the upscalers those that begin with hlx_ run in the HLX helper and need its files; fsr3 is FidelityFX FSR 3.1 in Kyty itself.
UPSCALERS = IMAGE_ROWS["KYTY_UPSCALER"]


def _kyty_upscaler(v):
    return v != "game" and v in UPSCALERS


# A kyty_emulator with FSR 3.1.4 (Kyty) holds the FSR 3.1 server's log event name; an older one does not know "fsr3".
FSR3_MARK = b"fsr3_context"
# HLX FSR 4 Full (hlx_fsr4_full): a kyty_emulator that knows it holds its key; the wrapper unpacks it from the HelixSR
# release's HelixSR Scaler folder (HLX_FULL_MEMBER, which a wrapper that does so names) into hlx/dlls/hlx-full. Offered
# with both, when that DLL is there or the release the wrapper unpacks from has it.
HLX_FULL_MARK = b"hlx_fsr4_full"
HLX_FULL_WRAPPER_MARK = "HLX FSR 4 Full/ffx/"
HLX_FULL_MEMBER = "helixsr-scaler/OptiScaler/custom/HLX FSR 4 Full/ffx/amd_fidelityfx_upscaler_dx12.dll"
HLX_FULL_DLL = os.path.join(SHARE, "hlx/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll")
# HLX FSR 4's skip list (HelixSR 3.4.1): HLX_FSR_skip.txt next to its DLL, a line "tier <n> d3d12core <bytes>" for each
# prebuilt shader set ("tier") it leaves out because the game ended while that set was being built; <bytes> is the size
# of the d3d12core.dll (vkd3d-proton) it ran on, the HLX prefix's system32 copy. A wrapper with hlx_skip_guard names the
# list in the game's log and reads KYTY_HLX_SKIP_GUARD (drop the lines for another d3d12core.dll). The plugin shows the
# list and moves it aside to HLX_FSR_skip.txt.bak-<date> as the wrapper names its backups (the newest 3 of those kept),
# never while a game runs: HLX reads the file when its helper starts. HLX FSR 4 Full has no such list.
HLX_SKIP_FILE = os.path.join(SHARE, "hlx/dlls/hlx/HLX_FSR_skip.txt")
HLX_D3D12CORE = os.path.join(SHARE, "hlx/wine-prefix/drive_c/windows/system32/d3d12core.dll")
HLX_SKIP_WRAPPER_MARK = "def hlx_skip_guard("
# A wrapper with hlx_skip_retry reads KYTY_HLX_SKIP_RETRY: a line for the current d3d12core.dll gets one more try.
HLX_SKIP_RETRY_MARK = "def hlx_skip_retry("
HLX_SKIP_BACKUPS = 3
HLX_SKIP_BACKUP = re.compile(r"HLX_FSR_skip\.txt\.bak-\d{8}-\d{6}")
# KYTY_UPSCALER_SHARPNESS (FSR 3.1.4 (Kyty) only): "off" or RCAS sharpness 0.0..1.0 in tenths, as Kyty's menu writes it;
# none: the game's own choice. The wrapper reads it from the menu file with the FSR 3.1 change.
SHARPNESS = ("off",) + tuple(f"{i // 10}.{i % 10}" for i in range(11))
SHARPNESS_WRAPPER_MARK = "'KYTY_UPSCALER_SHARPNESS'"
# KYTY_HLX_DESPECKLE (an upscaler other than the game's own on a composite-route title, PPSA38500): 0 off, 2 specks and
# glints, as Kyty's menu writes it; none: 1, the 8-neighbour clamp. The wrapper reads it from the menu file since the
# despeckle row (2026-12-17); Kyty's menu changes it live.
DESPECKLE = ("0", "1", "2")
DESPECKLE_WRAPPER_MARK = "'KYTY_HLX_DESPECKLE'"
# KYTY_FLIP_RATE: "title" the game's own rate, 0 a flip every vblank, 1 every second, 2 every third, 40 forty frames a second (VRR on a 120 Hz screen).
FLIP_RATES = ("title", "0", "40", "1", "2")
# Render presets that fix the render size (a profile's runtime.taa.startup_render_presets): quality is the game's own
# size (2560x1440 for PPSA38500, as on a base PS5), balanced and performance render below it.
RENDER_PRESETS_BASE = ("quality", "balanced", "performance")
# The rest of the DLSS ratios (2026-12-11): dlaa and ultra_quality render above the PS5's size, ultra_performance
# below it. Offered only with a launch wrapper that applies them (an older one starts those at quality with HLX and
# leaves the game's own size with its TAA).
RENDER_PRESETS = ("dlaa", "ultra_quality") + RENDER_PRESETS_BASE + ("ultra_performance",)
RENDER_PRESETS_WRAPPER_MARK = "'dlaa', 'ultra_quality', 'quality', 'balanced', 'performance', 'ultra_performance'"
# Render and output resolution per game (the per-game-resolution change): the wrapper reads KYTY_UPSCALE_OUTPUT from
# the menu file and works out what each title offers (title-defaults "resolution", the profile's render patches,
# Ghost of Yotei's mapped table). "dynamic" is Ghost of Yotei's own scaling. Output heights: 4K (no line) is the
# game's own; the ones below it with Kyty's upscalers; 1080 with the game's own upscaler where a check run showed it works.
RESOLUTION_WRAPPER_MARK = "KYTY_MENU_OUTPUT_HLX"
# A wrapper that offers HLX output sizes with startup render patches (PPSA38500; Kyty sizes HLX's output on the
# composite route at or above the render height).
RESOLUTION_COMPOSITE_MARK = "hlx_comp = bool("
# ... and one that does so where Kyty writes the size into the game's mode table.
RESOLUTION_WRITTEN_MARK = "written = E.get('KYTY_UPSCALER_RR_COMPOSITE')"
UPSCALE_OUTPUTS = tuple(v for v in IMAGE_ROWS["KYTY_UPSCALE_OUTPUT"] if v)
# With one of Kyty's upscalers: all of them with a wrapper that has the list, else what the wrappers before it took.
KYTY_OUTPUTS_MARK = "KYTY_OUTPUTS = ('1800', '1440', '1080')"
# What the game page's rows write to the menu file (image-pipeline-design.md): IMAGE_ROWS, but None for the two that are set another way.
# Kyty writes what its resolver decided for a game to PLAN_DIR/<title id>.json (graphics/presentation/gameMenu.cpp
# PlanFileTick); the page greys options from it and, without it, asks to start the game once.
IMAGE_KEYS = {
    **IMAGE_ROWS,
    "KYTY_RENDER_RESOLUTION": None,  # (its own setter, set_render_resolution)
    "KYTYPS5_TRINITY": None,  # (Pro console mode: the game page's PS5 Pro mode row writes the env file; G28)
}
PLAN_DIR = os.path.join(os.environ.get("XDG_STATE_HOME") or os.path.join(HOME, ".local/state"), "KytyPS5-Native", "plan")
PLAN_MAX = 256 * 1024  # bytes read from a plan file at most


def _sharpen_start(menu):
    """The Sharpening row's value as Kyty reads it at start (Picture::Control::StartSharpen): KYTY_SHARPEN, else the
    former KYTY_UPSCALER_SHARPNESS (with a Kyty upscaler, or alone) or KYTY_POSTFX_SHARPEN (CAS), as steps 1-10."""
    if menu.get("KYTY_SHARPEN") in IMAGE_KEYS["KYTY_SHARPEN"]:
        return menu["KYTY_SHARPEN"]
    up, cas = menu.get("KYTY_UPSCALER_SHARPNESS"), menu.get("KYTY_POSTFX_SHARPEN")
    kyty = menu.get("KYTY_UPSCALER", "game") not in ("", "game")
    try:
        if up and (kyty or not cas):
            if up == "off":
                return "off"
            v = float(up)
            return "game" if not 0.0 <= v <= 1.0 else ("off" if round(v * 10) == 0 else str(round(v * 10)))
        if cas:
            v = int(cas)
            return "game" if v <= 0 else str(min(max(int(v / 10.0 + 0.5), 1), 10))
    except ValueError:
        pass
    return "game"


def _plan_steps(tid, backend):
    """The render rows' steps from Kyty's plan file (gaps.md G27): {"scales", "heights", "floors"} when the plan is this
    title's, its backend is `backend` and it lists them; else None (the lists below stand)."""
    try:
        with open(os.path.join(PLAN_DIR, tid + ".json"), encoding="utf-8") as f:
            data = json.loads(f.read(PLAN_MAX))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or data.get("schema") != "kyty-image-plan" or data.get("title") != tid or \
            not backend or data.get("backend") != backend:
        return None
    rows = {r.get("key"): r for r in data.get("rows") or [] if isinstance(r, dict)}
    vals = lambda k: [v.get("value") for v in (rows.get(k) or {}).get("values") or [] if isinstance(v, dict)][:32]
    num = lambda s, lo, hi: int(s) if isinstance(s, str) and s.isdigit() and lo <= int(s) <= hi else None
    scales = [n for v in vals("render_value") if v and v.startswith("scale:") and (n := num(v[6:], 1, 400)) is not None]
    heights = [n for v in vals("render_value") if v and v.startswith("fixed:") and (n := num(v[6:], 144, 4320)) is not None]
    floors = [n for v in vals("lowest") if (n := num(v, 144, 4320)) is not None]
    return {"scales": scales, "heights": heights, "floors": floors} if scales or heights else None


def _image_plan(tid):
    """The game page's image pipeline rows: Kyty's plan file for the game (None before its first start with a Kyty that
    writes one), the menu file's values of the rows' keys, the ones its env file pins (which win) or starts with, and what
    a start without a line uses ("defaults")."""
    plan = None
    try:
        with open(os.path.join(PLAN_DIR, tid + ".json"), encoding="utf-8") as f:
            data = json.loads(f.read(PLAN_MAX))
        if isinstance(data, dict) and data.get("schema") == "kyty-image-plan" and data.get("title") == tid:
            plan = data
    except (OSError, ValueError):
        pass
    menu = _names_now(_keys_read(os.path.join(MENU_DIR, tid)))
    env = _names_now(_keys_read(os.path.join(ENV_DIR, tid)))
    values = {k: menu[k] for k in IMAGE_KEYS if k in menu}
    if any(k in menu for k in ("KYTY_SHARPEN", "KYTY_UPSCALER_SHARPNESS", "KYTY_POSTFX_SHARPEN")):
        values["KYTY_SHARPEN"] = _sharpen_start(menu)
    # Stale (G47 G5): the menu or env file changed after Kyty last wrote the plan, so its greyed options and its
    # status (with what ran in place of what was asked) are from before the change.
    stale = False
    if plan is not None:
        def mtime(p):
            try:
                return os.path.getmtime(p)
            except OSError:
                return 0.0
        stale = max(mtime(os.path.join(MENU_DIR, tid)), mtime(os.path.join(ENV_DIR, tid))) > mtime(os.path.join(PLAN_DIR, tid + ".json"))
    return {"plan": plan, "values": values, "env_sets": {k: env[k] for k in IMAGE_KEYS if k in env and _env_pinned(env, k)},
            "env_starts": {k: env[k] for k in IMAGE_KEYS if k in env and not _env_pinned(env, k) and k not in menu},
            "defaults": _image_defaults(menu, env, _title_defaults(tid), plan), "stale": stale, "title_rates": _title_rates(tid, env)}


def _title_rates(tid, env):
    """The refresh rates the game can get, in Hz (Kyty's Vrr::OutputHz and TitleVblankHz): 60, and 120 in a 120 Hz mode of
    its own unless a lower rate is set by hand. The Frame rate cap row is said in fps of it."""
    hz = _vblank_read(os.path.join(VBLANK_DIR, tid)) or _vblank_read(VBLANK_DEFAULT)
    if hz is not None and hz != "120":
        return [int(hz)]
    shipped = _title_defaults(tid).get("env")
    for keys in (env, shipped if isinstance(shipped, dict) else {}, _keys_read(ENV_DEFAULT)):  # (the launch wrapper's order)
        if "KYTY_VBLANK_HIGH_RATE" in keys:
            return [120] if hz == "120" and keys["KYTY_VBLANK_HIGH_RATE"] == "always" else [60, 120]
    return [60, 120]


# What Kyty starts a row with when nothing sets its key.
IMAGE_KYTY_DEFAULTS = {
    "KYTY_UPSCALER": "game", "KYTY_IMAGE_SOURCE": "standard", "KYTY_SHARPEN": "game", "KYTY_HLX_DESPECKLE": "1", "KYTY_FRAMEGEN": "off",
    "KYTY_UPSCALE_OUTPUT": "", "KYTY_FLIP_RATE": "title", "KYTY_HLX_BACKEND": "d3d12",
    "KYTY_MAKO_FG_VARIANT": "flow", "KYTY_FRAMEGEN_DRAW_AHEAD": "1", "KYTY_MAKO_FG_HUD_MASK": "1", "KYTY_FRAMEGEN_PACE_LEAD": "1",
}


def _image_defaults(menu, env, defaults, plan):
    """What a start without a line in the menu file uses for each image row, taken in the launch wrapper's order (as its
    export(): the first value of a name stays): the env file's unpinned lines, the title defaults, env-default, Kyty's own.
    The title's output size counts only with one of Kyty's upscalers, its PSSR one only with the PSSR image source: so it
    depends on what those two rows start with (menu file, else their default)."""
    out = {}

    def take(key, value):
        if key in IMAGE_KYTY_DEFAULTS and value not in (None, ""):
            out.setdefault(key, str(value))

    for k, v in env.items():
        if not _env_pinned(env, k):
            take(k, v)
    for k, v in (defaults.get("env") if isinstance(defaults.get("env"), dict) else {}).items():
        take(k, v)
    take("KYTY_UPSCALER", _upscaler_default(defaults, plan))
    take("KYTY_FRAMEGEN", defaults.get("framegen"))
    starts = lambda k: (env.get(k) if _env_pinned(env, k) else "") or menu.get(k) or env.get(k) or ""
    upscaler = starts("KYTY_UPSCALER") or out["KYTY_UPSCALER"]
    if _kyty_upscaler(upscaler):
        size = lambda name: str(defaults.get(name) or "").split("x")[-1]
        if (env.get("KYTY_PSSR_BASE") or ("1" if starts("KYTY_IMAGE_SOURCE") == "pssr" else "")) == "1":
            take("KYTY_UPSCALE_OUTPUT", size("upscale_output_pssr"))
        take("KYTY_UPSCALE_OUTPUT", size("upscale_output"))
    for k, v in _names_now(_keys_read(ENV_DEFAULT)).items():
        if k not in FLAG_WRAPPER_OWN:
            take(k, v)
    out = {**IMAGE_KYTY_DEFAULTS, **out}
    if out["KYTY_UPSCALE_OUTPUT"] == "2160":
        out["KYTY_UPSCALE_OUTPUT"] = ""  # (4K, the option's value)
    return out


# ~/.config/KytyPS5-Native/env/<title id>: the game's own variables (NAME=VALUE lines, # comments), read
# last by the launch wrapper, so they win over everything above.
ENV_DIR = os.path.join(CONFIG_DIR, "env")
# The menu file and the env file (the launch wrapper, 2026-12-20): for a name the menu file may hold, its line wins over
# the env file's, which is then only what the game starts with while the menu file has no line. KYTYPS5_PIN=<names,
# comma-separated, or all> in the env file keeps the env file's value of those names ("env_sets": the rows say so);
# "env_starts": the env file's unpinned values of names the menu file does not hold.
ENV_NOTE_KEYS = ("KYTY_UPSCALER", "KYTY_FLIP_RATE", "KYTY_UPSCALE_PRESET", "KYTY_UPSCALE_OUTPUT", "KYTY_UPSCALER_SHARPNESS",
                 "KYTY_RENDER_RESOLUTION", "KYTY_HLX_DESPECKLE")


# What a row's "Standard" wrote before Kyty's own default changed (KYTY_NATIVE_GPU_PS5_REGS without align, 2026-12-27). A file
# that still holds it would now turn off what the default has on.
FLAG_FORMER_STANDARD = {"KYTY_NATIVE_GPU_PS5_REGS": "hqd,kfd_gds,shmem"}


def _keep_beside(path, suffix):
    """A copy of one of the user's files beside it, byte for byte; one that is there already stays. The copy's path."""
    to = path + suffix
    with _files_lock:
        with open(path, "rb") as f:
            data = f.read()
        try:
            # Root writes in the user's folder: never through a link put there.
            out = os.open(to, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644)
        except FileExistsError:
            return to
        with os.fdopen(out, "wb") as f:
            f.write(data)
        os.lchown(to, *_ids())
    return to


def _drop_former_standards():
    """Takes those lines out of env-default and every game's env file, once per PC: the row is at its default again, and
    the same words chosen or written after that stay. Only env-default and files named as a title id, never copies beside
    them; a line KYTYPS5_PIN names was meant and stays. Each file changed is kept beside it as it was."""
    if _load().get("former_standards_dropped"):
        return
    try:
        games = [os.path.join(ENV_DIR, name) for name in sorted(os.listdir(ENV_DIR)) if TITLE_ID.fullmatch(name)]
    except FileNotFoundError:
        games = []
    for path in [ENV_DEFAULT] + games:
        for name, value in FLAG_FORMER_STANDARD.items():
            keys = _keys_read(path)
            if keys.get(name) == value and not _env_pinned(keys, name):
                backup = _keep_beside(path, ".bak-align-default")
                _keys_write(path, name, None)
                decky.logger.info("%s: %s=%s was the old standard, now the default; the file as it was: %s", path, name, value, backup)
    with _settings() as s:
        s["former_standards_dropped"] = True


def _env_pinned(env, key):
    pins = {x.strip() for x in env.get("KYTYPS5_PIN", "").split(",") if x.strip()}
    return "all" in pins or key in pins or FLAG_FORMER.get(key) in pins


def _names_now(keys):
    """The lines of a file, each under the name it has now (FLAG_FORMER); of both names the new one counts."""
    out = dict(keys)
    for name, former in FLAG_FORMER.items():
        value = out.pop(former, None)
        if value is not None:
            out.setdefault(name, value)
    return out


# ~/.config/KytyPS5-Native/hdr/<title id>: "on" or "off", this game's HDR over the switch for all games
# (SDR_FLAG). Read by launch wrappers from this change on; an older one uses the switch for all games.
HDR_DIR = os.path.join(CONFIG_DIR, "hdr")
HDR_MODES = ("on", "off")
# Where the launch wrapper finds title-profiles and title-defaults: next to it, then the package's.
PACKAGE_SHARE = "/usr/share/kytyps5-native"
AUDIO_MODES = ("auto", "2", "6", "8")
PATCH_CACHE = os.path.join(decky.DECKY_PLUGIN_RUNTIME_DIR, "patches")
PATCH_SOURCE = "https://raw.githubusercontent.com/TeeKay87/HEN-Cheats-Collection/master/cheats/"
# Recommended kernel settings (README, tools/bc250-amdgpu): GTT 14 GiB, KFD queues without CWSR.
GRUB_CFG = "/etc/default/grub.d/kytyps5-native.cfg"
MODPROBE_CONF = "/etc/modprobe.d/kytyps5-native.conf"
LIMINE_CONF = "/etc/limine-entry-tool.d/kytyps5-native.conf"
GTT_PAGES = "3670016"
AMDGPU = {"sched_policy": "2", "vm_update_mode": "0", "cwsr_enable": "0"}
# The window map (KYTY_AMM_WINMAP, on by default in Kyty) and its page-table batch: off by default in linux-cachyos-bc250,
# so only asked for on a kernel that has them (_kernel_status looks for the parameter).
AMDGPU_WINMAP = {"bc250_winmap": "1", "bc250_winmap_onejob": "1"}


def _ids():
    import pwd
    pw = pwd.getpwnam(USER)
    return pw.pw_uid, pw.pw_gid


def _chown(path):
    uid, gid = _ids()
    for root, dirs, files in os.walk(path):
        for name in dirs + files:
            os.lchown(os.path.join(root, name), uid, gid)
    os.lchown(path, uid, gid)


def _mkdir_user(path):
    os.makedirs(path, exist_ok=True)
    # Every level under the home belongs to the user, not root.
    uid, gid = _ids()
    p = path
    while p.startswith(HOME + "/"):
        os.lchown(p, uid, gid)
        p = os.path.dirname(p)


def _plugin_names():
    """The names Decky knows the installed plugins by (their plugin.json), without this one."""
    root = os.path.dirname(decky.DECKY_PLUGIN_DIR)
    names = set()
    try:
        folders = os.listdir(root)
    except OSError:
        return []
    for folder in folders:
        try:
            with open(os.path.join(root, folder, "plugin.json")) as f:
                name = json.load(f).get("name")
        except (OSError, ValueError, AttributeError):
            continue
        if isinstance(name, str) and name and name != "KytyPS5-Native":
            names.add(name)
    return sorted(names, key=str.lower)


def _keep_read():
    """The names in keep-plugins; "*" in it stands for all of them."""
    try:
        with open(KEEP_PLUGINS) as f:
            lines = [line.strip() for line in f]
    except OSError:
        return set()
    return {line for line in lines if line and not line.startswith("#")}


def _keep_write(names):
    """keep-plugins holds these names; no file at all when there is none."""
    if not names:
        if os.path.lexists(KEEP_PLUGINS):
            os.remove(KEEP_PLUGINS)
        return
    _write_file(KEEP_PLUGINS, "".join(name + "\n" for name in sorted(names, key=str.lower)))


def _plugins_state():
    keep = _keep_read()
    return [{"name": n, "keep": "*" in keep or n in keep} for n in _plugin_names()]


# The small files the plugin writes, and the settings among them. Its calls run on Decky's loop and on worker threads at
# the same time, so each file is written whole through one new file beside it, one writer at a time.
_files_lock = threading.RLock()


def _while_busy(work):
    """work(), with plugin-busy.lock held: a game started meanwhile leaves Decky running (kytyps5-decky.py). The lock goes
    with this process, however it ends."""
    _mkdir_user(SHARE)
    fd = os.open(os.path.join(SHARE, "plugin-busy.lock"), os.O_RDONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_SH)
        return work()
    finally:
        os.close(fd)


def _write_file(path, text, user=True):
    """Puts `text` in place of what the file holds: whoever reads it meanwhile has the old or the new one, whole.
    user: the file belongs to the user (a folder of his that is missing is made), not to root."""
    if user:
        _mkdir_user(os.path.dirname(path))
    else:
        os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with _files_lock:
        if os.path.lexists(tmp):
            os.remove(tmp)
        # Root writes in the user's folder: never through a link put there.
        with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w",
                       encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
        if user:
            os.lchown(path, *_ids())


# The plugin's settings (SETTINGS) are changed in one way: with _settings() as s. _load is for reading alone.
_settings_lock = threading.Lock()


def _load():
    """The settings to read; {} when there are none yet or they cannot be read (the log says so)."""
    try:
        with open(SETTINGS, encoding="utf-8") as f:
            s = json.load(f)
        if isinstance(s, dict):
            return s
        why = "no JSON object"
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as e:
        why = str(e)
    decky.logger.error("settings %s not readable: %s", SETTINGS, why)
    return {}


@contextlib.contextmanager
def _settings():
    """The settings to change: read, handed out and saved under one lock, so that no change made at the same time is lost.
    Not saved when the block raises, nor when it changed nothing. No await and no second _settings() inside.
    A file that is there and is no JSON object in UTF-8 is set aside as settings.json.unreadable, not saved over; one that
    cannot be read at all (OSError) raises."""
    with _settings_lock:
        try:
            with open(SETTINGS, "rb") as f:
                data = f.read()
        except FileNotFoundError:
            data = b"{}"
        try:
            s = json.loads(data.decode("utf-8"))
        except ValueError:  # (UnicodeDecodeError is one)
            s = None
        if not isinstance(s, dict):
            os.replace(SETTINGS, SETTINGS + ".unreadable")
            decky.logger.error("settings %s held no JSON object: kept as %s.unreadable, started anew", SETTINGS, SETTINGS)
            s = {}
        before = json.dumps(s)
        yield s
        if json.dumps(s) != before:
            _write_file(SETTINGS, json.dumps(s, indent=1), user=False)


def _run(*cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    out = (p.stdout + p.stderr).strip()
    decky.logger.info("%s -> %d %s", " ".join(cmd), p.returncode, out[-500:])
    return p.returncode, out


def _ssl_context():
    # Decky's bundled Python has no CA certificates of its own: the system's bundle.
    for ca in ("/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"):
        if os.path.exists(ca):
            return ssl.create_default_context(cafile=ca)
    return ssl.create_default_context()


def _get(url, path=None):
    req = urllib.request.Request(url, headers={"User-Agent": "KytyPS5-Native-Decky"})
    with urllib.request.urlopen(req, timeout=60, context=_ssl_context()) as r:
        if path is None:
            return r.read()
        with open(path, "wb") as f:
            shutil.copyfileobj(r, f)
    return None


# MAKO FG's model (MAKO FG by Eugenio Segala, CC BY-NC 4.0): neither this plugin nor Kyty ships it. It is downloaded
# only when the user asks (here on the Setup tab, or in Kyty's in-game menu) and accepts its licence. The download, the
# pinned files and their checks are in kytyps5_mako.py next to this file, which Kyty's menu runs too. Kyty's own MAKO FG
# runtime (KYTY_MAKO_FG_RUNTIME=kyty) reads the model from MAKO_DIR when KYTY_MAKO_FG_PACKAGE is not set.
def _load_mako():
    spec = importlib.util.spec_from_file_location("kytyps5_mako", os.path.join(os.path.dirname(os.path.abspath(__file__)), "kytyps5_mako.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_mako = _load_mako()
MAKO_REPO = _mako.REPO
MAKO_COMMIT = _mako.COMMIT
MAKO_VERSION = _mako.VERSION
MAKO_LICENSE_URL = _mako.LICENSE_URL
MAKO_FILES = dict(_mako.FILES)  # repository path: (file name, size, SHA-256)
# MAKO FG's own program (mako-fg-host, binary only, non-commercial terms) with its model files: the same rules.
MAKO_PROGRAM_COMMIT = _mako.PROGRAM_COMMIT
MAKO_PROGRAM_VERSION = _mako.PROGRAM_VERSION
MAKO_PROGRAM_FILES = dict(_mako.PROGRAM_FILES)


# HLX DLSS's set-up (gaps.md G65): HelixSR's own setup (by Lonewolf) builds HLX DLSS's network on this PC from NVIDIA's
# DLSS DLL, which it downloads from NVIDIA under NVIDIA's licence; the built files are never shipped. The run script
# does it before a game when they are missing; this plugin's Setup tab does it after its dialog, with no game running
# (during PPSA38500 it took the game from 31 to 27 fps and the box to 65 MB free for 25+ minutes; Kyty's menu greys HLX
# DLSS until it is built and names this tab). kytyps5-setup-helix-dlss.sh (next to kyty_emulator, or the package's)
# runs as the user at nice 19 in a session of its own, its progress in HLX_DLSS_STATUS ("title=", "state=", "percent=",
# "text=" lines) and its pid next to it (the run script starts no second one beside it).
HLX_DLSS_STATUS = os.path.join(SHARE, "hlx-dlss-setup.status")
HLX_DLSS_DLL = os.path.join(SHARE, "hlx/dlls/hlx-dlss/helixsr.dll")
HLX_DLSS_HELPER = os.path.join(SHARE, "hlx/helper/hlx_server.exe.so")
HLX_DLSS_LOG = os.path.join(SHARE, "hlx/logs/helix-dlss-setup.log")


def _hlx_dlss_script():
    program = os.path.dirname(_kyty()["emulator"])
    for p in (os.path.join(program, "kytyps5-setup-helix-dlss.sh"), os.path.join(PACKAGE_DIR, "kytyps5-setup-helix-dlss.sh")):
        if os.access(p, os.X_OK):
            return p
    return None


def _hlx_dlss_parse(content):
    """The progress file's lines: job ("" for none), percent (-1: unknown) and text."""
    v = {}
    for line in (content or "").splitlines():
        k, eq, val = line.rstrip("\r").partition("=")
        if eq:
            v[k] = val
    job = v.get("state", "")
    try:
        percent = int(v.get("percent", "-1"))
    except ValueError:
        percent = -1
    return {"job": job if job in ("running", "done", "failed", "cancelled") else "",
            "percent": percent if 0 <= percent <= 100 else -1, "text": v.get("text", "")}


def _hlx_dlss_pid():
    """The running set-up's pid (its pid file names a live kytyps5-setup-helix-dlss.sh), else 0."""
    try:
        pid = int(_read(HLX_DLSS_STATUS + ".pid").strip() or 0)
        with open("/proc/%d/cmdline" % pid, "rb") as f:
            return pid if pid > 1 and b"kytyps5-setup-helix-dlss" in f.read() else 0
    except (OSError, ValueError):
        return 0


def _hlx_dlss_session(pid):
    out = []
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            with open("/proc/%s/stat" % name) as f:
                fields = f.read().rpartition(")")[2].split()
            if int(fields[3]) == pid:
                out.append(int(name))
        except (OSError, ValueError, IndexError):
            pass
    return out


def _hlx_dlss_status():
    st = _hlx_dlss_parse(_read(HLX_DLSS_STATUS))
    pid = _hlx_dlss_pid()
    if st["job"] == "running" and not pid:
        st["job"] = "stopped"  # (ended without a result: killed, power off)
    try:
        when = time.strftime("%H:%M", time.localtime(os.path.getmtime(HLX_DLSS_STATUS))) if st["job"] else ""
        if st["job"] not in ("", "running") and time.time() - os.path.getmtime(HLX_DLSS_STATUS) > 24 * 3600:
            st["job"] = ""  # (a result older than a day is not shown)
    except OSError:
        when = ""
    script = _hlx_dlss_script()
    return {**st, "time": when, "running": bool(pid), "installed": os.path.isfile(HLX_DLSS_DLL), "game_running": _game_running(),
            "available": bool(script) and os.path.exists(HLX_DLSS_HELPER),
            "why": "" if script and os.path.exists(HLX_DLSS_HELPER) else
            "no kytyps5-setup-helix-dlss.sh in this Kyty" if not script else
            "HLX is set up at the first game start with an HLX upscaler: start a game once"}


def _hlx_dlss_start(popen=None):
    """Starts the set-up as the user (nice 19, a session of its own). Refused while one runs."""
    s = _hlx_dlss_status()
    if not s["available"]:
        return {"ok": False, "log": s["why"]}
    if s["running"]:
        return {"ok": False, "log": "the set-up runs already"}
    if s["game_running"]:
        return {"ok": False, "log": "a game is running: close it first (the set-up takes the CPU and memory the game needs)"}
    uid, gid = _ids()
    _mkdir_user(os.path.dirname(HLX_DLSS_LOG))
    _write_file(HLX_DLSS_STATUS, "title=HLX DLSS\nstate=running\npercent=-1\ntext=Starting...\nnote=\n")
    env = {"HOME": HOME, "USER": USER, "LOGNAME": USER, "PATH": "/usr/local/bin:/usr/bin:/bin",
           "XDG_RUNTIME_DIR": "/run/user/%d" % uid, "LANG": os.environ.get("LANG", "C.UTF-8")}
    log = open(HLX_DLSS_LOG, "a")
    try:
        (popen or subprocess.Popen)(["nice", "-n", "19", _hlx_dlss_script(), "--auto", "--status", HLX_DLSS_STATUS],
                                    cwd=HOME, env=env, user=uid, group=gid, extra_groups=[], start_new_session=True,
                                    stdin=subprocess.DEVNULL, stdout=log, stderr=log)
    finally:
        log.close()
    return {"ok": True, "log": ""}


def _hlx_dlss_cancel(kill=None):
    pid = _hlx_dlss_pid()
    if not pid:
        return {"ok": False, "log": "no set-up runs"}
    kill = kill or os.kill
    for p in _hlx_dlss_session(pid) or [pid]:
        try:
            kill(p, signal.SIGTERM)
        except OSError:
            pass

    def later():
        time.sleep(3)
        for p in _hlx_dlss_session(pid):
            try:
                kill(p, signal.SIGKILL)
            except OSError:
                pass
        _write_file(HLX_DLSS_STATUS, "title=HLX DLSS\nstate=cancelled\npercent=-1\ntext=Cancelled: nothing was changed.\nnote=\n")
    threading.Thread(target=later, daemon=True).start()
    return {"ok": True, "log": ""}


def _mako_dir():
    return os.path.join(SHARE, "mako-fg", "model")


def _sha256(path):
    return _mako.sha256(path)


def _mako_model():
    """The downloaded model: installed (the folder is there), ok (every file matches its hash)."""
    d = _mako_dir()
    s = _mako.status(d, MAKO_FILES)
    return {"installed": s["installed"], "ok": s["ok"], "version": MAKO_VERSION, "path": d, "source": MAKO_REPO,
            "commit": MAKO_COMMIT, "license_url": MAKO_LICENSE_URL, "size": _mako.total_size(MAKO_FILES)}


def _mako_install(get=None):
    """Downloads MAKO_FILES into a new folder, checks each, then swaps it in for the old one (kept until then)."""
    d = _mako_dir()
    _mkdir_user(os.path.dirname(d))
    _mako.install(d, MAKO_FILES, get=get or _get, owner=_ids(), accepted_in="the KytyPS5-Native Decky plugin",
                  repo=MAKO_REPO, commit=MAKO_COMMIT)
    return _mako_model()


def _mako_remove():
    _mako.remove(_mako_dir())
    return _mako_model()


def _mako_program_dir():
    return os.path.join(SHARE, "mako-fg", "program")


def _mako_program():
    """MAKO FG's downloaded program: installed (the folder is there), ok (every file matches its hash)."""
    d = _mako_program_dir()
    s = _mako.status(d, MAKO_PROGRAM_FILES)
    return {"installed": s["installed"], "ok": s["ok"], "version": MAKO_PROGRAM_VERSION, "path": d, "source": MAKO_REPO,
            "commit": MAKO_PROGRAM_COMMIT, "license_url": MAKO_REPO + "/blob/" + MAKO_PROGRAM_COMMIT + "/LICENSE",
            "size": _mako.total_size(MAKO_PROGRAM_FILES)}


def _mako_program_install(get=None):
    """Downloads MAKO_PROGRAM_FILES into a new folder, checks each, then swaps it in for the old one."""
    d = _mako_program_dir()
    _mkdir_user(os.path.dirname(d))
    _mako.install(d, MAKO_PROGRAM_FILES, get=get or _get, owner=_ids(), accepted_in="the KytyPS5-Native Decky plugin",
                  repo=MAKO_REPO, commit=MAKO_PROGRAM_COMMIT, what="program", executable=_mako.PROGRAM_EXECUTABLE)
    return _mako_program()


def _mako_program_remove():
    _mako.remove(_mako_program_dir())
    return _mako_program()


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return ""


# The build label compiled into kyty_emulator (src/kytyGitVersion.h.in KYTY_BUILD_LABEL): "Official build <tag>",
# "Fork build <repository> <hash>" or "Source build <hash>[-dirty]". The folder's VERSION file says what was copied
# there; a kyty_emulator put in its place by hand keeps the old VERSION (and the AppImage copies itself over the
# folder whenever VERSION differs from its own, so the file is left alone). One entry: the program in use.
_BUILD_LABEL = re.compile(rb"(Official build|Fork build|Source build) ([\x21-\x7e][\x20-\x7e]{0,120})\x00")
_build_cache = {}


_has_cache = {}


def _binary_has(path, needle):
    """Whether the program at `path` holds the bytes `needle` (a log format only a newer Kyty has); read once per
    size and time of the file, at most 8 entries kept."""
    try:
        st = os.stat(path)
    except OSError:
        return False
    key = (path, st.st_size, st.st_mtime_ns, needle)
    if key not in _has_cache:
        found = False
        try:
            with open(path, "rb") as f:
                tail = b""
                while not found:
                    chunk = f.read(4 << 20)
                    if not chunk:
                        break
                    found = needle in tail + chunk
                    tail = chunk[-len(needle):]
        except OSError:
            return False
        if len(_has_cache) >= 8:
            _has_cache.clear()
        _has_cache[key] = found
    return _has_cache[key]


def _kyty_build(path):
    """{"label", "hash", "dirty", "date"} of the program at `path`, or None; read once per size and time."""
    try:
        st = os.stat(path)
    except OSError:
        return None
    key = (path, st.st_size, st.st_mtime_ns)
    if key in _build_cache:
        return _build_cache[key]
    found = None
    try:
        with open(path, "rb") as f:
            tail = b""
            while found is None:
                chunk = f.read(4 << 20)
                if not chunk:
                    break
                found = _BUILD_LABEL.search(tail + chunk)
                tail = chunk[-160:]
    except OSError:
        return None
    build = None
    if found:
        kind, rest = found.group(1).decode(), found.group(2).decode()
        last = rest.split()[-1]
        build = {"label": f"{kind} {rest}", "hash": "" if kind == "Official build" else last.removesuffix("-dirty"),
                 "tag": rest if kind == "Official build" else "", "dirty": last.endswith("-dirty"),
                 "date": time.strftime("%Y-%m-%d", time.localtime(st.st_mtime))}
    _build_cache.clear()
    _build_cache[key] = build
    return build


def _ps5_apu():
    """The PS5's APU (BC-250 1002:13fe, PS5 1002:13da or 1002:13fc): the native backend, its kernel
    settings and the root helper. Kyty runs nowhere else."""
    for dev in glob.glob("/sys/class/drm/card*/device"):
        if _read(f"{dev}/vendor") == "0x1002" and _read(f"{dev}/device") in ("0x13fe", "0x13da", "0x13fc"):
            return True
    return False


def _install_helper():
    """The root helper as a service: the plugin's copy of install-helper.sh (the one in a Kyty release
    from before 2026-10-30 failed on stock SteamOS, /usr is read-only there) with the installed Kyty's
    files."""
    script = os.path.join(decky.DECKY_PLUGIN_DIR, "install-helper.sh")
    if not os.path.exists(script):
        script = os.path.join(KYTY_DIR, "install-helper.sh")
    env = dict(os.environ, SUDO_GID=str(_ids()[1]), KYTY_HELPER_FILES=KYTY_DIR)
    p = subprocess.run(["sh", script], capture_output=True, text=True, env=env)
    return p.returncode, (p.stdout + p.stderr).strip()[-400:]


# --- this PC (the Setup tab's checklist) ------------------------------------------------------------
# The checks of the AppImage's --doctor (packaging/appimage/doctor.sh), read by the backend, and the ones of them
# the plugin can fix: vm.max_map_count, zswap's shrinker, the user in the group render, the GPU helper, and the
# kernel config (kernel_apply). What the plugin changed is kept in the settings ("pc_changes"), and Undo reverses
# only that.

SYSFS = "/sys"
PROC = "/proc"
SYSCTL_CONF = "/etc/sysctl.d/99-kytyps5-native.conf"
ZSWAP_CONF = "/etc/tmpfiles.d/kytyps5-zswap.conf"  # the AppImage's --install-helper writes the same file
MAX_MAP_COUNT = 1048576
HELPER_SOCKET = "/run/kyty-lodhw.sock"
HELPER_UNIT = "/etc/systemd/system/kyty-lodhw.service"
GOVERNORS = ("cyan-skillfish-governor-smu", "cyan-skillfish-governor", "cyan-skillfish-governor-tt", "oberon-governor")


def _param(module, name):
    return _read(os.path.join(SYSFS, "module", module, "parameters", name))


def _amd_gpu():
    for dev in sorted(glob.glob(os.path.join(SYSFS, "class/drm/card*/device"))):
        if _read(os.path.join(dev, "vendor")) == "0x1002":
            return dev
    return ""


def _compute_units():
    best = 0
    for props in glob.glob(os.path.join(SYSFS, "class/kfd/kfd/topology/nodes/*/properties")):
        kv = dict(l.split()[:2] for l in _read(props).splitlines() if len(l.split()) >= 2)
        try:
            simd, per = int(kv.get("simd_count", 0)), int(kv.get("simd_per_cu", 0))
        except ValueError:
            continue
        if simd > 0 and per > 0:
            best = max(best, simd // per)
    return best


def _in_group(user, group):
    import grp
    import pwd
    try:
        g = grp.getgrnam(group)
        return user in g.gr_mem or pwd.getpwnam(user).pw_gid == g.gr_gid
    except KeyError:
        return False


def _helper_files():
    """The folder with kyty-lodhw and its unit for the Kyty in use (the plugin's or the package's); "" when it has
    none (the AppImage's program folder: its --install-helper installs the helper)."""
    k = _kyty()
    for d in (KYTY_DIR if k["source"] == "plugin" else "", PACKAGE_DIR if k["source"] == "package" else ""):
        if d and os.path.exists(os.path.join(d, "kyty-lodhw")) and os.path.exists(os.path.join(d, "kyty-lodhw.service")):
            return d
    return ""


def _pc_checks():
    """[{key, label, state (ok, warn, fail, reboot), detail, fix ("auto", "bios", "hand", "")}] in --doctor's order."""
    out = []

    def add(key, label, state, detail, fix=""):
        out.append({"key": key, "label": label, "state": state, "detail": detail, "fix": fix if state != "ok" else ""})

    gpu = _amd_gpu()
    dev = _read(os.path.join(gpu, "device")) if gpu else ""
    if not gpu:
        add("gpu", "GPU", "fail", "No AMD GPU found")
    else:
        apu = dev in ("0x13fe", "0x13f9", "0x13da", "0x13fc")
        add("gpu", "GPU", "ok" if apu else "warn",
            f"AMD PS5 APU (1002:{dev[2:]})" if apu else
            f"1002:{dev[2:]} is not a BC-250: this build is made for the BC-250's PS5 APU")
        try:
            mib = int(_read(os.path.join(gpu, "mem_info_vram_total")) or 0) // 1048576
        except ValueError:
            mib = 0
        if mib <= 0:
            add("vram", "VRAM", "warn", "Size unknown")
        else:
            add("vram", "VRAM", "ok" if mib <= 512 else "warn",
                f"{mib} MiB" if mib <= 512 else
                f"{mib} MiB: 512 MiB is recommended, the rest is RAM the larger games need (BIOS: UMA Frame Buffer Size 512M)",
                "bios")
    cus = _compute_units()
    add("cus", "Compute units", "ok" if cus > 0 else "fail",
        f"{cus}, unlocked by the driver" if cus >= 36 else
        f"The driver reports {cus}: fine if a tool unlocked them after boot" if cus else
        "No KFD GPU node: amdgpu not loaded, or a kernel without KFD")
    gov = next((g for g in GOVERNORS if _run("systemctl", "is-active", "--quiet", g + ".service")[0] == 0), "")
    add("governor", "GPU clock governor", "ok" if gov else "warn",
        gov or "None (cyan-skillfish-governor): the GPU then stays near 1500 MHz", "hand")
    release = _read(os.path.join(PROC, "sys/kernel/osrelease"))
    if re.search(r"cachyos.*bc250", release):
        add("kernel", "Kernel", "ok" if _param("amdgpu", "bc250_prt_remainder") == "Y" else "warn",
            f"linux-cachyos-bc250 {release}" if _param("amdgpu", "bc250_prt_remainder") == "Y" else
            f"An older linux-cachyos-bc250 ({release}): update it", "hand")
    elif re.search(r"^ID=\"?steamos", _read("/etc/os-release"), re.M) or re.search(r"valve|neptune", release, re.I):
        add("kernel", "Kernel", "ok", f"SteamOS (Valve) kernel {release}")
    else:
        add("kernel", "Kernel", "warn",
            f"{release}: not known to have explicit sync; games may stutter while streaming", "hand")
    k = _kernel_status()
    add("kernel_config", "Kernel config", "ok" if k["all_ok"] else "reboot" if k["reboot"] else "warn",
        "GTT 14 GiB and amdgpu " + " ".join(it["label"].removeprefix("amdgpu ") for it in k["items"] if it["key"] != "gtt") +
        ("" if k["all_ok"] else ": set, reboot to use it" if k["reboot"] else ": off"),
        "" if k["reboot"] else "auto" if k["method"] != "unsupported" else "hand")
    lock = re.search(r"\[(\w+)\]", _read(os.path.join(SYSFS, "kernel/security/lockdown")))
    if lock and lock.group(1) != "none":
        add("lockdown", "Kernel lockdown", "warn", "On (Secure Boot): the GPU helper cannot reach the GPU registers", "bios")
    if _param("zswap", "enabled") == "Y":
        on = _param("zswap", "shrinker_enabled") == "Y"
        add("zswap", "zswap shrinker", "warn" if on else "ok",
            "On: cold pages are written to the swap device and streaming games stall on the disk" if on else
            "Off: compressed pages stay in RAM", "auto")
    try:
        mmc = int(_read(os.path.join(PROC, "sys/vm/max_map_count")) or 0)
    except ValueError:
        mmc = 0
    add("max_map_count", "vm.max_map_count", "ok" if mmc >= MAX_MAP_COUNT else "warn",
        str(mmc) if mmc >= MAX_MAP_COUNT else f"{mmc}: {MAX_MAP_COUNT} or more (the emulator makes tens of thousands of mappings)",
        "auto")
    member = _in_group(USER, "render")
    add("render", "Group render", "ok" if member else "fail",
        f"{USER} is in it" if member else f"{USER} is not: the GPU's devices are the group's", "auto")
    for node in ("/dev/kfd", "/dev/dri/renderD128"):
        if not os.path.exists(node):
            add("dev", "GPU devices", "fail", f"{node} missing")
            break
    helper = os.path.exists(HELPER_SOCKET)
    files = _helper_files()
    add("helper", "GPU helper (kyty-lodhw)", "ok" if helper else "warn",
        "Running" if helper else
        "Not running: LOD statistics, KFD TLB flushes, GFXOFF off while a game runs" +
        ("" if files else ". This Kyty has no copy: the AppImage's --install-helper installs it"),
        "auto" if files else "hand")
    radv = any(glob.glob(p) for p in ("/usr/share/vulkan/icd.d/radeon_icd*.json", "/etc/vulkan/icd.d/radeon_icd*.json"))
    add("radv", "Vulkan driver", "ok" if radv else "fail", "Mesa RADV" if radv else "No RADV (radeon_icd*.json)", "hand")
    return out


def _pc_fix_sysctl():
    with open(SYSCTL_CONF, "w") as f:
        f.write(f"# KytyPS5-Native (Decky plugin): the emulator makes tens of thousands of mappings.\nvm.max_map_count = {MAX_MAP_COUNT}\n")
    os.chmod(SYSCTL_CONF, 0o644)
    _run("sysctl", "-w", f"vm.max_map_count={MAX_MAP_COUNT}")


def _pc_fix_zswap():
    param = os.path.join(SYSFS, "module/zswap/parameters/shrinker_enabled")
    with open(ZSWAP_CONF, "w") as f:
        f.write("# KytyPS5-Native (Decky plugin): zswap keeps compressed pages in RAM instead of writing them\n"
                f"# to the swap device in the background.\nw {param} - - - - N\n")
    os.chmod(ZSWAP_CONF, 0o644)
    try:
        with open(param, "w") as f:
            f.write("N")
    except OSError:
        pass


def _pc_helper(remove=False):
    script = os.path.join(decky.DECKY_PLUGIN_DIR, "install-helper.sh")
    if not os.path.exists(script):
        script = os.path.join(KYTY_DIR, "install-helper.sh")
    env = dict(os.environ, SUDO_GID=str(_ids()[1]), KYTY_HELPER_FILES=_helper_files() or KYTY_DIR)
    p = subprocess.run(["sh", script] + (["--remove"] if remove else []), capture_output=True, text=True, env=env)
    return p.returncode, (p.stdout + p.stderr).strip()[-300:]


def _helper_missing():
    """Kyty is installed but its helper is not: no unit, or no binary where the unit runs it."""
    if not _ps5_apu() or not os.path.exists(os.path.join(KYTY_DIR, "kyty-lodhw")):
        return False
    m = re.search(r"^ExecStart=(\S+)", _read("/etc/systemd/system/kyty-lodhw.service"), re.M)
    return not m or not os.path.exists(m.group(1))


def _kyty():
    """The Kyty to use, first found: the one this plugin installed ("plugin"), the kytyps5-native-git
    package ("package"), the AppImage's copy ("appimage"). A dict: source ("" for none), dir (where
    shortcuts start; the plugin's own when there is none), runner (what shortcuts run), emulator (for
    --zar-cat) and version (VERSION file)."""
    def found(source, folder, runner, program):
        return {"source": source, "dir": folder, "runner": runner,
                "emulator": os.path.join(program, "kyty_emulator"), "version": os.path.join(program, "VERSION")}
    if os.access(os.path.join(KYTY_DIR, "kyty_emulator"), os.X_OK):
        return found("plugin", KYTY_DIR, os.path.join(KYTY_DIR, "kytyps5-run.sh"), KYTY_DIR)
    if os.access(os.path.join(PACKAGE_DIR, "kyty_emulator"), os.X_OK) and os.access(PACKAGE_RUNNER, os.X_OK):
        return found("package", PACKAGE_COPY, PACKAGE_RUNNER, PACKAGE_DIR)
    if os.access(os.path.join(APPIMAGE_DIR, "kyty_emulator"), os.X_OK) and \
            os.path.exists(os.path.join(APPIMAGE_DIR, "kytyps5-run.sh")):
        return found("appimage", APPIMAGE_DIR, os.path.join(APPIMAGE_DIR, "kytyps5-run.sh"), APPIMAGE_DIR)
    return {**found("", KYTY_DIR, os.path.join(KYTY_DIR, "kytyps5-run.sh"), KYTY_DIR), "source": ""}


def _emulator():
    """kyty_emulator of the Kyty in use (for --zar-cat); the plugin's path when there is none."""
    return _kyty()["emulator"]


def _game_running():
    return _run("pgrep", "-x", "kyty_emulator")[0] == 0


def _channel():
    c = _load().get("channel")
    return c if c in CHANNELS else "stable"


def _tag_channel(tag):
    return "nightly" if tag.startswith(NIGHTLY_PREFIX) else "stable" if tag else ""


def _release_info(rel):
    assets = {a["name"]: a["browser_download_url"] for a in rel.get("assets", [])}
    kyty = next((u for n, u in assets.items() if n.endswith("-Linux-x86_64.tar.gz")), "")
    plugin = next((u for n, u in assets.items() if n.endswith("-Decky.zip")), "")
    return {"tag": rel.get("tag_name", ""), "kyty_url": kyty, "plugin_url": plugin}


def _fetch_release(channel):
    """The newest release of the channel: stable is GitHub's latest release, nightly the newest
    prerelease tagged nightly-."""
    if channel != "nightly":
        return _release_info(json.loads(_get(f"https://api.github.com/repos/{REPO}/releases/latest")))
    rels = json.loads(_get(f"https://api.github.com/repos/{REPO}/releases?per_page=30"))
    rels = [r for r in rels if r.get("prerelease") and not r.get("draft")
            and r.get("tag_name", "").startswith(NIGHTLY_PREFIX)]
    if not rels:
        raise RuntimeError("no nightly release")
    rels.sort(key=lambda r: r.get("published_at") or r.get("created_at") or "", reverse=True)
    return _release_info(rels[0])


def _release_tag(tag):
    """Whether a RELEASE file names one of the channels' releases. Anything else (a build of a branch,
    e.g. "trophies-526b73d98") is a local build: GitHub's releases are not newer versions of it, and
    updating would replace it with a different line's plugin."""
    return tag.startswith((STABLE_PREFIX, NIGHTLY_PREFIX)) and len(tag) > len(STABLE_PREFIX)


def _plugin_release():
    """The plugin's RELEASE and whether it is a local build ("" counts as neither: not compared)."""
    tag = _read(os.path.join(decky.DECKY_PLUGIN_DIR, "RELEASE"))
    return tag, bool(tag) and not _release_tag(tag)


def _update_flag(tag, newer):
    try:
        if newer:
            _mkdir_user(CONFIG_DIR)
            with open(UPDATE_FLAG, "w") as f:
                f.write(tag + "\n")
            _chown(UPDATE_FLAG)
        elif os.path.exists(UPDATE_FLAG):
            os.remove(UPDATE_FLAG)
    except OSError as e:
        decky.logger.error("update flag: %s", e)


# --- kernel ---------------------------------------------------------------------------------------


def _grub_cmdline():
    """The kernel command line grub-mkconfig makes, read the way it reads it: /etc/default/grub,
    grub.d/*.cfg, then SteamOS's grub-steamos, and GRUB_CMDLINE_LINUX before GRUB_CMDLINE_LINUX_DEFAULT
    (a ttm.pages_limit later on wins over ours). stderr stays out: a broken line's error names its text."""
    code, out = _run("sh", "-c", "exec 2>/dev/null; d=/etc/default; [ -f $d/grub ] && . $d/grub; "
                     'for f in $d/grub.d/*.cfg; do [ -e "$f" ] && . "$f"; done; [ -f $d/grub-steamos ] && . $d/grub-steamos; '
                     'printf "%s %s" "$GRUB_CMDLINE_LINUX" "$GRUB_CMDLINE_LINUX_DEFAULT"')
    return out if code == 0 else ""


def _modprobe_options():
    opts = {}
    for p in sorted(glob.glob("/etc/modprobe.d/*.conf")):
        for line in _read(p).splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[0] == "options" and parts[1] == "amdgpu":
                for kv in parts[2:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        opts[k] = (v, p)
    return opts


def _rpm_ostree():
    """rpm-ostree on Fedora Atomic systems (Bazzite): ostree owns the boot entries there, kernel
    arguments go through `rpm-ostree kargs` (the BLS and GRUB files are not ours to edit)."""
    return shutil.which("rpm-ostree", path=os.environ.get("PATH", "") + ":/usr/bin:/usr/sbin")


def _ostree_kargs(tool):
    """The kernel arguments of the deployment the next boot uses."""
    code, out = _run(tool, "kargs")
    if code != 0:
        return {}
    return dict(a.split("=", 1) if "=" in a else (a, "") for a in out.split())


def _limine():
    """limine-entry-tool (CachyOS with Limine, its default on the Handheld Edition): it writes the boot
    entries from its config, kernel arguments go into a drop-in of its own."""
    path = os.environ.get("PATH", "") + ":/usr/bin:/usr/sbin"
    return shutil.which("limine-entry-tool", path=path) and shutil.which("limine-update", path=path)


def _limine_kernel():
    """The package name of the running kernel (linux-cachyos-deckify), the key limine-entry-tool uses."""
    return _read(f"/usr/lib/modules/{os.uname().release}/pkgbase")


def _limine_kargs():
    """The kernel arguments limine-entry-tool gives the running kernel's entries, drop-ins included."""
    code, out = _run("limine-entry-tool", "--get-cmdline", _limine_kernel(), "--no-hooks")
    if code != 0 or not out:
        return None
    return dict(a.split("=", 1) if "=" in a else (a, "") for a in out.splitlines()[-1].split())


def _kernel_method():
    """How the kernel config is set here: SteamOS (GRUB snippet and modprobe file, tested on the
    BC-250), rpm-ostree (Bazzite: kernel arguments, tested on Fedora CoreOS), limine (CachyOS: kernel
    arguments in a limine-entry-tool drop-in, tested on a CachyOS VM), or not at all: other systems set
    it by hand (README)."""
    if _rpm_ostree():
        return "rpm-ostree"
    if re.search(r"^ID=\"?steamos\"?$", _read("/etc/os-release"), re.M):
        return "files"
    if _limine() and _limine_kernel():
        return "limine"
    return "unsupported"


# The kernel argument for each setting. On rpm-ostree and limine systems all of them are kernel
# arguments: amdgpu may load from an initramfs built without /etc/modprobe.d (Bazzite's docs say the
# same).
KARG_NAMES = {"gtt": "ttm.pages_limit", **{k: f"amdgpu.{k}" for k in (*AMDGPU, *AMDGPU_WINMAP)}}


def _kernel_status():
    method = _kernel_method()
    # Kernel arguments of the next boot, where the config is kernel arguments.
    kargs = None
    if method == "rpm-ostree":
        kargs = _ostree_kargs(_rpm_ostree())
    elif method == "limine":
        kargs = _limine_kargs() or {}
    # The limit ttm runs with: a command line can hold the argument twice (bc250-toolkit sets its own in
    # /etc/default/limine) and the last one wins, so a first match would read the wrong one.
    gtt_active = _read("/sys/module/ttm/parameters/pages_limit")
    if gtt_active in ("", "0"):
        m = re.findall(r"ttm\.pages_limit=(\d+)", _read("/proc/cmdline"))
        gtt_active = m[-1] if m else ""
    if kargs is not None:
        gtt_conf = kargs.get("ttm.pages_limit", "")
    else:
        g = re.findall(r"ttm\.pages_limit=(\d+)", _grub_cmdline())
        gtt_conf = g[-1] if g else ""
    items = [{
        "key": "gtt", "label": "GTT 14 GiB", "want": GTT_PAGES,
        "active": gtt_active, "configured": gtt_conf,
    }]
    opts = _modprobe_options()
    winmap = {k: v for k, v in AMDGPU_WINMAP.items() if os.path.exists(f"/sys/module/amdgpu/parameters/{k}")}
    for k, v in {**AMDGPU, **winmap}.items():
        conf, where = opts.get(k, ("", ""))
        if kargs and KARG_NAMES[k] in kargs:
            conf, where = kargs[KARG_NAMES[k]], "kernel arguments"
        items.append({
            "key": k, "label": f"amdgpu {k}={v}", "want": v,
            "active": _read(f"/sys/module/amdgpu/parameters/{k}"),
            "configured": conf,
            "file": where,
        })
    # Reverted in this boot: the old values stay active until a reboot.
    reverted = _load().get("reverted_boot") == _read("/proc/sys/kernel/random/boot_id")
    for it in items:
        it["ok"] = it["active"] == it["want"]
        it["pending"] = not it["ok"] and it["configured"] == it["want"]
        it["reverting"] = reverted and it["ok"] and it["configured"] != it["want"]
    return {
        "items": items,
        "method": method,
        "ours": bool(_load().get("ostree_kargs")) if method == "rpm-ostree" else
                os.path.exists(LIMINE_CONF) if method == "limine" else
                os.path.exists(GRUB_CFG) or os.path.exists(MODPROBE_CONF),
        "reboot": any(it["pending"] or it["reverting"] for it in items),
        "all_ok": all(it["ok"] for it in items),
    }


def _update_boot():
    """Regenerates the boot config after a kernel command line change."""
    if shutil.which("steamos-readonly"):
        was_ro = "enabled" in _run("steamos-readonly", "status")[1]
        if was_ro:
            _run("steamos-readonly", "disable")
        try:
            return _run("update-grub")
        finally:
            if was_ro:
                _run("steamos-readonly", "enable")
    if shutil.which("update-grub"):
        return _run("update-grub")
    if shutil.which("grub-mkconfig") and os.path.exists("/boot/grub/grub.cfg"):
        return _run("grub-mkconfig", "-o", "/boot/grub/grub.cfg")
    return 1, "no update-grub or grub-mkconfig: add ttm.pages_limit=%s to the kernel command line" % GTT_PAGES


def _boot_entries():
    """The firmware's BootOrder and each entry's line (with its loader path)."""
    code, out = _run("efibootmgr", "-v") if shutil.which("efibootmgr") else (1, "")
    if code != 0:
        return [], {}
    m = re.search(r"^BootOrder:[ \t]*(\S+)", out, re.M)
    lines = {e[4:8]: e for e in out.splitlines() if re.match(r"Boot[0-9A-Fa-f]{4}", e)}
    return (m.group(1).split(",") if m else []), lines


def _limine_update():
    """limine-update, with the firmware's first boot entry kept first. When limine-update registers its
    entry again (after an NVRAM reset, or with an older limine-entry-tool) it puts it in front, and an
    entry another tool keeps first would then never run: bc250-toolkit's CoreUnlock, which unlocks the
    CPU cores before the bootloader. The \\EFI\\BOOT fallback is not put back in front of a fresh entry."""
    before, lines = _boot_entries()
    code, out = _run("limine-update")
    after, _ = _boot_entries()
    first = before[0] if before else ""
    note = ""
    if first and after and after[0] != first and first in after and \
            not re.search(r"\\EFI\\BOOT\\BOOTX64\.EFI", lines.get(first, ""), re.I):
        c, _ = _run("efibootmgr", "-o", ",".join([first] + [b for b in after if b != first]))
        name = lines.get(first, "")[8:].lstrip("* ").split("\t")[0].strip() or f"Boot{first}"
        note = f"limine-update moved {name} down the boot order: put first again" if c == 0 else \
            f"limine-update moved {name} down the boot order and efibootmgr -o could not put it back"
    return code, out, note


def _limine_apply(st):
    """The arguments still missing go into the plugin's limine-entry-tool drop-in (with the ones it
    holds already); limine-update then writes the boot entries and initramfs. A value set otherwise
    (by the user, another file) is left alone."""
    log = []
    ours = set(re.findall(r"\S+=\S+", re.sub(r'.*\+="?|"$', "", _read(LIMINE_CONF), flags=re.M)))
    add = []
    for it in st["items"]:
        arg = f"{KARG_NAMES[it['key']]}={it['want']}"
        if it["configured"] == it["want"] and arg not in ours:
            continue
        if it["configured"] and it["configured"] != it["want"]:
            log.append(f"{KARG_NAMES[it['key']]}={it['configured']} is set in {it.get('file') or 'kernel arguments'}: left as it is")
            continue
        add.append(arg)
    before = _limine_kargs()
    if before is None:
        return {"ok": False, "log": "limine-entry-tool --get-cmdline failed"}
    # On a failure the drop-in goes back to what it was, so arguments that already worked stay.
    prev = _read(LIMINE_CONF) if os.path.exists(LIMINE_CONF) else None

    def restore():
        if prev is None:
            os.remove(LIMINE_CONF)
        else:
            with open(LIMINE_CONF, "w") as f:
                f.write(prev + "\n")
    os.makedirs(os.path.dirname(LIMINE_CONF), exist_ok=True)
    with open(LIMINE_CONF, "w") as f:
        f.write("# KytyPS5-Native (Decky plugin): GTT 14 GiB and KFD queues for PS5 games.\n"
                f'KERNEL_CMDLINE[default]+="{" ".join(add)}"\n')
    # A drop-in's += replaces a command line that only /etc/kernel/cmdline holds, and /etc/default/limine
    # may set one with = over it: the next boot must keep every argument it had and get ours.
    after = _limine_kargs() or {}
    lost = [k for k in before if k not in after and f"{k}={before[k]}" not in ours]
    missing = [a for a in add if a.split("=", 1)[0] not in after]
    if lost or missing:
        restore()
        return {"ok": False, "log": "limine-entry-tool would " +
                (f"drop {' '.join(lost)}" if lost else f"not take {' '.join(missing)}") +
                ": add the arguments to KERNEL_CMDLINE in /etc/default/limine by hand (README)"}
    code, out, note = _limine_update()
    if code != 0:
        restore()
        code2, _, note2 = _limine_update()
        out = "\n".join(x for x in [out[-400:], note or note2,
                                    code2 != 0 and "limine-update failed again with the previous drop-in: the boot entries may be stale"] if x)
        return {"ok": False, "log": out}
    with _settings() as s:
        s.pop("reverted_boot", None)
    return {"ok": True, "log": "\n".join(x for x in log + [note] if x)}


# --- games ----------------------------------------------------------------------------------------


def _title(param):
    lp = param.get("localizedParameters") or {}
    names = lp.get(lp.get("defaultLanguage", "")) or lp.get("en-US") or {}
    name = names.get("titleName") or param.get("titleId") or ""
    name = re.sub(r"[®™©]", "", name)
    return re.sub(r"\s+", " ", name).strip()


# Game sizes by folder, kept while the folder's mtime stays (du over a big dump takes a while).
_sizes = {}


def _size(path):
    try:
        st = os.stat(path)
    except OSError:
        return 0
    if os.path.isfile(path):
        return st.st_size
    mtime = st.st_mtime
    cached = _sizes.get(path)
    if cached and cached[0] == mtime:
        return cached[1]
    code, out = _run("du", "-sb", path)
    size = int(out.split()[0]) if code == 0 and out else 0
    _sizes[path] = (mtime, size)
    return size


# A game is a dump folder or a ZArchive of one (.zar, made by Kyty's launcher: Compress to ZAR).
# Kyty reads files inside an archive for us (zstd, which Decky's Python has no module for). What was read
# stays for the next look (each scan reads every archive's param.json), within a bound: files up to
# 8 MiB, 32 MiB in all, the least recently used going first. A changed archive's old files age out.
_zar_files = collections.OrderedDict()
ZAR_CACHE_FILE = 8 << 20
ZAR_CACHE_TOTAL = 32 << 20


_zar_lock = threading.Lock()  # scans and art reads run in worker threads


def _zar_cache_put(key, data):
    if len(data) > ZAR_CACHE_FILE:
        return
    with _zar_lock:
        _zar_files[key] = data
        _zar_files.move_to_end(key)
        total = sum(len(v) for v in _zar_files.values())
        while total > ZAR_CACHE_TOTAL:
            total -= len(_zar_files.popitem(last=False)[1])


def _dump_format(path):
    """How the game is stored: "folder", "zar" (ZArchive, zstd blocks), "kyl4" (the ZArchive layout with LZ4
    blocks, Kyty's tools/kyl4conv), "zar?" for a .zar whose footer is neither. The footer's last 8 bytes are
    its version and the ZArchive magic 0x169f52d6, big-endian; KYL4's version is "KYL4"."""
    if not path.endswith(".zar"):
        return "folder"
    try:
        with open(path, "rb") as f:
            f.seek(-8, os.SEEK_END)
            tail = f.read(8)
    except OSError:
        return "zar?"
    if len(tail) != 8 or tail[4:] != b"\x16\x9f\x52\xd6":
        return "zar?"
    return {b"\x61\xbf\x3a\x01": "zar", b"KYL4": "kyl4"}.get(tail[:4], "zar?")


def _param_facts(param):
    """What Steam's Game Info tab shows of a game, from its param.json: content ID, the language count,
    the age rating (the default one), the package's date and the system software it needs (12.00)."""
    loc = param.get("localizedParameters") if isinstance(param.get("localizedParameters"), dict) else {}
    langs = [k for k, v in loc.items() if k != "defaultLanguage" and isinstance(v, dict)]
    age = param.get("ageLevel") if isinstance(param.get("ageLevel"), dict) else {}
    created = (param.get("pubtools") or {}).get("creationDate") if isinstance(param.get("pubtools"), dict) else ""
    system = ""
    raw = param.get("requiredSystemSoftwareVersion")
    if isinstance(raw, str) and re.fullmatch(r"0x[0-9a-fA-F]{16}", raw):
        system = f"{raw[2:4]}.{raw[4:6]}".lstrip("0") or "0"
        if system.startswith("."):
            system = "0" + system
    return {
        "content_id": str(param.get("contentId") or ""),
        "languages": len(langs),
        "age": str(age.get("default", "")) if age else "",
        "created": str(created or "")[:10],
        "system": system,
    }


def _overlaid(path, rel):
    """A file of a game FOLDER as the game gets it: the one in <title id>.overlay beside the folder when
    there is one (Kyty's app overlay, KYTY_APP0_OVERLAY), else the folder's own. For an archive Kyty's
    --zar-cat applies the same rule. The title id is the folder's own param.json's."""
    own = os.path.join(path, rel)
    try:
        with open(os.path.join(path, "sce_sys", "param.json"), "rb") as f:
            tid = (json.loads(f.read(1 << 20)).get("titleId") or "")
    except (OSError, ValueError, AttributeError):
        return own
    if not re.fullmatch(r"[A-Z0-9]{4,16}", str(tid)):
        return own
    over = os.path.join(os.path.dirname(os.path.abspath(path)), tid + ".overlay", rel)
    return over if os.path.isfile(over) else own


def _sce_sys(path, name):
    """A file of the game's sce_sys, from the folder or from inside the archive; None when missing."""
    if not path.endswith(".zar"):
        try:
            with open(_overlaid(path, os.path.join("sce_sys", name)), "rb") as f:
                return f.read()
        except OSError:
            return None
    try:
        key = (path, name, os.stat(path).st_mtime)
    except OSError:
        return None
    with _zar_lock:
        if key in _zar_files:
            _zar_files.move_to_end(key)
            return _zar_files[key]
    try:
        p = subprocess.run([_emulator(), "--zar-cat", path, "sce_sys/" + name],
                           capture_output=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        decky.logger.error("%s %s: %s", path, name, e)
        return None
    if p.returncode != 0:
        decky.logger.error("%s %s: %s", path, name, p.stderr.decode(errors="replace").strip()[-300:])
        return None
    _zar_cache_put(key, p.stdout)
    return p.stdout


# The game paths of Kyty shortcuts, as the frontend last read them from Steam (set_shortcut_games): games
# kept outside the games folder, on another drive or where the AppImage's --add-shortcuts found them.
SHORTCUT_GAMES_MAX = 256


def _games(s=None):
    """Every game the plugin shows: the games folder's, then those of Kyty shortcuts elsewhere."""
    s = s or _load()
    # The plugin's own shortcuts are not followed: a game of one that left the folder is gone, as before.
    own = {g.get("appid") for g in s.get("games", {}).values() if g.get("own", True)}
    extra = [e["path"] for e in s.get("shortcut_games", []) if e.get("appid") not in own]
    return _scan(s.get("games_dir") or os.path.join(HOME, "Games"), extra)


def _scan(folder, extra=()):
    """The games in `folder`, then those at the `extra` paths (games of Kyty shortcuts elsewhere) that
    are not among them; a game shows once, by title id."""
    games = []
    try:
        entries = sorted(os.listdir(folder))
    except OSError:
        entries = []
    seen = set()
    s = _load()
    # What each archive held when it was last read: a .zar that cannot be read for a moment (Kyty being
    # updated) stays a game, its shortcut is not taken for one of a removed game.
    zars = s.get("zar_meta", {})
    zars_before = dict(zars)
    # Folders first: a game both unpacked and packed shows once, as the folder.
    paths = [(os.path.join(folder, e), False) for e in sorted(entries, key=lambda e: e.endswith(".zar"))]
    paths += [(p, True) for p in extra if os.path.dirname(p.rstrip("/")) != folder.rstrip("/")]
    for path, outside in paths:
        e = os.path.basename(path.rstrip("/"))
        zar = e.endswith(".zar")
        if zar != os.path.isfile(path):
            continue
        try:
            param = json.loads(_sce_sys(path, "param.json") or b"")
        except ValueError:
            param = None
        if param is not None:
            tid, name = param.get("titleId") or e.removesuffix(".zar"), _title(param)
            if zar:
                zars[path] = {"title_id": tid, "name": name}
        elif zar and path in zars:
            tid, name = zars[path]["title_id"], zars[path]["name"]
        else:
            continue
        if tid in seen or not _TITLE_ID.fullmatch(str(tid)):
            continue
        seen.add(tid)
        games.append({"title_id": tid, "name": name or tid, "path": path, "size": _size(path),
                      "icon": _icon(path, tid), "outside": outside})
    zars = {p: m for p, m in zars.items() if os.path.exists(p)}
    if zars != zars_before:
        try:
            with _settings() as s:
                s["zar_meta"] = zars
        except OSError as e:  # (what the archives held is only remembered: the games are found all the same)
            decky.logger.error("settings not saved: %s", e)
    return games


# --- add-ons ------------------------------------------------------------------------------------
# A label is 16 characters, A-Z and 0-9, and a game's executable names the ones it asks about as
# plain strings. Those of this game start as its own does (GHOST2SHIP000000: GHOST2APP0000000,
# GHOST2BASE000000, ...); a 16-character string that starts otherwise is something else.
_LABEL = re.compile(rb"(?<![A-Z0-9])([A-Z0-9]{16})\x00")
_LABEL_LINE = re.compile(r"^[A-Z0-9]{16}(=.+)?$")


def _executable_pieces(path):
    """The game's eboot.bin, read in pieces (it can be 200 MB). Raises OSError when it cannot be read to its end."""
    if not path.endswith(".zar"):
        with open(_overlaid(path, "eboot.bin"), "rb") as f:
            while piece := f.read(8 << 20):
                yield piece
        return
    pipe = subprocess.Popen([_emulator(), "--zar-cat", path, "eboot.bin"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    try:
        while piece := pipe.stdout.read(8 << 20):
            yield piece
        if pipe.wait() != 0:
            raise OSError("Kyty could not read eboot.bin in the archive")
    finally:
        pipe.kill()  # (nothing when it has ended)
        pipe.stdout.close()
        pipe.wait()


def _executable_labels(path):
    """Every label-shaped string of the game's eboot.bin; None when unreadable."""
    found = set()
    tail = b""
    try:
        for piece in _executable_pieces(path):
            data = tail + piece
            found.update(m.group(1).decode() for m in _LABEL.finditer(data))
            tail = data[-17:]  # a label cut by the piece's end is whole in the next one
    except OSError as e:
        decky.logger.error("add-ons of %s: %s", path, e)
        return None
    return found


def _supports_vr(path):
    """Whether the game supports VR, which Kyty says (loader/vrSupport.h); None when it cannot."""
    try:
        p = subprocess.run([_emulator(), "--supports-vr", path], capture_output=True, text=True, errors="replace", timeout=120)
    except (OSError, subprocess.SubprocessError) as e:
        decky.logger.error("VR of %s: %s", path, e)
        return None
    word = p.stdout.split()[-1:] if p.returncode == 0 else []
    if word not in (["yes"], ["no"]):
        decky.logger.error("VR of %s: Kyty did not say (%s): %s", path, p.returncode, p.stderr.strip()[-300:])
        return None
    return word == ["yes"]


def _vr_title(s, tid, path):
    """Whether the game has the VR headset setting: it was set once (here or in the Home menu, which also sees what
    the game's other modules need), or it supports VR. None: not looked at yet. With an older Kyty, which cannot say it,
    the row is there as well, greyed: it asks for a newer one."""
    if _vr_mode(tid):
        return True
    seen = s.get("headset")
    seen = seen.get(tid) if isinstance(seen, dict) else None
    key = _addon_key(path, tid)
    # (an entry that is not one of _vr_look's counts as none: the game is looked at again)
    if key and isinstance(seen, dict) and seen.get("key") == key:
        return bool(seen.get("uses"))
    return None if _wrapper_has("--vr-auto") else True


def _vr_look(tid, path):
    """Looks into the game's executable once, and again only when it changed (settings.json, "headset")."""
    known = _vr_title(_load(), tid, path)
    if known is not None:
        return known
    key, uses = _addon_key(path, tid), _supports_vr(path)
    if key and uses is not None:
        with _settings() as s:
            if not isinstance(s.get("headset"), dict):
                s["headset"] = {}
            seen = s["headset"]
            seen.pop(tid, None)
            seen[tid] = {"key": key, "uses": uses}
            while len(seen) > SHORTCUT_GAMES_MAX:
                del seen[next(iter(seen))]
    return uses


def _addon_key(path, tid):
    """Names the executable the game gets, by its place, size and time: what was read from another one no longer counts.
    "" without one. The one in <title id>.overlay (_overlaid) comes before the folder's or the archive's."""
    if path.endswith(".zar"):
        own = path
        over = os.path.join(os.path.dirname(os.path.abspath(path)), tid + ".overlay", "eboot.bin")
        file = over if os.path.isfile(over) else own
    else:
        own = os.path.join(path, "eboot.bin")
        file = _overlaid(path, "eboot.bin")
    try:
        st = os.stat(file)
    except OSError:
        return ""
    return f"{path if file == own else file}|{st.st_size}|{int(st.st_mtime)}"


def _own_label(path):
    try:
        content_id = json.loads(_sce_sys(path, "param.json") or b"").get("contentId") or ""
    except ValueError:
        content_id = ""
    return content_id.rsplit("-", 1)[-1]


def _find_addons(path):
    """The labels the game's executable names that begin as the game's own; None when unreadable."""
    own = _own_label(path)
    if len(own) != 16 or own.isdigit():
        return []
    labels = _executable_labels(path)
    if labels is None:
        return None
    return sorted(l for l in labels if l[:4] == own[:4] and l != own and not l.isdigit())


def _addcont_file(tid):
    return os.path.join(ADDCONT_DIR, tid)


def _addcont_lines(tid):
    """What the game's file lists now: label or label=folder, comments left out."""
    try:
        with open(_addcont_file(tid)) as f:
            lines = [l.split("#", 1)[0].strip() for l in f]
    except OSError:
        return []
    return [l for l in lines if _LABEL_LINE.match(l)]


def _addcont_foreign(tid):
    """The game's add-on file exists and was not written by this plugin (no ADDCONT_HEAD first line)."""
    try:
        with open(_addcont_file(tid)) as f:
            return f.readline() != ADDCONT_HEAD
    except OSError:
        return False


def _addcont_write(tid, entry):
    """The file the wrapper reads: what was found and is not switched off, then the user's own lines."""
    off = set(entry.get("off", []))
    lines = [l for l in entry.get("found", []) if l not in off]
    lines += [l for l in entry.get("extra", []) if l.split("=", 1)[0] not in off]
    path = _addcont_file(tid)
    if not lines:
        if os.path.exists(path):
            os.remove(path)
        return
    _write_file(path, ADDCONT_HEAD + "".join(l + "\n" for l in lines))


def _present_mode(tid):
    """The game's present mode: the word in its file when the launch wrapper takes it, else the default."""
    try:
        with open(os.path.join(PRESENT_DIR, tid)) as f:
            word = "".join(f.readline().split())
    except OSError:
        return PRESENT_MODES[0]
    return word if word in PRESENT_MODES + ("Immediate",) else PRESENT_MODES[0]


def _vblank_read(path):
    """The refresh rate in this file, or None when there is none (or it is not one of the rates)."""
    try:
        with open(path) as f:
            word = "".join(f.readline().split())
    except OSError:
        return None
    return word if word in VBLANK_RATES else None


def _vblank_write(path, rate):
    """The file the wrapper reads; none when rate is None."""
    if rate is None:
        if os.path.lexists(path):
            os.remove(path)
        return
    _write_file(path, rate + "\n")


def _audio_read(path):
    """The audio setting in this file, or None when there is none (or it is not one of the modes)."""
    try:
        with open(path) as f:
            word = "".join(f.readline().split())
    except OSError:
        return None
    return word if word in AUDIO_MODES else None


def _user_name_clean(text):
    """As the launch wrapper: no control characters or outer blanks, at most 16 bytes on a whole character."""
    text = "".join(c for c in text if unicodedata.category(c)[0] != "C").strip()
    return text.encode()[:16].decode("utf-8", "ignore").strip()


def _steam_persona(home=None):
    """The Steam name of the account last signed in (config/loginusers.vdf), as the launch wrapper reads it; None."""
    for base in (".local/share/Steam", ".steam/steam"):
        try:
            with open(os.path.join(home or HOME, base, "config/loginusers.vdf"), encoding="utf-8", errors="replace") as f:
                text = f.read(1 << 20)
        except OSError:
            continue
        users = []
        for block in re.findall(r'"\d+"\s*\{([^{}]*)\}', text):
            keys = {k.lower(): re.sub(r"\\(.)", r"\1", v)
                    for k, v in re.findall(r'"((?:[^"\\]|\\.)*)"\s+"((?:[^"\\]|\\.)*)"', block)}
            if keys.get("personaname"):
                users.append((keys.get("mostrecent") == "1", keys["personaname"]))
        if users:
            return sorted(users, key=lambda u: not u[0])[0][1]
    return None


def _user_name_line(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return _user_name_clean(f.readline())
    except OSError:
        return ""


def _user_name_state():
    """What the row shows: the choice in force, the hand-typed name (in use or set aside) and the Steam name."""
    custom = _user_name_line(USER_NAME_FILE)
    mode = "custom" if custom else "steam" if os.path.lexists(USER_NAME_STEAM) else "kyty"
    return {"mode": mode, "custom": custom or _user_name_line(USER_NAME_OFF), "steam": _user_name_clean(_steam_persona() or "")}


def _user_name_write(name):
    """The typed name becomes the user-name file (first line). Returns the name as kept: cleaned, at most 16 bytes."""
    kept = _user_name_clean(name)
    if not kept:
        raise OSError("no usable name: it is empty after control characters and blanks are removed")
    _mkdir_user(CONFIG_DIR)
    # Root writes in the user's folder: a link or anything else at that name is removed first, never written through.
    for path in (USER_NAME_FILE, USER_NAME_OFF):
        if os.path.lexists(path):
            os.remove(path)
    fd = os.open(USER_NAME_FILE, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(kept + "\n")
    os.lchown(USER_NAME_FILE, *_ids())
    return kept


def _user_name_set(mode, name=None):
    """kyty, steam: the typed name is set aside, not deleted; custom: it comes back, or `name` replaces it."""
    if mode == "custom":
        if name is not None:
            return _user_name_write(name)
        if not _user_name_line(USER_NAME_FILE):
            if not _user_name_line(USER_NAME_OFF):
                raise OSError("no name entered yet")
            os.replace(USER_NAME_OFF, USER_NAME_FILE)
        return _user_name_line(USER_NAME_FILE)
    if os.path.lexists(USER_NAME_FILE):
        os.replace(USER_NAME_FILE, USER_NAME_OFF)
    if mode == "steam":
        _mkdir_user(CONFIG_DIR)
        # Root writes in the user's folder: never through a link put there.
        os.close(os.open(USER_NAME_STEAM, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o644))
        os.lchown(USER_NAME_STEAM, *_ids())
    elif os.path.lexists(USER_NAME_STEAM):
        os.remove(USER_NAME_STEAM)
    return ""


def _audio_write(path, mode):
    """The file the wrapper reads; none when mode is None."""
    if mode is None:
        if os.path.lexists(path):
            os.remove(path)
        return
    _write_file(path, mode + "\n")


def _title_ok(tid):
    """A title id that names a file in one of the wrapper's folders, never a path."""
    return bool(tid) and os.path.basename(tid) == tid and tid not in (".", "..")


def _word_read(path, words):
    """The first word of one of the wrapper's one-word files when it is one of `words`, else None."""
    try:
        with open(path) as f:
            word = "".join(f.readline().split())
    except OSError:
        return None
    return word if word in words else None


def _kytylink_on():
    return _word_read(KYTYLINK, ("on",)) is not None


def _kytylink_library():
    """Whether Kyty finds the codec: beside its program, else where the system's loader looks."""
    k = _kyty()
    if any(os.path.isfile(os.path.join(d, KYTYLINK_LIBRARY)) for d in (os.path.dirname(os.path.realpath(k["emulator"])), k["dir"])):
        return True
    ldconfig = shutil.which("ldconfig", path="/usr/sbin:/sbin:/usr/bin:/bin")
    if ldconfig is None:
        return False
    listed = subprocess.run([ldconfig, "-p"], capture_output=True, text=True, errors="replace").stdout
    return any(line.split(" ", 1)[0] == KYTYLINK_LIBRARY for line in map(str.strip, listed.splitlines()))


def _vr_link(tid):
    """Whether the wrapper lets this game look for a headset: KytyLink, or a KYTY_VR_LINK of the env files, which wins over it."""
    return _kytylink_on() or any(_keys_read(p).get("KYTY_VR_LINK") for p in (os.path.join(ENV_DIR, tid), ENV_DEFAULT))


def _vr_mode(tid):
    """The game's VR headset setting, None without one."""
    word = _word_read(os.path.join(VR_DIR, tid), VR_MODES + ("on",))
    return "automatic" if word == "on" else word


def _keys_read(path):
    """NAME=VALUE lines of one of the wrapper's files (# starts a comment); the last of a name wins."""
    out = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read(1 << 20)
    except OSError:
        return out
    for line in text.splitlines():
        k, eq, v = line.split("#", 1)[0].strip().partition("=")
        if eq and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", k):
            out[k] = v.strip()
    return out


def _keys_write(path, key, value):
    """Sets key=value in one of the wrapper's NAME=VALUE files (value None: no line for it), keeping
    every other line, comments included, as it is. A file left with nothing in it is removed."""
    with _files_lock:  # (from the reading on: a line set at the same time stays)
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                text = f.read(1 << 20)
        except FileNotFoundError:
            text = ""
        keep = [l for l in text.splitlines() if l.split("#", 1)[0].strip().partition("=")[0].strip() != key]
        if value is not None:
            keep.append("%s=%s" % (key, value))
        if not any(l.strip() for l in keep):
            if os.path.lexists(path):
                os.remove(path)
            return
        _write_file(path, "".join(l + "\n" for l in keep))


def _wrapper_dirs(name):
    """The folders the launch wrapper of the Kyty in use reads `name` (title-profiles, title-defaults) from,
    in its order."""
    return [os.path.join(_kyty()["dir"], name), os.path.join(PACKAGE_SHARE, name)]


def _flag_titles():
    """The title gates: FLAG_TITLES, and those of the way to a game's own PSSR on the base console, a file an executable
    (title-profiles/<title id>-<version>.pssr.json, which Kyty and the wrapper read too)."""
    routes = {}
    for d in _wrapper_dirs("title-profiles"):
        for path in sorted(glob.glob(os.path.join(d, "*.pssr.json"))):
            routes.setdefault(os.path.basename(path), _json_read(path) or {})
        if routes:
            break
    titles = lambda take: tuple(sorted({n.split("-", 1)[0] for n, r in routes.items() if r.get("schema") == "kyty-pssr-route" and take(r)}))
    return {**FLAG_TITLES, **{k: titles(lambda r: True) for k in FLAG_TITLES_PSSR},
            **{k: titles(lambda r: r.get("render_size") == "scale_load") for k in FLAG_TITLES_PSSR_SCALE}}


def _title_defaults(tid):
    """The game's title-defaults/<title id>.json as the wrapper finds it, {} when there is none."""
    for d in _wrapper_dirs("title-defaults"):
        try:
            with open(os.path.join(d, tid + ".json"), encoding="utf-8") as f:
                data = json.load(f)
        except (OSError, ValueError):
            continue
        return data if isinstance(data, dict) else {}
    return {}


def _upscaler_versions(tid, render_presets=False):
    """The game versions with a tested upscaler profile naming this title id (title-profiles/*.json): the
    wrapper applies an upscaler only to those. With render_presets, only the profiles with startup render
    presets (runtime.taa.startup_render_presets)."""
    versions = set()
    for d in _wrapper_dirs("title-profiles"):
        for path in sorted(glob.glob(os.path.join(d, "*.json"))):
            if path.endswith((".calibration.json", ".runtime.json", ".pssr.json")):
                continue
            try:
                if os.path.getsize(path) > 16 << 20:
                    continue
                with open(path, encoding="utf-8") as f:
                    prof = json.load(f)
            except (OSError, ValueError):
                continue
            g = prof.get("game") if isinstance(prof, dict) and prof.get("schema") == "kyty-upscaler-profile" else None
            if render_presets:
                taa = (prof.get("runtime") or {}).get("taa") if isinstance(prof.get("runtime"), dict) else None
                if not isinstance(taa, dict) or not taa.get("startup_render_presets"):
                    continue
            if isinstance(g, dict) and (tid == g.get("title_id") or tid in (g.get("title_ids") or [])):
                versions.add(str(g.get("version") or ""))
    return sorted(v for v in versions if v)


# The game's own upscaler by the profile's runtime adapter, as Kyty names it (nativeUpscaler.cpp UpscalerName,
# picture/titles/profileReader.cpp): the TAA adapters, else the FSR3 one.
_UPSCALER_ADAPTERS = {"taa_paths_v1": "TAA", "taa_static_v1": "TAA", "ffx_agc_fsr3upscaler_v1": "FSR3"}


def _profile_path(tid, version):
    """The upscaler profile the wrapper copies for this title and version: the first shipped one of the first
    title-profiles folder that has one (the wrapper prefers the one for this executable when there are more)."""
    for d in _wrapper_dirs("title-profiles"):
        for path in sorted(glob.glob(os.path.join(d, "*.json"))):
            if path.endswith((".calibration.json", ".runtime.json", ".pssr.json")):
                continue
            try:
                prof = _json_read(path) if os.path.getsize(path) <= 16 << 20 else None
            except OSError:
                prof = None
            g = prof.get("game") if prof and prof.get("schema") == "kyty-upscaler-profile" else None
            if isinstance(g, dict) and g.get("version") == version and \
                    (tid == g.get("title_id") or tid in (g.get("title_ids") or [])):
                return path, prof
    return None, None


def _size_facts(tid, version, env):
    """What the upscaler profile of this start says of the title's render size, as the wrapper takes it: (the folder of its files, its TAA,
    its render presets, whether it maps the game's table of sizes: Kyty then sets the size during play, with either upscaler).
    ("", {}, {}, False) without a profile."""
    # A profile that the env file names runs instead of a shipped one. The wrapper takes the table of render sizes from
    # it, but no render preset, last pass or upsampling shader: those it asks of the shipped file alone.
    named = env.get("KYTY_UPSCALER_PROFILE", "")
    if named:
        path, prof = named, (_json_read(named) if _in_config(named) else None) or {}
    else:
        path, prof = _profile_path(tid, version)
    if not path:
        return "", {}, {}, False
    obj = lambda d, k: d.get(k) if isinstance(d.get(k), dict) else {}
    runtime = obj(prof, "runtime")
    taa = {} if named else obj(runtime, "taa")
    presets = obj(taa, "startup_render_presets")
    return os.path.dirname(path), taa, presets, obj(runtime, "resolution_controller").get("kind") == "level_table_override" and not presets


def _resolution_offer(size_facts, defaults, fixed, env):
    """What a title offers for render and output resolution, by the wrapper's rules: (render presets, output
    heights with HLX, output heights with the game's own upscaler)."""
    folder, taa, srp, mapped = size_facts
    res = defaults.get("resolution") if isinstance(defaults.get("resolution"), dict) else {}
    presets = [p for p in (res.get("presets") or []) if p in fixed]
    if not presets and folder:
        tpl = srp.get("patch") if isinstance(srp.get("patch"), str) else ""
        if tpl:
            presets = [p for p in fixed if os.path.isfile(os.path.join(folder, tpl.replace("<preset>", p)))]
    # HLX output sizes where a mapped dynamic-resolution table sets the render size (the profile's
    # runtime.resolution_controller {"kind": "level_table_override"}), and, with a wrapper and Kyty that size HLX's
    # output on the composite route (RESOLUTION_COMPOSITE_MARK), where startup render patches set it and the profile
    # names its final composite (PPSA38500). Not with neither (PPSA03671: the game keeps its render size, HLX 4K). The
    # wrapper's KYTY_MENU_OUTPUT_HLX follows the same rule.
    if mapped:  # Kyty offers every preset, and the game's own scaling
        presets = ["dynamic"] + list(fixed)
    comp = taa.get("upscale_composite") if isinstance(taa.get("upscale_composite"), dict) else {}
    # (KYTY_UPSCALER_RR_COMPOSITE=1, a title default or the env file's: the size written into the game's mode table counts as a patch.)
    title_env = defaults.get("env") if isinstance(defaults.get("env"), dict) else {}
    written = str(env.get("KYTY_UPSCALER_RR_COMPOSITE", title_env.get("KYTY_UPSCALER_RR_COMPOSITE", ""))) == "1" and _wrapper_has(RESOLUTION_WRITTEN_MARK)
    composite = bool((srp or written) and comp.get("shader_hash")) and _wrapper_has(RESOLUTION_COMPOSITE_MARK)
    # (a profile that names the engine's upsampling TAA shader, with a Kyty that sets the engine's upscale target, and
    # neither of that backend's switches off)
    engine = (bool(taa.get("upsampling_shader_hashes")) and _binary_has(_emulator(), RR_UPSCALE_TARGET_MARK)
              and "0" not in (str(env.get("KYTY_RENDER_DRS_UPSAMPLING", "")), str(env.get("KYTY_RENDER_DRS_BOUNDS", ""))))
    kytys = list(reversed(UPSCALE_OUTPUTS)) if _wrapper_has(KYTY_OUTPUTS_MARK) else ["1800", "1440"]
    hlx = kytys if folder and (mapped or composite or engine) else []
    game = [str(h) for h in (res.get("output_game") or []) if str(h) == "1080"]
    return presets, hlx, game


def _upscaler_kind(tid, version):
    """What the game's own upscaler is ("TAA", "FSR3"), from the upscaler profile Kyty would load for this title
    and version (the env file's KYTY_UPSCALER_PROFILE in the user's config, else the shipped title-profiles the
    wrapper picks from); "" when there is none or the profiles found disagree."""
    named = _keys_read(os.path.join(ENV_DIR, tid)).get("KYTY_UPSCALER_PROFILE", "")
    paths = [named] if named and _in_config(named) else []
    if not paths:
        for d in _wrapper_dirs("title-profiles"):
            paths = [p for p in sorted(glob.glob(os.path.join(d, "*.json")))
                     if not p.endswith((".calibration.json", ".runtime.json"))]
            found = []
            for path in paths:
                try:
                    prof = _json_read(path) if os.path.getsize(path) <= 16 << 20 else None
                except OSError:
                    prof = None
                g = prof.get("game") if prof and prof.get("schema") == "kyty-upscaler-profile" else None
                if isinstance(g, dict) and g.get("version") == version and \
                        (tid == g.get("title_id") or tid in (g.get("title_ids") or [])):
                    found.append(prof)
            if found:  # the wrapper takes the first folder with a match
                break
        else:
            found = []
    else:
        found = [p for p in [_json_read(paths[0])] if p]
    kinds = set()
    for prof in found:
        runtime = prof.get("runtime") if isinstance(prof.get("runtime"), dict) else {}
        kinds.add(_UPSCALER_ADAPTERS.get(runtime.get("adapter"), ""))
    return kinds.pop() if len(kinds) == 1 else ""


def _has_composite(tid, version):
    """Whether the upscaler profile for this title and version names the game's final composite (the composite
    route: PPSA38500), where Kyty's despeckle filter applies."""
    path, prof = _profile_path(tid, version)
    runtime = prof.get("runtime") if path and isinstance(prof.get("runtime"), dict) else {}
    taa = runtime.get("taa") if isinstance(runtime.get("taa"), dict) else {}
    comp = taa.get("upscale_composite") if isinstance(taa.get("upscale_composite"), dict) else {}
    return bool(comp.get("shader_hash"))


def _wrapper_has(marker):
    """Whether the launch wrapper of the Kyty in use has `marker` in it (the package's /usr/bin/kytyps5-run
    runs the kytyps5-run.sh it installs): how a setting the wrapper learnt later is known to work."""
    k = _kyty()
    script = os.path.join(PACKAGE_DIR if k.get("source") == "package" else k["dir"], "kytyps5-run.sh")
    try:
        with open(script, encoding="utf-8", errors="replace") as f:
            return marker in f.read(1 << 20)
    except OSError:
        return False


def _hdr_per_game():
    """Whether the wrapper reads hdr/<title id>."""
    return _wrapper_has('"$CONFIG/hdr/$TITLE"')


_zip_has_cache = {}


def _hlx_full_supported():
    """Whether HLX FSR 4 Full can be offered: a Kyty and a wrapper that know it, and its DLL unpacked already or in
    the HelixSR release the wrapper unpacks from (its own helixsr/ folder, else the helixsr package's; the newest
    zip, as the wrapper picks). The zip's listing is read once per size and time of the file, one entry kept."""
    if not _binary_has(_emulator(), HLX_FULL_MARK) or not _wrapper_has(HLX_FULL_WRAPPER_MARK):
        return False
    if os.path.isfile(HLX_FULL_DLL):
        return True
    k = _kyty()
    folder = PACKAGE_DIR if k.get("source") == "package" else k["dir"]
    zips = sorted(glob.glob(os.path.join(folder, "helixsr/HelixSR-*.zip"))) or \
        sorted(glob.glob("/usr/share/helixsr/HelixSR-*.zip"))
    if not zips:
        return False
    try:
        st = os.stat(zips[-1])
    except OSError:
        return False
    key = (zips[-1], st.st_size, st.st_mtime_ns)
    if key not in _zip_has_cache:
        member = os.path.basename(zips[-1])[:-4] + "/" + HLX_FULL_MEMBER
        try:
            with zipfile.ZipFile(zips[-1]) as z:
                found = member in z.namelist()
        except (OSError, zipfile.BadZipFile):
            found = False
        _zip_has_cache.clear()
        _zip_has_cache[key] = found
    return _zip_has_cache[key]


def _hlx_skip():
    """HLX FSR 4's skip list for the Upscaler tab: whether the wrapper in use knows it ("supported"), whether there is
    one ("exists"), the tiers it leaves out, those of them written for another d3d12core.dll than the prefix's ("stale";
    KYTY_HLX_SKIP_GUARD=1 drops them at the next start) and the prefix's d3d12core.dll size (0: none)."""
    out = {"supported": _wrapper_has(HLX_SKIP_WRAPPER_MARK), "exists": False, "tiers": [], "stale": [], "d3d12core": 0}
    try:
        out["d3d12core"] = os.path.getsize(HLX_D3D12CORE)
    except OSError:
        pass
    try:
        with open(HLX_SKIP_FILE, encoding="utf-8", errors="replace") as f:
            lines = f.read(1 << 16).splitlines()
    except OSError:
        return out
    out["exists"] = True
    tiers, stale = set(), set()
    for line in lines:
        p = line.split()
        if len(p) == 4 and p[0] == "tier" and p[2] == "d3d12core" and p[1].isdigit() and p[3].isdigit():
            tiers.add(int(p[1]))
            if out["d3d12core"] and int(p[3]) != out["d3d12core"]:
                stale.add(int(p[1]))
    out["tiers"], out["stale"] = sorted(tiers), sorted(stale)
    return out


def _hlx_skip_clear():
    """Moves HLX FSR 4's skip list aside (HLX_FSR_skip.txt.bak-<date>) and keeps the newest HLX_SKIP_BACKUPS of those
    backups (others, named by hand, stay). The backup's name; None when there is no list."""
    if not os.path.lexists(HLX_SKIP_FILE):
        return None
    bak = HLX_SKIP_FILE + time.strftime(".bak-%Y%m%d-%H%M%S")
    os.rename(HLX_SKIP_FILE, bak)  # (a link is moved as the link, never followed)
    folder = os.path.dirname(HLX_SKIP_FILE)
    for name in sorted(n for n in os.listdir(folder) if HLX_SKIP_BACKUP.fullmatch(n))[:-HLX_SKIP_BACKUPS]:
        os.remove(os.path.join(folder, name))
    return os.path.basename(bak)


def _flag_values(keys):
    """The Kyty switches among the names and values of a file, each under the name it has now."""
    return _names_now({str(k): str(v) for k, v in keys.items() if FLAG_NAME.fullmatch(str(k))})


def _screen_vrr():
    """Whether a connected screen takes a variable refresh rate: amdgpu's vrr_range of each connector ("Min: 48", "Max: 120"; no range: both 0 or
    the same; not connected: the read fails). None when nothing says it (another driver, debugfs not mounted)."""
    known = False
    for path in glob.glob(VRR_RANGE_FILES):
        try:
            with open(path, encoding="ascii", errors="replace") as f:
                said = dict(re.findall(r"^(Min|Max):\s*(\d+)", f.read(256), re.M))
        except OSError:
            continue
        if len(said) != 2:
            continue
        known = True
        if 0 < int(said["Min"]) < int(said["Max"]):
            return True
    return False if known else None


def _flags(tid):
    """The flag manager's view: Kyty switches for every game (env-default), and with a title id the game's
    own (its env file) and its title defaults' ("env" of title-defaults/<title id>.json)."""
    out = {
        "global": _flag_values(_keys_read(ENV_DEFAULT)),
        "global_supported": _wrapper_has("'env-default'"),
        # Switches only a newer helper or Kyty reads: KYTY_HLX_BACKEND=vulkan (hlx_server's hlx_vulkan.cpp),
        # KYTY_LIVE_RENDER_SCALE=menu (runtimeLinker.cpp), KYTY_AMM_WINMAP (gemBacking.h),
        # KYTY_STATUS_SHM (performanceOverlay.cpp), KYTY_DMEM_WINMAP and
        # KYTY_DMEM_WINMAP_RANGES (memoryAddressSpace.inc); KYTY_HLX_SKIP_GUARD (kytyps5-run.sh hlx_skip_guard),
        # KYTY_HLX_SKIP_RETRY (hlx_skip_retry); KYTYPS5_OOM_ADJ (kytyps5-run.sh oom_adj); KYTY_NATIVE_PSSR (nativeUpscaler.cpp),
        # KYTY_PSSR_BASE (loader/pssrUnlockInstall.h), KYTYPS5_TRINITY (kytyps5-run.sh);
        # KYTY_MAKO_FG_MODE and KYTY_MAKO_FG_FLOW (makoSwitches.h); KYTY_FRAMEGEN_FLOW_DIRECT (fsr3Settings.cpp); KYTY_PAD_GLYPHS (padGlyphs.h,
        # per game: only a title with a recipe, so never on the page for every game).
        "supports": {"hlx_vulkan": _binary_has(HLX_HELPER, HLX_VULKAN_MARK),
                     "live_render_scale": _binary_has(_emulator(), LIVE_SCALE_MARK),
                     "live_render_scale_sync": _binary_has(_emulator(), LIVE_SCALE_SYNC_MARK),
                     "stream_guards": _binary_has(_emulator(), STREAM_GUARDS_MARK),
                     "zar_dontneed": _binary_has(_emulator(), ZAR_DONTNEED_MARK),
                     "exact_inputs": _binary_has(_emulator(), EXACT_INPUTS_MARK),
                     "fg_flow_direct": _binary_has(_emulator(), FG_FLOW_DIRECT_MARK),
                     "amm_winmap": _binary_has(_emulator(), AMM_WINMAP_MARK),
                     "dmem_winmap": _binary_has(_emulator(), DMEM_WINMAP_MARK),
                     "status_shm": _binary_has(_emulator(), STATUS_SHM_MARK),
                     "rr_composite": _binary_has(_emulator(), RR_COMPOSITE_MARK),
                     "cinematic_scale": _binary_has(_emulator(), CINEMATIC_SCALE_MARK),
                     "vrr_anchor": _binary_has(_emulator(), VRR_ANCHOR_MARK), "vrr_tell": _binary_has(_emulator(), VRR_TELL_MARK), "vblank_follow": _binary_has(_emulator(), VBLANK_FOLLOW_MARK),
                     "display_pace": _binary_has(_emulator(), DISPLAY_PACE_MARK),
                     "present_tiled_import": _binary_has(_emulator(), PRESENT_TILED_IMPORT_MARK),
                     "present_dcc_import": _binary_has(_emulator(), PRESENT_DCC_IMPORT_MARK),
                     "present_import_gtt": _binary_has(_emulator(), PRESENT_IMPORT_GTT_MARK),
                     "stop_skip_kfd": _binary_has(_emulator(), STOP_SKIP_KFD_MARK),
                     "fallback_tick": _binary_has(_emulator(), FALLBACK_TICK_MARK),
                     "hlx_skip_guard": _wrapper_has(HLX_SKIP_WRAPPER_MARK),
                     "hlx_skip_retry": _wrapper_has(HLX_SKIP_RETRY_MARK),
                     "oom_adj": _wrapper_has(OOM_ADJ_WRAPPER_MARK),
                     "pad_glyphs": _binary_has(_emulator(), PAD_GLYPHS_MARK),
                     "native_pssr": _binary_has(_emulator(), NATIVE_PSSR_MARK),
                     "pssr_base": _binary_has(_emulator(), PSSR_BASE_MARK),
                     "pssr_live": _binary_has(_emulator(), PSSR_LIVE_MARK),
                     "pssr_base_free": _binary_has(_emulator(), PSSR_BASE_FREE_MARK),
                     "pssr_live_fov": _binary_has(_emulator(), PSSR_LIVE_FOV_MARK),
                     "pssr_cb_sil": _binary_has(_emulator(), PSSR_CB_SIL_MARK),
                     "pssr_tonemap_bridge": _binary_has(_emulator(), PSSR_TONEMAP_BRIDGE_MARK),
                     "trinity": _wrapper_has(TRINITY_WRAPPER_MARK),
                     "mako_fg": _binary_has(_emulator(), MAKO_FG_MARK), "fg_pace": _binary_has(_emulator(), FG_PACE_MARK)},
        # HLX FSR 4's skip list (the Upscaler tab's row while there is one).
        "hlx_skip": _hlx_skip(),
        # What a row needs of the screen (flagcatalog.ts "screen"): false greys it out; None (not known) does not.
        "screen": {"vrr": _screen_vrr()},
    }
    # Title gates: on a game's page only for their titles; on the page for every game with their titles.
    gates = _flag_titles()
    for key, titles in gates.items():
        here = _canon(tid) in titles if tid else key not in FLAG_TITLES_GAME_ONLY
        out["supports"][key] = out["supports"].get(key, True) and here
    if not tid:
        out["flag_titles"] = {k: list(v) for k, v in gates.items() if k not in FLAG_TITLES_GAME_ONLY}
    if tid:
        out["game"] = _flag_values(_keys_read(os.path.join(ENV_DIR, tid)))
        env = _title_defaults(tid).get("env")
        out["title_defaults"] = _flag_values(env if isinstance(env, dict) else {})
    return out


def _resolution_settings(tid, version, defaults, menu, env, preset_versions):
    """The render resolution row (presets: what the wrapper in use applies for this title; empty: no row) and the
    output resolution row (output_supported, outputs_hlx, outputs_game, output: the menu file's line). preset_own: the height the
    game itself renders at, where the profile knows it (0: not); size_table: its presets hold with either upscaler."""
    size_facts = _size_facts(tid, version, env)
    own = size_facts[2].get("game_lines")
    facts = {"preset_own": own if isinstance(own, int) else 0, "size_table": size_facts[3]}
    fixed = RENDER_PRESETS if _wrapper_has(RENDER_PRESETS_WRAPPER_MARK) else RENDER_PRESETS_BASE
    if _wrapper_has(RESOLUTION_WRAPPER_MARK):
        presets, hlx, game = _resolution_offer(size_facts, defaults, fixed, env)
        return {**facts, "presets": presets, "preset_supported": bool(presets), "output_supported": True,
                "outputs_hlx": hlx, "outputs_game": game,
                "output": menu.get("KYTY_UPSCALE_OUTPUT") if menu.get("KYTY_UPSCALE_OUTPUT") in UPSCALE_OUTPUTS else "default"}
    # An older wrapper: presets only where the version's profile has render presets, no output resolution.
    supported = version in preset_versions and _wrapper_has("'KYTY_FLIP_RATE', 'KYTY_UPSCALE_PRESET'")
    return {**facts, "presets": list(fixed) if supported else [], "preset_supported": supported, "output_supported": False,
            "outputs_hlx": [], "outputs_game": [], "output": "default"}


def _render_res_split(value):
    """A KYTY_RENDER_RESOLUTION value's two parts: the value before ",min:" and the floor height (0: none or not one
    Kyty takes; loader/renderResolution.h ParseFloor)."""
    base, sep, floor = str(value).partition(",min:")
    if not sep:
        return base, 0
    return base, int(floor) if floor.isdigit() and floor == str(int(floor)) and int(floor) in RENDER_RES_FLOOR_HEIGHTS else 0


def _render_res_ok(value):
    """Whether `value` is a KYTY_RENDER_RESOLUTION Kyty takes (loader/renderResolution.h Parse), with or without a
    floor (",min:<height>")."""
    has_floor = ",min:" in str(value)
    value, floor = _render_res_split(value)
    if has_floor and not floor:
        return False
    if value == "game":
        return True
    kind, _, n = str(value).partition(":")
    if not n.isdigit() or n != str(int(n)):
        return False
    return (kind == "scale" and int(n) in RENDER_RES_SCALES) or \
        (kind == "fixed" and (int(n) in RENDER_RES_HEIGHTS or int(n) in RENDER_RES_STEP_HEIGHTS or int(n) in RENDER_RES_TIER_HEIGHTS))


def _render_resolution(tid, version, defaults, menu, env):
    """The Render resolution rows: which backend the title has ("live": PPSA38500 01.002.001 with KYTY_LIVE_RENDER_SCALE=menu
    from its title defaults or env file; "table": its profile maps the game's table of sizes; "step": Wolverine 01.001.005; "mode":
    Demon's Souls 01.007.000 and Gran Turismo 7 01.710.000 (at start only); "bounds": Saros 01.005.002; "tier": Astro
    Bot 01.019.000; "": none, no
    rows), whether the Kyty and
    wrapper in use take it, the menu file's choice ("default": none), the steps offered (PPSA38500: up to its PS5 size, what
    its render memory plan takes at the 4K output; a table: up to its mode's best), the game's own height where
    known without the game running (PPSA38500 1440), whether the value is an upper limit (dynamic resolution), and the title
    default's preset for a table (its "upscale_preset")."""
    tdenv = defaults.get("env") if isinstance(defaults.get("env"), dict) else {}
    live = str(env.get("KYTY_LIVE_RENDER_SCALE", tdenv.get("KYTY_LIVE_RENDER_SCALE", "")))
    key = (_canon(tid), version)  # (a region's copy: the title's rows, G17)
    backend = ("live" if key[0] == GFX_TITLE and key[1] in GFX_VERSIONS and live.startswith("menu")
               else "table" if _size_facts(tid, version, env)[3]
               else "step" if key == RENDER_RES_STEP and str(env.get("KYTY_RENDER_STEP_TABLE", "")) != "0"
               else "mode" if key in RENDER_RES_MODE and str(env.get("KYTY_RENDER_MODE_TABLE", "")) != "0"
               else "bounds" if key in RENDER_RES_BOUNDS_ALL and str(env.get("KYTY_RENDER_DRS_BOUNDS", "")) != "0"
               else "tier" if key == RENDER_RES_TIER and str(env.get("KYTY_RENDER_FIXED_TIER", "")) != "0" else "")
    own_h, max_scale, second_mode = RENDER_RES_MODE.get(key, (0, 0, False))
    bounds_mark, bounds_h, bounds_floor = RENDER_RES_BOUNDS_ALL.get(key, (b"", 0, 0))
    value = menu.get("KYTY_RENDER_RESOLUTION", "")
    p38500 = backend == "live"
    # The preset this start runs with, as the run script exports it (gaps.md G14): the env file's or menu file's line, else
    # title-defaults' only with Kyty's upscalers (HLX, FSR 3.1); with the game's own and no line, none (the game's own
    # dynamic resolution, shown as the game's).
    up = env.get("KYTY_UPSCALER") or menu.get("KYTY_UPSCALER") or defaults.get("upscaler") or "game"
    preset = env.get("KYTY_UPSCALE_PRESET") or menu.get("KYTY_UPSCALE_PRESET") or (
        defaults.get("upscale_preset") if _kyty_upscaler(up) else "")
    preset = preset if backend == "table" and preset in RENDER_PRESETS else ""
    d = {
        "rr_backend": backend,
        "rr_supported": bool(backend) and _binary_has(_emulator(), RENDER_RES_MARK) and _wrapper_has(RENDER_RES_WRAPPER_MARK)
        and (backend != "step" or _binary_has(_emulator(), RENDER_RES_STEP_MARK))
        and (backend != "mode" or _binary_has(_emulator(), RENDER_RES_MODE_MARK))
        and (backend != "bounds" or _binary_has(_emulator(), bounds_mark))
        and (backend != "tier" or _binary_has(_emulator(), RENDER_RES_TIER_MARK)),
        "rr": _render_res_split(value)[0] if _render_res_ok(value) else "default",
        # Saros: the Lowest row (a Kyty that takes ",min:"): the floor height in the menu file (0: the game's), the
        # heights offered (the page shows those not above the upper limit), the game's own.
        "rr_floor_supported": backend == "bounds" and _binary_has(_emulator(), RENDER_RES_FLOOR_MARK),
        "rr_floor": _render_res_split(value)[1] if _render_res_ok(value) else 0,
        "rr_floors": list(RENDER_RES_FLOOR_HEIGHTS) if backend == "bounds" else [],
        "rr_game_floor": bounds_floor if backend == "bounds" else 0,
        "rr_scales": ([p for p in RENDER_RES_SCALES if p <= max_scale] if backend == "mode"
                      else [p for p in RENDER_RES_SCALES if p * bounds_h <= 2160 * 100]  # (up to the 4K output)
                      if backend == "bounds" else [] if backend == "tier" else [p for p in RENDER_RES_SCALES if p <= 100]),
        "rr_heights": (list(RENDER_RES_STEP_OFFERED) if backend == "step"
                       else list(RENDER_RES_TIER_OFFERED if _binary_has(_emulator(), RENDER_RES_TIER_RESIZE_MARK) else RENDER_RES_TIER_HEIGHTS)
                       if backend == "tier" else [h for h in RENDER_RES_HEIGHTS if not p38500 or h <= 1440]),
        "rr_ps5": 1440 if p38500 else own_h if backend == "mode" else bounds_h if backend == "bounds" else 1368 if backend == "tier" else 0,
        "rr_drs": backend in ("table", "step", "bounds"),
        "rr_default": preset,
        "rr_second_mode": second_mode,  # Scale leaves its Cinematic mode alone, Fixed changes both
    }
    steps = _plan_steps(tid, backend)  # (the steps Kyty offered at the title's last start, when its plan file has them)
    if steps:
        d["rr_scales"], d["rr_heights"] = steps["scales"], steps["heights"]
        if backend == "bounds" and steps["floors"]:
            d["rr_floors"] = steps["floors"]
    return d


def _upscaler_default(defaults, plan=None):
    """What a start without a menu-file line runs: the title default's upscaler, except an HLX one that Kyty's last
    start could not set up (its plan greys it with missing:hlx_helper / missing:helixsr / missing:proton), which the
    launch wrapper turns to the game's own (kytyps5-run.sh hlx_setup; G47 A1/G7). Without a plan: the title default."""
    up = defaults.get("upscaler") if defaults.get("upscaler") in UPSCALERS else "game"
    if up.startswith("hlx_") and isinstance(plan, dict):
        row = next((r for r in plan.get("rows") or [] if isinstance(r, dict) and r.get("key") == "upscaler"), {})
        opt = next((o for o in row.get("options") or [] if isinstance(o, dict) and o.get("value") == up), {})
        if str(opt.get("reason", "")) in ("missing:hlx_helper", "missing:helixsr", "missing:proton"):
            return "game"
    return up


def _launch_settings(tid, version):
    """The game page's view of the upscaler and the flip rate cap: the choice in the menu file ("default"
    when there is none), what the game starts with without one, and any of them its env file pins (KYTYPS5_PIN:
    those win over the menu file) or only starts with."""
    menu = _keys_read(os.path.join(MENU_DIR, tid))
    env = _keys_read(os.path.join(ENV_DIR, tid))
    defaults = _title_defaults(tid)
    versions = _upscaler_versions(tid)
    preset_versions = _upscaler_versions(tid, True)
    flip_default = str((defaults.get("env") or {}).get("KYTY_FLIP_RATE", "title"))
    hz = _vblank_read(os.path.join(VBLANK_DIR, tid)) or _vblank_read(VBLANK_DEFAULT) or "0"  # 0: the screen's
    return {
        "upscaler": menu.get("KYTY_UPSCALER") if menu.get("KYTY_UPSCALER") in UPSCALERS else "default",
        "upscaler_default": _upscaler_default(defaults, _image_plan(tid)["plan"]),
        "upscaler_supported": version in versions,
        # FSR 3.1.4 (Kyty) is offered with a Kyty that has it, its sharpening with a wrapper that passes it.
        "fsr3_supported": _binary_has(_emulator(), FSR3_MARK),
        # HLX FSR 4 Full with a Kyty, a wrapper and a HelixSR release that have it.
        "hlx_full_supported": _hlx_full_supported(),
        "sharpness_supported": _wrapper_has(SHARPNESS_WRAPPER_MARK),
        "sharpness": menu.get("KYTY_UPSCALER_SHARPNESS") if menu.get("KYTY_UPSCALER_SHARPNESS") in SHARPNESS else "default",
        # The despeckle row: a title whose profile names its final composite, with a wrapper that passes the line.
        "despeckle_supported": _wrapper_has(DESPECKLE_WRAPPER_MARK) and _has_composite(tid, version),
        "despeckle": menu.get("KYTY_HLX_DESPECKLE") if menu.get("KYTY_HLX_DESPECKLE") in DESPECKLE else "default",
        # "TAA" or "FSR3": what the game's own upscaler ("Game default") is, as Kyty's Home menu shows it.
        "upscaler_game_kind": _upscaler_kind(tid, version),
        "upscaler_versions": versions,
        "flip_rate": menu.get("KYTY_FLIP_RATE") if menu.get("KYTY_FLIP_RATE") in FLIP_RATES else "default",
        "flip_rate_default": flip_default if flip_default in FLIP_RATES else "title",
        "refresh_hz": int(hz),
        "env_sets": {k: env[k] for k in ENV_NOTE_KEYS if k in env and _env_pinned(env, k)},
        "env_starts": {k: env[k] for k in ENV_NOTE_KEYS if k in env and not _env_pinned(env, k) and k not in menu},
        # The render size of a game whose profile has render presets: the player's choice in the menu file
        # ("default": none, the game's own size with its own TAA; title-defaults' preset with HLX). The wrapper
        # reads it from the menu file since 2026-12-10 (6ff5cffff); an older one ignores it there.
        "preset": menu.get("KYTY_UPSCALE_PRESET") if menu.get("KYTY_UPSCALE_PRESET") in RENDER_PRESETS + ("dynamic",) else "default",
        "preset_default": defaults.get("upscale_preset") if defaults.get("upscale_preset") in RENDER_PRESETS + ("dynamic",) else "quality",
        "preset_versions": preset_versions,
        **_resolution_settings(tid, version, defaults, menu, env, preset_versions),
        **_render_resolution(tid, version, defaults, menu, env),
        # Post-processing (Picture tab): the menu file's KYTY_POSTFX_* lines, the env file's pinned ones (which win), its
        # unpinned ones without a menu line (what the game starts with), and whether the game has a LUT file.
        "postfx_supported": _wrapper_has(POSTFX_MARKER),
        "postfx": {k: v for k, v in menu.items() if k in POSTFX},
        "postfx_env": {k: v for k, v in env.items() if k.startswith("KYTY_POSTFX_") and _env_pinned(env, k)},
        "postfx_starts": {k: v for k, v in env.items() if k.startswith("KYTY_POSTFX_") and not _env_pinned(env, k) and k not in menu},
        "postfx_lut": os.path.isfile(os.path.join(LUT_DIR, tid + ".cube")),
        # PPSA38500 graphics settings: offered for that title with a Kyty that has the engine.
        "graphics_supported": _canon(tid) == GFX_TITLE and _binary_has(_emulator(), GFX_SCHEMA.encode()),
        "hdr": _word_read(os.path.join(HDR_DIR, tid), HDR_MODES) or "global",
        "hdr_all": not os.path.exists(SDR_FLAG),
        "hdr_per_game": _hdr_per_game(),
    }


def _present_mode_write(tid, mode):
    """The file the wrapper reads; none for the default."""
    path = os.path.join(PRESENT_DIR, tid)
    if mode == PRESENT_MODES[0]:
        if os.path.lexists(path):
            os.remove(path)
        return
    _write_file(path, mode + "\n")


def _addons_scan(games, again=""):
    """Looks for the add-ons of every game not looked at yet (or changed since, or `again`): all
    found are on. Lines the user wrote into a game's file by hand stay, as the game's extra ones."""
    done = 0
    for g in games:
        tid = g["title_id"]
        key = _addon_key(g["path"], tid)
        entry = _load().get("addcont", {}).get(tid)
        if not key or (entry and entry.get("key") == key and tid != again):
            continue
        found = _find_addons(g["path"])
        if found is None:
            continue
        with _settings() as s:
            _addons_found(s.setdefault("addcont", {}), tid, key, found)
        done += 1
    return done


def _addons_found(addcont, tid, key, found):
    """What the look into a game's executable found goes to the settings' `addcont` and, but for a file that is not the
    plugin's, to the file the wrapper reads."""
    entry = addcont.get(tid)
    if not entry and _addcont_foreign(tid):
        # A file the plugin did not write (by hand, or by another tool): what it lists stays what the
        # game gets, and it is not rewritten. Found labels it leaves out start switched off.
        listed = _addcont_lines(tid)
        labels = {l.split("=", 1)[0] for l in listed}
        addcont[tid] = entry = {"key": key, "found": found,
                                "extra": sorted(l for l in listed if l.split("=", 1)[0] not in found),
                                "off": [l for l in found if l not in labels]}
        decky.logger.info("add-ons of %s: %d found, the existing file kept (%d off)", tid, len(found), len(entry["off"]))
        return
    entry = dict(entry or {})
    known = set(found) | set(entry.get("off", []))
    extra = entry.get("extra", []) + [l for l in _addcont_lines(tid) if l.split("=", 1)[0] not in known]
    entry.update({"key": key, "found": found, "extra": sorted(set(extra)),
                  "off": [l for l in entry.get("off", []) if l in found or l in {e.split("=", 1)[0] for e in extra}]})
    addcont[tid] = entry
    _addcont_write(tid, entry)
    decky.logger.info("add-ons of %s: %d found, %d by hand", tid, len(found), len(entry["extra"]))


def _addons(tid, entry):
    """The game's add-ons for its menu: found ones first, then the user's own lines."""
    off = set((entry or {}).get("off", []))
    rows = [{"label": l, "on": l not in off, "found": True, "folder": ""} for l in (entry or {}).get("found", [])]
    for l in (entry or {}).get("extra", []):
        label, _, folder = l.partition("=")
        rows.append({"label": label, "on": label not in off, "found": False, "folder": folder})
    return rows


# --- patches ------------------------------------------------------------------------------------
# A patch (a cheat) rewrites bytes of the game's code in memory as the game loads. Kyty stops a game
# given a file for another version, or with a write it cannot place: only a file for exactly this
# version is taken, and only the patches whose every write Kyty can apply.
_PATCH_NAME = re.compile(r"\A([A-Z]{4}[0-9]{5})_([0-9]+(?:\.[0-9]+)+)_[A-Za-z0-9_.-]+\.(json|shn)\Z")
_PATCH_OFFSET = re.compile(r"\A(?:0[xX])?[0-9a-fA-F]{1,16}\Z")
_PATCH_BYTES = re.compile(r"\A(?:[0-9a-fA-F]{2})+\Z")
_PATCH_UNPLACED = ("section", "sectionName", "sectionProtection", "logicalOffset", "sectionOffset")
_PATCH_DOWNLOAD = (OSError, http.client.HTTPException)
_patch_catalog = {"time": 0.0, "files": None}


def _get_limited(url, limit):
    req = urllib.request.Request(url, headers={"User-Agent": "KytyPS5-Native-Decky"})
    with urllib.request.urlopen(req, timeout=20, context=_ssl_context()) as r:
        data = r.read(limit + 1)
    if len(data) > limit:
        raise ValueError("the download is larger than expected")
    return data


def _patch_files(again=False):
    """The collection's files by title id, and why it could not be read now ("" when it was). Read at
    most once an hour; while the collection cannot be reached, the list read last (None without one)."""
    now = time.time()
    if _patch_catalog["files"] is not None and not again and now - _patch_catalog["time"] < 3600:
        return _patch_catalog["files"], ""
    index = os.path.join(PATCH_CACHE, "index.json")
    files = {}
    try:
        for fmt in ("json", "shn"):
            text = _get_limited(PATCH_SOURCE + fmt + ".txt", 2 << 20).decode("utf-8", "replace").lstrip("\ufeff")
            for line in text.splitlines():
                name = line.split("=", 1)[0].strip()
                m = _PATCH_NAME.match(name)
                if m and m.group(3) == fmt:
                    files.setdefault(m.group(1), []).append({"name": name, "version": m.group(2), "format": fmt})
    except (*_PATCH_DOWNLOAD, ValueError) as e:
        _patch_catalog.update(time=0.0, files=None)
        try:
            with open(index) as f:
                return json.load(f), str(e) or type(e).__name__
        except (OSError, ValueError):
            return None, str(e) or type(e).__name__
    _write_file(index, json.dumps(files), user=False)
    _patch_catalog.update(time=now, files=files)
    return files, ""


_XML_ENTITY = re.compile(r"&(#[xX][0-9a-fA-F]+|#[0-9]+|amp|lt|gt|quot|apos);")
_XML_ATTRIBUTE = re.compile(r'(\w+)="([^"]*)"')


def _xml_text(text):
    def entity(m):
        e = m.group(1)
        if e[0] == "#":
            return chr(int(e[2:], 16) if e[1] in "xX" else int(e[1:]))
        return {"amp": "&", "lt": "<", "gt": ">", "quot": '"', "apos": "'"}[e]
    return _XML_ENTITY.sub(entity, text)


def _patch_trainer(data):
    """A trainer file (XML) as the patch document Kyty reads. Read by its few tags: Decky's Python has
    no XML parser."""
    text = data.decode("utf-8", "replace").lstrip("\ufeff")
    head = re.search(r"<Trainer\b([^>]*)>", text)
    if head is None:
        raise ValueError("not a trainer file")
    trainer = {k: _xml_text(v) for k, v in _XML_ATTRIBUTE.findall(head.group(1))}
    mods = []
    for cheat in re.finditer(r"<Cheat\b([^>]*?)(?:/>|>(.*?)</Cheat>)", text, re.S):
        memory = []
        for line in re.finditer(r"<Cheatline\b[^>]*>(.*?)</Cheatline>", cheat.group(2) or "", re.S):
            fields = {k: _xml_text(v).strip() for k, v in re.findall(r"<(\w+)>([^<]*)</\1>", line.group(1))}
            write = {}
            if "Offset" in fields:
                write["offset"] = fields["Offset"]
            if "ValueOn" in fields:
                write["on"] = fields["ValueOn"].replace("-", "")
            if "ValueOff" in fields:
                write["off"] = fields["ValueOff"].replace("-", "")
            if fields.get("Section", "0") != "0":
                write["section"] = fields["Section"]
            if re.search(r"<Absolute\b", line.group(1)):
                write["absolute"] = True
            memory.append(write)
        mods.append({"name": _xml_text(dict(_XML_ATTRIBUTE.findall(cheat.group(1))).get("Text", "")), "memory": memory})
    return {"name": trainer.get("Game", ""), "id": trainer.get("Cusa", ""), "version": trainer.get("Version", ""),
            "process": trainer.get("Process", ""), "credits": [trainer.get("Moder", "")], "mods": mods}


def _patch_writes(memory):
    """A patch's writes as Kyty takes them; None when it could not place one of them."""
    if not isinstance(memory, list) or not memory:
        return None
    writes = []
    for w in memory:
        if not isinstance(w, dict) or any(k in w for k in _PATCH_UNPLACED) or w.get("absolute") not in (None, False):
            return None
        offset, on, off = w.get("offset"), w.get("on"), w.get("off")
        if not all(isinstance(v, str) for v in (offset, on, off)):
            return None
        if not _PATCH_OFFSET.match(offset) or not _PATCH_BYTES.match(on) or not _PATCH_BYTES.match(off) or len(on) != len(off):
            return None
        expected = w.get("expected")
        if expected is not None and (not isinstance(expected, str) or expected.lower() != off.lower()):
            return None
        writes.append({"offset": offset, "on": on, "off": off})
    return writes


def _patch_document(doc, tid, version):
    """The document cut down to what Kyty can apply to this game; ValueError says why there is nothing."""
    if not isinstance(doc, dict) or str(doc.get("id", "")).upper() != tid.upper():
        raise ValueError("made for another game")
    if doc.get("version") != version:
        raise ValueError("made for another version of the game")
    if str(doc.get("process", "")).lower() != "eboot.bin" or "master" in doc:
        raise ValueError("made in a way Kyty cannot apply")
    mods, names = [], set()
    for mod in doc.get("mods") if isinstance(doc.get("mods"), list) else []:
        if not isinstance(mod, dict) or not isinstance(mod.get("name"), str) or "module_name" in mod:
            continue
        name = " ".join(mod["name"].split())
        writes = _patch_writes(mod.get("memory"))
        if not name or writes is None:
            continue
        # The switches go by name: a second patch of the same name gets a number.
        unique, n = name, 2
        while unique in names:
            unique, n = f"{name} ({n})", n + 1
        names.add(unique)
        hint = mod.get("hint")
        mods.append({"name": unique, "hint": " ".join(hint.split()) if isinstance(hint, str) else "", "memory": writes})
    if not mods:
        raise ValueError("nothing in it Kyty can apply")
    credits = doc.get("credits") if isinstance(doc.get("credits"), list) else []
    return {"name": str(doc.get("name") or ""), "id": tid, "version": version, "process": "eboot.bin",
            "credits": [c.strip() for c in credits if isinstance(c, str) and c.strip()], "mods": mods}


def _patch_file(tid):
    return os.path.join(PATCHES_DIR, tid + ".json")


def _patch_cached(name):
    return os.path.join(PATCH_CACHE, name + ".json")


def _patch_write(tid, doc, on):
    """The file the wrapper gives Kyty: every patch of the document, the switched-on ones enabled.
    No file while none is on."""
    path = _patch_file(tid)
    if doc is None or not any(m["name"] in on for m in doc["mods"]):
        if os.path.exists(path):
            os.remove(path)
        return
    out = {**doc, "mods": [{**m, "enabled": m["name"] in on} for m in doc["mods"]]}
    _write_file(path, json.dumps(out, indent=1, ensure_ascii=False))


def _patch_forget(tid):
    with _settings() as s:
        s.get("patches", {}).pop(tid, None)


def _patch_read(tid, version, again=False):
    """The game's patch document (None without one) and what to show: state "ready", "none" (the
    collection has none for this version; `others` are the versions it has) or "offline"."""
    entry = _load().get("patches", {}).get(tid)
    if entry and entry.get("version") != version:
        # The game was replaced by another version: its old patches would stop it from starting.
        _patch_write(tid, None, [])
        _patch_forget(tid)
        entry = None
    cached = None
    if entry:
        try:
            with open(_patch_cached(entry["file"]), encoding="utf-8") as f:
                cached = json.load(f)
        except (OSError, ValueError, KeyError):
            cached = None
    if cached and not again:
        return cached, {"state": "ready"}
    files, error = _patch_files(again)
    if files is None:
        return cached, {"state": "ready" if cached else "offline", "error": error}
    mine = files.get(tid, [])
    others = sorted({f["version"] for f in mine} - {version})
    why = ""
    # The collection's own format first: it has a description of each patch.
    for f in sorted((f for f in mine if f["version"] == version), key=lambda f: (f["format"] != "json", f["name"])):
        try:
            data = _get_limited(PATCH_SOURCE + f["format"] + "/" + f["name"], 8 << 20)
            doc = _patch_document(json.loads(data) if f["format"] == "json" else _patch_trainer(data), tid, version)
        except _PATCH_DOWNLOAD as e:
            return cached, {"state": "ready" if cached else "offline", "error": str(e) or type(e).__name__}
        except ValueError as e:
            why = f"{f['name']}: {e}"
            decky.logger.info("patches of %s: %s", tid, why)
            continue
        _write_file(_patch_cached(f["name"]), json.dumps(doc, ensure_ascii=False), user=False)
        names = {m["name"] for m in doc["mods"]}
        with _settings() as s:
            kept = s.setdefault("patches", {})
            on = [n for n in (kept.get(tid) or {}).get("on", []) if n in names]  # (as it is now: the download took its time)
            kept[tid] = {"version": version, "file": f["name"], "count": len(doc["mods"]), "on": on}
            _patch_write(tid, doc, on)
        return doc, {"state": "ready"}
    if entry:
        _patch_write(tid, None, [])
        _patch_forget(tid)
    return None, {"state": "none", "others": others, "error": why}


def _icon(path, tid):
    """The shortcut's icon file: the folder's own, or one taken out of the archive."""
    if not path.endswith(".zar"):
        return _overlaid(path, os.path.join("sce_sys", "icon0.png"))
    icon = os.path.join(ART_CACHE, f"{tid}-icon0.png")
    if not os.path.exists(icon):
        data = _sce_sys(path, "icon0.png")
        if data:
            os.makedirs(ART_CACHE, exist_ok=True)
            with open(icon, "wb") as f:
                f.write(data)
    return icon


# --- trophies -------------------------------------------------------------------------------------
# A game's trophies for Steam's achievement pages (frontend: trophies.ts; off until switched on). The
# list is the game's sce_sys/trophy2/trophy00.ucp, read with the same rules and limits as Kyty's own
# reader (src/common/trophies.cpp); what is unlocked is the file Kyty writes,
# <SHARE>/data/_Trophies/<title id>/trophies_<user id>_0.json. Nothing is written back.
TROPHY_LOCALES = ("ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR",
                  "zh-Hant", "zh-Hans", "fi-FI", "sv-SE", "da-DK", "no-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR",
                  "es-419", "ar-AE", "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID",
                  "uk-UA")  # Kyty's console languages, in their order (src/common/localization.cpp)
TROPHY_PACKAGE_MAX = 1 << 30
TROPHY_UNLOCKS_MAX = 1 << 20
TROPHY_EPOCH_TICK = 62135596800000000  # 1970-01-01 in Kyty's ticks (microseconds since 0001-01-01)
TROPHY_TICK_MAX = 315537897599999999
TROPHY_GRADES = {"P": "platinum", "G": "gold", "S": "silver", "B": "bronze"}
TROPHY_DIR = os.path.join(decky.DECKY_PLUGIN_RUNTIME_DIR, "trophies")
TROPHY_UNLOCKS_DIR = os.path.join(SHARE, "data", "_Trophies")
# Bounds: parsed lists of 4 games in memory, icons of 8 games on disk; the least recently asked for go.
TROPHY_LISTS = 4
TROPHY_ICON_GAMES = 8
_TITLE_ID = re.compile(r"\A[A-Za-z0-9_-]{1,32}\Z")
_trophy_lists = collections.OrderedDict()
_trophy_lock = threading.Lock()


def _be(data):
    return int.from_bytes(data, "big")


def _ucp_files(read, total):
    """The files of a trophy package: {name: (offset, length)}, or None when it is not one."""
    if total < 0x40 or total > TROPHY_PACKAGE_MAX:
        return None
    head = read(0, 0x18)
    if len(head) < 0x18 or _be(head[0:4]) != 0xb228c60a or _be(head[4:8]) != 1:
        return None
    size, count, toc = _be(head[8:16]), _be(head[16:20]), _be(head[20:24])
    if size < 0x40 or size > total or count > 4096 or toc > size or 0x20 + count * 0x40 > size - toc:
        return None
    table = read(toc + 0x20, count * 0x40)
    if len(table) < count * 0x40:
        return None
    files = {}
    for i in range(count):
        entry = table[i * 0x40:(i + 1) * 0x40]
        name = entry[:0x20].split(b"\0", 1)[0].decode("utf-8", "replace")
        offset, length = _be(entry[0x20:0x28]), _be(entry[0x28:0x30])
        if offset > size or length > size - offset:
            return None
        files[name] = (offset, length)
    return files


def _trophy_id(value):
    """An id as Kyty reads one: a non-negative int, or a string of digits; -1 otherwise."""
    if isinstance(value, bool):
        return -1
    if isinstance(value, int):
        return value if 0 <= value <= 0x7fffffff else -1
    if isinstance(value, str) and value.isdigit() and value.isascii():
        n = int(value)
        return n if n <= 0x7fffffff else -1
    return -1


def _trophy_unsigned(value):
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value if value >= 0 else None
    if isinstance(value, str) and value.isdigit() and value.isascii():
        return int(value)
    return None


def _ucp_parse(read, files, locale):
    """The trophy list of a package, texts in `locale` (else the package's default language); None
    when the package does not read as Kyty would read it."""
    def json_file(name):
        if name not in files:
            return None
        offset, length = files[name]
        try:
            return json.loads(read(offset, length))
        except ValueError:
            return None

    conf = json_file("tropconf.json")
    if not isinstance(conf, dict) or not isinstance(conf.get("trophies"), list) or \
            len(conf["trophies"]) > 1000 or not isinstance(conf.get("defaultLanguage"), str):
        return None
    meta = json_file(f"tropmeta_{locale}.json")
    if meta is None:
        meta = json_file(f"tropmeta_{conf['defaultLanguage']}.json")
    texts = meta.get("metadata") if isinstance(meta, dict) else None
    if not isinstance(texts, dict) or not isinstance(texts.get("titleMetadata"), dict) or \
            not isinstance(texts["titleMetadata"].get("name"), str) or \
            not isinstance(texts.get("trophyMetadata"), list):
        return None
    title = texts["titleMetadata"]["name"]
    groups = {-1: title}
    trophies = {}
    for d in conf["trophies"]:
        if not isinstance(d, dict) or "id" not in d or not isinstance(d.get("grade"), str):
            return None
        tid = _trophy_id(d["id"])
        if tid < 0 or d["grade"] not in TROPHY_GRADES:
            return None
        group = -1
        if "groupId" in d:
            group = _trophy_id(d["groupId"])
            if group < 0:
                return None
        t = {"id": tid, "grade": TROPHY_GRADES[d["grade"]], "group": group, "hidden": d.get("hidden") is True,
             "platinum": _trophy_id(d["platinumTrophyId"]) if "platinumTrophyId" in d else -1,
             "name": "", "detail": "", "target": 0, "icon": f"trop{tid:04}.png" in files}
        cond = d.get("unlockCondition")
        if isinstance(cond, dict) and cond.get("progressive") is True:
            target = _trophy_unsigned(cond.get("targetValue"))
            if target:
                t["target"] = target
        groups.setdefault(group, "")
        if len(groups) > 50 or tid in trophies:
            return None
        trophies[tid] = t
    for g in texts.get("groupMetadata") or []:
        if isinstance(g, dict) and isinstance(g.get("name"), str):
            gid = _trophy_id(g.get("id"))
            if gid in groups:
                groups[gid] = g["name"]
    for text in texts["trophyMetadata"]:
        t = trophies.get(_trophy_id(text.get("id"))) if isinstance(text, dict) else None
        if t is None:
            continue
        for key, field in (("name", "name"), ("detail", "detail")):
            if isinstance(text.get(key), str):
                t[field] = text[key]
    return {"title": title, "groups": [{"id": g, "name": n} for g, n in sorted(groups.items())],
            "trophies": [trophies[k] for k in sorted(trophies)]}


def _trophies_on(s):
    """Trophies in Steam: on unless switched off (settings key trophies_in_steam)."""
    return bool(s.get("trophies_in_steam", True))


def _ucp_stamp(path):
    """Size and time of the game's trophy package (of the .zar holding it): what a change shows in."""
    target = path if path.endswith(".zar") else os.path.join(path, "sce_sys", "trophy2", "trophy00.ucp")
    try:
        st = os.stat(target)
    except OSError:
        return None
    return f"{st.st_size}-{int(st.st_mtime)}"


def _ucp_reader(path):
    """(read(offset, length), total size) for the game's trophy package, None without one. A folder's
    package is read where needed; one in a .zar comes out whole (Kyty's --zar-cat), is used and dropped,
    not kept in the .zar cache."""
    if not path.endswith(".zar"):
        ucp = _overlaid(path, os.path.join("sce_sys", "trophy2", "trophy00.ucp"))
        try:
            total = os.path.getsize(ucp)
        except OSError:
            return None

        def read(offset, length):
            with open(ucp, "rb") as f:
                f.seek(offset)
                return f.read(length)
        return read, total
    try:
        p = subprocess.run([_emulator(), "--zar-cat", path, "sce_sys/trophy2/trophy00.ucp"],
                           capture_output=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as e:
        decky.logger.error("trophies of %s: %s", path, e)
        return None
    if p.returncode != 0 or not p.stdout:
        return None
    data = p.stdout
    return (lambda offset, length: data[offset:offset + length]), len(data)


def _icons_current(title_id, stamp):
    return _read(os.path.join(TROPHY_DIR, title_id, "stamp")) == stamp


def _icons_write(title_id, read, files, stamp, trophies):
    """The trophies' icons as files Decky serves (data/trophies/<title id>/); a locked one is an SVG
    showing the same picture in grey."""
    folder = os.path.join(TROPHY_DIR, title_id)
    shutil.rmtree(folder, ignore_errors=True)
    os.makedirs(folder, exist_ok=True)
    for t in trophies:
        name = f"trop{t['id']:04}"
        if not t["icon"] or name + ".png" not in files:
            continue
        png = read(*files[name + ".png"])
        with open(os.path.join(folder, name + ".png"), "wb") as f:
            f.write(png)
        w, h = (_be(png[16:20]), _be(png[20:24])) if png[12:16] == b"IHDR" else (256, 256)
        with open(os.path.join(folder, name + "_locked.svg"), "w") as f:
            f.write(f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">'
                    '<filter id="g"><feColorMatrix type="saturate" values="0"/></filter>'
                    f'<image width="{w}" height="{h}" filter="url(#g)" opacity="0.6" '
                    f'href="data:image/png;base64,{base64.b64encode(png).decode()}"/></svg>')
    with open(os.path.join(folder, "stamp"), "w") as f:
        f.write(stamp)


def _icons_keep(title_id):
    """Marks the game's icons as just used; those of all but the TROPHY_ICON_GAMES most recent go."""
    try:
        os.utime(os.path.join(TROPHY_DIR, title_id, "stamp"))
        games = [d for d in os.listdir(TROPHY_DIR) if os.path.isdir(os.path.join(TROPHY_DIR, d))]
    except OSError:
        return

    def used(d):
        try:
            return os.path.getmtime(os.path.join(TROPHY_DIR, d, "stamp"))
        except OSError:
            return 0
    for d in sorted(games, key=used, reverse=True)[TROPHY_ICON_GAMES:]:
        shutil.rmtree(os.path.join(TROPHY_DIR, d), ignore_errors=True)


def _trophy_unlocks(title_id):
    """{trophy id: (unix seconds or 0, ...)}, {trophy id: progress} from Kyty's file (the newest one
    when there are several users)."""
    files = glob.glob(os.path.join(TROPHY_UNLOCKS_DIR, title_id, "trophies_*_0.json"))
    if not files:
        return {}, {}
    path = max(files, key=os.path.getmtime)
    try:
        if os.path.getsize(path) > TROPHY_UNLOCKS_MAX:
            return {}, {}
        with open(path, "rb") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}, {}
    if not isinstance(data, dict) or not isinstance(data.get("unlockedTrophies"), list):
        return {}, {}
    unlocked = {i: 0 for i in map(_trophy_id, data["unlockedTrophies"]) if i >= 0}
    for key, tick in (data.get("unlockedAt") or {}).items():
        i, tick = _trophy_id(key), _trophy_unsigned(tick)
        if i in unlocked and tick is not None and TROPHY_EPOCH_TICK <= tick <= TROPHY_TICK_MAX:
            unlocked[i] = (tick - TROPHY_EPOCH_TICK) // 1000000
    progress = {}
    for key, value in (data.get("progressValues") or {}).items():
        i, value = _trophy_id(key), _trophy_unsigned(value)
        if i >= 0 and value is not None:
            progress[i] = value
    return unlocked, progress


def _trophies(path, language):
    """The game's trophies and what is unlocked, for Steam; None without a trophy list."""
    locale = TROPHY_LOCALES[language] if isinstance(language, int) and 0 <= language < len(TROPHY_LOCALES) \
        else TROPHY_LOCALES[1]
    try:
        param = json.loads(_sce_sys(path, "param.json") or b"")
    except ValueError:
        return None
    title_id = param.get("titleId") or ""
    if not _TITLE_ID.match(title_id):
        return None
    stamp = _ucp_stamp(path)
    if stamp is None:
        return None
    key = (path, stamp, locale)
    with _trophy_lock:
        listed = _trophy_lists.get(key)
        if listed is not None:
            _trophy_lists.move_to_end(key)
    if listed is None or not _icons_current(title_id, stamp):
        reader = _ucp_reader(path)
        files = _ucp_files(*reader) if reader else None
        if listed is None:
            listed = _ucp_parse(reader[0], files, locale) if files else None
            if listed is None:
                decky.logger.error("trophies of %s: no package, or it does not read", path)
                return None
            with _trophy_lock:
                _trophy_lists[key] = listed
                while len(_trophy_lists) > TROPHY_LISTS:
                    _trophy_lists.popitem(last=False)
        if files and not _icons_current(title_id, stamp):
            _icons_write(title_id, reader[0], files, stamp, listed["trophies"])
    _icons_keep(title_id)
    unlocked, progress = _trophy_unlocks(title_id)
    return {"title_id": title_id, **listed,
            "unlocked": {str(k): v for k, v in unlocked.items()},
            "progress": {str(k): v for k, v in progress.items()}}


class Plugin:
    async def _main(self):
        decky.logger.info("KytyPS5-Native plugin %s", decky.DECKY_PLUGIN_VERSION)
        # Nothing is scanned or downloaded at start: a game's add-ons are looked for when the
        # game is opened or launched in Steam (look_for_addons_at) or from its page here (find_addons),
        # releases when Updates is pressed. Written once: _drop_former_standards.
        try:
            await asyncio.to_thread(_drop_former_standards)
        except OSError:
            decky.logger.exception("old standards")  # (tried again at the next start)
        loop = asyncio.get_event_loop()
        loop.create_task(self._repair_helper())

    # One add-on scan at a time (it reads the whole executable).
    _addons_lock = None

    async def _scan_addons(self, games, again=""):
        if Plugin._addons_lock is None:
            Plugin._addons_lock = asyncio.Lock()
        async with Plugin._addons_lock:
            try:
                return await asyncio.to_thread(_addons_scan, games, again)
            except Exception:
                decky.logger.exception("add-ons")
                return 0

    async def look_for_addons_at(self, path):
        """The add-ons of the game a Steam shortcut starts (folder or .zar, anywhere), when the shortcut
        is opened or launched: looked for once per executable, as for the games in the folder."""
        if not (os.path.isdir(path) or (path.endswith(".zar") and os.path.isfile(path))):
            return {"ok": False, "log": "no game there"}
        try:
            param = json.loads(await asyncio.to_thread(_sce_sys, path, "param.json") or b"")
        except ValueError:
            param = {}
        tid = param.get("titleId") or ""
        if not re.fullmatch(r"[A-Za-z0-9_-]+", tid):
            return {"ok": False, "log": "no title id"}
        return {"ok": True, "found": await self._scan_addons([{"title_id": tid, "path": path}])}

    # A helper that did not install (stock SteamOS before 2026-10-30) or went missing goes in again.
    async def _repair_helper(self):
        if await asyncio.to_thread(_helper_missing):
            code, out = await asyncio.to_thread(_install_helper)
            decky.logger.info("root helper reinstalled (%d): %s", code, out)

    async def _unload(self):
        pass

    # --- state ------------------------------------------------------------------------------------

    async def get_state(self):
        s = _load()
        folder = s.get("games_dir") or os.path.join(HOME, "Games")
        games = await asyncio.to_thread(_games, s)
        known = s.get("games", {})
        # A missing folder (a drive not mounted) has no games: their shortcuts go, and come back with it.
        try:
            folder_state = "ok" if os.listdir(folder) else "empty"
        except OSError:
            folder_state = "missing"
        addcont = s.get("addcont", {})
        for g in games:
            g.update({"appid": 0, "keep_steam": False, **known.get(g["title_id"], {})})
            rows = _addons(g["title_id"], addcont.get(g["title_id"]))
            g["addons"] = len(rows)
            g["addons_on"] = sum(r["on"] for r in rows)
            g["patches_on"] = len(s.get("patches", {}).get(g["title_id"], {}).get("on", []))
        kyty = _kyty()
        release, local = _plugin_release()
        # Nothing here can be updated from GitHub: a notice left by an earlier check would be wrong.
        if local and kyty["source"] != "plugin" and os.path.exists(UPDATE_FLAG):
            await asyncio.to_thread(_update_flag, "", False)
        return {
            "kyty_dir": kyty["dir"],
            "runner": kyty["runner"],
            "kyty_version": _read(kyty["version"]),
            "kyty_build": await asyncio.to_thread(_kyty_build, kyty["emulator"]) if kyty["source"] else None,
            # "plugin": installed and updated by this plugin; "package": MastaG's kytyps5-native-git,
            # updated by pacman; "appimage": the AppImage's copy, which the AppImage updates. Only the
            # plugin's own is installed, updated or rolled back here. "": none.
            "kyty_source": kyty["source"],
            "kyty_previous": _read(os.path.join(KYTY_PREV, "VERSION"))
            if os.access(os.path.join(KYTY_PREV, "kyty_emulator"), os.X_OK) else "",
            "channel": _channel(),
            "kyty_installed": bool(kyty["source"]),
            "helper": _run("systemctl", "is-active", "kyty-lodhw.service")[1] == "active",
            "plugin_version": decky.DECKY_PLUGIN_VERSION,
            "plugin_release": release,
            "plugin_local": local,
            "home": HOME,
            "games_dir": folder,
            "games_dir_state": folder_state,
            "art_version": s.get("art_version", 1),
            "games": games,
            "gone": {k: v for k, v in known.items() if k not in {g["title_id"] for g in games} and v.get("appid")},
            "hdr": not os.path.exists(SDR_FLAG),
            "user_name": _user_name_state(),
            "plugins": _plugins_state(),
            "vblank": _vblank_read(VBLANK_DEFAULT) or "screen",
            "audio": _audio_read(AUDIO_DEFAULT) or "auto",
            "language": _word_read(LANGUAGE_DEFAULT, TROPHY_LOCALES) or "steam",
            "kytylink": _kytylink_on(),
            "kytylink_supported": _wrapper_has('"$CONFIG/kytylink"'),
            "kytylink_library": await asyncio.to_thread(_kytylink_library),
            "ps5_apu": _ps5_apu(),
            "kernel": _kernel_status(),
            "game_running": _game_running(),
            "trophies_in_steam": _trophies_on(s),
        }

    async def latest_release(self, channel=None):
        channel = channel if channel in CHANNELS else _channel()
        try:
            rel = await asyncio.to_thread(_fetch_release, channel)
        except Exception as e:
            decky.logger.error("latest %s release: %s", channel, e)
            return {"tag": "", "channel": channel, "error": str(e)}
        rel["channel"] = channel
        # Any other tag is an update, older ones too: switching the channel goes to its release. The
        # AppImage's Kyty has its own releases and updates: only the plugin's own install is compared.
        kyty = _read(os.path.join(KYTY_DIR, "VERSION")) if _kyty()["source"] == "plugin" else ""
        plugin, local = _plugin_release()
        newer = (kyty and rel["kyty_url"] and rel["tag"] != kyty) or \
                (plugin and not local and rel["plugin_url"] and rel["tag"] != plugin)
        # Only the set channel's release is offered when a game starts.
        if channel == _channel():
            _update_flag(rel["tag"], newer)
        return rel

    async def set_channel(self, channel):
        if channel not in CHANNELS:
            return {"tag": "", "channel": _channel(), "error": f"unknown channel {channel}"}
        with _settings() as s:
            s["channel"] = channel
        return await self.latest_release(channel)

    # --- KytyPS5-Native ---------------------------------------------------------------------------

    async def install_kyty(self, url, tag):
        if _game_running():
            return {"ok": False, "log": "a game is running"}

        def work():
            _mkdir_user(SHARE)
            with tempfile.TemporaryDirectory(dir=SHARE) as tmp:
                archive = os.path.join(tmp, "kyty.tar.gz")
                _get(url, archive)
                new = os.path.join(tmp, "kyty")
                with tarfile.open(archive) as t:
                    try:
                        t.extractall(new, filter="data")
                    except TypeError:
                        t.extractall(new)
                with open(os.path.join(new, "VERSION"), "w") as f:
                    f.write(tag + "\n")
                # Kyty keeps saves, trophies and download data in its working folder, its own folder when
                # its launcher starts it. They live in data/ (an update replaces kyty/ whole), linked here
                # so Kyty run that way and the shortcuts (kytyps5-run.sh works in data/) share them.
                for d in ("_SaveData", "_Trophies", "_DownloadData"):
                    os.makedirs(os.path.join(SHARE, "data", d), exist_ok=True)
                    if not os.path.lexists(os.path.join(new, d)):
                        os.symlink(os.path.join("..", "data", d), os.path.join(new, d))
                _chown(os.path.join(SHARE, "data"))
                _chown(new)
                # The installed Kyty stays as the previous one (a single copy) for rollback_kyty.
                if os.access(os.path.join(KYTY_DIR, "kyty_emulator"), os.X_OK):
                    old = KYTY_PREV + ".old"
                    shutil.rmtree(old, ignore_errors=True)
                    if os.path.lexists(KYTY_PREV):
                        os.rename(KYTY_PREV, old)
                    os.rename(KYTY_DIR, KYTY_PREV)
                    shutil.rmtree(old, ignore_errors=True)
                else:
                    shutil.rmtree(KYTY_DIR, ignore_errors=True)
                os.rename(new, KYTY_DIR)
            if os.path.exists(UPDATE_FLAG):
                os.remove(UPDATE_FLAG)
            if not _ps5_apu():
                return {"ok": True, "log": ""}
            code, out = _install_helper()
            return {"ok": code == 0, "log": out}
        try:
            return await asyncio.to_thread(_while_busy, work)
        except Exception as e:
            decky.logger.exception("install")
            return {"ok": False, "log": str(e)}

    async def mako_model_status(self):
        """MAKO FG's downloaded model (see MAKO_FILES)."""
        return await asyncio.to_thread(_mako_model)

    async def install_mako_model(self):
        """Downloads MAKO FG's model. The Setup tab calls it only after the user accepted the licence."""
        try:
            m = await asyncio.to_thread(_while_busy, _mako_install)
        except Exception as e:
            decky.logger.exception("mako model")
            return {"ok": False, "log": str(e)}
        decky.logger.info("MAKO FG model %s from %s at %s (licence accepted by the user)", MAKO_VERSION, MAKO_REPO, MAKO_COMMIT)
        return {"ok": m["ok"], "log": "" if m["ok"] else "the files do not match after the download"}

    async def hlx_dlss_status(self):
        """HLX DLSS's set-up: available, installed, running, job, percent, text, time, why."""
        return await asyncio.to_thread(_hlx_dlss_status)

    async def start_hlx_dlss_setup(self):
        """Starts HLX DLSS's set-up. The Setup tab calls it only after the user accepted what it downloads."""
        try:
            r = await asyncio.to_thread(_hlx_dlss_start)
        except Exception as e:
            decky.logger.exception("hlx dlss setup")
            return {"ok": False, "log": str(e)}
        if r["ok"]:
            decky.logger.info("HLX DLSS set-up started (NVIDIA's DLSS DLL licence accepted by the user)")
        return r

    async def cancel_hlx_dlss_setup(self):
        return await asyncio.to_thread(_hlx_dlss_cancel)

    async def mako_program_status(self):
        """MAKO FG's downloaded program (see MAKO_PROGRAM_FILES)."""
        return await asyncio.to_thread(_mako_program)

    async def install_mako_program(self):
        """Downloads MAKO FG's own program. The Setup tab calls it only after the user accepted its terms."""
        try:
            m = await asyncio.to_thread(_while_busy, _mako_program_install)
        except Exception as e:
            decky.logger.exception("mako program")
            return {"ok": False, "log": str(e)}
        decky.logger.info("MAKO FG program %s from %s at %s (terms accepted by the user)", MAKO_PROGRAM_VERSION, MAKO_REPO, MAKO_PROGRAM_COMMIT)
        return {"ok": m["ok"], "log": "" if m["ok"] else "the files do not match after the download"}

    async def remove_mako_program(self):
        m = await asyncio.to_thread(_mako_program_remove)
        return {"ok": not m["installed"], "log": "" if not m["installed"] else "could not remove " + m["path"]}

    async def remove_mako_model(self):
        m = await asyncio.to_thread(_mako_remove)
        return {"ok": not m["installed"], "log": "" if not m["installed"] else "could not remove " + m["path"]}

    async def rollback_kyty(self):
        """Back to the Kyty the last install replaced; the one installed now becomes the previous."""
        if _game_running():
            return {"ok": False, "log": "a game is running"}
        if not os.access(os.path.join(KYTY_PREV, "kyty_emulator"), os.X_OK):
            return {"ok": False, "log": "no previous version"}

        def work():
            swap = KYTY_DIR + ".swap"
            shutil.rmtree(swap, ignore_errors=True)
            if os.path.lexists(KYTY_DIR):
                os.rename(KYTY_DIR, swap)
            os.rename(KYTY_PREV, KYTY_DIR)
            if os.path.lexists(swap):
                os.rename(swap, KYTY_PREV)
            tag = _read(os.path.join(KYTY_DIR, "VERSION"))
            if not _ps5_apu():
                return {"ok": True, "log": "", "tag": tag}
            code, out = _install_helper()
            return {"ok": code == 0, "log": out, "tag": tag}
        try:
            r = await asyncio.to_thread(_while_busy, work)
        except Exception as e:
            decky.logger.exception("rollback")
            return {"ok": False, "log": str(e)}
        await self.latest_release()
        return r

    async def install_plugin(self, url, tag):
        def work():
            with tempfile.TemporaryDirectory() as tmp:
                z = os.path.join(tmp, "plugin.zip")
                _get(url, z)
                with zipfile.ZipFile(z) as f:
                    f.extractall(tmp)
                src = next(os.path.join(tmp, d) for d in os.listdir(tmp)
                           if os.path.exists(os.path.join(tmp, d, "plugin.json")))
                with open(os.path.join(src, "RELEASE"), "w") as f:
                    f.write(tag + "\n")
                dst = decky.DECKY_PLUGIN_DIR
                old = dst + ".old"
                shutil.rmtree(old, ignore_errors=True)
                shutil.copytree(src, dst + ".new")
                os.rename(dst, old)
                os.rename(dst + ".new", dst)
                shutil.rmtree(old, ignore_errors=True)
            # Decky loads the new version on its restart; this process goes with it.
            subprocess.Popen(["sh", "-c", "sleep 2; systemctl restart plugin_loader"], start_new_session=True)
            return {"ok": True}
        try:
            return await asyncio.to_thread(_while_busy, work)
        except Exception as e:
            decky.logger.exception("plugin update")
            return {"ok": False, "log": str(e)}

    # --- kernel -----------------------------------------------------------------------------------

    async def kernel_apply(self):
        def work():
            if _kernel_method() == "unsupported":
                return {"ok": False, "log": "kernel config is not supported on this OS"}
            log = []
            st = _kernel_status()
            ostree = _rpm_ostree()
            if ostree:
                # One rpm-ostree transaction (a new deployment) with every argument still missing; a
                # value set otherwise (by the user, another file) is left alone.
                add = []
                for it in st["items"]:
                    if it["configured"] == it["want"]:
                        continue
                    if it["configured"]:
                        log.append(f"{KARG_NAMES[it['key']]}={it['configured']} is set in {it.get('file') or 'kernel arguments'}: left as it is")
                        continue
                    add.append(f"{KARG_NAMES[it['key']]}={it['want']}")
                if add:
                    code, out = _run(ostree, "kargs", *[f"--append-if-missing={a}" for a in add])
                    if code != 0:
                        return {"ok": False, "log": out[-400:]}
                with _settings() as s:
                    s["ostree_kargs"] = sorted(set(s.get("ostree_kargs", [])) | set(add))
                    s.pop("reverted_boot", None)
                return {"ok": True, "log": "\n".join(log)}
            if st["method"] == "limine":
                return _limine_apply(st)
            gtt = st["items"][0]
            if gtt["configured"] and gtt["configured"] != GTT_PAGES:
                log.append(f"ttm.pages_limit={gtt['configured']} is set in the GRUB config: left as it is")
            elif gtt["configured"] != GTT_PAGES and not gtt["ok"]:
                # Stock SteamOS has no grub.d; its grub-mkconfig reads grub.d/*.cfg all the same.
                os.makedirs(os.path.dirname(GRUB_CFG), exist_ok=True)
                with open(GRUB_CFG, "w") as f:
                    f.write("# KytyPS5-Native (Decky plugin): GTT 14 GiB for PS5 games.\n"
                            f'GRUB_CMDLINE_LINUX="${{GRUB_CMDLINE_LINUX}} ttm.pages_limit={GTT_PAGES}"\n')
                code, out = _update_boot()
                if code != 0:
                    return {"ok": False, "log": "\n".join(log + [out[-300:]])}
            mine = {}
            for it in st["items"][1:]:
                if it["configured"] and it["configured"] != it["want"] and it.get("file") != MODPROBE_CONF:
                    log.append(f"{it['key']}={it['configured']} is set in {it['file']}: left as it is")
                elif it["configured"] != it["want"] or it.get("file") == MODPROBE_CONF:
                    mine[it["key"]] = it["want"]
            with _settings() as s:
                s.pop("reverted_boot", None)
            if mine:
                with open(MODPROBE_CONF, "w") as f:
                    f.write("# KytyPS5-Native (Decky plugin): KFD queues for PS5 games.\n"
                            "options amdgpu " + " ".join(f"{k}={v}" for k, v in mine.items()) + "\n")
            return {"ok": True, "log": "\n".join(x for x in log if x)}
        return await asyncio.to_thread(work)

    async def kernel_revert(self):
        def work():
            if _kernel_method() == "unsupported":
                return {"ok": False, "log": "kernel config is not supported on this OS"}
            log = []
            if os.path.exists(MODPROBE_CONF):
                os.remove(MODPROBE_CONF)
            ostree = _rpm_ostree()
            if ostree:
                # Exactly the arguments this plugin added.
                added = _load().get("ostree_kargs", [])
                if added:
                    code, out = _run(ostree, "kargs", *[f"--delete-if-present={a}" for a in added])
                    if code != 0:
                        return {"ok": False, "log": out[-400:]}
                with _settings() as s:
                    s["ostree_kargs"] = []
            elif os.path.exists(LIMINE_CONF):
                prev = _read(LIMINE_CONF)
                os.remove(LIMINE_CONF)
                code, out, note = _limine_update()
                if code != 0:
                    # Back as it was, boot entries included.
                    with open(LIMINE_CONF, "w") as f:
                        f.write(prev + "\n")
                    code2, _, note2 = _limine_update()
                    out = "\n".join(x for x in [out[-400:], note or note2,
                                                code2 != 0 and "limine-update failed again with the drop-in back: the boot entries may be stale"] if x)
                    return {"ok": False, "log": out}
                log.append(note)
            elif os.path.exists(GRUB_CFG):
                os.remove(GRUB_CFG)
                code, out = _update_boot()
                if code != 0:
                    log.append(out[-300:])
            with _settings() as s:
                s["reverted_boot"] = _read("/proc/sys/kernel/random/boot_id")
            return {"ok": True, "log": "\n".join(x for x in log if x)}
        return await asyncio.to_thread(work)

    # --- this PC --------------------------------------------------------------------------------

    async def get_pc(self):
        """The checklist, and what the plugin changed (Undo's list)."""
        checks = await asyncio.to_thread(_pc_checks)
        s = _load()
        # A group change applies to new logins: reboot until the boot it was made in is over.
        group = s.get("pc_group_boot") == _read("/proc/sys/kernel/random/boot_id")
        return {"checks": checks, "changes": s.get("pc_changes", []),
                "undo": bool(s.get("pc_changes")) or (await asyncio.to_thread(_kernel_status))["ours"],
                "reboot": group or any(c["state"] == "reboot" for c in checks)}

    async def pc_setup(self):
        """Fixes every check that is off and that the plugin can fix; returns what it did and what is left."""
        if _game_running():
            return {"ok": False, "log": "a game is running"}
        checks = {c["key"]: c for c in await asyncio.to_thread(_pc_checks)}
        todo = [k for k, c in checks.items() if c["state"] != "ok" and c["fix"] == "auto"]
        done, log, ok, group = [], [], True, False
        for key in todo:
            try:
                if key == "max_map_count":
                    await asyncio.to_thread(_pc_fix_sysctl)
                    log.append(f"vm.max_map_count {MAX_MAP_COUNT} ({SYSCTL_CONF})")
                elif key == "zswap":
                    existed = os.path.exists(ZSWAP_CONF)
                    await asyncio.to_thread(_pc_fix_zswap)
                    if existed:
                        key = ""  # the AppImage's file: not this plugin's to remove
                    log.append(f"zswap shrinker off ({ZSWAP_CONF})")
                elif key == "render":
                    code, out = await asyncio.to_thread(_run, "usermod", "-aG", "render", USER)
                    if code != 0:
                        raise OSError(out)
                    log.append(f"{USER} added to the group render (applies after a reboot)")
                    group = True
                elif key == "helper":
                    existed = os.path.exists(HELPER_UNIT)
                    code, out = await asyncio.to_thread(_pc_helper)
                    if code != 0:
                        raise OSError(out)
                    if existed:
                        key = ""
                    log.append("GPU helper installed")
                elif key == "kernel_config":
                    r = await self.kernel_apply()
                    if not r.get("ok"):
                        raise OSError(r.get("log") or "kernel config failed")
                    log.append("Kernel config set (applies after a reboot)" + (f": {r['log']}" if r.get("log") else ""))
                    key = ""  # kernel_revert knows what it added
                if key:
                    done.append(key)
            except OSError as e:
                ok = False
                log.append(f"{checks[key]['label'] if key in checks else 'step'} failed: {str(e)[-200:]}")
                decky.logger.exception("pc setup %s", key)
        with _settings() as s:
            s["pc_changes"] = sorted(set(s.get("pc_changes", [])) | set(done))
            if group:
                s["pc_group_boot"] = _read("/proc/sys/kernel/random/boot_id")
        return {"ok": ok, "log": "\n".join(log) or "Nothing to set up"}

    async def pc_undo(self):
        """Reverses what pc_setup changed (and the kernel config this plugin added); the rest stays."""
        if _game_running():
            return {"ok": False, "log": "a game is running"}
        changes = _load().get("pc_changes", [])
        log, left, group = [], [], False
        for key in changes:
            try:
                if key == "max_map_count":
                    if os.path.exists(SYSCTL_CONF):
                        os.remove(SYSCTL_CONF)
                    log.append("vm.max_map_count file removed (the old value comes back with a reboot)")
                elif key == "zswap":
                    if os.path.exists(ZSWAP_CONF):
                        os.remove(ZSWAP_CONF)
                    log.append("zswap file removed (the shrinker comes back with a reboot)")
                elif key == "render":
                    code, out = await asyncio.to_thread(_run, "gpasswd", "-d", USER, "render")
                    if code != 0:
                        raise OSError(out)
                    log.append(f"{USER} removed from the group render")
                    group = True
                elif key == "helper":
                    code, out = await asyncio.to_thread(_pc_helper, True)
                    if code != 0:
                        raise OSError(out)
                    log.append("GPU helper removed")
            except OSError as e:
                left.append(key)
                log.append(f"{key} not undone: {str(e)[-200:]}")
        if (await asyncio.to_thread(_kernel_status))["ours"]:
            r = await self.kernel_revert()
            log.append("Kernel config removed (after a reboot)" if r.get("ok") else f"kernel config not reverted: {r.get('log')}")
        with _settings() as s:
            s["pc_changes"] = left
            if group:
                s["pc_group_boot"] = _read("/proc/sys/kernel/random/boot_id")
        return {"ok": not left, "log": "\n".join(log) or "Nothing to undo"}

    async def reboot(self):
        subprocess.Popen(["sh", "-c", "sleep 1; systemctl reboot"], start_new_session=True)

    # --- games ------------------------------------------------------------------------------------

    async def set_games_dir(self, path):
        with _settings() as s:
            s["games_dir"] = path

    async def set_art_version(self, version):
        with _settings() as s:
            s["art_version"] = version

    async def set_game(self, title_id, appid, keep_steam, path="", own=True):
        with _settings() as s:
            games = s.setdefault("games", {})
            if appid:
                # shortcut_path: the game the shortcut starts; a game packed to .zar (or unpacked) gets it again.
                # own: False for a shortcut made elsewhere (the AppImage, by hand), which the plugin leaves alone.
                games[title_id] = {"appid": appid, "keep_steam": bool(keep_steam), "shortcut_path": path,
                                   "own": bool(own)}
            else:
                games.pop(title_id, None)

    # --- a game's menu --------------------------------------------------------------------------------

    async def get_game(self, title_id):
        s = _load()
        games = await asyncio.to_thread(_games, s)
        g = next((g for g in games if g["title_id"] == title_id), None)
        if g is None:
            return None
        try:
            param = json.loads(_sce_sys(g["path"], "param.json") or b"")
        except ValueError:
            param = {}
        entry = s.get("addcont", {}).get(title_id)
        patches = s.get("patches", {}).get(title_id, {})
        return {
            "title_id": title_id,
            "name": g["name"],
            "path": g["path"],
            "size": g["size"],
            "appid": s.get("games", {}).get(title_id, {}).get("appid", 0),
            "version": param.get("contentVersion") or "",
            # As last read from the collection (get_patches reads it again): how many there are and are on.
            "patches": patches.get("count", 0),
            "patches_on": len(patches.get("on", [])),
            "addons": _addons(title_id, entry),
            # False while the game's executable is still being read for the first time.
            "addons_known": bool(entry) and entry.get("key") == _addon_key(g["path"], title_id),
            "present_mode": _present_mode(title_id),
            "vblank": _vblank_read(os.path.join(VBLANK_DIR, title_id)) or "global",
            "audio": _audio_read(os.path.join(AUDIO_DIR, title_id)) or "global",
            "language": _word_read(os.path.join(LANGUAGE_DIR, title_id), TROPHY_LOCALES) or "global",
            # The VR headset row: shown for a game that supports VR (None: find_headset looks), with a wrapper that reads it.
            "vr": _vr_mode(title_id) or "automatic",
            "vr_link": _vr_link(title_id),
            "vr_title": _vr_title(s, title_id, g["path"]),
            "vr_supported": _wrapper_has('--vr-auto'),
            **_launch_settings(title_id, param.get("contentVersion") or ""),
            "facts": _param_facts(param),
            "format": _dump_format(g["path"]),
            "game_running": _game_running(),
        }

    async def set_addon(self, title_id, label, on):
        def work():
            with _settings() as s:
                entry = s.setdefault("addcont", {}).setdefault(title_id, {})
                off = set(entry.get("off", []))
                (off.discard if on else off.add)(label)
                entry["off"] = sorted(off)
                _addcont_write(title_id, entry)
        try:
            await asyncio.to_thread(work)
        except OSError as e:
            decky.logger.exception("add-ons file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_present_mode(self, title_id, mode):
        # The title id names the file: one of a game here, never a path.
        if mode not in PRESENT_MODES or not title_id or os.path.basename(title_id) != title_id or title_id in (".", ".."):
            return {"ok": False, "log": "not a present mode of a game"}
        try:
            await asyncio.to_thread(_present_mode_write, title_id, mode)
        except OSError as e:
            decky.logger.exception("present mode file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_upscale_preset(self, title_id, preset):
        """The game's render preset, in the in-game menu's file (KYTY_UPSCALE_PRESET, which Kyty keeps when it
        rewrites the file); "default": none there, the game's own size."""
        if preset not in RENDER_PRESETS + ("dynamic", "default") or not _title_ok(title_id):
            return {"ok": False, "log": "not a render preset of a game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), "KYTY_UPSCALE_PRESET",
                                    None if preset == "default" else preset)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_render_resolution(self, title_id, value):
        """The Render resolution rows' choice, in the in-game menu's file (KYTY_RENDER_RESOLUTION, which Kyty keeps when it
        rewrites the file and the Home menu's rows change): game | scale:<percent> | fixed:<height>, Saros also with
        ",min:<height>" (the Lowest row); "default": none
        there, the title default. For the next start: refused while a game runs (its Home menu changes it then)."""
        if not _title_ok(title_id) or not (value == "default" or _render_res_ok(value)):
            return {"ok": False, "log": "not a render resolution"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), "KYTY_RENDER_RESOLUTION",
                                    None if value == "default" else value)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def get_graphics(self, title_id):
        """PPSA38500 graphics settings: the catalogue, whether the engine is on (not turned off in the env file) and
        the file it reads, that file's values, and the last run's status (<file>.status.json) when there is one."""
        if _canon(title_id) != GFX_TITLE:
            return None
        def work():
            path, on = _gfx_path(title_id)
            inside = _in_config(path)
            doc = (_json_read(path) if inside else None) or {}
            values = doc.get("values") if isinstance(doc.get("values"), dict) else {}
            status = (_json_read(path + ".status.json") if inside else None) or {}
            settings = status.get("settings") if isinstance(status.get("settings"), dict) else {}
            return {"catalog": GFX, "on": on, "path": path, "outside": not inside,
                    "values": {k: v for k, v in values.items() if k in GFX_BY_ID},
                    "status": {k: v for k, v in settings.items() if k in GFX_BY_ID and isinstance(v, dict)},
                    "supported": _binary_has(_emulator(), GFX_SCHEMA.encode()), "game_running": _game_running()}
        return await asyncio.to_thread(work)

    async def set_graphics_value(self, title_id, key, value):
        """One value in the game's graphics settings file (None: the game's own); key None: every value goes
        (Reset). Every other key of the file stays. Only while the engine is on for the game and no game runs (the
        game's Home menu rewrites the file)."""
        if _canon(title_id) != GFX_TITLE or (key is not None and key not in GFX_BY_ID):
            return {"ok": False, "log": "not a graphics setting"}
        if key is not None and value is not None and not _gfx_value_ok(GFX_BY_ID[key], value):
            return {"ok": False, "log": "not a value for that setting"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        def work():
            path, on = _gfx_path(title_id)
            if not on:
                decky.logger.info("graphics settings of %s: KYTY_GRAPHICS_SETTINGS=0 in its env file", title_id)
                return "Switched off in this game's settings file"
            if not _in_config(path):
                decky.logger.info("graphics settings of %s: its env file names %s, outside %s", title_id, path, CONFIG_DIR)
                return "These settings are kept in another file. Change them there"
            doc = _json_read(path)
            if doc is None:
                if os.path.exists(path):
                    return "the settings file is not JSON: " + path
                doc = {"schema": GFX_SCHEMA, "title_id": GFX_TITLE}  # (no version: the values are the same in each one Kyty knows)
            values = doc.get("values") if isinstance(doc.get("values"), dict) else {}
            if key is None:
                values = {k: v for k, v in values.items() if k not in GFX_BY_ID}
            elif value is None:
                values.pop(key, None)
            else:
                values[key] = value if GFX_BY_ID[key]["kind"] in ("toggle", "float") else int(value)
            doc["values"] = values
            _json_write_user(path, doc)
            return ""
        try:
            why = await asyncio.to_thread(work)
        except OSError as e:
            decky.logger.exception("graphics settings")
            return {"ok": False, "log": str(e)}
        return {"ok": not why, "log": why}

    async def set_postfx(self, title_id, key, value):
        """One post-processing value of a game in its menu file (KYTY_POSTFX_*, an integer in its range); None or
        the neutral value removes the line (the stage is off), except the LUT mix, kept whenever the game has a LUT
        file, and a neutral value over the env file's unpinned one, which would apply without a line. key None: every
        KYTY_POSTFX_ line goes (Reset). Refused while a game runs: the game's Home menu rewrites the file, and the
        wrapper reads it at the start."""
        if not _title_ok(title_id) or (key is not None and key not in POSTFX):
            return {"ok": False, "log": "not a post-processing setting of a game"}
        if key is not None and value is not None:
            lo, hi, _, _ = POSTFX[key]
            if isinstance(value, bool) or not isinstance(value, int) or not lo <= value <= hi:
                return {"ok": False, "log": "not a value for that setting"}
        if key == "KYTY_POSTFX_LUT_MIX" and not os.path.isfile(os.path.join(LUT_DIR, title_id + ".cube")):
            return {"ok": False, "log": "this game has no LUT file"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        path = os.path.join(MENU_DIR, title_id)
        def work():
            if key is None:
                for k in [k for k in _keys_read(path) if k.startswith("KYTY_POSTFX_")]:
                    _keys_write(path, k, None)
                return
            env = _keys_read(os.path.join(ENV_DIR, title_id))
            line = key == "KYTY_POSTFX_LUT_MIX" or (bool(env.get(key)) and not _env_pinned(env, key))
            off = value is None or (value == POSTFX[key][3] and not line)
            _keys_write(path, key, None if off else str(value))
        try:
            await asyncio.to_thread(work)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def get_image_plan(self, title_id):
        if not _title_ok(title_id):
            return {"plan": None, "values": {}, "env_sets": {}, "defaults": {}, "stale": False}
        return await asyncio.to_thread(_image_plan, title_id)

    async def set_image_option(self, title_id, key, value):
        """An image pipeline row's value in the in-game menu's file (IMAGE_KEYS); "default": no line (the env file's or
        Kyty's default). Kyty reads it at the game's next start; its Home menu shows and changes the same lines."""
        allowed = IMAGE_KEYS.get(key) if isinstance(key, str) else None
        if not allowed or not _title_ok(title_id) or not (value == "default" or value in allowed):
            return {"ok": False, "log": "not an image setting of a game"}
        # (the checks of the former set_upscaler: an upscaler the Kyty or HelixSR in use has)
        if key == "KYTY_UPSCALER" and value == "fsr3" and not await asyncio.to_thread(_binary_has, _emulator(), FSR3_MARK):
            return {"ok": False, "log": "This Kyty has no FSR 3.1.4: update it in Setup"}
        if key == "KYTY_UPSCALER" and value == "hlx_fsr4_full" and not await asyncio.to_thread(_hlx_full_supported):
            return {"ok": False, "log": "HLX FSR 4.1.2 Full is not part of the upscaler files on this PC"}
        if key == "KYTY_UPSCALE_OUTPUT" and value == "":
            value = "2160"  # 4K as a line: a title default's output (Demon's Souls 1440) would apply without one (G41)
        try:
            await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), key,
                                    None if value in ("default", "") else value)
            if key in FLAG_FORMER:  # (both names for one release, for a player who goes back to an older Kyty: menuFile.h, FrameGenLines)
                await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), FLAG_FORMER[key],
                                        None if value in ("default", "") else value)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_game_hdr(self, title_id, mode):
        """This game's HDR: "on", "off", or "global" (no file: the switch for all games)."""
        if mode not in HDR_MODES + ("global",) or not _title_ok(title_id):
            return {"ok": False, "log": "not an HDR setting of a game"}
        try:
            # The same one-line file as the refresh rate's.
            await asyncio.to_thread(_vblank_write, os.path.join(HDR_DIR, title_id), None if mode == "global" else mode)
        except OSError as e:
            decky.logger.exception("hdr file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_vblank(self, title_id, rate):
        if rate not in VBLANK_RATES + ("global",) or not title_id or os.path.basename(title_id) != title_id or title_id in (".", ".."):
            return {"ok": False, "log": "not a refresh rate of a game"}
        try:
            await asyncio.to_thread(_vblank_write, os.path.join(VBLANK_DIR, title_id), None if rate == "global" else rate)
        except OSError as e:
            decky.logger.exception("refresh rate file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_vblank_default(self, rate):
        """The rate for every game: "screen" (no file: Kyty follows the screen) or a rate, 60 included."""
        if rate not in VBLANK_RATES + ("screen",):
            return {"ok": False, "log": "not a refresh rate"}
        try:
            await asyncio.to_thread(_vblank_write, VBLANK_DEFAULT, None if rate == "screen" else rate)
        except OSError as e:
            decky.logger.exception("refresh rate default file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_language(self, title_id, code):
        """This game's console language: one of Kyty's, or "global" for the setting for every game."""
        if code not in TROPHY_LOCALES + ("global",) or not title_id or os.path.basename(title_id) != title_id or title_id in (".", ".."):
            return {"ok": False, "log": "not a console language of a game"}
        try:
            await asyncio.to_thread(_audio_write, os.path.join(LANGUAGE_DIR, title_id), None if code == "global" else code)
        except OSError as e:
            decky.logger.exception("language file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_language_default(self, code):
        """The console language for every game: one of Kyty's, or "steam" for Steam's language."""
        if code not in TROPHY_LOCALES + ("steam",):
            return {"ok": False, "log": "not a console language"}
        try:
            await asyncio.to_thread(_audio_write, LANGUAGE_DEFAULT, None if code == "steam" else code)
        except OSError as e:
            decky.logger.exception("language default file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_vr(self, title_id, mode):
        """Whether this game finds a VR headset when one comes, "automatic" or "off"."""
        if mode not in VR_MODES or not _title_ok(title_id):
            return {"ok": False, "log": "not a VR headset setting of a game"}
        try:
            await asyncio.to_thread(_audio_write, os.path.join(VR_DIR, title_id), mode)
        except OSError as e:
            decky.logger.exception("vr file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_kytylink(self, on):
        """KytyLink for the whole system. Off leaves no file."""
        try:
            await asyncio.to_thread(_audio_write, KYTYLINK, "on" if on is True else None)
        except OSError as e:
            decky.logger.exception("kytylink file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def find_headset(self, title_id):
        """Whether this game supports VR: its page asks once per executable, which Kyty reads for it."""
        g = next((g for g in await asyncio.to_thread(_games) if g["title_id"] == title_id), None)
        if g is None:
            return {"ok": False, "log": "no such game"}
        if Plugin._addons_lock is None:
            Plugin._addons_lock = asyncio.Lock()
        async with Plugin._addons_lock:
            try:
                uses = await asyncio.to_thread(_vr_look, title_id, g["path"])
            except OSError as e:
                decky.logger.exception("vr of %s", title_id)
                return {"ok": False, "log": str(e)}
        return {"ok": uses is not None, "uses": bool(uses)}

    async def set_audio(self, title_id, mode):
        if mode not in AUDIO_MODES + ("global",) or not title_id or os.path.basename(title_id) != title_id or title_id in (".", ".."):
            return {"ok": False, "log": "not an audio setting of a game"}
        try:
            await asyncio.to_thread(_audio_write, os.path.join(AUDIO_DIR, title_id), None if mode == "global" else mode)
        except OSError as e:
            decky.logger.exception("audio file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def get_controllers(self):
        """Each kind's profile, in _pad_kinds' order."""
        def work():
            out = []
            for kind in _pad_kinds():
                path = os.path.join(PAD_DIR, kind)
                keys = _keys_read(path)
                maps = 0
                try:
                    with open(path, encoding="utf-8", errors="replace") as f:
                        maps = sum(1 for l in f.read(1 << 20).splitlines()
                                   if not l.startswith("#") and re.match(r"(?:[A-Z0-9]{9}\.)?map\.", l))
                except OSError:
                    pass
                out.append({"kind": kind, "values": {k: keys[k] for k in (*PAD_PERCENT, *PAD_SWITCHES) if k in keys},
                            "mappings": maps})
            return out
        return {"profiles": await asyncio.to_thread(work), "game_running": await asyncio.to_thread(_game_running),
                "shaping": await asyncio.to_thread(_binary_has, _emulator(), PAD_SHAPING)}

    async def get_game_controllers(self, title_id):
        """A game's mappings by kind of controller: this game's lines, the every-game lines and the shipped ones
        (title-defaults' "controllers") they override, and the kind's every-game strengths (set elsewhere)."""
        if not isinstance(title_id, str) or not TITLE_ID.fullmatch(title_id):
            return None
        def work():
            shipped_all = _title_defaults(title_id).get("controllers")
            shipped_all = shipped_all if isinstance(shipped_all, dict) else {}
            out = []
            for kind in _pad_kinds():
                path = os.path.join(PAD_DIR, kind)
                every, game = _pad_maps(path, title_id)
                shipped = shipped_all.get(kind) if isinstance(shipped_all.get(kind), dict) else {}
                keys = _keys_read(path)
                out.append({"kind": kind, "game": game, "every": every,
                            "shipped": {str(k): str(v) for k, v in shipped.items() if k in PAD_SOURCES},
                            "values": {k: keys[k] for k in (*PAD_PERCENT, *PAD_SWITCHES) if k in keys},
                            "game_values": _pad_game_values(path, title_id)})
            return out
        # Strengths per game are offered only when the Kyty in use reads them; an older one would ignore the lines.
        return {"profiles": await asyncio.to_thread(work), "game_running": await asyncio.to_thread(_game_running),
                "game_strengths": await asyncio.to_thread(_binary_has, _emulator(), PAD_GAME_STRENGTHS),
                "shaping": await asyncio.to_thread(_binary_has, _emulator(), PAD_SHAPING)}

    async def set_game_strength(self, title_id, kind, key, value):
        """A strength or switch for one game ("<title id>.<key>=<value>", over the kind's line for every game); None
        removes it, and the line for every game applies again. Only with a Kyty that reads such lines, and only while
        no game runs."""
        if not isinstance(title_id, str) or not TITLE_ID.fullmatch(title_id) or \
                not isinstance(kind, str) or not PAD_KIND.fullmatch(kind):
            return {"ok": False, "log": "not a game or not a kind of controller"}
        refused = await asyncio.to_thread(_pad_value_refused, key, value)
        if refused:
            return {"ok": False, "log": refused}
        if not await asyncio.to_thread(_binary_has, _emulator(), PAD_GAME_STRENGTHS):
            return {"ok": False, "log": "the Kyty in use keeps these for all games only"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(PAD_DIR, kind), f"{title_id}.{key}",
                                    None if value is None else str(int(value)))
        except OSError as e:
            decky.logger.exception("controller profile")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_game_mapping(self, title_id, kind, source, target):
        """One source's mapping for one game ("<title id>.map.<source>=<target>"), or with title id "" for every game
        ("map.<source>="), as the Home menu's "Applies to" does; None removes the line (for a game: the shipped
        mapping or the every-game one applies again). source None with target None removes every line of that layer
        for the kind. Refused while a game runs."""
        if not isinstance(title_id, str) or not (title_id == "" or TITLE_ID.fullmatch(title_id)) or \
                not isinstance(kind, str) or not PAD_KIND.fullmatch(kind):
            return {"ok": False, "log": "not a game or not a kind of controller"}
        if source is not None and source not in PAD_SOURCES:
            return {"ok": False, "log": "not a control"}
        if target is not None and (source is None or not isinstance(target, str) or not PAD_TARGET.fullmatch(target)):
            return {"ok": False, "log": "not a mapping"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        path = os.path.join(PAD_DIR, kind)
        def work():
            every, game = _pad_maps(path, title_id)
            sources = [source] if source is not None else list(game if title_id else every)
            for s in sources:
                _keys_write(path, f"{title_id}.map.{s}" if title_id else f"map.{s}", target)
        try:
            await asyncio.to_thread(work)
        except OSError as e:
            decky.logger.exception("controller profile")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_controller(self, kind, key, value):
        """One strength (a percent in its bounds) or switch (0 or 1) of a kind's profile; None: no line, the
        global setting or Kyty's default. Refused while a game runs: its Home menu rewrites the file."""
        if not isinstance(kind, str) or not PAD_KIND.fullmatch(kind):
            return {"ok": False, "log": "not a kind of controller"}
        refused = await asyncio.to_thread(_pad_value_refused, key, value)
        if refused:
            return {"ok": False, "log": refused}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: change it in the game's Home menu, or after the game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(PAD_DIR, kind), key,
                                    None if value is None else str(int(value)))
        except OSError as e:
            decky.logger.exception("controller profile")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def get_flags(self, title_id=""):
        """Kyty switches for every game and, with a title id, the game's; None for a name that is not a game."""
        if title_id and not _title_ok(title_id):
            return None
        return await asyncio.to_thread(_flags, title_id)

    async def hlx_skip_clear(self):
        """Moves HLX FSR 4's skip list aside, so HelixSR tries every shader set again at the next start. Refused while a
        game runs (HLX reads the file when its helper starts) and with a wrapper that does not know the list."""
        if not await asyncio.to_thread(_wrapper_has, HLX_SKIP_WRAPPER_MARK):
            return {"ok": False, "log": "the Kyty in use does not know HLX FSR 4's skip list"}
        if await asyncio.to_thread(_game_running):
            return {"ok": False, "log": "a game is running: do this after the game"}
        try:
            bak = await asyncio.to_thread(_hlx_skip_clear)
        except OSError as e:
            decky.logger.exception("hlx skip list")
            return {"ok": False, "log": str(e)}
        return {"ok": True, "log": ("moved to %s: the next start tries every shader set again" % bak) if bak else "no skip list"}

    async def set_flag(self, title_id, name, value):
        """Sets a Kyty switch (value None: no line for it) in the game's env file, or with no title id in
        env-default. Only KYTY_ names (and KYTYPS5_OOM_ADJ, KYTYPS5_TRINITY) and plain values; env-default refuses the names
        the wrapper decides."""
        if not isinstance(name, str) or not FLAG_NAME.fullmatch(name) or \
                (value is not None and (not isinstance(value, str) or not FLAG_VALUE.fullmatch(value))):
            return {"ok": False, "log": "not a Kyty switch and value"}
        if title_id:
            if not _title_ok(title_id):
                return {"ok": False, "log": "not a game"}
            path = os.path.join(ENV_DIR, title_id)
        elif name in FLAG_WRAPPER_OWN:
            return {"ok": False, "log": "%s is set per game" % name}
        else:
            path = ENV_DEFAULT
        try:
            await asyncio.to_thread(_keys_write, path, name, value)
            if name in FLAG_FORMER:
                await asyncio.to_thread(_keys_write, path, FLAG_FORMER[name], None)
        except OSError as e:
            decky.logger.exception("env file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_audio_default(self, mode):
        if mode not in AUDIO_MODES:
            return {"ok": False, "log": "not an audio setting"}
        try:
            await asyncio.to_thread(_audio_write, AUDIO_DEFAULT, None if mode == "auto" else mode)
        except OSError as e:
            decky.logger.exception("audio default file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def find_addons(self, title_id):
        """Looks again, for this game only."""
        games = await asyncio.to_thread(_games)
        await self._scan_addons([g for g in games if g["title_id"] == title_id], title_id)
        return {"ok": True}

    # --- trophies in Steam ----------------------------------------------------------------------------

    _trophies_lock = None

    async def get_trophies(self, path, language=1):
        """For Steam's achievement pages: the trophies of the game a shortcut starts (folder or .zar),
        texts in the console language `language`, and what is unlocked. None when switched off or the
        game has no trophy list."""
        if not _trophies_on(_load()):
            return None
        if not (os.path.isdir(path) or (path.endswith(".zar") and os.path.isfile(path))):
            return None
        if Plugin._trophies_lock is None:
            Plugin._trophies_lock = asyncio.Lock()
        async with Plugin._trophies_lock:
            try:
                return await asyncio.to_thread(_trophies, path, language)
            except Exception:
                decky.logger.exception("trophies of %s", path)
                return None

    async def trophies_in_steam(self):
        return _trophies_on(_load())

    async def set_trophies_in_steam(self, on):
        with _settings() as s:
            s["trophies_in_steam"] = bool(on)
        if not on:
            await asyncio.to_thread(shutil.rmtree, TROPHY_DIR, True)
        return {"ok": True}

    async def set_shortcut_games(self, shortcuts):
        """Steam's Kyty shortcuts as [{path, appid}] (the frontend reads them; the backend cannot): the
        games of those this plugin did not make are listed with the games folder's. Absolute paths only,
        at most SHORTCUT_GAMES_MAX."""
        if not isinstance(shortcuts, list):
            return {"ok": False, "log": "not a list"}
        keep, paths = [], set()
        for e in shortcuts:
            p, appid = (e.get("path"), e.get("appid")) if isinstance(e, dict) else (None, None)
            if isinstance(p, str) and p.startswith("/") and "\0" not in p and len(p) < 4096 and isinstance(appid, int):
                p = os.path.normpath(p)
                if p not in paths:
                    paths.add(p)
                    keep.append({"path": p, "appid": appid})
        keep = keep[:SHORTCUT_GAMES_MAX]
        with _settings() as s:
            s["shortcut_games"] = keep
        return {"ok": True}

    async def get_shortcuts(self):
        """The games' shortcuts as the settings have them (no folder scan): for the library's menu."""
        return [{"title_id": t, "appid": g.get("appid", 0)} for t, g in _load().get("games", {}).items()]

    async def _version(self, title_id):
        """The game's version as its param.json has it; None when the game is not in the folder."""
        games = await asyncio.to_thread(_games)
        g = next((g for g in games if g["title_id"] == title_id), None)
        if g is None:
            return None
        try:
            return json.loads(_sce_sys(g["path"], "param.json") or b"").get("contentVersion") or ""
        except ValueError:
            return ""

    async def get_patches(self, title_id, again=False):
        version = await self._version(title_id)
        if not version:
            return {"state": "none", "version": "", "file": "", "credits": [], "mods": [], "others": [], "error": ""}
        try:
            doc, info = await asyncio.to_thread(_patch_read, title_id, version, again)
        except OSError as e:
            decky.logger.exception("patches of %s", title_id)
            doc, info = None, {"state": "offline", "error": str(e)}
        entry = _load().get("patches", {}).get(title_id, {})
        on = set(entry.get("on", []))
        return {
            "others": [],
            "error": "",
            **info,
            "version": version,
            "file": entry.get("file", "") if doc else "",
            "credits": doc["credits"] if doc else [],
            "mods": [{"name": m["name"], "hint": m["hint"], "on": m["name"] in on} for m in doc["mods"]] if doc else [],
        }

    async def set_patch(self, title_id, name, on):
        """Switches one patch; with no name and `on` false, all of them off."""
        version = await self._version(title_id)

        def work():
            doc, _ = _patch_read(title_id, version or "")
            with _settings() as s:
                entry = s.get("patches", {}).get(title_id)
                if doc is None or entry is None:
                    return {"ok": False, "log": "The patches of this game are not there any more"}
                chosen = set(entry.get("on", [])) if name else set()
                (chosen.add if on else chosen.discard)(name)
                entry["on"] = [m["name"] for m in doc["mods"] if m["name"] in chosen]
                _patch_write(title_id, doc, entry["on"])
            return {"ok": True}
        try:
            return await asyncio.to_thread(work)
        except OSError as e:
            decky.logger.exception("patches file")
            return {"ok": False, "log": str(e)}

    # Artwork made once per game (the frontend composes it) and kept: a shortcut added again reuses it.
    # The composed artwork, by "<title id>-v<version>" (shortcuts.ts ART_VERSION): capsule, hero, wide, and a
    # logo, which a game without one has as an empty file.
    ART_KINDS = ("capsule", "hero", "wide", "logo")

    async def get_cached_art(self, title_id):
        def work():
            if not _title_ok(title_id):
                return {}
            out = {}
            for kind in self.ART_KINDS:
                try:
                    with open(os.path.join(ART_CACHE, title_id, kind + ".png"), "rb") as f:
                        out[kind] = base64.b64encode(f.read()).decode()
                except OSError:
                    return {}
            return out
        return await asyncio.to_thread(work)

    async def save_art(self, title_id, kind, data):
        def work():
            if kind not in self.ART_KINDS or not _title_ok(title_id):
                return
            d = os.path.join(ART_CACHE, title_id)
            # One version kept per game: the others' folders go when a new one is written.
            base, _, version = title_id.rpartition("-v")
            if base and version.isdigit():
                for old in glob.glob(os.path.join(ART_CACHE, glob.escape(base) + "-v*")):
                    if old != d and os.path.isdir(old):
                        shutil.rmtree(old, ignore_errors=True)
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(d, kind + ".png"), "wb") as f:
                f.write(base64.b64decode(data))
        await asyncio.to_thread(work)

    async def get_art(self, path):
        """The game's icon0, pic0 and pic2 (the layer the PS5 draws over the key art: a title logo in some
        games, a figure or nothing in others)."""
        def b64(name):
            return base64.b64encode(_sce_sys(path, name) or b"").decode()
        return await asyncio.to_thread(lambda: {"icon": b64("icon0.png"), "pic": b64("pic0.png"), "over": b64("pic2.png")})

    # --- display ----------------------------------------------------------------------------------

    async def set_hdr(self, on):
        try:
            _mkdir_user(CONFIG_DIR)
            if not on:
                # Root writes in the user's folder: never through a link put there.
                os.close(os.open(SDR_FLAG, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o644))
                _chown(SDR_FLAG)
            elif os.path.lexists(SDR_FLAG):
                os.remove(SDR_FLAG)
            if os.path.lexists(OLD_HDR_FLAG):
                os.remove(OLD_HDR_FLAG)
            return {"ok": True}
        except OSError as e:
            decky.logger.error("hdr: %s", e)
            return {"ok": False, "log": str(e)}

    async def set_user_name(self, mode, name=None):
        """The PS5 user name games see: Kyty's own, the Steam name, or a typed one (`name`; without it the one
        typed before). `name` in the answer is the typed name as kept, which is shorter when it was cut."""
        if mode not in USER_NAME_MODES or not (name is None or (mode == "custom" and isinstance(name, str) and len(name) <= 256)):
            return {"ok": False, "log": "not a user name choice"}
        try:
            kept = await asyncio.to_thread(_user_name_set, mode, name)
        except OSError as e:
            decky.logger.error("user name: %s", e)
            return {"ok": False, "log": str(e)}
        return {"ok": True, "name": kept}

    async def set_plugin_keep(self, name, keep):
        """Leave this plugin on while a game runs (keep), or turn it off with the others."""
        installed = _plugin_names()
        if name not in installed:
            return {"ok": False, "log": "not an installed Decky plugin"}
        try:
            names = _keep_read()
            if "*" in names:
                # Everything was kept: the list now says which, by name.
                names = (names - {"*"}) | set(installed)
            names.add(name) if keep else names.discard(name)
            await asyncio.to_thread(_keep_write, names)
        except OSError as e:
            decky.logger.exception("keep-plugins file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

