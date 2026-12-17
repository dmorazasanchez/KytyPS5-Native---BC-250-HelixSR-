# KytyPS5-Native Decky plugin, the root side: kernel settings, KytyPS5-Native and plugin updates from
# GitHub releases, the games folder. Steam shortcuts are made by the frontend
# (SteamClient lives there); this side remembers which shortcut belongs to which game.
import asyncio
import base64
import collections
import glob
import http.client
import json
import os
import re
import shutil
import ssl
import subprocess
import tarfile
import tempfile
import threading
import time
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
# The Kyty an install replaced, one copy: rollback_kyty swaps it back.
KYTY_PREV = KYTY_DIR + ".prev"
# Where the BC-250 AppImage copies its program and runs it from (packaging/appimage/AppRun), refreshed
# by the AppImage when its version changes. Used when the plugin has not installed a Kyty of its own.
APPIMAGE_DIR = os.path.join(SHARE, "appimage")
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
# a game, vblank/<title id>, which wins. 60 is Kyty's default.
VBLANK_DEFAULT = os.path.join(CONFIG_DIR, "vblank-default")
VBLANK_DIR = os.path.join(CONFIG_DIR, "vblank")
VBLANK_RATES = ("60", "90", "120")
# The audio output's channels (KYTY_AUDIO_CHANNELS): 2, 6, 8 or auto, in audio-default and, for a game, in
# audio/<title id>, which wins.
AUDIO_DEFAULT = os.path.join(CONFIG_DIR, "audio-default")
# Kyty's switches for every game (the flag manager); the wrapper reads it below a game's own env file, the
# in-game menu and the title's defaults.
ENV_DEFAULT = os.path.join(CONFIG_DIR, "env-default")
FLAG_NAME = re.compile(r"(?:KYTY_[A-Z0-9_]{1,64}|KYTYPS5_OOM_ADJ)")
FLAG_VALUE = re.compile(r"[A-Za-z0-9_.,:/+-]{1,128}")
# Names the wrapper sets itself and does not take from env-default.
FLAG_WRAPPER_OWN = {"KYTY_UPSCALER", "KYTY_UPSCALE_PRESET", "KYTY_UPSCALE_OUTPUT", "KYTY_UPSCALER_PROFILE", "KYTY_FRAMEGEN",
                    "KYTY_FLIP_RATE", "KYTY_NATIVE_RT", "KYTY_MENU_SETTINGS", "KYTY_RENDER_PRESET_PATCH"}
AUDIO_DIR = os.path.join(CONFIG_DIR, "audio")
# The in-game menu's choices, ~/.config/KytyPS5-Native/menu/<title id>: KYTY_UPSCALER, KYTY_FRAMEGEN and
# KYTY_FLIP_RATE lines Kyty writes when they are switched on its Upscaling page; the launch wrapper reads
# them at the next start, over the game's title-defaults and under its env file. The game page sets the
# upscaler and the flip rate cap there as well, so the last change, here or in the game, wins.
MENU_DIR = os.path.join(CONFIG_DIR, "menu")
UPSCALERS = ("game", "hlx_fsr4", "hlx_dlss_e")
# HLX FSR 4's skip list (HelixSR 3.4.1): HLX_FSR_skip.txt next to its DLL, a line "tier <n> d3d12core <bytes>" for each
# prebuilt shader set ("tier") it leaves out because the game ended while that set was being built; <bytes> is the size
# of the d3d12core.dll (vkd3d-proton) it ran on: the one Wine finds first, next to the helper (helper/, where the beta
# packaging links Proton's), else the HLX prefix's system32 copy. A wrapper with hlx_skip_guard names the list in the
# game's log and reads KYTY_HLX_SKIP_GUARD (drop the lines for another d3d12core.dll). The plugin shows the list and
# moves it aside to HLX_FSR_skip.txt.bak-<date>[-n] as the wrapper names its backups (every backup kept, none
# overwritten), never while a game or an HLX helper runs: HLX reads the file when its helper starts.
HLX_SKIP_FILE = os.path.join(SHARE, "hlx/dlls/hlx/HLX_FSR_skip.txt")
HLX_D3D12CORE = (os.path.join(SHARE, "hlx/helper/d3d12core.dll"),
                 os.path.join(SHARE, "hlx/wine-prefix/drive_c/windows/system32/d3d12core.dll"))
