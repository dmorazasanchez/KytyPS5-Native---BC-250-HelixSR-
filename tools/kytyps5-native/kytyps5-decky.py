#!/usr/bin/env python3
"""Turns the Decky plugins off while a game runs, and back on after it.

Usage: kytyps5-decky.py disable | enable | list

Decky Loader keeps every plugin's backend running, with Steam or without it, and a big PS5 game needs
that memory. This asks Decky itself to disable each plugin, the same call as its plugin menu makes, so a
plugin stops the way it does there (no process is killed, Decky is not restarted). Enable undoes exactly
what disable did: a plugin that was already off stays off.

What it turned off is kept in ~/.local/share/KytyPS5-Native/plugins-disabled.json until it is turned back
on, so a game that ended badly (a crash, a power cut) is followed by an enable at the next launch.

~/.config/KytyPS5-Native/keep-plugins lists plugin names to leave on, one a line (a line starting with #
is a comment); a line with * leaves every plugin on, which turns this off. The plugin's Plugins tab writes
it. KytyPS5-Native is always left on.

It never fails a launch: any error is printed and the exit status stays 0.

Usage: kytyps5-decky.py install [<plugin folder>] | install --pending | restore | status [<plugin folder>]
       | auto [<plugin folder>]

Installs the Kyty Decky plugin Kyty ships (decky/KytyPS5-Native next to this script, made by
kytyps5-decky-bundle.sh), or another unpacked plugin folder, through Decky's own installer: Decky (root) stops the
old plugin, replaces its folder, sets the owners and starts the new one. The Home menu (Settings > System) runs it.
Before that the installed plugin is copied to ~/.local/share/KytyPS5-Native/decky-backup/ (the 2 newest copies
are kept); restore installs the newest copy the same way and removes it. When Steam is running, Decky restarts
afterwards so that Steam's side menu loads the new plugin; without Steam (a game started by kytyps5-run.sh) Steam
loads it when it starts again.
install --pending does what the menu's "After the game" left in ~/.local/share/KytyPS5-Native/decky-install-request
("install" or "restore"); kytyps5-run.sh runs it when the game has ended, before Steam starts again.
The last result is one line in ~/.local/share/KytyPS5-Native/decky-install.result ("running <what>", "ok <text>",
"error <text>"), read by the menu. Install, restore and status exit 1 on an error.
auto (run by a distribution package after it installs or updates Kyty) installs the shipped plugin when Decky Loader
is installed and the plugin is not, or when the installed one is an older build of Kyty's own (its kyty-bundle.json
time is earlier). A newer build, or one without a build time or changed by hand, is left alone, as is everything
while a game runs; the Home menu (Settings > System) installs the shipped one then.
"""
import asyncio
import base64
import fcntl
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import time
import urllib.parse
import zipfile

DECKY = os.environ.get("KYTYPS5_DECKY_URL", "http://127.0.0.1:1337")
ALWAYS_KEEP = {"KytyPS5-Native"}
SHARE = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"), "KytyPS5-Native")
CONFIG = os.path.join(os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config"), "KytyPS5-Native")
STATE = os.path.join(SHARE, "plugins-disabled.json")
KEEP = os.path.join(CONFIG, "keep-plugins")
# One of these at a time (Decky takes one websocket client: a second one would cut the first off).
LOCK = os.path.join(SHARE, "decky.lock")

# The plugin Kyty ships, and where Decky keeps plugins (PluginLoader's PRIVILEGED_PATH on SteamOS, Bazzite, CachyOS).
PLUGIN_NAME = "KytyPS5-Native"
BUNDLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "decky", PLUGIN_NAME)
HOMEBREW = os.environ.get("KYTYPS5_DECKY_HOME") or os.path.expanduser("~/homebrew")
PLUGINS = os.path.join(HOMEBREW, "plugins")
BACKUPS = os.path.join(SHARE, "decky-backup")
BACKUPS_KEPT = 2
REQUEST = os.path.join(SHARE, "decky-install-request")
RESULT = os.path.join(SHARE, "decky-install.result")
# Compared file by file between a plugin folder and the installed one (RELEASE and kyty-bundle.json name the build;
# a source map or __pycache__ in either is not the plugin).
SKIP = {"RELEASE", "kyty-bundle.json"}

