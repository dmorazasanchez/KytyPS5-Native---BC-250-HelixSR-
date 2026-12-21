#!/usr/bin/env python3
"""MAKO FG's model for KytyPS5-Native's own MAKO FG runtime (KYTY_MAKO_FG_RUNTIME=kyty), and MAKO FG's own program
(mako-fg-host, KYTY_MAKO_FG_RUNTIME=host) with the model files it reads.

MAKO FG is by Eugenio Segala, licensed CC BY-NC 4.0. Neither Kyty nor its Decky plugin ships the model: it is
downloaded only when the user asks and accepts its licence, from the author's Hugging Face repository at a fixed
commit, and each file must match its size and SHA-256 before the new folder replaces the old one.

Two callers share this file (standard library only):
- the Decky plugin's Setup tab: main.py loads it from its own folder and calls install() / status() / remove();
- Kyty's in-game menu: runs it as `python3 kytyps5_mako.py install --dir <model dir> --status <file> --accepted-in
  <where>`; the status file holds one line, replaced as the download goes on:
      running <bytes done> <bytes total> <file name>
      ok <text>
      error <text>
  SIGTERM cancels it (the menu's Cancel): the half-downloaded folder is removed, the model already there is kept.
"""
import argparse
import hashlib
import os
import shutil
import signal
import ssl
import sys
import time
import urllib.error
import urllib.request

REPO = "https://huggingface.co/eugeniosegala/MAKO-FG"
COMMIT = "5756c98390729436fd9a0b2fbb0930b9f1accdeb"
VERSION = "V1.33"
LICENSE_URL = "https://creativecommons.org/licenses/by-nc/4.0/"
FILES = {  # repository path: (file name, size, SHA-256)
    "model/transport.spv": ("transport.spv", 74224, "e3538ff85fec5c4d2adb45964419e7960cb90456b2315fff26456d0506c94f9c"),
    "model/weights.bin": ("weights.bin", 914, "0169b959f5d09789fb920bd5c0fbade8df560afdf1f9b580d01770bdb0b4f85f"),
    "LICENSE": ("LICENSE", 1918, "0040257d9a708834f6337b77b0fc11b0c1141af43321cb341760bd781e76db3c"),
}
# MAKO FG's own program: the prebuilt mako-fg-host of the same author, binary only, with the four model files it reads.
# The release's LICENSE allows it to be "used, run or linked from your own software and redistributed unmodified, free
# of charge and for non-commercial purposes only, to run MAKO FG models", asks for the name "MAKO FG" in the setting
# that turns it on, and for THIRD_PARTY_NOTICES (ncnn, glslang) to stay with every copy: both files are downloaded with
# it. Hashes: the release's MANIFEST.json and runtime/RUNTIME.json at PROGRAM_COMMIT.
PROGRAM_COMMIT = "4b14464d3608d07ec04bb8ce10106efdc5fda0cb"
PROGRAM_VERSION = "V1.34"
PROGRAM_FILES = {  # repository path: (path in the program folder, size, SHA-256)
    "runtime/x64/bin/mako-fg-host": ("mako-fg-host", 23808648, "9eb1e1e5ee7690d1698faa7c9f7f0377ac81aac3c5919fbba80b49194ac70aa0"),
    "runtime/THIRD_PARTY_NOTICES": ("THIRD_PARTY_NOTICES", 61528, "8595328bc0da204886179891b277fcf305b7cb7194f7e7672c929a1e2cd2ce10"),
    "runtime/RUNTIME.json": ("RUNTIME.json", 1348, "0660f735827c54467273e3cc3d59e0141dc60ff5f063038cbbea5d3377b9554c"),
    "LICENSE": ("LICENSE", 1918, "8518a8899e8e6ead3349f2bf09924aa446d85513d9b1eeacccc58ac34bd5ac1d"),
    "model/weights.bin": ("model/weights.bin", 914, "0169b959f5d09789fb920bd5c0fbade8df560afdf1f9b580d01770bdb0b4f85f"),
    "model/transport.spv": ("model/transport.spv", 74224, "e3538ff85fec5c4d2adb45964419e7960cb90456b2315fff26456d0506c94f9c"),
    "model/ops.spv": ("model/ops.spv", 53432, "431ec6d0224111435a62e9e1235d844cc9180083e9e5c79461b47d46a2b950ea"),
    "model/mixture.spv": ("model/mixture.spv", 59752, "df16a8b4391df3c0bb9e30cb688b5573ee6cec832fedc655ec2039a110cfab94"),
}
PROGRAM_EXECUTABLE = ("mako-fg-host",)  # (0755 after the check; everything else 0644)
CHUNK = 16 * 1024