HLX_SKIP_WRAPPER_MARK = "def hlx_skip_guard("
# KYTY_FLIP_RATE: "title" the game's own rate, 0 a flip every vblank, 1 every second, 2 every third.
FLIP_RATES = ("title", "0", "1", "2")
# ~/.config/KytyPS5-Native/env/<title id>: the game's own variables (NAME=VALUE lines, # comments), read
# last by the launch wrapper, so they win over everything above.
ENV_DIR = os.path.join(CONFIG_DIR, "env")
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
    _mkdir_user(CONFIG_DIR)
    tmp = KEEP_PLUGINS + ".tmp"
    if os.path.lexists(tmp):
        os.remove(tmp)
    # Root writes in the user's folder: never through a link put there.
    with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w") as f:
        f.write("".join(name + "\n" for name in sorted(names, key=str.lower)))
    os.replace(tmp, KEEP_PLUGINS)
    os.lchown(KEEP_PLUGINS, *_ids())


def _plugins_state():
    keep = _keep_read()
    return [{"name": n, "keep": "*" in keep or n in keep} for n in _plugin_names()]


def _load():
    try:
        with open(SETTINGS) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def _save(s):
    os.makedirs(os.path.dirname(SETTINGS), exist_ok=True)
    tmp = SETTINGS + ".tmp"
    with open(tmp, "w") as f:
        json.dump(s, f, indent=1)
    os.replace(tmp, SETTINGS)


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


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return ""


def _ps5_apu():
    """The PS5's APU (BC-250 1002:13fe, PS5 1002:13da or 1002:13fc): the native backend, its kernel
    settings and the root helper. Elsewhere Kyty runs on its Vulkan path and needs none of them."""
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
KARG_NAMES = {"gtt": "ttm.pages_limit", **{k: f"amdgpu.{k}" for k in AMDGPU}}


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
    for k, v in AMDGPU.items():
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
    s = _load()
    s.pop("reverted_boot", None)
    _save(s)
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


def _sce_sys(path, name):
    """A file of the game's sce_sys, from the folder or from inside the archive; None when missing."""
    if not path.endswith(".zar"):
        try:
            with open(os.path.join(path, "sce_sys", name), "rb") as f:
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
        # Read again: a shortcut saved meanwhile (set_game) stays.
        s = _load()
        s["zar_meta"] = zars
        _save(s)
    return games


# --- add-ons ------------------------------------------------------------------------------------
# A label is 16 characters, A-Z and 0-9, and a game's executable names the ones it asks about as
# plain strings. Those of this game start as its own does (GHOST2SHIP000000: GHOST2APP0000000,
# GHOST2BASE000000, ...); a 16-character string that starts otherwise is something else.
_LABEL = re.compile(rb"(?<![A-Z0-9])([A-Z0-9]{16})\x00")
_LABEL_LINE = re.compile(r"^[A-Z0-9]{16}(=.+)?$")