# Decky's websocket messages (decky_loader/wsrouter.py).
CALL, REPLY, DISCARD, RECEIVED, ERROR = 0, 1, 2, 3, -1
EVENT = 5


def say(text):
    print(f"decky: {text}", flush=True)


def read_keep():
    keep = set(ALWAYS_KEEP)
    try:
        with open(KEEP) as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#"):
                    keep.add(line)
    except OSError:
        pass
    return keep


def read_state():
    try:
        with open(STATE) as f:
            names = json.load(f)
        return [n for n in names if isinstance(n, str)]
    except (OSError, ValueError):
        return []


def write_state(names):
    if not names:
        try:
            os.remove(STATE)
        except OSError:
            pass
        return
    os.makedirs(SHARE, exist_ok=True)
    tmp = STATE + ".tmp"
    with open(tmp, "w") as f:
        json.dump(names, f)
    os.replace(tmp, STATE)


def first_line(head):
    return head.split(b"\r\n", 1)[0].decode(errors="replace")


class WebSocket:
    """A text-only websocket client (RFC 6455) on asyncio streams: no aiohttp, which neither the system
    Python nor the AppImage's has, so this runs with any python3."""

    def __init__(self, reader, writer):
        self.reader, self.writer = reader, writer

    @classmethod
    async def connect(cls, host, port, path):
        reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), 3)
        key = base64.b64encode(os.urandom(16)).decode()
        writer.write((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        await writer.drain()
        head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), 5)
        if not head.startswith(b"HTTP/1.1 101"):
            writer.close()
            raise ConnectionError("websocket refused: " + first_line(head))
        return cls(reader, writer)

    async def _send(self, opcode, payload):
        mask = os.urandom(4)
        n = len(payload)
        head = bytes([0x80 | opcode])
        head += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536 else \
            bytes([0x80 | 127]) + struct.pack(">Q", n)
        self.writer.write(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))
        await self.writer.drain()

    async def send_json(self, data):
        await self._send(0x1, json.dumps(data).encode())

    async def receive_json(self):
        """The next text message, as JSON; pings are answered, a close ends it with ConnectionError."""
        message = b""
        while True:
            b0, b1 = await self.reader.readexactly(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", await self.reader.readexactly(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", await self.reader.readexactly(8))[0]
            mask = await self.reader.readexactly(4) if b1 & 0x80 else None
            payload = await self.reader.readexactly(n)
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            opcode = b0 & 0x0F
            if opcode == 0x8:
                raise ConnectionError("Decky closed the connection")
            if opcode == 0x9:
                await self._send(0xA, payload)
                continue
            if opcode in (0x0, 0x1, 0x2):
                message += payload
                if b0 & 0x80:
                    if opcode == 0x2:  # (binary: not Decky's)
                        message = b""
                        continue
                    return json.loads(message)

    async def close(self):
        try:
            await self._send(0x8, b"")
        except OSError:
            pass
        self.writer.close()