def default_dir(what="model"):
    """$XDG_DATA_HOME (else ~/.local/share), then KytyPS5-Native/mako-fg/model (where Kyty's runtime reads the model)
    or .../mako-fg/program (where Kyty looks for mako-fg-host when KYTY_MAKO_FG_HOST is not set)."""
    x = os.environ.get("XDG_DATA_HOME", "")
    base = x if x.startswith("/") else os.path.join(os.path.expanduser("~"), ".local", "share")
    return os.path.join(base, "KytyPS5-Native", "mako-fg", "program" if what == "program" else "model")


def ssl_context():
    # Decky's bundled Python has no CA certificates of its own: the system's bundle.
    for ca in ("/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"):
        if os.path.exists(ca):
            return ssl.create_default_context(cafile=ca)
    return ssl.create_default_context()


def fetch(url, path, on_bytes=None):
    """Downloads url to path; on_bytes(n) after each chunk with the bytes written so far."""
    req = urllib.request.Request(url, headers={"User-Agent": "KytyPS5-Native"})
    with urllib.request.urlopen(req, timeout=60, context=ssl_context()) as r, open(path, "wb") as f:
        n = 0
        while True:
            b = r.read(CHUNK)
            if not b:
                break
            f.write(b)
            n += len(b)
            if on_bytes:
                on_bytes(n)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 16), b""):
            h.update(b)
    return h.hexdigest()


def total_size(files=None):
    files = files or FILES
    return sum(size for _, size, _ in files.values())


def status(d, files=None):
    """installed (the folder is there), ok (every file matches its hash)."""
    files = files or FILES
    installed = os.path.isdir(d)
    ok = installed
    for name, size, sha in files.values():
        p = os.path.join(d, name)
        try:
            ok = ok and os.path.getsize(p) == size and sha256(p) == sha
        except OSError:
            ok = False
    return {"installed": installed, "ok": ok}