def _executable_labels(path):
    """Every label-shaped string of the game's eboot.bin, read in pieces (it can be 200 MB)."""
    zar = path.endswith(".zar")
    try:
        if zar:
            pipe = subprocess.Popen([_emulator(), "--zar-cat", path, "eboot.bin"],
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            stream = pipe.stdout
        else:
            pipe = None
            stream = open(os.path.join(path, "eboot.bin"), "rb")
    except OSError as e:
        decky.logger.error("add-ons of %s: %s", path, e)
        return None
    found = set()
    tail = b""
    with stream:
        while True:
            piece = stream.read(8 << 20)
            if not piece:
                break
            data = tail + piece
            found.update(m.group(1).decode() for m in _LABEL.finditer(data))
            tail = data[-17:]  # a label cut by the piece's end is whole in the next one
    if pipe is not None and pipe.wait() != 0:
        return None
    return found


def _addon_key(path):
    try:
        st = os.stat(path if path.endswith(".zar") else os.path.join(path, "eboot.bin"))
    except OSError:
        return ""
    return f"{path}|{st.st_size}|{int(st.st_mtime)}"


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
    _mkdir_user(ADDCONT_DIR)
    with open(path + ".tmp", "w") as f:
        f.write(ADDCONT_HEAD + "".join(l + "\n" for l in lines))
    os.replace(path + ".tmp", path)
    os.lchown(path, *_ids())


def _present_default(tid):
    return "Fifo" if tid == "PPSA38500" else PRESENT_MODES[0]


def _present_mode(tid):
    """The game's present mode: the word in its file when the launch wrapper takes it, else the default."""
    default = _present_default(tid)
    try:
        with open(os.path.join(PRESENT_DIR, tid)) as f:
            word = "".join(f.readline().split())
    except OSError:
        return default
    return word if word in PRESENT_MODES + ("Immediate",) else default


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
    _mkdir_user(os.path.dirname(path))
    tmp = path + ".tmp"
    if os.path.lexists(tmp):
        os.remove(tmp)
    # Root writes in the user's folder: never through a link put there.
    with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w") as f:
        f.write(rate + "\n")
    os.replace(tmp, path)
    os.lchown(path, *_ids())


def _audio_read(path):
    """The audio setting in this file, or None when there is none (or it is not one of the modes)."""
    try:
        with open(path) as f:
            word = "".join(f.readline().split())
    except OSError:
        return None
    return word if word in AUDIO_MODES else None


def _audio_write(path, mode):
    """The file the wrapper reads; none when mode is None."""
    if mode is None:
        if os.path.lexists(path):
            os.remove(path)
        return
    _mkdir_user(os.path.dirname(path))
    tmp = path + ".tmp"
    if os.path.lexists(tmp):
        os.remove(tmp)
    # Root writes in the user's folder: never through a link put there.
    with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w") as f:
        f.write(mode + "\n")
    os.replace(tmp, path)
    os.lchown(path, *_ids())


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
    _mkdir_user(os.path.dirname(path))
    tmp = path + ".tmp"
    if os.path.lexists(tmp):
        os.remove(tmp)
    # Root writes in the user's folder: never through a link put there.
    with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w",
                   encoding="utf-8") as f:
        f.write("".join(l + "\n" for l in keep))
    os.replace(tmp, path)
    os.lchown(path, *_ids())


def _wrapper_dirs(name):
    """The folders the launch wrapper of the Kyty in use reads `name` (title-profiles, title-defaults) from,
    in its order."""
    return [os.path.join(_kyty()["dir"], name), os.path.join(PACKAGE_SHARE, name)]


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


def _upscaler_versions(tid):
    """The game versions with a tested upscaler profile naming this title id (title-profiles/*.json): the
    wrapper applies an upscaler only to those (and to Ghost of Yotei, whose profile is built into Kyty)."""
    versions = set()
    for d in _wrapper_dirs("title-profiles"):
        for path in sorted(glob.glob(os.path.join(d, "*.json"))):
            if path.endswith((".calibration.json", ".runtime.json")):
                continue
            try:
                if os.path.getsize(path) > 16 << 20:
                    continue
                with open(path, encoding="utf-8") as f:
                    prof = json.load(f)
            except (OSError, ValueError):
                continue
            g = prof.get("game") if isinstance(prof, dict) and prof.get("schema") == "kyty-upscaler-profile" else None
            if isinstance(g, dict) and (tid == g.get("title_id") or tid in (g.get("title_ids") or [])):
                versions.add(str(g.get("version") or ""))
    return sorted(v for v in versions if v)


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


