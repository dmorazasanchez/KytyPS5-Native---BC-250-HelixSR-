#!/usr/bin/env python3
"""KytyPS5 Native BC-250 and HelixSR updater + local HLX DLSS builder.

Pure Python standard library (runs on the packaged Python without numpy).
Emits newline-delimited JSON events when --json is passed (used by the Avalonia GUI)
or concise human-readable progress in interactive CLI mode.

Never bundles or redistributes proprietary NVIDIA/AMD materials or modifies HelixSR:
downloads only official releases from GitHub (verified by SHA-256) and invokes
HelixSR's own unmodified setup/helixsr_setup.py after explicit user consent.
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

DEFAULT_KYTY_REPO = 'dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-'
DEFAULT_HELIX_REPO = 'lonewolf0622/HelixSR'
DEFAULT_GITHUB_API = 'https://api.github.com'

# Official tool archives used by HelixSR 3.x setup (same URLs and SHA-256 checksums as helixsr-setup.sh).
HELIX_PORTABLE_PY_URL = (
    'https://github.com/astral-sh/python-build-standalone/releases/download/20261003/'
    'cpython-3.12.15%2B20261003-x86_64-unknown-linux-gnu-install_only.tar.gz'
)
HELIX_PORTABLE_PY_SHA256 = 'f937814031eab4698ca6d07ec606ede1825768f3f3e99af76d9db3900bee03c5'
HELIX_DXC_WIN_URL = (
    'https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.9.2607/dxc_2026_07_29.zip'
)
HELIX_DXC_WIN_SHA256 = 'a1dfb116ba3eeae6a1582291b53a8e7bf65ad760676bd3194685c8f7367cd241'

HELIX_EMBED_MAGIC = b'HXSRNET1'
HELIX_PAK_MAGIC = b'HXSRKPAK'

USER_AGENT = 'KytyPS5-Native-BC250-Updater/0.1.2'


class UpdaterError(RuntimeError):
    """Actionable updater error surfaced cleanly to both GUI and CLI."""


class Emitter:
    def __init__(self, json_mode: bool = False):
        self.json_mode = json_mode

    def _emit(self, payload: dict[str, Any]) -> None:
        if self.json_mode:
            print(json.dumps(payload, ensure_ascii=False), flush=True)

    def stage(self, stage: str, message: str) -> None:
        if self.json_mode:
            self._emit({'event': 'stage', 'stage': stage, 'message': message})
        else:
            print(f'[{stage}] {message}', flush=True)

    def progress(
        self,
        stage: str,
        percent: float,
        message: str,
        downloaded: int | None = None,
        total: int | None = None,
    ) -> None:
        pct = max(0.0, min(100.0, float(percent)))
        if self.json_mode:
            ev: dict[str, Any] = {
                'event': 'progress',
                'stage': stage,
                'percent': round(pct, 1),
                'message': message,
            }
            if downloaded is not None:
                ev['downloaded'] = downloaded
            if total is not None:
                ev['total'] = total
            self._emit(ev)
        else:
            print(f'[{stage}] {pct:5.1f}%  {message}', flush=True)

    def log(self, line: str) -> None:
        if self.json_mode:
            self._emit({'event': 'log', 'line': line})
        else:
            print(line, flush=True)

    def result(self, ok: bool, data: dict[str, Any] | None = None, error: str | None = None) -> None:
        if self.json_mode:
            ev: dict[str, Any] = {'event': 'result', 'ok': ok}
            if data is not None:
                ev['data'] = data
            if error is not None:
                ev['error'] = error
            self._emit(ev)
        elif not ok and error:
            print(f'Error: {error}', file=sys.stderr, flush=True)


# ---- Environment and paths ----------------------------------------------------------------------------------------

def bundle_root() -> Path:
    env = os.environ.get('KYTYPS5_BUNDLE_ROOT')
    if env:
        return Path(env)
    return Path(__file__).resolve().parent


def data_root() -> Path:
    env = os.environ.get('KYTYPS5_DATA_ROOT')
    if env:
        return Path(env)
    xdg = os.environ.get('XDG_DATA_HOME') or str(Path.home() / '.local/share')
    return Path(xdg) / 'KytyPS5-Beta'


def cache_root() -> Path:
    env = os.environ.get('KYTYPS5_CACHE_ROOT')
    if env:
        return Path(env)
    xdg = os.environ.get('XDG_CACHE_HOME') or str(Path.home() / '.cache')
    return Path(xdg) / 'KytyPS5-Beta'


def state_root() -> Path:
    env = os.environ.get('KYTYPS5_STATE_ROOT')
    if env:
        return Path(env)
    xdg = os.environ.get('XDG_STATE_HOME') or str(Path.home() / '.local/state')
    return Path(xdg) / 'KytyPS5-Beta'


def helix_shared_data() -> Path:
    xdg = os.environ.get('XDG_DATA_HOME') or str(Path.home() / '.local/share')
    return Path(xdg) / 'HelixSR'


def kyty_repo() -> str:
    return (os.environ.get('KYTYPS5_UPDATE_REPO') or DEFAULT_KYTY_REPO).strip()


def helix_repo() -> str:
    return (os.environ.get('KYTYPS5_HELIX_REPO') or DEFAULT_HELIX_REPO).strip()


def github_api_base() -> str:
    return (os.environ.get('KYTYPS5_UPDATE_API_BASE') or DEFAULT_GITHUB_API).rstrip('/')


def current_kyty_version() -> str:
    override = os.environ.get('KYTYPS5_CURRENT_VERSION')
    if override:
        return override.strip()
    for candidate in (bundle_root() / 'VERSION', Path(__file__).resolve().parents[2] / 'VERSION'):
        if candidate.is_file():
            text = candidate.read_text(encoding='utf-8').strip()
            if text:
                return text
    # Fallback when running from an unpacked git tree (check stage script / manifest if present)
    manifest = bundle_root() / 'BUILD-MANIFEST.json'
    if manifest.is_file():
        try:
            ver = str(json.loads(manifest.read_text(encoding='utf-8')).get('version', '')).strip()
            if ver:
                return ver
        except (OSError, ValueError):
            pass
    return '0.1.1'


def write_json_atomic(path: Path, doc: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.kytyps5-tmp')
    tmp.write_text(json.dumps(doc, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    os.replace(tmp, path)


# ---- Version parsing & comparison ---------------------------------------------------------------------------------

_SEMVER_RE = re.compile(
    r'^[vV]?(\d+)\.(\d+)(?:\.(\d+))?(?:[-._]?(alpha|beta|rc|pre|dev)(\d*))?$',
    re.IGNORECASE,
)
_PRE_RANK = {'dev': 0, 'alpha': 1, 'beta': 2, 'pre': 3, 'rc': 4}


def parse_version(raw: str | None) -> tuple[int, int, int, int, int, int, int]:
    """Return a sortable tuple comparing semver releases cleanly above legacy date-based beta tags.

    Format: (is_semver, major, minor, patch, is_stable, pre_kind_rank, pre_num)
    Legacy date tags such as '2026.12.03-beta12' have major >= 2000, so they are sorted
    with is_semver=0 below modern semver releases like 'v0.1.0', 'v0.1.1', 'v0.2.0'.
    """
    if not raw:
        return (0, 0, 0, 0, 0, -1, 0)
    s = raw.strip()
    m = _SEMVER_RE.match(s)
    if not m:
        nums = [int(x) for x in re.findall(r'\d+', s)[:3]]
        while len(nums) < 3:
            nums.append(0)
        is_semver = 0 if nums[0] >= 1000 else 1
        return (is_semver, nums[0], nums[1], nums[2], 0, -1, 0)
    major = int(m.group(1))
    minor = int(m.group(2))
    patch = int(m.group(3) or 0)
    pre_kind = (m.group(4) or '').lower()
    pre_num = int(m.group(5) or 0) if m.group(5) else 0
    is_semver = 0 if major >= 1000 else 1
    is_stable = 0 if pre_kind else 1
    pre_rank = _PRE_RANK.get(pre_kind, 5 if is_stable else 0)
    return (is_semver, major, minor, patch, is_stable, pre_rank, pre_num)


def normalize_version_label(raw: str | None) -> str:
    if not raw:
        return ''
    s = raw.strip()
    if s.startswith(('v', 'V')) and len(s) > 1 and s[1].isdigit():
        return s[1:]
    return s


def is_newer_version(candidate: str, current: str) -> bool:
    if not candidate:
        return False
    if not current:
        return True
    return parse_version(candidate) > parse_version(current)


# ---- HTTP & checksum helpers --------------------------------------------------------------------------------------

def _http_headers(accept: str = 'application/vnd.github+json') -> dict[str, str]:
    headers = {
        'User-Agent': USER_AGENT,
        'Accept': accept,
    }
    token = os.environ.get('GITHUB_TOKEN') or os.environ.get('GH_TOKEN')
    if token:
        headers['Authorization'] = f'Bearer {token.strip()}'
    return headers


def http_get_json(url: str, timeout: int = 20) -> Any:
    req = urllib.request.Request(url, headers=_http_headers())
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode('utf-8'))
    except urllib.error.HTTPError as exc:
        detail = ''
        try:
            body = exc.read().decode('utf-8', errors='replace')
            msg = json.loads(body).get('message')
            if msg:
                detail = f': {msg}'
        except Exception:
            pass
        if exc.code == 403 and 'rate limit' in detail.lower():
            raise UpdaterError('GitHub API rate limit reached. Wait a few minutes and try again.') from exc
        raise UpdaterError(f'HTTP {exc.code} from {url}{detail}') from exc
    except urllib.error.URLError as exc:
        raise UpdaterError(f'Network error contacting {url}: {exc.reason}') from exc
    except (TimeoutError, OSError, ValueError) as exc:
        raise UpdaterError(f'Failed to fetch {url}: {exc}') from exc


def http_get_text(url: str, timeout: int = 20) -> str:
    req = urllib.request.Request(url, headers=_http_headers(accept='text/plain, */*'))
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.read().decode('utf-8', errors='replace')
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        raise UpdaterError(f'Failed to download {url}: {exc}') from exc


def parse_sha256sums(text: str) -> dict[str, str]:
    sums: dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        m = re.match(r'^([0-9a-fA-F]{64})\s+\*?(.+)$', line)
        if m:
            digest = m.group(1).lower()
            name = Path(m.group(2).strip()).name
            sums[name] = digest
    return sums


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().lower()


def download_file(
    url: str,
    dest: Path,
    expected_sha256: str | None,
    emit: Emitter,
    stage: str,
    label: str,
    timeout: int = 120,
) -> str:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_name(dest.name + f'.part.{os.getpid()}')
    req = urllib.request.Request(url, headers=_http_headers(accept='application/octet-stream, */*'))
    h = hashlib.sha256()
    last_report = 0.0
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp, tmp.open('wb') as out:
            total = int(resp.headers.get('Content-Length') or 0)
            downloaded = 0
            emit.progress(stage, 0.0, f'Downloading {label}…', downloaded=0, total=total)
            while True:
                chunk = resp.read(256 * 1024)
                if not chunk:
                    break
                out.write(chunk)
                h.update(chunk)
                downloaded += len(chunk)
                now = time.monotonic()
                if now - last_report >= 0.25 or (total and downloaded >= total):
                    pct = (100.0 * downloaded / total) if total > 0 else 0.0
                    dl_mb = downloaded / (1024 * 1024)
                    if total > 0:
                        tot_mb = total / (1024 * 1024)
                        msg = f'{label}  ({dl_mb:.1f} / {tot_mb:.1f} MiB)'
                    else:
                        msg = f'{label}  ({dl_mb:.1f} MiB)'
                    emit.progress(stage, pct, msg, downloaded=downloaded, total=total)
                    last_report = now
        actual = h.hexdigest().lower()
        if expected_sha256:
            want = expected_sha256.lower().removeprefix('sha256:')
            emit.stage('verifying', f'Verifying SHA-256 of {label}…')
            if actual != want:
                tmp.unlink(missing_ok=True)
                raise UpdaterError(
                    f'SHA-256 verification failed for {label}: expected {want[:16]}…, got {actual[:16]}…'
                )
        os.replace(tmp, dest)
        return actual
    except UpdaterError:
        tmp.unlink(missing_ok=True)
        raise
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        tmp.unlink(missing_ok=True)
        raise UpdaterError(f'Download failed for {label}: {exc}') from exc


# ---- HelixSR DLL & Proton inspection ------------------------------------------------------------------------------

def inspect_helix_dlss_dll(dll_path: Path) -> dict[str, Any]:
    """Inspect a locally built HelixSR helixsr.dll for HXSRNET1 footer and HXSRKPAK/hx_vk_pak."""
    info: dict[str, Any] = {
        'installed': False,
        'path': str(dll_path),
        'size': 0,
        'valid_network': False,
        'shaders': 0,
        'vulkan': False,
        'mtime': None,
    }
    if not dll_path.is_file():
        return info
    try:
        st = dll_path.stat()
        info['size'] = st.st_size
        info['mtime'] = int(st.st_mtime)
        if st.st_size < 64:
            return info
        with dll_path.open('rb') as f:
            if f.read(2) != b'MZ':
                return info
            f.seek(-32, os.SEEK_END)
            footer = f.read(32)
            if len(footer) != 32 or footer[:8] != HELIX_EMBED_MAGIC:
                return info
            nw, np_, fmt_ver = struct.unpack('<QQQ', footer[8:])
            if fmt_ver != 1 or nw <= 0 or np_ <= 16 or nw + np_ > st.st_size - 32:
                return info
            pak_offset = st.st_size - 32 - np_
            f.seek(pak_offset, os.SEEK_SET)
            pak_hdr = f.read(16)
            if len(pak_hdr) != 16 or pak_hdr[:8] != HELIX_PAK_MAGIC:
                return info
            _pak_ver, count = struct.unpack('<II', pak_hdr[8:])
            if count == 0 or count > 100000:
                return info
            has_vk = False
            table = f.read(count * 40)
            for idx in range(min(count, len(table) // 40)):
                raw_name = table[idx * 40: idx * 40 + 32]
                name = raw_name.split(b'\0', 1)[0]
                if name == b'hx_vk_pak':
                    has_vk = True
                    break
            info['installed'] = True
            info['valid_network'] = True
            info['shaders'] = count
            info['vulkan'] = has_vk
            return info
    except OSError:
        return info


def probe_wine_version(proton_files_dir: Path) -> str | None:
    wine = proton_files_dir / 'bin/wine'
    if not wine.is_file() or not os.access(wine, os.X_OK):
        return None
    try:
        r = subprocess.run(
            [str(wine), '--version'],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if r.returncode == 0:
            return r.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def discover_proton_candidates() -> list[dict[str, Any]]:
    home = Path.home()
    roots = [
        home / '.local/share/Steam/compatibilitytools.d',
        home / '.steam/steam/compatibilitytools.d',
        home / '.steam/root/compatibilitytools.d',
        home / '.local/share/Steam/steamapps/common',
        home / '.steam/steam/steamapps/common',
        home / '.var/app/com.valvesoftware.Steam/.local/share/Steam/compatibilitytools.d',
        home / '.var/app/com.valvesoftware.Steam/.local/share/Steam/steamapps/common',
    ]
    seen: set[Path] = set()
    results: list[dict[str, Any]] = []
    for root in roots:
        if not root.is_dir():
            continue
        try:
            entries = sorted(root.iterdir(), key=lambda p: p.name.lower())
        except OSError:
            continue
        for entry in entries:
            if not entry.is_dir():
                continue
            files_dir = entry / 'files'
            if not (files_dir / 'bin/wine').is_file():
                continue
            try:
                resolved = files_dir.resolve()
            except OSError:
                continue
            if resolved in seen:
                continue
            seen.add(resolved)
            version = probe_wine_version(resolved)
            if not version:
                continue
            results.append({
                'name': entry.name,
                'path': str(resolved),
                'version': version,
                'compatible': version.startswith('wine-11.'),
            })
    results.sort(key=lambda c: (not c['compatible'], c['name'].lower()))
    return results


def active_proton_info() -> dict[str, Any]:
    up = data_root() / 'upscalers'
    env_proton = os.environ.get('KYTY_HLX_PROTON')
    candidates_paths = [Path(env_proton)] if env_proton else []
    candidates_paths.append(up / 'proton')
    for p in candidates_paths:
        if (p / 'bin/wine').is_file():
            try:
                resolved = p.resolve()
            except OSError:
                resolved = p
            ver = probe_wine_version(resolved)
            if ver:
                return {
                    'registered': ver.startswith('wine-11.'),
                    'path': str(resolved),
                    'version': ver,
                }
    return {'registered': False, 'path': None, 'version': None}


def has_python_numpy(python_exe: Path | str) -> bool:
    try:
        r = subprocess.run(
            [str(python_exe), '-c', 'import numpy, sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)'],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        return r.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def find_python_with_numpy() -> str | None:
    hdata = helix_shared_data()
    for cand in (hdata / 'python/bin/python3', Path('/usr/bin/python3')):
        if cand.is_file() and os.access(cand, os.X_OK) and has_python_numpy(cand):
            return str(cand)
    which_py = shutil.which('python3')
    if which_py and has_python_numpy(which_py):
        return which_py
    return None


def find_local_helix_desktop_releases() -> list[dict[str, Any]]:
    xdg = os.environ.get('XDG_DATA_HOME') or str(Path.home() / '.local/share')
    base = Path(xdg) / 'HelixSR-Desktop/releases'
    found: list[dict[str, Any]] = []
    if not base.is_dir():
        return found
    try:
        for tag_dir in sorted(base.iterdir(), reverse=True):
            if not tag_dir.is_dir():
                continue
            for rel_dir in sorted(tag_dir.iterdir()):
                if not rel_dir.is_dir():
                    continue
                dll = rel_dir / 'HelixSR/helixsr.dll'
                fsr = rel_dir / 'HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll'
                if dll.is_file() or fsr.is_file():
                    dlss_info = inspect_helix_dlss_dll(dll)
                    found.append({
                        'tag': tag_dir.name,
                        'path': str(rel_dir),
                        'has_fsr4': fsr.is_file(),
                        'has_dlss': dlss_info['valid_network'],
                        'dlss_vulkan': dlss_info['vulkan'],
                    })
    except OSError:
        pass
    return found


def load_helix_state() -> dict[str, Any]:
    path = data_root() / 'upscalers/helixsr-state.json'
    if not path.is_file():
        return {}
    try:
        obj = json.loads(path.read_text(encoding='utf-8'))
        return obj if isinstance(obj, dict) else {}
    except (OSError, ValueError):
        return {}


def save_helix_state(state: dict[str, Any]) -> None:
    write_json_atomic(data_root() / 'upscalers/helixsr-state.json', state)


def appimage_status() -> dict[str, Any]:
    raw = os.environ.get('APPIMAGE') or ''
    if not raw:
        return {
            'mode': 'directory',
            'appimage_path': None,
            'appimage_target': None,
            'writable': False,
            'rollback_available': False,
            'rollback_version': None,
        }
    p = Path(raw)
    is_link = p.is_symlink()
    try:
        resolved = p.resolve()
    except OSError:
        resolved = p
    parent = p.parent
    writable = parent.is_dir() and os.access(parent, os.W_OK)
    if is_link:
        writable = writable and resolved.parent.is_dir() and os.access(resolved.parent, os.W_OK)

    rollback_available = False
    rollback_version: str | None = None
    if is_link:
        meta_path = p.with_name(p.name + '.rollback.json')
        if meta_path.is_file():
            try:
                meta = json.loads(meta_path.read_text(encoding='utf-8'))
                prev_target = Path(meta.get('previous_target', ''))
                if prev_target.is_file() and prev_target.resolve() != resolved:
                    rollback_available = True
                    rollback_version = meta.get('previous_version')
            except (OSError, ValueError):
                pass
    else:
        prev_file = p.with_name(p.name + '.previous')
        if prev_file.is_file():
            rollback_available = True
            meta_path = p.with_name(p.name + '.previous.meta.json')
            if meta_path.is_file():
                try:
                    rollback_version = json.loads(meta_path.read_text(encoding='utf-8')).get('previous_version')
                except (OSError, ValueError):
                    pass

    return {
        'mode': 'appimage_symlink' if is_link else 'appimage',
        'appimage_path': str(p),
        'appimage_target': str(resolved),
        'writable': writable,
        'rollback_available': rollback_available,
        'rollback_version': rollback_version,
    }


def inspect_qssr_prx(prx_path: Path) -> dict[str, Any]:
    """Inspect a user-supplied libScePsmlMfsr2b.prx (never bundled)."""
    info: dict[str, Any] = {
        'installed': False,
        'path': str(prx_path),
        'size': 0,
        'sha256': None,
        'default_weight_set': None,
        'source_game': None,
    }
    if not prx_path.is_file():
        return info
    try:
        st = prx_path.stat()
        info['size'] = st.st_size
        if st.st_size < 64:
            return info
        raw = prx_path.read_bytes()
        if raw[:4] != b'\x54\x14\xf5\xee':
            return info
        if b'libScePsmlMfsr2b' not in raw or b'sce::Psml::Mfsr2b::dispatch: ' not in raw:
            return info
        info['installed'] = True
        info['sha256'] = hashlib.sha256(raw).hexdigest()
        for cand in (b'r44_eoie_3d_2p_171', b'r44_eoie_02'):
            if cand in raw:
                info['default_weight_set'] = cand.decode('ascii')
                break
        manifest_path = prx_path.with_name('qssr.json')
        if manifest_path.is_file():
            try:
                m = json.loads(manifest_path.read_text(encoding='utf-8'))
                if isinstance(m, dict):
                    if m.get('default_weight_set'):
                        info['default_weight_set'] = str(m['default_weight_set'])
                    game = m.get('game')
                    if isinstance(game, dict) and game.get('title_name'):
                        tid = game.get('title_id') or ''
                        info['source_game'] = f"{game['title_name']} ({tid})" if tid else str(game['title_name'])
            except (OSError, ValueError):
                pass
        return info
    except OSError:
        return info


def import_qssr(source: Path, emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        src = source.expanduser().resolve()
        if not src.exists():
            raise UpdaterError(f'QSSR source not found: {src}')
        extractor = bundle_root() / 'tools/qssr/extract-qssr.py'
        if not extractor.is_file():
            extractor = Path(__file__).resolve().parents[2] / 'tools/qssr/extract-qssr.py'
        if not extractor.is_file():
            raise UpdaterError('QSSR extractor script (tools/qssr/extract-qssr.py) was not found in this package.')
        dest_dir = data_root() / 'qssr'
        emit.stage('installing', f'Verifying and installing QSSR PRX from {src.name}…')
        proc = subprocess.run(
            [sys.executable, '-I', str(extractor), str(src), '--out', str(dest_dir)],
            capture_output=True,
            text=True,
            check=False,
        )
        for line in (proc.stdout or '').splitlines():
            if line.strip():
                emit.log(line)
        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout or '').strip()
            raise UpdaterError(err or f'QSSR import failed (exit {proc.returncode}).')
        info = inspect_qssr_prx(dest_dir / 'libScePsmlMfsr2b.prx')
        if not info['installed']:
            raise UpdaterError('Imported file failed libScePsmlMfsr2b.prx verification.')
        emit.stage('done', f"QSSR (libScePsmlMfsr2b.prx) installed to {info['path']}.")
        return {'imported': True, 'qssr': info}
    finally:
        lock.close()


def remove_qssr(emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        qssr_dir = data_root() / 'qssr'
        prx = qssr_dir / 'libScePsmlMfsr2b.prx'
        manifest = qssr_dir / 'qssr.json'
        removed = False
        for p in (prx, manifest):
            if p.is_file():
                p.unlink()
                removed = True
        emit.stage('done', 'Removed user-supplied QSSR PRX.' if removed else 'No QSSR PRX was installed.')
        return {'removed': removed, 'qssr': inspect_qssr_prx(prx)}
    finally:
        lock.close()


def build_status() -> dict[str, Any]:
    up = data_root() / 'upscalers'
    fsr_dx12 = up / 'dlls/hlx/amd_fidelityfx_upscaler_dx12.dll'
    fsr_vk = up / 'dlls/hlx/amd_fidelityfx_upscaler_vk.dll'
    dlss_dll = up / 'dlls/hlx-dlss/helixsr.dll'
    dlss_prev = up / 'dlls/hlx-dlss/helixsr.dll.previous'
    dlss_info = inspect_helix_dlss_dll(dlss_dll)
    hstate = load_helix_state()
    fsr4_installed = fsr_dx12.is_file() and fsr_vk.is_file()

    installed_helix_ver = hstate.get('version')
    if not installed_helix_ver and (fsr4_installed or dlss_info['installed']):
        # Detect legacy 3.4.1 installs made before helixsr-state.json existed.
        src_md = up / 'HelixSR-SOURCE.md'
        if src_md.is_file() and '2.3.1' in src_md.read_text(encoding='utf-8', errors='replace'):
            installed_helix_ver = '3.4.1'
        else:
            installed_helix_ver = 'unknown'

    hdata = helix_shared_data()
    xdg_cache = Path(os.environ.get('XDG_CACHE_HOME') or str(Path.home() / '.cache'))
    dxc_win = hdata / 'dxc-win/bin/x64/dxc.exe'
    dxc_vk = xdg_cache / 'helixsr-setup/dxc2609-linux/bin/dxc'
    cache_net = hdata / 'build-cache/network'
    cache_present = cache_net.is_dir() and any(cache_net.iterdir())

    proton = active_proton_info()
    proton['candidates'] = discover_proton_candidates()

    kyty_st = appimage_status()
    kyty_st['version'] = current_kyty_version()
    kyty_st['repo'] = kyty_repo()
    kyty_st['bundle_root'] = str(bundle_root())

    cached_check = None
    check_file = state_root() / 'update-check.json'
    if check_file.is_file():
        try:
            cached_check = json.loads(check_file.read_text(encoding='utf-8'))
        except (OSError, ValueError):
            pass

    return {
        'kyty': kyty_st,
        'helix': {
            'repo': helix_repo(),
            'installed_version': installed_helix_ver,
            'fsr4_installed': fsr4_installed,
            'fsr4_dx12_size': fsr_dx12.stat().st_size if fsr_dx12.is_file() else 0,
            'fsr4_vk_size': fsr_vk.stat().st_size if fsr_vk.is_file() else 0,
            'dlss_installed': dlss_info['installed'],
            'dlss_size': dlss_info['size'],
            'dlss_shaders': dlss_info['shaders'],
            'dlss_vulkan': dlss_info['vulkan'],
            'dlss_version': hstate.get('dlss_version') or (installed_helix_ver if dlss_info['installed'] else None),
            'dlss_rollback_available': dlss_prev.is_file(),
            'build_cache_present': cache_present,
            'state': hstate,
        },
        'proton': proton,
        'helix_tools': {
            'python_numpy': find_python_with_numpy(),
            'dxc_win': str(dxc_win) if dxc_win.is_file() else None,
            'dxc_vk': str(dxc_vk) if dxc_vk.is_file() else None,
            'local_releases': find_local_helix_desktop_releases(),
        },
        'qssr': inspect_qssr_prx(data_root() / 'qssr/libScePsmlMfsr2b.prx'),
        'last_check': cached_check,
    }


# ---- GitHub release discovery -------------------------------------------------------------------------------------

def _extract_asset_sha256(release: dict[str, Any], asset: dict[str, Any]) -> str | None:
    digest = asset.get('digest')
    if isinstance(digest, str) and digest.lower().startswith('sha256:'):
        cand = digest.split(':', 1)[1].strip().lower()
        if len(cand) == 64:
            return cand
    # Fallback: fetch SHA256SUMS / SHA256SUMS.txt asset from the same release
    for a in release.get('assets') or []:
        name = str(a.get('name', ''))
        if name.upper() in ('SHA256SUMS', 'SHA256SUMS.TXT'):
            url = a.get('browser_download_url')
            if url:
                try:
                    sums = parse_sha256sums(http_get_text(url, timeout=15))
                    hit = sums.get(asset.get('name', ''))
                    if hit:
                        return hit
                except UpdaterError:
                    pass
    return None


def _pick_best_release(
    releases: list[dict[str, Any]],
    asset_predicate,
    include_prereleases: bool = False,
    exact_tag: str | None = None,
) -> tuple[dict[str, Any], dict[str, Any]] | None:
    eligible: list[tuple[tuple, str, dict[str, Any], dict[str, Any]]] = []
    for rel in releases:
        if not isinstance(rel, dict) or rel.get('draft'):
            continue
        tag = str(rel.get('tag_name') or '')
        if exact_tag:
            if tag != exact_tag and normalize_version_label(tag) != normalize_version_label(exact_tag):
                continue
        elif rel.get('prerelease') and not include_prereleases:
            continue
        chosen = None
        for asset in rel.get('assets') or []:
            if asset_predicate(str(asset.get('name') or '')):
                chosen = asset
                break
        if chosen is None:
            continue
        eligible.append((parse_version(tag), str(rel.get('published_at') or ''), rel, chosen))
    if not eligible:
        return None
    eligible.sort(key=lambda item: (item[0], item[1]), reverse=True)
    _, _, rel, asset = eligible[0]
    return rel, asset


def _is_kyty_appimage(name: str) -> bool:
    low = name.lower()
    return low.endswith('.appimage') and 'x86_64' in low and 'kyty' in low


def _is_helix_zip(name: str) -> bool:
    return bool(re.fullmatch(r'HelixSR-[0-9]+(?:\.[0-9]+)+(?:-[A-Za-z0-9._]+)?\.zip', name))


def _summarize_notes(body: str, max_chars: int = 1800) -> str:
    text = (body or '').strip()
    if len(text) <= max_chars:
        return text
    return text[: max_chars - 1].rstrip() + '…'


def check_updates(include_prereleases: bool = False, emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    status = build_status()
    api = github_api_base()
    result: dict[str, Any] = {
        'checked_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        'include_prereleases': include_prereleases,
        'kyty': None,
        'helix': None,
        'errors': [],
    }

    # 1. KytyPS5 Native BC-250 releases
    emit.stage('checking', f'Checking KytyPS5 releases ({kyty_repo()})…')
    try:
        kyty_releases = http_get_json(f'{api}/repos/{kyty_repo()}/releases?per_page=15')
        if not isinstance(kyty_releases, list):
            raise UpdaterError('Unexpected response from KytyPS5 GitHub releases API.')
        picked = _pick_best_release(kyty_releases, _is_kyty_appimage, include_prereleases=include_prereleases)
        if picked is None:
            result['kyty'] = {
                'current_version': status['kyty']['version'],
                'latest_version': None,
                'update_available': False,
                'error': 'No matching x86_64 AppImage release found.',
            }
        else:
            rel, asset = picked
            tag = str(rel.get('tag_name') or '')
            latest_ver = normalize_version_label(tag)
            current_ver = status['kyty']['version']
            sha = _extract_asset_sha256(rel, asset)
            result['kyty'] = {
                'current_version': current_ver,
                'latest_version': latest_ver,
                'tag': tag,
                'name': str(rel.get('name') or tag),
                'prerelease': bool(rel.get('prerelease')),
                'published_at': str(rel.get('published_at') or ''),
                'html_url': str(rel.get('html_url') or ''),
                'notes': _summarize_notes(str(rel.get('body') or '')),
                'update_available': is_newer_version(latest_ver, current_ver),
                'asset_name': str(asset.get('name') or ''),
                'asset_url': str(asset.get('browser_download_url') or ''),
                'asset_size': int(asset.get('size') or 0),
                'asset_sha256': sha,
            }
    except UpdaterError as exc:
        result['errors'].append(f'KytyPS5 check failed: {exc}')
        result['kyty'] = {
            'current_version': status['kyty']['version'],
            'latest_version': None,
            'update_available': False,
            'error': str(exc),
        }

    # 2. HelixSR releases
    emit.stage('checking', f'Checking HelixSR releases ({helix_repo()})…')
    try:
        helix_releases = http_get_json(f'{api}/repos/{helix_repo()}/releases?per_page=10')
        if not isinstance(helix_releases, list):
            raise UpdaterError('Unexpected response from HelixSR GitHub releases API.')
        picked = _pick_best_release(helix_releases, _is_helix_zip, include_prereleases=include_prereleases)
        if picked is None:
            result['helix'] = {
                'installed_version': status['helix']['installed_version'],
                'latest_version': None,
                'update_available': False,
                'error': 'No official HelixSR ZIP release found.',
            }
        else:
            rel, asset = picked
            tag = str(rel.get('tag_name') or '')
            latest_ver = normalize_version_label(tag)
            inst_ver = status['helix']['installed_version'] or ''
            fsr4_ok = bool(status['helix']['fsr4_installed'])
            update_avail = (not fsr4_ok) or (inst_ver == 'unknown') or is_newer_version(latest_ver, inst_ver)
            sha = _extract_asset_sha256(rel, asset)
            result['helix'] = {
                'installed_version': inst_ver or None,
                'latest_version': latest_ver,
                'tag': tag,
                'name': str(rel.get('name') or tag),
                'prerelease': bool(rel.get('prerelease')),
                'published_at': str(rel.get('published_at') or ''),
                'html_url': str(rel.get('html_url') or ''),
                'notes': _summarize_notes(str(rel.get('body') or '')),
                'update_available': update_avail,
                'dlss_update_available': (
                    not status['helix']['dlss_installed']
                    or not status['helix']['dlss_vulkan']
                    or is_newer_version(latest_ver, status['helix'].get('dlss_version') or '')
                ),
                'asset_name': str(asset.get('name') or ''),
                'asset_url': str(asset.get('browser_download_url') or ''),
                'asset_size': int(asset.get('size') or 0),
                'asset_sha256': sha,
            }
    except UpdaterError as exc:
        result['errors'].append(f'HelixSR check failed: {exc}')
        result['helix'] = {
            'installed_version': status['helix']['installed_version'],
            'latest_version': None,
            'update_available': False,
            'error': str(exc),
        }

    try:
        write_json_atomic(state_root() / 'update-check.json', result)
    except OSError:
        pass
    return result


# ---- KytyPS5 self-update & rollback -------------------------------------------------------------------------------

def _updater_lock():
    lock_path = state_root() / '.updater.lock'
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    f = lock_path.open('a')
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError as exc:
        f.close()
        raise UpdaterError('Another update operation is already in progress.') from exc
    return f


def update_kyty(
    include_prereleases: bool = False,
    exact_tag: str | None = None,
    dest_dir: Path | None = None,
    force: bool = False,
    emit: Emitter | None = None,
) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        emit.stage('checking', 'Fetching latest KytyPS5 release metadata…')
        releases = http_get_json(f'{github_api_base()}/repos/{kyty_repo()}/releases?per_page=15')
        if not isinstance(releases, list):
            raise UpdaterError('Unexpected response from GitHub releases API.')
        picked = _pick_best_release(
            releases, _is_kyty_appimage, include_prereleases=include_prereleases, exact_tag=exact_tag
        )
        if picked is None:
            raise UpdaterError('No matching KytyPS5 x86_64 AppImage release found.')
        rel, asset = picked
        tag = str(rel.get('tag_name') or '')
        latest_ver = normalize_version_label(tag)
        current_ver = current_kyty_version()
        if not force and not is_newer_version(latest_ver, current_ver):
            emit.stage('done', f'KytyPS5 {current_ver} is already up to date.')
            return {
                'updated': False,
                'already_current': True,
                'current_version': current_ver,
                'latest_version': latest_ver,
            }
        asset_name = str(asset.get('name') or f'KytyPS5-Native-BC-250-{latest_ver}-x86_64.AppImage')
        asset_url = str(asset.get('browser_download_url') or '')
        expected_sha = _extract_asset_sha256(rel, asset)
        if not expected_sha:
            raise UpdaterError(
                f'Release {tag} does not publish a SHA-256 checksum for {asset_name}; refusing unverified install.'
            )

        st = appimage_status()
        mode = st['mode']
        if mode in ('appimage', 'appimage_symlink'):
            appimage_path = Path(st['appimage_path'])
            if not st['writable']:
                raise UpdaterError(f'AppImage directory is not writable: {appimage_path.parent}')
            target_dir = Path(st['appimage_target']).parent if mode == 'appimage_symlink' else appimage_path.parent
            staged = target_dir / f'.kytyps5-update-{latest_ver}-{os.getpid()}.AppImage'
            actual_sha = download_file(asset_url, staged, expected_sha, emit, 'downloading', asset_name)
            with staged.open('rb') as f:
                if f.read(4) != b'\x7fELF':
                    staged.unlink(missing_ok=True)
                    raise UpdaterError(f'Downloaded file {asset_name} is not a valid Linux ELF/AppImage executable.')
            staged.chmod(0o755)

            emit.stage('installing', f'Installing KytyPS5 {latest_ver} atomically…')
            if mode == 'appimage_symlink':
                old_target = Path(st['appimage_target'])
                new_target = target_dir / asset_name
                if new_target.resolve() == old_target.resolve():
                    new_target = target_dir / f'KytyPS5-Native-BC-250-{latest_ver}-x86_64.AppImage'
                os.replace(staged, new_target)
                tmp_link = appimage_path.with_name(f'.{appimage_path.name}.new.{os.getpid()}')
                try:
                    rel_link = os.path.relpath(new_target, appimage_path.parent)
                    tmp_link.symlink_to(rel_link if '/' not in rel_link else str(new_target))
                    os.replace(tmp_link, appimage_path)
                except OSError:
                    tmp_link.unlink(missing_ok=True)
                    raise
                write_json_atomic(
                    appimage_path.with_name(appimage_path.name + '.rollback.json'),
                    {
                        'previous_target': str(old_target),
                        'previous_version': current_ver,
                        'updated_to': latest_ver,
                        'updated_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                    },
                )
                installed_path = str(new_target)
            else:
                backup = appimage_path.with_name(appimage_path.name + '.previous')
                backup_tmp = appimage_path.with_name(f'.{appimage_path.name}.prev.{os.getpid()}')
                try:
                    shutil.copy2(appimage_path, backup_tmp)
                    os.replace(backup_tmp, backup)
                except OSError:
                    backup_tmp.unlink(missing_ok=True)
                    staged.unlink(missing_ok=True)
                    raise
                write_json_atomic(
                    appimage_path.with_name(appimage_path.name + '.previous.meta.json'),
                    {
                        'previous_version': current_ver,
                        'updated_to': latest_ver,
                        'updated_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                    },
                )
                os.replace(staged, appimage_path)
                installed_path = str(appimage_path)

            emit.stage('done', f'KytyPS5 {latest_ver} installed and verified.')
            return {
                'updated': True,
                'mode': mode,
                'previous_version': current_ver,
                'version': latest_ver,
                'sha256': actual_sha,
                'installed_path': installed_path,
                'relaunch_target': str(appimage_path),
            }

        # Directory / unpacked tree mode: download verified AppImage to dest_dir (default ~/Applications)
        out_dir = (dest_dir or (Path.home() / 'Applications')).expanduser()
        out_dir.mkdir(parents=True, exist_ok=True)
        dest_file = out_dir / asset_name
        actual_sha = download_file(asset_url, dest_file, expected_sha, emit, 'downloading', asset_name)
        with dest_file.open('rb') as f:
            if f.read(4) != b'\x7fELF':
                dest_file.unlink(missing_ok=True)
                raise UpdaterError(f'Downloaded file {asset_name} is not a valid Linux ELF/AppImage executable.')
        dest_file.chmod(0o755)
        emit.stage('done', f'Downloaded verified KytyPS5 {latest_ver} AppImage to {dest_file}.')
        return {
            'updated': True,
            'mode': 'directory',
            'previous_version': current_ver,
            'version': latest_ver,
            'sha256': actual_sha,
            'installed_path': str(dest_file),
            'relaunch_target': str(dest_file),
        }
    finally:
        lock.close()


def rollback_kyty(emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        st = appimage_status()
        mode = st['mode']
        if mode not in ('appimage', 'appimage_symlink') or not st['rollback_available']:
            raise UpdaterError('No previous KytyPS5 AppImage backup is available for rollback.')
        appimage_path = Path(st['appimage_path'])
        current_ver = current_kyty_version()
        if mode == 'appimage_symlink':
            meta_path = appimage_path.with_name(appimage_path.name + '.rollback.json')
            meta = json.loads(meta_path.read_text(encoding='utf-8'))
            prev_target = Path(meta['previous_target'])
            if not prev_target.is_file():
                raise UpdaterError(f'Rollback target no longer exists: {prev_target}')
            old_target = Path(st['appimage_target'])
            tmp_link = appimage_path.with_name(f'.{appimage_path.name}.rb.{os.getpid()}')
            rel_link = os.path.relpath(prev_target, appimage_path.parent)
            tmp_link.symlink_to(rel_link if '/' not in rel_link else str(prev_target))
            os.replace(tmp_link, appimage_path)
            write_json_atomic(
                meta_path,
                {
                    'previous_target': str(old_target),
                    'previous_version': current_ver,
                    'updated_to': meta.get('previous_version') or 'previous',
                    'updated_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                },
            )
            target_ver = meta.get('previous_version') or 'previous'
        else:
            backup = appimage_path.with_name(appimage_path.name + '.previous')
            meta_path = appimage_path.with_name(appimage_path.name + '.previous.meta.json')
            target_ver = 'previous'
            if meta_path.is_file():
                try:
                    target_ver = json.loads(meta_path.read_text(encoding='utf-8')).get('previous_version') or 'previous'
                except (OSError, ValueError):
                    pass
            swap_tmp = appimage_path.with_name(f'.{appimage_path.name}.swap.{os.getpid()}')
            shutil.copy2(appimage_path, swap_tmp)
            os.replace(backup, appimage_path)
            os.replace(swap_tmp, backup)
            write_json_atomic(
                meta_path,
                {
                    'previous_version': current_ver,
                    'updated_to': target_ver,
                    'updated_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                },
            )
        emit.stage('done', f'Rolled back KytyPS5 to {target_ver}.')
        return {
            'rolled_back': True,
            'version': target_ver,
            'relaunch_target': str(appimage_path),
        }
    finally:
        lock.close()


# ---- Proton registration ------------------------------------------------------------------------------------------

def register_proton(proton_path: Path, emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    resolved = proton_path.expanduser().resolve()
    if (resolved / 'files/bin/wine').is_file() and not (resolved / 'bin/wine').is_file():
        resolved = (resolved / 'files').resolve()
    ver = probe_wine_version(resolved)
    if not ver:
        raise UpdaterError(f'Could not run Proton Wine at {resolved / "bin/wine"}.')
    if not ver.startswith('wine-11.'):
        raise UpdaterError(f'Proton Wine 11 is required for HelixSR (found {ver!r}).')
    up = data_root() / 'upscalers'
    up.mkdir(parents=True, exist_ok=True)
    link = up / 'proton'
    if link.is_dir() and not link.is_symlink():
        raise UpdaterError(f'Existing non-symlink Proton directory at {link}; remove or move it first.')
    tmp_link = up / f'.proton.new.{os.getpid()}'
    tmp_link.symlink_to(resolved, target_is_directory=True)
    os.replace(tmp_link, link)
    helper = up / 'helper'
    if helper.is_dir():
        for name, engine in (('d3d12.dll', 'vkd3d-proton'), ('d3d12core.dll', 'vkd3d-proton'), ('dxgi.dll', 'dxvk')):
            src = resolved / 'lib/wine' / engine / 'x86_64-windows' / name
            dst = helper / name
            if src.is_file() and (dst.is_symlink() or not dst.exists()):
                tmp_dll = helper / f'.{name}.new.{os.getpid()}'
                tmp_dll.symlink_to(src.resolve())
                os.replace(tmp_dll, dst)
    emit.stage('done', f'Registered {ver} at {resolved}.')
    return {'registered': True, 'path': str(resolved), 'version': ver}


# ---- HelixSR extraction, FSR 4 import, and unmodified HLX DLSS local build ---------------------------------------

def _detect_zip_helix_prefix(zf: zipfile.ZipFile) -> str:
    """Detect the top-level HelixSR-<ver> directory inside an official HelixSR ZIP."""
    roots: set[str] = set()
    for name in zf.namelist():
        norm = name.replace('\\', '/').lstrip('/')
        if '/' in norm:
            roots.add(norm.split('/', 1)[0])
    for root in sorted(roots):
        if (f'{root}/HelixSR/helixsr.dll' in zf.namelist()
                or f'{root}/HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll' in zf.namelist()):
            return root
    raise UpdaterError('Unrecognized HelixSR ZIP layout (missing HelixSR/helixsr.dll and HLX-FSR4/).')


def _infer_helix_version_from_name(name: str) -> str:
    m = re.search(r'HelixSR[-_ ]+v?([0-9]+(?:\.[0-9]+)+(?:-[A-Za-z0-9._]+)?)', name, re.IGNORECASE)
    return m.group(1) if m else ''


def _install_helix_fsr4_from_dir(release_dir: Path, up: Path) -> list[str]:
    members = {
        'HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll': 'dlls/hlx/amd_fidelityfx_upscaler_dx12.dll',
        'helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll': 'dlls/hlx/amd_fidelityfx_upscaler_vk.dll',
        'HLX-FSR4/HLX-FSR4-built.txt': 'dlls/hlx/HLX-FSR4-built.txt',
        'LICENSE': 'HelixSR-LICENSE',
        'SOURCE.md': 'HelixSR-SOURCE.md',
        'THIRD_PARTY_NOTICES.md': 'HelixSR-THIRD_PARTY_NOTICES.md',
    }
    installed: list[str] = []
    with (up / '.install-hlx.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        with tempfile.TemporaryDirectory(dir=up) as tmp:
            staged_pairs: list[tuple[Path, Path]] = []
            for rel_src, rel_dst in members.items():
                src = release_dir / rel_src
                if not src.is_file():
                    if rel_dst.startswith('dlls/hlx/amd_fidelityfx_upscaler_'):
                        raise UpdaterError(f'Official HelixSR archive is missing {rel_src}.')
                    continue
                staged = Path(tmp) / Path(rel_dst).name
                shutil.copy2(src, staged)
                staged_pairs.append((staged, up / rel_dst))
            for staged, dst in staged_pairs:
                dst.parent.mkdir(parents=True, exist_ok=True)
                os.replace(staged, dst)
                installed.append(str(dst.relative_to(up)))
            installed += _install_helix_full_from_dir(release_dir, up, Path(tmp))
    return installed


# HLX FSR 4 Full (KYTY_UPSCALER=hlx_fsr4_full, opt-in): HelixSR's full FSR 4.1.2 network (one D3D12 DLL) and the
# hlx_fsr4.ini (DeepReuse) it reads next to itself, into dlls/hlx-full. Optional: a release without it installs as before
# and Full is not offered. The release's ini goes in only when there is none (a player's edits are kept); its copy is
# kept as hlx_fsr4.ini.release. (Staged under their own names: the FSR 4 DLL above has the same file name.)
HELIX_FULL_DIR = 'helixsr-scaler/OptiScaler/custom/HLX FSR 4 Full/ffx'


def _install_helix_full_from_dir(release_dir: Path, up: Path, tmp: Path) -> list[str]:
    src = release_dir / HELIX_FULL_DIR / 'amd_fidelityfx_upscaler_dx12.dll'
    if not src.is_file():
        return []
    dest_dir = up / 'dlls/hlx-full'
    dest_dir.mkdir(parents=True, exist_ok=True)
    staged = tmp / 'full.amd_fidelityfx_upscaler_dx12.dll'
    shutil.copy2(src, staged)
    os.replace(staged, dest_dir / 'amd_fidelityfx_upscaler_dx12.dll')
    done = ['dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll']
    ini = release_dir / HELIX_FULL_DIR / 'hlx_fsr4.ini'
    if ini.is_file():
        staged_ini = tmp / 'full.hlx_fsr4.ini.release'
        shutil.copy2(ini, staged_ini)
        os.replace(staged_ini, dest_dir / 'hlx_fsr4.ini.release')
        if not (dest_dir / 'hlx_fsr4.ini').exists():
            staged_ini = tmp / 'full.hlx_fsr4.ini'
            shutil.copy2(ini, staged_ini)
            os.replace(staged_ini, dest_dir / 'hlx_fsr4.ini')
            done.append('dlls/hlx-full/hlx_fsr4.ini')
    return done


def _install_helix_dlss_from_dir(release_dir: Path, up: Path, require_vulkan: bool) -> dict[str, Any]:
    dll = release_dir / 'HelixSR/helixsr.dll'
    ini = release_dir / 'HelixSR/helixsr.ini'
    info = inspect_helix_dlss_dll(dll)
    if not info['valid_network'] or info['size'] < 20_000_000:
        raise UpdaterError('HelixSR setup did not produce a valid local HLX DLSS network inside helixsr.dll.')
    if require_vulkan and not info['vulkan']:
        raise UpdaterError('HelixSR setup finished without native Vulkan SPIR-V shaders (hx_vk_pak missing).')
    dest_dir = up / 'dlls/hlx-dlss'
    dest_dir.mkdir(parents=True, exist_ok=True)
    dest_dll = dest_dir / 'helixsr.dll'
    if dest_dll.is_file():
        prev_tmp = dest_dir / f'.helixsr.dll.prev.{os.getpid()}'
        shutil.copy2(dest_dll, prev_tmp)
        os.replace(prev_tmp, dest_dir / 'helixsr.dll.previous')
    staged = dest_dir / f'.helixsr.dll.new.{os.getpid()}'
    shutil.copy2(dll, staged)
    staged.chmod(0o644)
    os.replace(staged, dest_dll)
    if ini.is_file():
        dest_ini = dest_dir / 'helixsr.ini'
        if not dest_ini.is_file():
            shutil.copy2(ini, dest_ini)
            dest_ini.chmod(0o644)
        else:
            shutil.copy2(ini, dest_dir / 'helixsr.ini.default')
    return inspect_helix_dlss_dll(dest_dll)


def _ensure_python_with_numpy(emit: Emitter) -> str:
    existing = find_python_with_numpy()
    if existing:
        emit.log(f'Using Python with numpy: {existing}')
        return existing
    hdata = helix_shared_data()
    hdata.mkdir(parents=True, exist_ok=True)
    py_exe = hdata / 'python/bin/python3'
    if not py_exe.is_file():
        archive = hdata / 'python.tar.gz'
        download_file(
            HELIX_PORTABLE_PY_URL,
            archive,
            HELIX_PORTABLE_PY_SHA256,
            emit,
            'downloading',
            'Portable Python 3.12 (for HelixSR build)',
        )
        emit.stage('extracting', 'Extracting portable Python 3.12…')
        with tarfile.open(archive, 'r:gz') as tf:
            tf.extractall(hdata, filter='data')
        archive.unlink(missing_ok=True)
    emit.stage('building', 'Installing numpy into portable Python…')
    r = subprocess.run(
        [str(py_exe), '-m', 'pip', 'install', '--quiet', '--disable-pip-version-check', 'numpy'],
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode != 0 or not has_python_numpy(py_exe):
        raise UpdaterError(f'Failed to install numpy for HelixSR build: {(r.stderr or r.stdout)[-500:]}')
    return str(py_exe)


def _ensure_windows_dxc(emit: Emitter) -> Path:
    hdata = helix_shared_data()
    dxc_exe = hdata / 'dxc-win/bin/x64/dxc.exe'
    if dxc_exe.is_file():
        return dxc_exe
    hdata.mkdir(parents=True, exist_ok=True)
    archive = hdata / 'dxc-win.zip'
    download_file(
        HELIX_DXC_WIN_URL,
        archive,
        HELIX_DXC_WIN_SHA256,
        emit,
        'downloading',
        'Microsoft DirectX Shader Compiler (DXC)',
    )
    emit.stage('extracting', 'Unpacking Microsoft DXC…')
    dxc_root = hdata / 'dxc-win'
    count = 0
    with zipfile.ZipFile(archive) as zf:
        for member in zf.namelist():
            norm = member.replace('\\', '/')
            if norm.startswith('bin/x64/') and not norm.endswith('/'):
                out = dxc_root / norm
                out.parent.mkdir(parents=True, exist_ok=True)
                out.write_bytes(zf.read(member))
                count += 1
    archive.unlink(missing_ok=True)
    if count == 0 or not dxc_exe.is_file():
        raise UpdaterError('Could not unpack Microsoft DirectX Shader Compiler (dxc.exe).')
    return dxc_exe


_HELIX_BAR_RE = re.compile(r'\[helixsr-setup\]\s+\[[#-]+\]\s+(\d+)%\s+(\d+:\d+)\s+(.*)')


def _run_unmodified_helix_dlss_build(
    release_dir: Path,
    proton_wine: Path,
    vulkan: bool,
    no_cache: bool,
    dlss_dll: Path | None,
    emit: Emitter,
) -> None:
    setup_py = release_dir / 'setup/helixsr_setup.py'
    if not setup_py.is_file():
        raise UpdaterError(f'HelixSR release is missing setup/helixsr_setup.py: {release_dir}')
    # Ensure HelixSR's static helper binary is executable after ZIP extraction.
    synth = release_dir / 'setup/lib/model/launch_synth'
    if synth.is_file():
        synth.chmod(synth.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    py_numpy = _ensure_python_with_numpy(emit)
    dxc_exe = _ensure_windows_dxc(emit)

    with tempfile.TemporaryDirectory(prefix='kyty-helix-dxc-') as work_str:
        work = Path(work_str)
        wineprefix = work / 'wineprefix'
        wrapper = work / 'dxc-wine.sh'
        wrapper.write_text(
            '#!/usr/bin/env bash\n'
            '# DXC through Wine: absolute Linux paths become Z:\\ paths\n'
            'args=()\n'
            'for a in "$@"; do\n'
            '  case "$a" in\n'
            '    /*) args+=("Z:$(printf \'%s\' "$a" | tr / \'\\\\\')") ;;\n'
            '    *)  args+=("$a") ;;\n'
            '  esac\n'
            'done\n'
            f'WINEPREFIX={json.dumps(str(wineprefix))} WINEDEBUG=-all exec {json.dumps(str(proton_wine))} '
            f'{json.dumps(str(dxc_exe))} "${{args[@]}}"\n',
            encoding='utf-8',
        )
        wrapper.chmod(0o755)

        cmd = [
            py_numpy,
            '-u',
            str(setup_py),
            str(release_dir),
            '--dxc',
            str(wrapper),
            '--no-fg',
            '--no-hlx',
        ]
        if vulkan:
            cmd.append('--vulkan')
        if no_cache:
            cmd.append('--no-cache')
        if dlss_dll is not None:
            cmd.extend(['--dlss', str(dlss_dll.expanduser().resolve())])
        else:
            # --yes is only passed after the user explicitly approved the NVIDIA download prompt in the GUI/CLI.
            cmd.append('--yes')

        emit.stage('building', 'Running official HelixSR DLSS network builder (unmodified helixsr_setup.py)…')
        emit.progress('building', 2.0, 'Starting HelixSR network synthesis…')

        env = os.environ.copy()
        env['PYTHONUNBUFFERED'] = '1'
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            env=env,
        )
        tail: list[str] = []
        assert proc.stdout is not None
        for raw_line in proc.stdout:
            line = raw_line.rstrip('\r\n')
            if not line:
                continue
            tail.append(line)
            if len(tail) > 40:
                tail.pop(0)
            emit.log(line)
            m = _HELIX_BAR_RE.search(line)
            if m:
                pct = float(m.group(1))
                elapsed = m.group(2)
                detail = m.group(3).strip()
                emit.progress('building', pct, f'{detail}  ({elapsed})')
            elif 'reusing the earlier build' in line:
                emit.progress('building', 90.0, 'Reusing cached HLX DLSS build…')
            elif 'downloading nvngx_dlss.dll' in line:
                emit.progress('building', 5.0, 'Downloading NVIDIA DLSS 310.7.0 DLL…')
            elif 'Vulkan:' in line and 'shaders' in line:
                emit.progress('building', 96.0, line.replace('[helixsr-setup]', '').strip())
        rc = proc.wait()
        # helixsr_setup.py returns 0 on clean success (3/4/5 are optional FG/HLX/Preset-K sub-warnings)
        if rc not in (0, 3, 4, 5):
            summary = '\n'.join(tail[-12:])
            raise UpdaterError(f'HelixSR DLSS build failed (exit {rc}).\n{summary}')


def update_helix(
    zip_path: Path | None = None,
    exact_tag: str | None = None,
    include_prereleases: bool = False,
    build_dlss: bool = False,
    vulkan: bool = True,
    no_cache: bool = False,
    dlss_dll: Path | None = None,
    consent_nvidia: bool = False,
    emit: Emitter | None = None,
) -> dict[str, Any]:
    emit = emit or Emitter(False)
    if build_dlss and dlss_dll is None and not consent_nvidia:
        raise UpdaterError(
            'Building HLX DLSS from NVIDIA requires explicit user consent (--consent-nvidia) or a local --dlss-dll.'
        )

    proton = active_proton_info()
    if build_dlss and not proton['registered']:
        raise UpdaterError(
            'Proton Wine 11 must be registered before building HLX DLSS. Select a Proton 11 install in Updates & HelixSR first.'
        )

    lock = _updater_lock()
    try:
        up = data_root() / 'upscalers'
        up.mkdir(parents=True, exist_ok=True)
        hcache = cache_root() / 'helixsr'
        hcache.mkdir(parents=True, exist_ok=True)

        version_label = ''
        zip_sha = ''
        local_zip: Path
        if zip_path is not None:
            local_zip = zip_path.expanduser().resolve()
            if not local_zip.is_file():
                raise UpdaterError(f'HelixSR ZIP not found: {local_zip}')
            emit.stage('verifying', f'Hashing {local_zip.name}…')
            zip_sha = sha256_file(local_zip)
            version_label = _infer_helix_version_from_name(local_zip.name)
        else:
            emit.stage('checking', f'Fetching HelixSR release metadata ({helix_repo()})…')
            releases = http_get_json(f'{github_api_base()}/repos/{helix_repo()}/releases?per_page=10')
            if not isinstance(releases, list):
                raise UpdaterError('Unexpected response from HelixSR GitHub releases API.')
            picked = _pick_best_release(
                releases, _is_helix_zip, include_prereleases=include_prereleases, exact_tag=exact_tag
            )
            if picked is None:
                raise UpdaterError('No official HelixSR ZIP release found on GitHub.')
            rel, asset = picked
            tag = str(rel.get('tag_name') or '')
            version_label = normalize_version_label(tag)
            asset_name = str(asset.get('name') or f'HelixSR-{version_label}.zip')
            asset_url = str(asset.get('browser_download_url') or '')
            expected_sha = _extract_asset_sha256(rel, asset)
            if not expected_sha:
                raise UpdaterError(
                    f'HelixSR release {tag} has no verified SHA-256 checksum for {asset_name}; refusing unverified download.'
                )
            cached_zip = hcache / asset_name
            if cached_zip.is_file() and sha256_file(cached_zip) == expected_sha:
                emit.stage('verifying', f'Reusing verified cached {asset_name}.')
                local_zip = cached_zip
                zip_sha = expected_sha
            else:
                zip_sha = download_file(asset_url, cached_zip, expected_sha, emit, 'downloading', asset_name)
                local_zip = cached_zip

        with tempfile.TemporaryDirectory(prefix='kyty-helix-extract-', dir=up) as work_str:
            work = Path(work_str)
            emit.stage('extracting', f'Extracting {local_zip.name}…')
            with zipfile.ZipFile(local_zip) as zf:
                prefix = _detect_zip_helix_prefix(zf)
                if not version_label:
                    version_label = _infer_helix_version_from_name(prefix) or 'unknown'
                # Safe extraction preventing ZipSlip
                for member in zf.infolist():
                    rel_member = member.filename.replace('\\', '/')
                    if rel_member.startswith('/') or '..' in Path(rel_member).parts:
                        raise UpdaterError(f'Unsafe archive member path: {member.filename}')
                zf.extractall(work)
            release_dir = work / prefix

            emit.stage('installing', f'Installing HLX FSR 4 ({version_label}) and official HelixSR notices…')
            fsr4_files = _install_helix_fsr4_from_dir(release_dir, up)

            dlss_result: dict[str, Any] | None = None
            if build_dlss:
                proton_wine = Path(proton['path']) / 'bin/wine'
                _run_unmodified_helix_dlss_build(
                    release_dir=release_dir,
                    proton_wine=proton_wine,
                    vulkan=vulkan,
                    no_cache=no_cache,
                    dlss_dll=dlss_dll,
                    emit=emit,
                )
                emit.stage('installing', 'Verifying and installing built HLX DLSS (Model E) DLL…')
                dlss_result = _install_helix_dlss_from_dir(release_dir, up, require_vulkan=vulkan)

        hstate = load_helix_state()
        now_iso = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
        hstate.update({
            'version': version_label,
            'zip_sha256': zip_sha,
            'fsr4_updated_at': now_iso,
            'fsr4_files': fsr4_files,
        })
        if dlss_result is not None:
            hstate.update({
                'dlss_version': version_label,
                'dlss_built_at': now_iso,
                'dlss_vulkan': dlss_result['vulkan'],
                'dlss_shaders': dlss_result['shaders'],
                'dlss_size': dlss_result['size'],
            })
        save_helix_state(hstate)

        done_msg = (
            f'HelixSR {version_label} FSR 4 + HLX DLSS (Model E'
            + (' · Vulkan + DX12' if dlss_result and dlss_result['vulkan'] else ' · DX12')
            + ') installed.'
            if dlss_result is not None
            else f'HelixSR {version_label} HLX FSR 4 installed.'
        )
        emit.progress('done', 100.0, done_msg)
        emit.stage('done', done_msg)
        return {
            'updated': True,
            'version': version_label,
            'zip_sha256': zip_sha,
            'fsr4_files': fsr4_files,
            'dlss': dlss_result,
        }
    finally:
        lock.close()


def import_helix_dir(release_dir: Path, emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        rel = release_dir.expanduser().resolve()
        if not rel.is_dir():
            raise UpdaterError(f'HelixSR folder does not exist: {rel}')
        up = data_root() / 'upscalers'
        up.mkdir(parents=True, exist_ok=True)
        version_label = _infer_helix_version_from_name(rel.name) or _infer_helix_version_from_name(rel.parent.name) or 'local'
        emit.stage('installing', f'Importing HLX FSR 4 from {rel.name}…')
        fsr4_files = _install_helix_fsr4_from_dir(rel, up)
        dlss_result = None
        dll = rel / 'HelixSR/helixsr.dll'
        if inspect_helix_dlss_dll(dll)['valid_network']:
            emit.stage('installing', 'Importing locally built HLX DLSS (Model E) DLL…')
            dlss_result = _install_helix_dlss_from_dir(rel, up, require_vulkan=False)
        hstate = load_helix_state()
        now_iso = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())
        hstate.update({
            'version': version_label,
            'imported_from': str(rel),
            'fsr4_updated_at': now_iso,
            'fsr4_files': fsr4_files,
        })
        if dlss_result is not None:
            hstate.update({
                'dlss_version': version_label,
                'dlss_built_at': now_iso,
                'dlss_vulkan': dlss_result['vulkan'],
                'dlss_shaders': dlss_result['shaders'],
                'dlss_size': dlss_result['size'],
            })
        save_helix_state(hstate)
        emit.stage('done', f'Imported HelixSR {version_label} from {rel}.')
        return {'imported': True, 'version': version_label, 'fsr4_files': fsr4_files, 'dlss': dlss_result}
    finally:
        lock.close()


def rollback_helix_dlss(emit: Emitter | None = None) -> dict[str, Any]:
    emit = emit or Emitter(False)
    lock = _updater_lock()
    try:
        dest_dir = data_root() / 'upscalers/dlls/hlx-dlss'
        cur = dest_dir / 'helixsr.dll'
        prev = dest_dir / 'helixsr.dll.previous'
        if not prev.is_file():
            raise UpdaterError('No previous HLX DLSS DLL backup is available.')
        info = inspect_helix_dlss_dll(prev)
        if not info['valid_network']:
            raise UpdaterError('Backup HLX DLSS DLL is not valid.')
        if cur.is_file():
            swap = dest_dir / f'.helixsr.swap.{os.getpid()}'
            shutil.copy2(cur, swap)
            os.replace(prev, cur)
            os.replace(swap, prev)
        else:
            os.replace(prev, cur)
        emit.stage('done', 'Restored previous HLX DLSS DLL.')
        return {'rolled_back': True, 'dlss': inspect_helix_dlss_dll(cur)}
    finally:
        lock.close()


# ---- CLI entrypoint -----------------------------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description='KytyPS5 Native BC-250 and HelixSR updater')
    p.add_argument('--json', action='store_true', help='Emit newline-delimited JSON events')
    sub = p.add_subparsers(dest='command', required=True)

    sub.add_parser('status', help='Report local KytyPS5, HelixSR, and Proton status (offline)')

    p_check = sub.add_parser('check', help='Check GitHub for KytyPS5 and HelixSR updates')
    p_check.add_argument('--include-prereleases', action='store_true')

    p_kyty = sub.add_parser('update-kyty', help='Download, verify, and install the latest KytyPS5 AppImage')
    p_kyty.add_argument('--include-prereleases', action='store_true')
    p_kyty.add_argument('--tag', default=None)
    p_kyty.add_argument('--dest-dir', type=Path, default=None)
    p_kyty.add_argument('--force', action='store_true')

    sub.add_parser('rollback-kyty', help='Roll back KytyPS5 AppImage to its previous backup')

    p_proton = sub.add_parser('register-proton', help='Register a Proton 11 installation for HelixSR')
    p_proton.add_argument('--path', type=Path, required=True)

    p_helix = sub.add_parser('update-helix', help='Update HelixSR (HLX FSR 4) and optionally build HLX DLSS locally')
    p_helix.add_argument('--zip', dest='zip_path', type=Path, default=None)
    p_helix.add_argument('--tag', default=None)
    p_helix.add_argument('--include-prereleases', action='store_true')
    p_helix.add_argument('--build-dlss', action='store_true')
    p_helix.add_argument('--no-vulkan', action='store_true')
    p_helix.add_argument('--no-cache', action='store_true')
    p_helix.add_argument('--dlss-dll', type=Path, default=None)
    p_helix.add_argument('--consent-nvidia', action='store_true')

    p_imp = sub.add_parser('import-helix-dir', help='Import an already-extracted/built HelixSR release folder')
    p_imp.add_argument('--dir', dest='release_dir', type=Path, required=True)

    sub.add_parser('rollback-helix-dlss', help='Restore the previous HLX DLSS DLL backup')

    p_qssr = sub.add_parser('import-qssr', help='Import or extract a user-supplied libScePsmlMfsr2b.prx for QSSR')
    p_qssr.add_argument('--source', type=Path, required=True)

    sub.add_parser('remove-qssr', help='Remove the installed user-supplied QSSR PRX')
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    emit = Emitter(json_mode=args.json)
    try:
        if args.command == 'status':
            data = build_status()
            if args.json:
                emit.result(True, data)
            else:
                print(json.dumps(data, indent=2, ensure_ascii=False))
            return 0
        if args.command == 'check':
            data = check_updates(include_prereleases=args.include_prereleases, emit=emit)
            if args.json:
                emit.result(True, data)
            else:
                print(json.dumps(data, indent=2, ensure_ascii=False))
            return 0
        if args.command == 'update-kyty':
            data = update_kyty(
                include_prereleases=args.include_prereleases,
                exact_tag=args.tag,
                dest_dir=args.dest_dir,
                force=args.force,
                emit=emit,
            )
            emit.result(True, data)
            return 0
        if args.command == 'rollback-kyty':
            data = rollback_kyty(emit=emit)
            emit.result(True, data)
            return 0
        if args.command == 'register-proton':
            data = register_proton(args.path, emit=emit)
            emit.result(True, data)
            return 0
        if args.command == 'update-helix':
            data = update_helix(
                zip_path=args.zip_path,
                exact_tag=args.tag,
                include_prereleases=args.include_prereleases,
                build_dlss=args.build_dlss,
                vulkan=not args.no_vulkan,
                no_cache=args.no_cache,
                dlss_dll=args.dlss_dll,
                consent_nvidia=args.consent_nvidia,
                emit=emit,
            )
            emit.result(True, data)
            return 0
        if args.command == 'import-helix-dir':
            data = import_helix_dir(args.release_dir, emit=emit)
            emit.result(True, data)
            return 0
        if args.command == 'rollback-helix-dlss':
            data = rollback_helix_dlss(emit=emit)
            emit.result(True, data)
            return 0
        if args.command == 'import-qssr':
            data = import_qssr(args.source, emit=emit)
            emit.result(True, data)
            return 0
        if args.command == 'remove-qssr':
            data = remove_qssr(emit=emit)
            emit.result(True, data)
            return 0
        raise UpdaterError(f'Unknown command: {args.command}')
    except UpdaterError as exc:
        emit.result(False, error=str(exc))
        return 1
    except KeyboardInterrupt:
        emit.result(False, error='Cancelled by user.')
        return 130


if __name__ == '__main__':
    raise SystemExit(main())