def install(d, files=None, get=None, progress=None, owner=None, accepted_in="the KytyPS5-Native Decky plugin",
            repo=REPO, commit=COMMIT, what="model", executable=()):
    """Downloads `files` into a new folder, checks each, then swaps it in for the old one (kept until then).

    get(url, path) or, with progress, get(url, path, on_bytes); progress(done, total, name) as bytes arrive.
    owner: (uid, gid) for the new files (the Decky plugin runs as root). Raises on any failure: nothing changed then.
    what: "model" or "program" (SOURCE.txt's wording); executable: the names that get mode 0755 once they match.
    """
    files = files or FILES
    get = get or fetch
    total = total_size(files)
    new, old = d + ".new", d + ".old"
    shutil.rmtree(new, ignore_errors=True)
    shutil.rmtree(old, ignore_errors=True)
    os.makedirs(new)
    try:
        done = 0
        for src, (name, size, sha) in files.items():
            path = os.path.join(new, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            url = f"{repo}/resolve/{commit}/{src}"
            if progress:
                base = done
                progress(base, total, name)
                get(url, path, lambda n, base=base, name=name: progress(min(base + n, total), total, name))
            else:
                get(url, path)
            got = os.path.getsize(path)
            if got != size or sha256(path) != sha:
                raise ValueError(f"{name} is not the expected file ({got} bytes): nothing changed")
            os.chmod(path, 0o755 if name in executable else 0o644)
            done += size
            if progress:
                progress(done, total, name)
        with open(os.path.join(new, "SOURCE.txt"), "w") as f:
            if what == "program":
                f.write(f"MAKO FG {PROGRAM_VERSION} by Eugenio Segala: the prebuilt mako-fg-host program (binary only, unmodified) "
                        f"and its model files, for non-commercial use only (see LICENSE; third-party licences in "
                        f"THIRD_PARTY_NOTICES, keep both with the program).\n"
                        f"Downloaded from {repo} at commit {commit} on {time.strftime('%Y-%m-%d %H:%M:%S %z')}, after "
                        f"the licence was accepted in {accepted_in}. Not part of KytyPS5-Native; started by it as a "
                        f"separate program.\n")
            else:
                f.write(f"MAKO FG {VERSION} by Eugenio Segala, CC BY-NC 4.0 ({LICENSE_URL}, see LICENSE).\n"
                        f"Downloaded from {repo} at commit {commit} on {time.strftime('%Y-%m-%d %H:%M:%S %z')}, after "
                        f"the licence was accepted in {accepted_in}. Not part of KytyPS5-Native; read by its MAKO FG "
                        f"runtime.\n")
        if owner:
            os.lchown(new, owner[0], owner[1])
            for root, dirs, names in os.walk(new):
                for n in dirs + names:
                    os.lchown(os.path.join(root, n), owner[0], owner[1])
        if os.path.lexists(d):
            os.rename(d, old)
        os.rename(new, d)
    finally:
        shutil.rmtree(new, ignore_errors=True)
        shutil.rmtree(old, ignore_errors=True)
    return status(d, files)


def remove(d):
    shutil.rmtree(d, ignore_errors=True)
    try:
        os.rmdir(os.path.dirname(d))
    except OSError:
        pass
    return status(d)


def write_status(path, line):
    """The status file's one line, replaced in one step (Kyty reads it while it changes)."""
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(line.replace("\n", " ") + "\n")
    os.replace(tmp, path)


def run_install(d, status_path, accepted_in, get=None, what="model"):
    """The menu's download: the status file from start to end. Returns the exit code."""
    last = [0.0]

    def progress(done, total, name):
        now = time.monotonic()
        if done == total or now - last[0] >= 0.1:  # (at most ten writes a second)
            last[0] = now
            write_status(status_path, f"running {done} {total} {name}")

    try:
        os.makedirs(os.path.dirname(d), exist_ok=True)
        program = what == "program"
        files = PROGRAM_FILES if program else FILES
        write_status(status_path, f"running 0 {total_size(files)} -")
        s = install(d, files, get=get, progress=progress, accepted_in=accepted_in, commit=PROGRAM_COMMIT if program else COMMIT,
                    what=what, executable=PROGRAM_EXECUTABLE if program else ())
        if not s["ok"]:
            raise ValueError("the files do not match after the download")
    except KeyboardInterrupt:  # (SIGTERM: the menu's Cancel; the new folder is removed, the old one kept)
        write_status(status_path, "error cancelled: nothing changed")
        print("MAKO FG model: cancelled", file=sys.stderr)
        return 1
    except Exception as e:  # (any failure: one line the menu shows)
        reason = str(e) or type(e).__name__
        host = REPO.split("/")[2]
        if isinstance(e, urllib.error.HTTPError):
            reason = f"{host} answered {e.code} {e.reason}"
        elif isinstance(e, urllib.error.URLError):  # no network, DNS, TLS
            reason = f"no connection to {host} ({e.reason})"
        write_status(status_path, f"error {reason}")
        print(f"MAKO FG model: {reason}", file=sys.stderr)
        return 1
    if what == "program":
        write_status(status_path, f"ok MAKO FG {PROGRAM_VERSION} program downloaded")
        print(f"MAKO FG program {PROGRAM_VERSION} from {REPO} at {PROGRAM_COMMIT} into {d} (licence accepted in {accepted_in})")
        return 0
    write_status(status_path, f"ok MAKO FG {VERSION} model downloaded")
    print(f"MAKO FG model {VERSION} from {REPO} at {COMMIT} into {d} (licence accepted in {accepted_in})")
    return 0


def main(argv=None):
    a = argparse.ArgumentParser(description="MAKO FG's model for KytyPS5-Native (CC BY-NC 4.0, by Eugenio Segala)")
    a.add_argument("command", choices=("install", "status"))
    a.add_argument("--what", choices=("model", "program"), default="model", help="the model (default) or MAKO FG's own program")
    a.add_argument("--dir", help="default: the model's or the program's folder under KytyPS5-Native/mako-fg")
    a.add_argument("--status", help="install: the status file Kyty's menu reads")
    a.add_argument("--accepted-in", default="KytyPS5-Native's in-game menu")
    o = a.parse_args(argv)
    o.dir = o.dir or default_dir(o.what)
    if o.command == "status":
        s = status(o.dir, PROGRAM_FILES if o.what == "program" else FILES)
        print(f"installed={int(s['installed'])} ok={int(s['ok'])} dir={o.dir}")
        return 0 if s["ok"] else 1
    if not o.status:
        a.error("install needs --status")
    signal.signal(signal.SIGTERM, _on_term)
    return run_install(o.dir, o.status, o.accepted_in, what=o.what)


def _on_term(*_):
    raise KeyboardInterrupt


if __name__ == "__main__":
    sys.exit(main())