def _hlx_skip():
    """HLX FSR 4's skip list for the Upscaler tab: whether the wrapper in use knows it ("supported"), whether there is
    one ("exists"), the tiers it leaves out, those of them written for another d3d12core.dll than the one HLX runs on
    ("stale"; KYTY_HLX_SKIP_GUARD=1 drops them at the next start) and that d3d12core.dll's size (0: none)."""
    out = {"supported": _wrapper_has(HLX_SKIP_WRAPPER_MARK), "exists": False, "tiers": [], "stale": [], "d3d12core": 0}
    for dll in HLX_D3D12CORE:  # (the helper's own first, as Wine loads it; a dangling link counts as none)
        try:
            out["d3d12core"] = os.path.getsize(dll)
            break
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
    """Moves HLX FSR 4's skip list aside (HLX_FSR_skip.txt.bak-<date>, -1, -2, ... when that name is taken). Every
    backup is kept: none is removed or overwritten. The backup's name; None when there is no list."""
    if not os.path.lexists(HLX_SKIP_FILE):
        return None
    bak = stamp = HLX_SKIP_FILE + time.strftime(".bak-%Y%m%d-%H%M%S")
    n = 0
    while os.path.lexists(bak):
        n += 1
        bak = "%s-%d" % (stamp, n)
    os.rename(HLX_SKIP_FILE, bak)  # (a link is moved as the link, never followed)
    return os.path.basename(bak)


def _hlx_helper_running():
    """Whether an HLX helper (hlx_server.exe) runs, also one a game left behind: HelixSR reads and writes its skip list
    from the helper, so the plugin never moves it then."""
    return _run("pgrep", "-f", "hlx_server.exe")[0] == 0


def _flags(tid):
    """The flag manager's view: Kyty switches for every game (env-default), and with a title id the game's
    own (its env file) and its title defaults' ("env" of title-defaults/<title id>.json)."""
    out = {
        "global": {k: v for k, v in _keys_read(ENV_DEFAULT).items() if FLAG_NAME.fullmatch(k)},
        "global_supported": _wrapper_has("'env-default'"),
        # HLX FSR 4's skip list (the Upscaler tab's row while there is one). (Upstream's "supports" map of newer
        # switches is not in this tree; the row gates on hlx_skip.supported, the wrapper's own marker.)
        "hlx_skip": _hlx_skip(),
        "new_switches": {"KYTY_HLX_SKIP_RETRY": _wrapper_has("HLX_FSR_skip.kyty"),
                         "KYTYPS5_OOM_ADJ": _wrapper_has("oom_adj()")},
    }
    if tid:
        out["game"] = {k: v for k, v in _keys_read(os.path.join(ENV_DIR, tid)).items() if FLAG_NAME.fullmatch(k)}
        env = _title_defaults(tid).get("env")
        out["title_defaults"] = {str(k): str(v) for k, v in (env if isinstance(env, dict) else {}).items()
                                 if FLAG_NAME.fullmatch(str(k))}
    return out


# HLX FSR 4 Full (hlx_fsr4_full, opt-in): a kyty_emulator that knows it holds its key; the wrapper unpacks it from the
# HelixSR release's HelixSR Scaler folder (HLX_FULL_MEMBER, which a wrapper that does so names) into hlx/dlls/hlx-full.
# Offered with both, when that DLL is there or the release the wrapper unpacks from has it.
UPSCALERS += ("hlx_fsr4_full",)
HLX_FULL_MARK = b"hlx_fsr4_full"
HLX_FULL_WRAPPER_MARK = "HLX FSR 4 Full/ffx/"
HLX_FULL_MEMBER = "helixsr-scaler/OptiScaler/custom/HLX FSR 4 Full/ffx/amd_fidelityfx_upscaler_dx12.dll"
HLX_FULL_DLL = os.path.join(SHARE, "hlx/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll")
_has_cache = {}
_zip_has_cache = {}
HLX_SYSTEM_ZIP_DIR = "/usr/share/helixsr"


def _binary_has(path, needle):
    """Whether the program at `path` holds the bytes `needle` (a key only a newer Kyty has); read once per size and
    time of the file, at most 8 entries kept."""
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
        sorted(glob.glob(os.path.join(HLX_SYSTEM_ZIP_DIR, "HelixSR-*.zip")))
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