async def http_get(host, port, path):
    reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), 3)
    try:
        writer.write(f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nConnection: close\r\n\r\n".encode())
        await writer.drain()
        data = await asyncio.wait_for(reader.read(), 5)
    finally:
        writer.close()
    head, _, body = data.partition(b"\r\n\r\n")
    if not head.startswith(b"HTTP/1.1 200") and not head.startswith(b"HTTP/1.0 200"):
        raise ConnectionError(path + ": " + first_line(head))
    if b"transfer-encoding: chunked" in head.lower():  # (one chunk is enough for a token)
        size, _, rest = body.partition(b"\r\n")
        body = rest[:int(size, 16)]
    return body.decode()


class Decky:
    """One websocket to Decky Loader, the way its own frontend talks to it."""

    async def __aenter__(self):
        url = urllib.parse.urlsplit(DECKY)
        host, port = url.hostname, url.port or 80
        last = None
        # Right after a boot Decky may still be starting.
        for _ in range(10):
            try:
                token = (await http_get(host, port, "/auth/token")).strip()
                self.ws = await WebSocket.connect(host, port, "/ws?" + urllib.parse.urlencode({"auth": token}))
                # Decky keeps the answer to an id until it hears it was received, over connections too: ids that
                # were not used before, so that a connection lost half way does not answer for the next one.
                self.next_id = time.time_ns() // 1000
                self.events = []
                return self
            except (OSError, asyncio.TimeoutError, asyncio.IncompleteReadError, ConnectionError) as e:
                last = e
                await asyncio.sleep(1)
        raise ConnectionError(f"Decky is not reachable ({last})")

    async def __aexit__(self, *exc):
        await self.ws.close()

    async def call(self, route, *args, timeout=30):
        result = (await self.call_each(route, [args], timeout))[0]
        if isinstance(result, Exception):
            raise result
        return result

    async def call_each(self, route, calls, timeout=30, done=None):
        """One call of route per argument list, all at once: Decky runs each in a task of its own.

        Returns the results in the order of calls, an exception where a call failed. done(index, result) is
        called as each one ends.
        """
        waiting = {}
        results = [None] * len(calls)

        def finish(index, result):
            results[index] = result
            if done is not None:
                done(index, result)

        for index, args in enumerate(calls):
            self.next_id += 1
            waiting[self.next_id] = index
            await self.ws.send_json({"type": CALL, "id": self.next_id, "route": route, "args": list(args)})

        async def answers():
            while waiting:
                data = await self.ws.receive_json()
                # Events Decky emits on its own (plugin loaded, disabled...) are not an answer; they are kept for
                # wait_event (a few per call, read only by install).
                if isinstance(data, dict) and data.get("type") == EVENT:
                    self.events.append(data)
                    del self.events[:-64]
                    continue
                if not isinstance(data, dict) or data.get("id") not in waiting or \
                        data.get("type") not in (REPLY, DISCARD, ERROR):
                    continue
                index = waiting.pop(data["id"])
                if data["type"] == ERROR:
                    error = data.get("error")
                    message = error.get("message") if isinstance(error, dict) else error
                    finish(index, RuntimeError(message or error))
                else:
                    finish(index, data.get("result"))
                await self.ws.send_json({"type": RECEIVED, "id": data["id"]})

        try:
            await asyncio.wait_for(answers(), timeout)
        except (asyncio.TimeoutError, asyncio.IncompleteReadError, OSError) as e:
            for index in waiting.values():
                finish(index, ConnectionError(str(e) or "Decky did not answer in time"))
        return results

    async def wait_event(self, name, match, timeout):
        """The arguments of the first event called name for which match(args) is true, seen during a call or after."""

        async def look():
            while True:
                for e in self.events:
                    args = e.get("args") or []
                    if e.get("event") == name and match(args):
                        self.events.remove(e)
                        return args
                data = await self.ws.receive_json()
                if isinstance(data, dict) and data.get("type") == EVENT:
                    self.events.append(data)

        return await asyncio.wait_for(look(), timeout)


async def list_plugins(decky):
    return await decky.call("loader/get_plugins")


async def off_now(decky, plugins):
    """The plugins that are off at this moment, whoever turned them off.

    Decky's own list (disabled) only knows the ones that were off when Decky started: a plugin turned off
    from its menu since is written in its disabled_plugins setting and nowhere else. Both are read, and
    an error is not caught: not knowing what is off, nothing is turned off (a plugin the user turned off
    must never be turned back on).
    """
    off = {p["name"] for p in plugins if p.get("disabled")}
    off.update(await decky.call("utilities/settings/get", "disabled_plugins", []))
    return off


async def disable():
    keep = read_keep()
    if "*" in keep:
        say("keep-plugins has *: every plugin stays on")
        return
    # What a game that ended badly left off is turned back on first, so the snapshot below is the user's.
    await enable()
    async with Decky() as decky:
        plugins = await list_plugins(decky)
        off = await off_now(decky, plugins)
        names = [p["name"] for p in plugins if p["name"] not in off and p["name"] not in keep]
        if not names:
            return
        # Default to a single batch so shutdown timeouts overlap. Keep the
        # explicit sequential option for plugins that cannot stop together.
        serial = os.environ.get("KYTY_DECKY_PARALLEL_DISABLE") == "0"
        for batch in ([[name] for name in names] if serial else [names]):
            # Only record the batch about to be sent. A crash during serial
            # shutdown must leave unrequested plugins out of recovery.
            state = read_state()
            write_state(state + [n for n in batch if n not in state])

            def done(index, result, batch=batch):
                failed = isinstance(result, Exception)
                say(f"{batch[index]}: " + (f"could not turn off ({result})" if failed else "off"))

            await decky.call_each("utilities/disable_plugin", [(n,) for n in batch], done=done)


async def sync_flags(decky):
    """Makes Decky's plugin list say what its disabled_plugins setting says.

    Steam's frontend shows a plugin as off only if that list says so when the frontend starts, and Decky's
    disable call (its menu's, as ours) does not update the list. Steam starts again after every game, so
    a plugin the user had turned off would show as on, as if it had been started again. Reloading a plugin
    that is in the setting makes Decky build it again as disabled, without starting it.
    """
    off = await decky.call("utilities/settings/get", "disabled_plugins", [])
    for p in await list_plugins(decky):
        if p["name"] in off and not p.get("disabled"):
            await decky.call("loader/reload_plugin", p["name"])
            say(f"{p['name']}: kept off")


async def enable():
    state = read_state()
    async with Decky() as decky:
        for name in list(state):
            try:
                await decky.call("utilities/enable_plugin", name)
                say(f"{name}: on")
            except RuntimeError as e:
                # Decky answered: a plugin uninstalled since is not coming back, do not keep asking.
                say(f"{name}: could not turn on ({e})")
            state.remove(name)
            write_state(state)
        await sync_flags(decky)


async def show():
    async with Decky() as decky:
        plugins = await list_plugins(decky)
        off = await off_now(decky, plugins)
        for p in plugins:
            say(f"{p['name']}: {'off' if p['name'] in off else 'on'}")
    say(f"turned off by us: {read_state() or 'none'}")


# --- the plugin Kyty ships ------------------------------------------------------------------------------------------


def result(text):
    os.makedirs(SHARE, exist_ok=True)
    tmp = RESULT + ".tmp"
    with open(tmp, "w") as f:
        f.write(text.replace("\n", " ") + "\n")
    os.replace(tmp, RESULT)
    say(text)


def plugin_files(folder):
    """The plugin's own files in folder, relative (no RELEASE / kyty-bundle.json, source maps, __pycache__)."""
    files = []
    for root, dirs, names in os.walk(folder):
        dirs[:] = [d for d in dirs if d != "__pycache__"]
        for n in names:
            rel = os.path.relpath(os.path.join(root, n), folder)
            if rel not in SKIP and not n.endswith((".map", ".pyc")):
                files.append(rel)
    return sorted(files)


def same_files(src, dst):
    """Whether every plugin file of src is in dst with the same bytes."""
    files = plugin_files(src)
    if not files:
        return False
    for rel in files:
        try:
            with open(os.path.join(src, rel), "rb") as a, open(os.path.join(dst, rel), "rb") as b:
                if a.read() != b.read():
                    return False
        except OSError:
            return False
    return True


def build_info(folder):
    """(release, commit time) of a plugin folder: its kyty-bundle.json, else its RELEASE and 0."""
    try:
        with open(os.path.join(folder, "kyty-bundle.json")) as f:
            j = json.load(f)
        return str(j.get("release") or ""), int(j.get("time") or 0)
    except (OSError, ValueError, TypeError, AttributeError):
        pass
    try:
        with open(os.path.join(folder, "RELEASE")) as f:
            return f.read().strip(), 0
    except OSError:
        return "", 0


def plugin_name(folder):
    try:
        with open(os.path.join(folder, "plugin.json")) as f:
            return json.load(f).get("name")
    except (OSError, ValueError, AttributeError):
        return None


def installed_folder():
    """The folder Decky has the plugin in (found by the name in its plugin.json, as Decky finds it), or None."""
    try:
        names = sorted(os.listdir(PLUGINS))
    except OSError:
        return None
    for n in names:
        if plugin_name(os.path.join(PLUGINS, n)) == PLUGIN_NAME:
            return os.path.join(PLUGINS, n)
    return None


def backups():
    """The backup folders, oldest first (a name starts with the time it was made)."""
    try:
        names = sorted(os.listdir(BACKUPS))
    except OSError:
        return []
    return [os.path.join(BACKUPS, n) for n in names if plugin_name(os.path.join(BACKUPS, n)) == PLUGIN_NAME]


def back_up(folder):
    """A copy of the installed plugin in BACKUPS; only the BACKUPS_KEPT newest copies stay."""
    release = build_info(folder)[0] or "unknown"
    safe = "".join(c if c.isalnum() or c in "-_." else "_" for c in release)[:64]
    dst = os.path.join(BACKUPS, time.strftime("%Y%m%d-%H%M%S") + "-" + safe)
    os.makedirs(BACKUPS, exist_ok=True)
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(folder, dst, ignore=shutil.ignore_patterns("__pycache__", "*.map"))
    for old in backups()[:-BACKUPS_KEPT]:
        shutil.rmtree(old, ignore_errors=True)
    return dst


def make_zip(folder, path):
    """folder zipped under a top folder PLUGIN_NAME, as Decky's installer unpacks it; returns its SHA-256."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        for root, dirs, names in os.walk(folder):
            dirs[:] = sorted(d for d in dirs if d != "__pycache__")
            for n in sorted(names):
                if n.endswith((".map", ".pyc")):
                    continue
                full = os.path.join(root, n)
                z.write(full, os.path.join(PLUGIN_NAME, os.path.relpath(full, folder)))
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def steam_running():
    """Whether Steam's UI (steamwebhelper, where Decky's frontend lives) runs."""
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                if f.read().strip() == "steamwebhelper":
                    return True
        except OSError:
            pass
    return False


async def install_folder(folder, what):
    """Installs the plugin in folder through Decky's installer; the text of the result. Raises on an error."""
    if plugin_name(folder) != PLUGIN_NAME:
        raise RuntimeError(f"no {PLUGIN_NAME} plugin in {folder}")
    if not os.path.exists(os.path.join(HOMEBREW, "services", "PluginLoader")):
        raise RuntimeError(f"Decky Loader is not installed ({HOMEBREW})")
    release = build_info(folder)[0] or "local"
    old = installed_folder()
    z = os.path.join(SHARE, "decky-install.zip")
    try:
        async with Decky() as decky:
            # Decky answers: now the copy. Decky deletes the installed folder first; the copy is what Restore goes back
            # to. A failed copy stops here.
            if old and not same_files(folder, old):
                say(f"backed up {old} to {back_up(old)}")
            sha = make_zip(folder, z)
            order = await decky.call("utilities/settings/get", "pluginOrder", [])
            # 2 UPDATE / 0 INSTALL (browser.py PluginInstallType): only the wording of Decky's question.
            await decky.call("utilities/install_plugin", "file://" + z, PLUGIN_NAME, release, sha, 2 if old else 0)
            # Decky asks its frontend to confirm. This script holds Decky's only websocket, so the question comes here;
            # the Home menu's dialog was the user's yes. Only the request made above (name and release) is answered.
            args = await decky.wait_event("loader/add_plugin_install_prompt",
                                          lambda a: len(a) >= 3 and a[0] == PLUGIN_NAME and a[1] == release, 15)
            # Answered when Decky has stopped the old plugin, unpacked the new one (checking the SHA-256) and started it.
            await decky.call("utilities/confirm_plugin_install", args[2], timeout=180)
            # Decky drops a reinstalled plugin from its order (browser.py, uninstall_plugin): put it back where it was.
            if isinstance(order, list) and PLUGIN_NAME in order:
                if await decky.call("utilities/settings/get", "pluginOrder", []) != order:
                    await decky.call("utilities/settings/set", "pluginOrder", order)
    finally:
        try:
            os.remove(z)
        except OSError:
            pass
    new = installed_folder()
    if not new or not same_files(folder, new):
        raise RuntimeError("Decky did not install it (journalctl -u plugin_loader)" +
                           ("; the previous plugin is in the backup: Restore" if old else ""))
    text = f"{what} {release}"
    # Steam's side menu still has the old plugin's frontend: the "load it" event came to this script. Decky's own
    # restart (as after a Decky update) makes Steam load the new one. Without Steam it loads it when Steam starts.
    if steam_running():
        try:
            async with Decky() as decky:
                await decky.call("updater/do_restart", timeout=10)
        except Exception as e:  # noqa: BLE001 - the restart may cut the answer off
            say(f"Decky restart: {e}")
        text += "; Decky restarted"
    return text