def _launch_settings(tid, version):
    """The game page's view of the upscaler and the flip rate cap: the choice in the menu file ("default"
    when there is none), what the game starts with without one, and any of them its env file sets (which
    wins over the menu file)."""
    menu = _keys_read(os.path.join(MENU_DIR, tid))
    env = _keys_read(os.path.join(ENV_DIR, tid))
    defaults = _title_defaults(tid)
    versions = _upscaler_versions(tid)
    flip_default = str((defaults.get("env") or {}).get("KYTY_FLIP_RATE", "title"))
    hz = _vblank_read(os.path.join(VBLANK_DIR, tid)) or _vblank_read(VBLANK_DEFAULT) or "60"
    return {
        "upscaler": menu.get("KYTY_UPSCALER") if menu.get("KYTY_UPSCALER") in UPSCALERS else "default",
        "upscaler_default": defaults.get("upscaler") if defaults.get("upscaler") in UPSCALERS else "game",
        "upscaler_supported": tid == "PPSA26344" or version in versions,
        # HLX FSR 4 Full with a Kyty, a wrapper and a HelixSR release that have it.
        "hlx_full_supported": _hlx_full_supported(),
        "upscaler_versions": versions,
        "flip_rate": menu.get("KYTY_FLIP_RATE") if menu.get("KYTY_FLIP_RATE") in FLIP_RATES else "default",
        "flip_rate_default": flip_default if flip_default in FLIP_RATES else "title",
        "refresh_hz": int(hz),
        "env_sets": {k: env[k] for k in ("KYTY_UPSCALER", "KYTY_FLIP_RATE") if k in env},
        # Native ray tracing: the wrapper passes --native-rt when the title-defaults say "nativeRt": "1"
        # and KYTY_NATIVE_RT is not 0. The switch is offered for those games only.
        "rt_available": str(defaults.get("nativeRt", "0")) == "1",
        "rt": env.get("KYTY_NATIVE_RT", "1") != "0",
        "hdr": _word_read(os.path.join(HDR_DIR, tid), HDR_MODES) or "global",
        "hdr_all": not os.path.exists(SDR_FLAG),
        "hdr_per_game": _hdr_per_game(),
    }


def _present_mode_write(tid, mode):
    """The file the wrapper reads; none for the default."""
    path = os.path.join(PRESENT_DIR, tid)
    if mode == _present_default(tid):
        if os.path.lexists(path):
            os.remove(path)
        return
    _mkdir_user(PRESENT_DIR)
    tmp = path + ".tmp"
    if os.path.lexists(tmp):
        os.remove(tmp)
    # Root writes in the user's folder: never through a link put there.
    with os.fdopen(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644), "w") as f:
        f.write(mode + "\n")
    os.replace(tmp, path)
    os.lchown(path, *_ids())


def _addons_scan(games, again=""):
    """Looks for the add-ons of every game not looked at yet (or changed since, or `again`): all
    found are on. Lines the user wrote into a game's file by hand stay, as the game's extra ones."""
    done = 0
    for g in games:
        tid, key = g["title_id"], _addon_key(g["path"])
        entry = _load().get("addcont", {}).get(tid)
        if not key or (entry and entry.get("key") == key and tid != again):
            continue
        found = _find_addons(g["path"])
        if found is None:
            continue
        if not entry and _addcont_foreign(tid):
            # A file the plugin did not write (by hand, or by another tool): what it lists stays what the
            # game gets, and it is not rewritten. Found labels it leaves out start switched off.
            listed = _addcont_lines(tid)
            labels = {l.split("=", 1)[0] for l in listed}
            entry = {"key": key, "found": found, "extra": sorted(l for l in listed if l.split("=", 1)[0] not in found),
                     "off": [l for l in found if l not in labels]}
            s = _load()
            s.setdefault("addcont", {})[tid] = entry
            _save(s)
            decky.logger.info("add-ons of %s: %d found, the existing file kept (%d off)", tid, len(found),
                              len(entry["off"]))
            done += 1
            continue
        entry = dict(entry or {})
        known = set(found) | set(entry.get("off", []))
        extra = entry.get("extra", []) + [l for l in _addcont_lines(tid) if l.split("=", 1)[0] not in known]
        entry.update({"key": key, "found": found, "extra": sorted(set(extra)),
                      "off": [l for l in entry.get("off", []) if l in found or l in {e.split("=", 1)[0] for e in extra}]})
        s = _load()
        s.setdefault("addcont", {})[tid] = entry
        _save(s)
        _addcont_write(tid, entry)
        decky.logger.info("add-ons of %s: %d found, %d by hand", tid, len(found), len(entry["extra"]))
        done += 1
    return done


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
    os.makedirs(PATCH_CACHE, exist_ok=True)
    with open(index + ".tmp", "w") as f:
        json.dump(files, f)
    os.replace(index + ".tmp", index)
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
    _mkdir_user(PATCHES_DIR)
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(out, f, indent=1, ensure_ascii=False)
    os.replace(path + ".tmp", path)
    os.lchown(path, *_ids())