async def install(folder=None):
    folder = os.path.abspath(folder or BUNDLE)
    result("running install")
    try:
        result("ok " + await install_folder(folder, "installed"))
        return 0
    except Exception as e:  # noqa: BLE001 - reported to the menu
        result(f"error {e}")
        return 1


def game_running():
    """A Kyty game of this user runs: auto leaves the plugin alone then (an install restarts Decky)."""
    try:
        return subprocess.run(["pgrep", "-u", str(os.getuid()), "-x", "kyty_emulator"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    except OSError:
        return False


async def auto(folder=None):
    folder = os.path.abspath(folder or BUNDLE)
    if plugin_name(folder) != PLUGIN_NAME:
        say(f"auto: no shipped plugin in {folder}")
        return 0
    if not os.path.exists(os.path.join(HOMEBREW, "services", "PluginLoader")):
        say("auto: Decky Loader is not installed, nothing to do")
        return 0
    br, bt = build_info(folder)
    old = installed_folder()
    if old:
        if same_files(folder, old):
            say(f"auto: the plugin is up to date ({br or 'unknown'})")
            return 0
        ir, it = build_info(old)
        if not it or not bt or it >= bt:
            say(f"auto: the installed plugin ({ir or 'unknown'}) is newer or changed by hand, left alone "
                "(Kyty's Home menu, Settings > System, installs the shipped one)")
            return 0
    if game_running():
        say("auto: a game is running, the plugin is left alone (Kyty's Home menu, Settings > System, installs it)")
        return 0
    say(f"auto: {'updating' if old else 'installing'} the Decky plugin ({br or 'unknown'})")
    r = await install(folder)
    try:
        with open(RESULT) as f:
            say("auto: " + f.read().strip())
    except OSError:
        pass
    return r


async def restore():
    found = backups()
    if not found:
        result("error no backup to restore")
        return 1
    target = found[-1]
    result("running restore")
    try:
        text = await install_folder(target, "restored")
    except Exception as e:  # noqa: BLE001 - reported to the menu
        result(f"error {e}")
        return 1
    # Restored: this copy is installed now (the plugin it replaced was backed up, so Restore goes back to it).
    shutil.rmtree(target, ignore_errors=True)
    result("ok " + text)
    return 0


async def pending():
    """What the menu's "After the game" asked for, once (a failing install is not tried again after every game)."""
    try:
        with open(REQUEST) as f:
            what = f.read().strip()
        os.remove(REQUEST)
    except OSError:
        return 0
    if what == "install":
        return await install()
    if what == "restore":
        return await restore()
    result(f"error unknown request {what!r}")
    return 1


async def status(folder=None):
    folder = os.path.abspath(folder or BUNDLE)
    loader = os.path.join(HOMEBREW, "services", "PluginLoader")
    say(f"Decky Loader: {'installed' if os.path.exists(loader) else 'not found'} ({HOMEBREW})")
    br, bt = build_info(folder)
    say(f"bundled: {br or 'none'} (time {bt}) in {folder}")
    old = installed_folder()
    if old:
        ir, it = build_info(old)
        say(f"installed: {ir or 'unknown'} (time {it}) in {old}: {'same files' if same_files(folder, old) else 'differs'}")
    else:
        say("installed: none")
    say(f"backups: {', '.join(os.path.basename(b) for b in backups()) or 'none'}")
    say(f"request: {open(REQUEST).read().strip() if os.path.exists(REQUEST) else 'none'}")
    return 0


def main():
    command = sys.argv[1] if len(sys.argv) > 1 else ""
    arg = sys.argv[2] if len(sys.argv) > 2 else None
    plugin = {"install": (lambda: pending()) if arg == "--pending" else (lambda: install(arg)),
              "restore": restore, "status": lambda: status(arg), "auto": lambda: auto(arg)}.get(command)
    work = plugin or {"disable": disable, "enable": enable, "list": show}.get(command)
    if work is None:
        print(__doc__)
        return 0
    os.makedirs(SHARE, exist_ok=True)
    # One at a time: a second websocket would cut the first one off (an install from the menu and the game's end).
    with open(LOCK, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            return asyncio.run(work()) or 0
        except Exception as e:  # noqa: BLE001 - never fail a launch
            say(f"{command}: {e}")
            if plugin:
                if command not in ("status", "auto"):
                    result(f"error {e}")
                return 1
            return 0


if __name__ == "__main__":
    sys.exit(main())