def _patch_entry(tid, entry):
    s = _load()
    if entry is None:
        s.get("patches", {}).pop(tid, None)
    else:
        s.setdefault("patches", {})[tid] = entry
    _save(s)


def _patch_read(tid, version, again=False):
    """The game's patch document (None without one) and what to show: state "ready", "none" (the
    collection has none for this version; `others` are the versions it has) or "offline"."""
    entry = _load().get("patches", {}).get(tid)
    if entry and entry.get("version") != version:
        # The game was replaced by another version: its old patches would stop it from starting.
        _patch_write(tid, None, [])
        _patch_entry(tid, None)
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
        os.makedirs(PATCH_CACHE, exist_ok=True)
        with open(_patch_cached(f["name"]) + ".tmp", "w", encoding="utf-8") as out:
            json.dump(doc, out, ensure_ascii=False)
        os.replace(_patch_cached(f["name"]) + ".tmp", _patch_cached(f["name"]))
        names = {m["name"] for m in doc["mods"]}
        on = [n for n in (entry or {}).get("on", []) if n in names]
        _patch_entry(tid, {"version": version, "file": f["name"], "count": len(doc["mods"]), "on": on})
        _patch_write(tid, doc, on)
        return doc, {"state": "ready"}
    if entry:
        _patch_write(tid, None, [])
        _patch_entry(tid, None)
    return None, {"state": "none", "others": others, "error": why}


def _icon(path, tid):
    """The shortcut's icon file: the folder's own, or one taken out of the archive."""
    if not path.endswith(".zar"):
        return os.path.join(path, "sce_sys", "icon0.png")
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
        ucp = os.path.join(path, "sce_sys", "trophy2", "trophy00.ucp")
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
        # Nothing is scanned, written or downloaded at start: a game's add-ons are looked for when the
        # game is opened or launched in Steam (look_for_addons_at) or from its page here (find_addons),
        # releases when Updates is pressed.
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
        return {
            "kyty_dir": kyty["dir"],
            "runner": kyty["runner"],
            "kyty_version": _read(kyty["version"]),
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
            "plugin_release": _read(os.path.join(decky.DECKY_PLUGIN_DIR, "RELEASE")),
            "home": HOME,
            "games_dir": folder,
            "games_dir_state": folder_state,
            "art_version": s.get("art_version", 1),
            "games": games,
            "gone": {k: v for k, v in known.items() if k not in {g["title_id"] for g in games} and v.get("appid")},
            "hdr": not os.path.exists(SDR_FLAG),
            "plugins": _plugins_state(),
            "vblank": _vblank_read(VBLANK_DEFAULT) or "60",
            "audio": _audio_read(AUDIO_DEFAULT) or "auto",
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
        plugin = _read(os.path.join(decky.DECKY_PLUGIN_DIR, "RELEASE"))
        newer = (kyty and rel["kyty_url"] and rel["tag"] != kyty) or \
                (plugin and rel["plugin_url"] and rel["tag"] != plugin)
        # Only the set channel's release is offered when a game starts.
        if channel == _channel():
            _update_flag(rel["tag"], newer)
        return rel

    async def set_channel(self, channel):
        if channel not in CHANNELS:
            return {"tag": "", "channel": _channel(), "error": f"unknown channel {channel}"}
        s = _load()
        s["channel"] = channel
        _save(s)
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
            return await asyncio.to_thread(work)
        except Exception as e:
            decky.logger.exception("install")
            return {"ok": False, "log": str(e)}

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
            r = await asyncio.to_thread(work)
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
            return await asyncio.to_thread(work)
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
                s = _load()
                s["ostree_kargs"] = sorted(set(s.get("ostree_kargs", [])) | set(add))
                s.pop("reverted_boot", None)
                _save(s)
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
            s = _load()
            s.pop("reverted_boot", None)
            _save(s)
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
                s = _load()
                s["ostree_kargs"] = []
                _save(s)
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
            s = _load()
            s["reverted_boot"] = _read("/proc/sys/kernel/random/boot_id")
            _save(s)
            return {"ok": True, "log": "\n".join(x for x in log if x)}
        return await asyncio.to_thread(work)

    async def reboot(self):
        subprocess.Popen(["sh", "-c", "sleep 1; systemctl reboot"], start_new_session=True)

    # --- games ------------------------------------------------------------------------------------

    async def set_games_dir(self, path):
        s = _load()
        s["games_dir"] = path
        _save(s)

    async def set_art_version(self, version):
        s = _load()
        s["art_version"] = version
        _save(s)

    async def set_game(self, title_id, appid, keep_steam, path="", own=True):
        s = _load()
        games = s.setdefault("games", {})
        if appid:
            # shortcut_path: the game the shortcut starts; a game packed to .zar (or unpacked) gets it again.
            # own: False for a shortcut made elsewhere (the AppImage, by hand), which the plugin leaves alone.
            games[title_id] = {"appid": appid, "keep_steam": bool(keep_steam), "shortcut_path": path,
                               "own": bool(own)}
        else:
            games.pop(title_id, None)
        _save(s)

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
            "addons_known": bool(entry) and entry.get("key") == _addon_key(g["path"]),
            "present_mode": _present_mode(title_id),
            "vblank": _vblank_read(os.path.join(VBLANK_DIR, title_id)) or "global",
            "audio": _audio_read(os.path.join(AUDIO_DIR, title_id)) or "global",
            **_launch_settings(title_id, param.get("contentVersion") or ""),
            "facts": _param_facts(param),
            "game_running": _game_running(),
        }

    async def set_addon(self, title_id, label, on):
        s = _load()
        entry = s.setdefault("addcont", {}).setdefault(title_id, {})
        off = set(entry.get("off", []))
        (off.discard if on else off.add)(label)
        entry["off"] = sorted(off)
        _save(s)
        try:
            await asyncio.to_thread(_addcont_write, title_id, entry)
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

    async def set_upscaler(self, title_id, upscaler):
        """The game's upscaler, in the in-game menu's file; "default": none there (title-defaults decide)."""
        if upscaler not in UPSCALERS + ("default",) or not _title_ok(title_id):
            return {"ok": False, "log": "not an upscaler of a game"}
        if upscaler == "hlx_fsr4_full" and not await asyncio.to_thread(_hlx_full_supported):
            return {"ok": False, "log": "HLX FSR 4 Full is not in the Kyty or HelixSR release in use"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), "KYTY_UPSCALER",
                                    None if upscaler == "default" else upscaler)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_flip_rate(self, title_id, rate):
        """The game's flip rate cap, in the in-game menu's file; "default": none there."""
        if rate not in FLIP_RATES + ("default",) or not _title_ok(title_id):
            return {"ok": False, "log": "not a flip rate of a game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(MENU_DIR, title_id), "KYTY_FLIP_RATE",
                                    None if rate == "default" else rate)
        except OSError as e:
            decky.logger.exception("menu file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_native_rt(self, title_id, on):
        """Native ray tracing of a game whose defaults turn it on: off is KYTY_NATIVE_RT=0 in its env file
        (the only line of that file this changes); on removes that line."""
        if not _title_ok(title_id):
            return {"ok": False, "log": "not a game"}
        try:
            await asyncio.to_thread(_keys_write, os.path.join(ENV_DIR, title_id), "KYTY_NATIVE_RT",
                                    None if on else "0")
        except OSError as e:
            decky.logger.exception("env file")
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
        if rate not in VBLANK_RATES:
            return {"ok": False, "log": "not a refresh rate"}
        try:
            await asyncio.to_thread(_vblank_write, VBLANK_DEFAULT, None if rate == VBLANK_RATES[0] else rate)
        except OSError as e:
            decky.logger.exception("refresh rate default file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    async def set_audio(self, title_id, mode):
        if mode not in AUDIO_MODES + ("global",) or not title_id or os.path.basename(title_id) != title_id or title_id in (".", ".."):
            return {"ok": False, "log": "not an audio setting of a game"}
        try:
            await asyncio.to_thread(_audio_write, os.path.join(AUDIO_DIR, title_id), None if mode == "global" else mode)
        except OSError as e:
            decky.logger.exception("audio file")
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
            return {"ok": False, "log": "a game is running: HLX reads its skip list when it starts; clear it after the game"}
        if await asyncio.to_thread(_hlx_helper_running):
            return {"ok": False, "log": "an HLX helper is still running: HLX reads its skip list from it; clear it once it has ended"}
        try:
            bak = await asyncio.to_thread(_hlx_skip_clear)
        except OSError as e:
            decky.logger.exception("hlx skip list")
            return {"ok": False, "log": str(e)}
        return {"ok": True, "log": ("moved to %s: the next start tries every shader set again" % bak) if bak else "no skip list"}

    async def set_flag(self, title_id, name, value):
        """Sets a Kyty switch (value None: no line for it) in the game's env file, or with no title id in
        env-default. Only KYTY_ names and plain values; env-default refuses the names the wrapper decides."""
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
        s = _load()
        s["trophies_in_steam"] = bool(on)
        _save(s)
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
        s = _load()
        if s.get("shortcut_games") != keep:
            s["shortcut_games"] = keep
            _save(s)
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
        try:
            doc, _ = await asyncio.to_thread(_patch_read, title_id, version or "")
            entry = _load().get("patches", {}).get(title_id)
            if doc is None or entry is None:
                return {"ok": False, "log": "The patches of this game are not there any more"}
            chosen = set(entry.get("on", [])) if name else set()
            (chosen.add if on else chosen.discard)(name)
            entry["on"] = [m["name"] for m in doc["mods"] if m["name"] in chosen]
            _patch_entry(title_id, entry)
            await asyncio.to_thread(_patch_write, title_id, doc, entry["on"])
        except OSError as e:
            decky.logger.exception("patches file")
            return {"ok": False, "log": str(e)}
        return {"ok": True}

    # Artwork made once per game (the frontend composes it) and kept: a shortcut added again reuses it.
    async def get_cached_art(self, title_id):
        def work():
            out = {}
            for kind in ("capsule", "hero", "wide"):
                try:
                    with open(os.path.join(ART_CACHE, title_id, kind + ".png"), "rb") as f:
                        out[kind] = base64.b64encode(f.read()).decode()
                except OSError:
                    return {}
            return out
        return await asyncio.to_thread(work)

    async def save_art(self, title_id, kind, data):
        def work():
            d = os.path.join(ART_CACHE, title_id)
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(d, kind + ".png"), "wb") as f:
                f.write(base64.b64decode(data))
        await asyncio.to_thread(work)

    async def get_art(self, path):
        def b64(name):
            return base64.b64encode(_sce_sys(path, name) or b"").decode()
        return await asyncio.to_thread(lambda: {"icon": b64("icon0.png"), "pic": b64("pic0.png")})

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
