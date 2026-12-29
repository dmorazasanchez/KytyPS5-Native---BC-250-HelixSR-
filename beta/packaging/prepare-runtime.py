#!/usr/bin/env python3
"""Create only beta-owned writable state; rebind exact-SHA manual profiles on this host."""
import fcntl, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile, time, zipfile
from pathlib import Path

bundle = Path(os.environ['KYTYPS5_BUNDLE_ROOT'])
data = Path(os.environ['KYTYPS5_DATA_ROOT'])

def sync_bundled_directory(source, target):
    """Refresh managed data across AppImage remounts; never overwrite user-owned real directories."""
    stamp=target.parent / ('.' + target.name + '-bundle-version')
    version=(bundle/'VERSION').read_text().strip()
    lock=target.parent / ('.' + target.name + '-bundle.lock')
    with lock.open('a') as f:
        fcntl.flock(f,fcntl.LOCK_EX)
        if target.is_dir() and not target.is_symlink() and not stamp.exists():
            return  # user-owned directory
        tag = version
        if (source / 'hlx_server.exe.so').is_file():
            tag = version + ':' + hashlib.sha256((source / 'hlx_server.exe.so').read_bytes()).hexdigest()[:16]
        if target.is_dir() and not target.is_symlink() and stamp.exists() and stamp.read_text().strip()==tag:
            return
        with tempfile.TemporaryDirectory(dir=target.parent) as temp:
            staged=Path(temp)/target.name
            shutil.copytree(source,staged,symlinks=True)
            if target.is_symlink():target.unlink()
            if target.exists():
                old=Path(temp)/'old'
                target.rename(old)
                try:staged.rename(target)
                except OSError:
                    old.rename(target)
                    raise
            else:staged.rename(target)
        stamp.write_text(tag+'\n')

PATCH_ADDRESS_KEYS = ('source_base', 'relocate_console_immediates', 'restart_only')

def _write_json_atomic(path, doc):
    tmp = path.with_name(path.name + '.kytyps5-tmp')
    tmp.write_text(json.dumps(doc, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    os.replace(tmp, path)

def install_bundled_patch(src, dst):
    """Bring a bundled cheat file into the user's _Patches folder.

    New file: copied. Existing file of the same game and version: the bundle becomes the base, the user's on/off
    choice carries over to entries with the same name (or the same writes), and the user's own entries are kept at the
    end; the previous file is backed up first. A file with other address options (another patch format) is never
    rewritten: the bundle is put next to it as <name>.new for the user to merge."""
    new = json.loads(src.read_text(encoding='utf-8'))
    try:
        with dst.open('x', encoding='utf-8') as target:
            target.write(src.read_text(encoding='utf-8'))
        return
    except FileExistsError:
        pass
    try:
        old = json.loads(dst.read_text(encoding='utf-8-sig'))
        old_mods = old['mods']
        if old.get('id') != new['id'] or old.get('version') != new['version'] or not isinstance(old_mods, list):
            return
    except (OSError, ValueError, KeyError, TypeError):
        return  # unreadable or not a cheat file: the user's, left alone
    if any(old.get(k) != new.get(k) for k in PATCH_ADDRESS_KEYS):
        side = dst.with_name(dst.name + '.new')
        if not side.exists() or side.read_text(encoding='utf-8') != src.read_text(encoding='utf-8'):
            side.write_text(src.read_text(encoding='utf-8'), encoding='utf-8')
        return

    def writes(mod):
        return sorted((str(w.get('offset', '')).upper().removeprefix('0X').lstrip('0'), str(w.get('on', '')).upper())
                      for w in mod.get('memory', []) if isinstance(w, dict))

    by_name = {m.get('name'): m for m in old_mods if isinstance(m, dict)}
    by_writes = {}
    for m in old_mods:
        if isinstance(m, dict):
            by_writes.setdefault(repr(writes(m)), m)
    merged, used = [], set()
    for mod in new['mods']:
        mod = dict(mod)
        prev = by_name.get(mod['name']) or by_writes.get(repr(writes(mod)))
        if prev is not None:
            mod['enabled'] = prev.get('enabled', True) is True
            used.add(id(prev))
        merged.append(mod)
    bundled = {repr(writes(m)) for m in merged}
    for m in old_mods:
        if isinstance(m, dict) and id(m) not in used and repr(writes(m)) not in bundled:
            merged.append(m)  # the user's own entry
    result = dict(new, mods=merged)
    if result == old:
        return
    backup = dst.parent / '.backup'
    backup.mkdir(exist_ok=True)
    stamp = (bundle / 'VERSION').read_text().strip() if (bundle / 'VERSION').is_file() else 'previous'
    target = backup / f'{dst.stem}.before-{stamp}.json'
    if not target.exists():
        shutil.copy2(dst, target)
    _write_json_atomic(dst, result)

def initialize():
    root = data / 'runtime'
    for name in ('_SaveData', '_PipelineCache', '_TempData', '_DownloadData', '_Trophies', '_Patches'):
        (root / name).mkdir(parents=True, exist_ok=True)
    assets = root / 'assets'
    sync_bundled_directory(bundle / 'assets', assets)
    for f in sorted((bundle / 'patches').glob('*.json')):
        install_bundled_patch(f, root / '_Patches' / f.name)
    config = Path(os.environ['KYTYPS5_CONFIG_ROOT'])
    profiles = Path(os.environ['KYTYPS5_PROFILE_ROOT'])
    profiles.mkdir(parents=True, exist_ok=True)
    # Exclusive creation preserves user changes and avoids two launchers racing first run.
    # Global defaults: the tested route. Per-title defaults ship in title-defaults/ (the launcher merges them).
    defaults = {'KYTY_NATIVE_GPU_PM4_MODE': 'upstream', 'fg_mode': 'off', 'framegen': 'off', 'upscaler': 'game',
                'upscale_preset': 'quality', 'resolution': '1920x1080', 'fullscreen': '1'}
    legacy = {'KYTY_NATIVE_GPU_PM4_MODE': 'upstream', 'fg_mode': 'off', 'framegen': 'off', 'upscaler': 'game'}
    target = profiles / 'global.json'
    try:
        with target.open('x') as f:
            json.dump(defaults, f, indent=2)
    except FileExistsError:
        # Betas 1-3 wrote `legacy` (Helix and frame generation off). Upgrade it once, only if never edited.
        try:
            if json.loads(target.read_text()) == legacy:
                target.write_text(json.dumps(defaults, indent=2))
        except (OSError, ValueError): pass
    state = Path(os.environ.get('KYTYPS5_STATE_ROOT', data))
    (state / 'logs').mkdir(parents=True, exist_ok=True)
    for name in ('upscalers/logs/ngx', 'upscalers/cache/hlx-game/vkd3d', 'upscalers/cache/hlx-game/mesa', 'astro'):
        (data / name).mkdir(parents=True, exist_ok=True)
    helper = data / 'upscalers/helper'
    sync_bundled_directory(bundle / 'upscalers/helper', helper)
    helper_khl2_src = bundle / 'upscalers/helper-khl2'
    helper_khl2 = data / 'upscalers/helper-khl2'
    if helper_khl2_src.is_dir():
        sync_bundled_directory(helper_khl2_src, helper_khl2)
    proton = Path(os.environ.get('KYTY_HLX_PROTON') or data / 'upscalers/proton')
    if (proton / 'bin/wine').is_file():
        helper_dirs = [helper] + ([helper_khl2] if helper_khl2.is_dir() else [])
        for name, engine in (('d3d12.dll', 'vkd3d-proton'), ('d3d12core.dll', 'vkd3d-proton'), ('dxgi.dll', 'dxvk')):
            source = proton / 'lib/wine' / engine / 'x86_64-windows' / name
            if source.is_file():
                resolved = source.resolve()
                for target_dir in helper_dirs:
                    target = target_dir / name
                    if not target.exists():
                        try: target.symlink_to(resolved)
                        except FileExistsError: pass


HELIX_RELEASE = 'HelixSR-3.4.1'
HELIX_MEMBERS = {'HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll': 'dlls/hlx/amd_fidelityfx_upscaler_dx12.dll',
                 'helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll': 'dlls/hlx/amd_fidelityfx_upscaler_vk.dll',
                 'HLX-FSR4/HLX-FSR4-built.txt': 'dlls/hlx/HLX-FSR4-built.txt',
                 'LICENSE': 'HelixSR-LICENSE', 'SOURCE.md': 'HelixSR-SOURCE.md',
                 'THIRD_PARTY_NOTICES.md': 'HelixSR-THIRD_PARTY_NOTICES.md'}
# HLX FSR 4 Full (KYTY_UPSCALER=hlx_fsr4_full, opt-in): HelixSR's full FSR 4.1.2 network, one D3D12 DLL for every RDNA
# card, and the hlx_fsr4.ini (DeepReuse) it reads next to itself. Optional: a release without them imports as before
# and Full is not offered (the selector and Kyty fall back to HLX FSR 4). The release's ini goes in only when there is
# none, so a player's edits are kept; its copy is kept as hlx_fsr4.ini.release.
HELIX_FULL_DIR = 'helixsr-scaler/OptiScaler/custom/HLX FSR 4 Full/ffx/'
HELIX_FULL_DLL = (HELIX_FULL_DIR + 'amd_fidelityfx_upscaler_dx12.dll', 'dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll')
HELIX_FULL_INI = (HELIX_FULL_DIR + 'hlx_fsr4.ini', 'dlls/hlx-full/hlx_fsr4.ini')


def import_hlx_full(release, prefix, up):
    """HLX FSR 4 Full from an open HelixSR ZIP (`prefix`: its top folder), when it is there. Never raises for a
    release without it; the caller holds the install lock."""
    names = set(release.namelist())
    src, dest = HELIX_FULL_DLL
    if f'{prefix}/{src}' not in names:
        print('HLX FSR 4 Full is not in this HelixSR release; HLX FSR 4 stays the FSR 4 choice.')
        return False
    target = up / dest
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        staged = Path(tmp) / target.name
        with release.open(f'{prefix}/{src}') as s, staged.open('wb') as out:
            shutil.copyfileobj(s, out)
        staged.replace(target)
        ini_src, ini_dest = HELIX_FULL_INI
        if f'{prefix}/{ini_src}' in names:
            data_ini = release.read(f'{prefix}/{ini_src}')
            shipped = (up / ini_dest).with_name('hlx_fsr4.ini.release')
            staged_ini = Path(tmp) / 'hlx_fsr4.ini.release'
            staged_ini.write_bytes(data_ini)
            staged_ini.replace(shipped)
            if not (up / ini_dest).exists():
                (Path(tmp) / 'hlx_fsr4.ini').write_bytes(data_ini)
                (Path(tmp) / 'hlx_fsr4.ini').replace(up / ini_dest)
    print(f'Imported HLX FSR 4 Full into {target.parent}')
    return True


def import_hlx_fsr4(archive):
    """Import only the selected FSR runtime and notices from the supplied release."""
    expected = '31ab3fcee0aa385712c123c6717dc579c60aeaeff40f705dbe91753f96ac46da'
    with archive.open('rb') as source:
        if hashlib.file_digest(source, 'sha256').hexdigest() != expected:
            raise ValueError(f'Expected the official {HELIX_RELEASE} ZIP (SHA-256 {expected})')
        source.seek(0)
        up = data / 'upscalers'
        up.mkdir(parents=True, exist_ok=True)
        with (up / '.install-hlx.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            with zipfile.ZipFile(source) as release, tempfile.TemporaryDirectory(dir=up) as tmp:
                for member, dest in HELIX_MEMBERS.items():
                    staged = Path(tmp) / Path(dest).name
                    with release.open(f'{HELIX_RELEASE}/{member}') as src, staged.open('wb') as out:
                        shutil.copyfileobj(src, out)
                for dest in HELIX_MEMBERS.values():
                    target = up / dest
                    target.parent.mkdir(parents=True, exist_ok=True)
                    (Path(tmp) / target.name).replace(target)
                try: import_hlx_full(release, HELIX_RELEASE, up)
                except (OSError, KeyError, zipfile.BadZipFile) as error:  # (HLX FSR 4 is in place: Full only is left out)
                    print(f'HLX FSR 4 Full not imported ({error}); HLX FSR 4 stays the FSR 4 choice.')
        print(f'Imported HLX FSR 4 into {up}')

# GTA VI executables with a pre-calibrated profile (title, version) -> SHA-256s; the emulator's own exact-build table is
# src/loader/gtaBuild.h. PPSA01547 01.003.001 (EU): same TAA shader and bindings, profile re-keyed (Dec 20).
GTA_TESTED = {
    ('PPSA38500', '01.002.001'): ('4a8b2d1dc72d7f8320b98a61293cd9a0aad3a99d61b375e4a99e436afc13f3b1',
                                  'f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772'),
    ('PPSA01547', '01.003.001'): ('c6ffaa504ac5e046492fbe6d377453d26c5894fefafe715b6daceeac55a8f910',),
}


def gta_profile(scan):
    """Bind the pre-calibrated GTA VI profile to the scanned executable."""
    profiles = bundle / 'upscalers' / 'title-profiles'
    try:
        scan = Path(scan)
        actual = json.loads(scan.read_text())['game']
        key = (actual['title_id'], actual['version'])
        sha = actual['sha256']
        if sha not in GTA_TESTED.get(key, ()):
            return
        name = f'{key[0]}-{key[1]}-' + sha[:12]
        template = profiles / (name + '.json')
        expected = json.loads(template.read_text())['game']
        if any(actual[key] != expected[key] for key in ('title_id', 'version', 'sha256')):
            return
        dest = scan.parent / (name + '.tested.json')
        for source, target in ((profiles / (name + '.calibration.json'), dest.with_suffix('.calibration.json')),
                               (template, dest)):
            if target.is_file() and target.read_bytes() == source.read_bytes():
                continue
            with tempfile.TemporaryDirectory(dir=scan.parent) as tmp:
                staged = Path(tmp) / target.name
                shutil.copyfile(source, staged)
                staged.replace(target)
        if dest.is_file():
            print(dest)
    except (OSError, ValueError, KeyError, TypeError):
        return


def steam_libraries():
    roots = [Path.home() / '.local/share/Steam', Path.home() / '.steam/steam', Path.home() / '.steam/root',
             Path.home() / '.var/app/com.valvesoftware.Steam/.local/share/Steam']
    seen = []
    for root in roots:
        vdf = root / 'steamapps/libraryfolders.vdf'
        candidates = [root]
        try: candidates += [Path(x) for x in re.findall(r'"path"\s+"([^"]+)"', vdf.read_text(errors='replace'))]
        except OSError: pass
        for c in candidates:
            try: r = c.resolve()
            except OSError: continue
            if r not in seen and (r / 'steamapps').is_dir(): seen.append(r)
    return seen


def lossless_dll():
    """The user's Lossless.dll: imported with --setup-lossless, or from a Steam install of Lossless Scaling."""
    imported = data / 'lossless/Lossless.dll'
    if imported.is_file(): return imported
    for lib in steam_libraries():
        f = lib / 'steamapps/common/Lossless Scaling/Lossless.dll'
        if f.is_file(): return f
    return None


def mako_config():
    """Write the MAKO Renderer profiles with the user's DLL; print the config path (nothing if no DLL)."""
    dll = lossless_dll()
    if dll is None: return
    path = Path(os.environ['KYTYPS5_CONFIG_ROOT']) / 'lsfg/mako.toml'
    path.parent.mkdir(parents=True, exist_ok=True)
    text = f"""# Written by KytyPS5 before each Lossless Scaling launch; edit the profiles in the launcher instead.
version = 2

[global]
dll = {json.dumps(str(dll))}
allow_fp16 = true

[[profile]]
name = "Kyty Fixed 2x"
frame_generation_provisioned = true
frame_generation_enabled = true
adaptive = false
multiplier = 2
flow_scale = 0.85
performance_mode = true
pacing = "none"

[[profile]]
name = "Kyty Adaptive 60 FPS"
frame_generation_provisioned = true
frame_generation_enabled = true
adaptive = true
target_fps = 60
adaptive_max_multiplier = 2
adaptive_stable_cadence = false
flow_scale = 0.85
performance_mode = true
pacing = "none"

[[profile]]
name = "Yotei Dynamic 60 FPS"
frame_generation_provisioned = true
frame_generation_enabled = true
adaptive = true
target_fps = 60
adaptive_target_refresh_rate = false
adaptive_max_multiplier = 2
adaptive_auto_base_fps_cap = false
adaptive_fractional_real_frame_priority = "auto"
adaptive_stable_cadence = false
base_fps_cap = 60
dynamic_cadence_recovery = false
gpu_headroom_percent = 0
scaling_enabled = false
flow_scale = 0.50
performance_mode = true
pacing = "none"
"""
    if not path.is_file() or path.read_text() != text: path.write_text(text)
    print(path)


def setup_lossless(source):
    src = Path(source).expanduser().resolve()
    if not src.is_file() or src.open('rb').read(2) != b'MZ': raise SystemExit(f'{src} is not a Windows DLL (Lossless.dll)')
    dest = data / 'lossless/Lossless.dll'
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dest)
    print('Imported your Lossless.dll for Lossless Scaling frame generation: ' + str(dest))


def qssr_prx():
    """The user-supplied QSSR PRX (libScePsmlMfsr2b.prx), if present."""
    env = os.environ.get('KYTY_QSSR_PRX')
    if env and Path(env).is_file():
        return Path(env)
    installed = data / 'qssr/libScePsmlMfsr2b.prx'
    if installed.is_file():
        return installed
    return None


def setup_qssr(source):
    """Import or extract a user-supplied libScePsmlMfsr2b.prx (direct PRX, Control Resonant .zar/.lz4.zar, or folder)."""
    src = Path(source).expanduser().resolve()
    if not src.exists():
        raise SystemExit(f'QSSR source not found: {src}')
    extractor = bundle / 'tools/qssr/extract-qssr.py'
    if not extractor.is_file():
        extractor = Path(__file__).resolve().parents[2] / 'tools/qssr/extract-qssr.py'
    if not extractor.is_file():
        raise SystemExit('QSSR extractor script (tools/qssr/extract-qssr.py) is missing from this package.')
    res = subprocess.run([sys.executable, '-I', str(extractor), str(src), '--out', str(data / 'qssr')], check=False)
    if res.returncode != 0:
        raise SystemExit(res.returncode)

def astro(game_arg):
    sys.path.insert(0, str(bundle / 'tools/upscaler-scan'))
    from kyty_upscaler_scan import game
    path = game_arg.split('!/', 1)[0]
    expected = json.loads((bundle / 'upscalers/astro-templates/astro-manual.json').read_text())['game']
    # Metadata first, then a full executable digest. Never bind another region/version by title alone.
    key = hashlib.sha256(str(Path(path).resolve()).encode()).hexdigest()[:16]
    dest = data / 'astro' / key
    stamp = game.quick_stamp(path)
    base = dest / 'astro-manual.json'
    if base.exists():
        cached = json.loads(base.read_text())
        if cached['game'].get('stamp') == stamp:
            # Same executable: refresh the templates a newer package added or changed (new render presets).
            for f in (bundle / 'upscalers/astro-templates').glob('*.json'):
                obj = json.loads(f.read_text())
                if 'game' in obj:
                    obj['game']['location'] = cached['game'].get('location')
                    obj['game']['stamp'] = stamp
                text = json.dumps(obj, indent=2) + '\n'
                if not (dest / f.name).is_file() or (dest / f.name).read_text() != text:
                    (dest / f.name).write_text(text)
            print(dest); return
    loaded = game.load(path)
    if loaded.title_id != expected['title_id'] or loaded.version != expected['version'] or loaded.sha256 != expected['sha256']:
        return
    dest.mkdir(parents=True, exist_ok=True)
    for f in (bundle / 'upscalers/astro-templates').glob('*.json'):
        obj = json.loads(f.read_text())
        if 'game' in obj:
            obj['game']['location'] = loaded.location
            obj['game']['stamp'] = loaded.stamp
        (dest / f.name).write_text(json.dumps(obj, indent=2) + '\n')
    print(dest)

def archive_codec(game_arg):
    path = Path(game_arg.split('!/', 1)[0])
    suffix = path.suffix.lower()
    if suffix not in ('.zar', '.lz4') or path.is_dir(): return
    try:
        with path.open('rb') as f:
            length = f.seek(0, 2)
            if length <= 144: raise ValueError('incomplete ZArchive footer')
            f.seek(-144, 2)
            footer = f.read(144)
        codecs = {bytes.fromhex('4b594c34169f52d6'): 'kyl4', bytes.fromhex('61bf3a01169f52d6'): 'zstd'}
        codec = codecs.get(footer[-8:])
        if int.from_bytes(footer[-16:-8], 'big') != length or codec is None:
            raise ValueError('unsupported or damaged ZArchive footer')
        sections = list(struct.iter_unpack('>QQ', footer[:96]))
        if any(offset > length - 144 or size > length - 144 - offset for offset, size in sections):
            raise ValueError('archive index sections exceed the file bounds')
        if sum(size for _, size in sections[1:4]) > 64 * 1024 * 1024:
            raise ValueError('archive metadata index exceeds 64 MiB')
        if suffix == '.lz4' and codec != 'kyl4':
            raise ValueError('.lz4 requires a KYL4 archive; rename a standard ZArchive to .zar')
        print(codec)
    except (OSError, ValueError) as error:
        raise SystemExit(f'KytyPS5: cannot open archive {path}: {error}')

def title(game_arg):
    path = Path(game_arg.split('!/', 1)[0])
    try:
        if path.suffix.lower() in ('.zar', '.lz4') and path.is_file():
            sys.path.insert(0, str(bundle / 'tools/upscaler-scan'))
            from kyty_upscaler_scan.gamefs import Zar
            archive = Zar(path)
            try:
                candidates = sorted((p for p, is_file in archive.paths() if is_file and p.endswith('sce_sys/param.json')), key=lambda p:p.count('/'))
                if not candidates: return
                param = json.loads(archive.read_node(archive.lookup(candidates[0])[0]))
            finally: archive.close()
        else:
            root = path if path.is_dir() else path.parent
            param = json.loads((root / 'sce_sys/param.json').read_text())
        print(param.get('titleId', ''))
    except (OSError, ValueError, KeyError): return

def zswap_policy(title_id, game_path=''):
    """Resolve persisted per-game/global zswap_shrinker policy (auto|enabled|disabled) for direct/Steam --runtime launches."""
    profile_root = Path(os.environ.get('KYTYPS5_PROFILE_ROOT') or
                        Path(os.environ.get('KYTYPS5_CONFIG_ROOT') or
                             Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'KytyPS5-Beta') / 'profiles')
    valid = {'auto', 'enabled', 'disabled'}
    result = 'auto'
    layers = [profile_root / 'global.json']
    if game_path:
        raw = game_path.split('!', 1)[0]
        candidates = [raw]
        try:
            p = Path(raw)
            if p.is_dir() and (p / 'eboot.bin').is_file():
                candidates.append(str(p / 'eboot.bin'))
        except OSError:
            pass
        clean_title = ''.join(ch for ch in (title_id or '') if ch.isalnum()) or 'game'
        for cand in candidates:
            try:
                full = str(Path(cand).resolve())
            except OSError:
                full = os.path.abspath(cand)
            tag = hashlib.sha256(full.encode('utf-8')).hexdigest()[:12]
            layers.append(profile_root / f'{clean_title}-{tag}.json')
    for layer in layers:
        if not layer.is_file():
            continue
        try:
            data = json.loads(layer.read_text(encoding='utf-8'))
            val = str(data.get('zswap_shrinker', '')).strip().lower()
            if val in valid:
                result = val
        except (OSError, ValueError):
            pass
    print(result)

def hlx_helper_running():
    """Any HLX helper (hlx_server.exe) alive: HelixSR reads and writes its skip list from it."""
    for pid in os.listdir('/proc'):
        if not pid.isdigit(): continue
        try:
            with open(f'/proc/{pid}/cmdline', 'rb') as f:
                if b'hlx_server.exe' in f.read(4096).lower(): return True
        except OSError: pass
    return False


def hlx_skip_guard(home, guard=None, now=None, retry=None):
    """HLX FSR 4's skip list (HelixSR 3.4.1 HLX_FSR_skip.txt next to its DLL; a line "tier <n> d3d12core <bytes>" for
    each shader set it leaves out because the game ended while that set was built; <bytes> the size of the
    d3d12core.dll it ran on). The same rules as kytyps5-run.sh hlx_skip_guard: the d3d12core.dll is the one Wine loads
    first, next to the helper (helper/, linked from Proton above), else the prefix's system32 copy; a dangling link
    counts as none. With KYTY_HLX_SKIP_GUARD=1 lines for another d3d12core.dll are dropped after a copy to
    HLX_FSR_skip.txt.bak-<date>[-n] (every backup kept: none removed or overwritten); lines for the current one and of
    another form stay; nothing changes while an HLX helper runs. A list left afterwards is named on stderr.
    With KYTY_HLX_SKIP_RETRY=1, retry a same-runtime tier once. Remember attempts in HLX_FSR_skip.kyty; clear
    an attempt when the most recent load reports that tier active, or d3d12core changes. Keep at most 32 attempts.
    Returns the backup's path, or None."""
    home = Path(home)
    skip = home / 'dlls/hlx/HLX_FSR_skip.txt'
    note = skip.with_name('HLX_FSR_skip.kyty')
    guard = os.environ.get('KYTY_HLX_SKIP_GUARD') if guard is None else guard
    retry = os.environ.get('KYTY_HLX_SKIP_RETRY') if retry is None else retry
    if not skip.is_file() and not (retry == '1' and note.is_file()): return None
    current = None
    for dll in (home / 'helper/d3d12core.dll', home / 'wine-prefix/drive_c/windows/system32/d3d12core.dll'):
        try: current = dll.stat().st_size; break
        except OSError: pass
    def read(path=skip):
        with path.open(encoding='utf-8', errors='replace') as f: return f.read(1 << 16).splitlines()
    def entry(line):  # (tier, d3d12core bytes), or None for a line of another form
        p = line.split()
        return (int(p[1]), int(p[3])) if len(p) == 4 and p[0] == 'tier' and p[2] == 'd3d12core' and p[1].isdigit() and p[3].isdigit() else None
    bak = None
    try:
        lines = read() if skip.is_file() else []
        stale = [l for l in lines if entry(l) and current is not None and entry(l)[1] != current] if guard == '1' else []
        fresh = []
        tried = None
        if retry == '1' and current is not None:
            try: tried = {e for e in map(entry, read(note)) if e and e[1] == current}
            except FileNotFoundError: tried = set()
            # A last-load success retires that tier's retry note; do not infer success from older loads.
            try:
                with (skip.parent / 'HLX_FSR.log').open('rb') as f:
                    f.seek(0, 2); f.seek(max(0, f.tell() - (1 << 16)))
                    log = f.read().decode('utf-8', 'replace')
                marker = log.rfind('HLX-FSR-4 loaded')
                if marker >= 0:
                    log = log[marker:]
                    at = log.rfind('own runtime active: ')
                    if at >= 0:
                        t = log[at:].split('\n', 1)[0].partition('(tier ')[2].partition(')')[0]
                        if t.isdigit(): tried.discard((int(t), current))
            except OSError: pass
            # At the cap, leave other tiers alone rather than repeatedly retrying unrecorded tiers.
            mine = {entry(l) for l in lines if entry(l) and entry(l)[1] == current}
            candidates = set(sorted(mine - tried)[:max(0, 32-len(tried))])
            fresh = [l for l in lines if entry(l) in candidates]
            kept = sorted(t for t, _ in mine & tried)
            if kept:
                print(f'[Kyty launcher] HLX FSR 4 skip list: tier {", ".join(map(str, kept))} written again after retry; left out.', file=sys.stderr)
            tried |= candidates
        keep = [l for l in lines if l not in stale and l not in fresh]
        changed = len(keep) != len(lines)
        if changed or tried is not None:
            if hlx_helper_running():
                print('[Kyty launcher] HLX FSR 4 skip list not changed: an HLX helper is running.', file=sys.stderr)
            else:
                if changed:
                    stamp = str(skip) + (now or time.strftime('.bak-%Y%m%d-%H%M%S'))
                    bak, n = stamp, 0
                    while os.path.lexists(bak):
                        n += 1; bak = f'{stamp}-{n}'
                    shutil.copy2(skip, bak)
                # Record attempts before removing lines. If saving notes fails, leave the original skip list.
                if tried is not None:
                    if tried:
                        tmp = note.with_name(note.name + '.new')
                        tmp.write_text(''.join(f'tier {t} d3d12core {d}\n' for t,d in sorted(tried)), encoding='utf-8')
                        os.replace(tmp, note)
                    elif note.is_file(): note.unlink()
                if changed:
                    if any(l.strip() for l in keep):
                        tmp = skip.with_name(skip.name + '.new')
                        tmp.write_text(''.join(l + '\n' for l in keep), encoding='utf-8')
                        os.replace(tmp, skip)
                    else:
                        skip.unlink()
                    if stale:
                        gone = sorted({entry(l)[0] for l in stale})
                        print(f'[Kyty launcher] HLX FSR 4 skip list: tier {", ".join(map(str, gone))} dropped, written for another '
                              f'd3d12core.dll than this one ({current} bytes); the file was kept as {os.path.basename(bak)}.', file=sys.stderr)
                    if fresh:
                        gone = sorted({entry(l)[0] for l in fresh})
                        print(f'[Kyty launcher] HLX FSR 4 skip list: tier {", ".join(map(str, gone))} given one more try; '
                              f'the file was kept as {os.path.basename(bak)}.', file=sys.stderr)
        if not skip.is_file(): return bak
        found = [e for e in map(entry, read()) if e]
    except OSError as error:
        print(f'[Kyty launcher] HLX FSR 4 skip list {skip} not read ({error}).', file=sys.stderr)
        return bak
    tiers = sorted({t for t, _ in found})
    stale = sorted({t for t, b in found if current is not None and b != current})
    print(f'[Kyty launcher] HLX FSR 4 skips tier {", ".join(map(str, tiers)) or "none"} (HLX_FSR_skip.txt; d3d12core '
          f'{", ".join(map(str, sorted({b for _, b in found}))) or "?"}, this one {current if current is not None else "?"})'
          + (f'; tier {", ".join(map(str, stale))} for another d3d12core.dll (KYTYPS5_HLX_SKIP_GUARD=1 drops those)' if stale else '')
          + ': deleting or moving the file aside lets it try them again.', file=sys.stderr)
    return bak


def hlx_vk_skip_retry(home, now=None, tries=2, window=86400):
    """HLX FSR 4's Vulkan skip list (HLX_FSR_vk_skip.txt, "tier <n> driver <version>"): the DLL blames a shader set
    whenever the process ends while that set is built, also when the title crashed or was closed, and from then on every
    game runs a set for old GPUs (9-10 ms instead of 4 on a BC-250, 2026-12-21). So each line gets `tries` more tries in
    `window` seconds; a set that really ends the helper is left out for the rest of it. Tries are kept in
    HLX_FSR_vk_skip.kyty, the last list in HLX_FSR_vk_skip.txt.bak. Nothing changes while a helper runs.
    Returns the tiers given another try."""
    skip = Path(home) / 'dlls/hlx/HLX_FSR_vk_skip.txt'
    note = skip.with_name('HLX_FSR_vk_skip.kyty')
    now = int(time.time() if now is None else now)
    def read(path):
        with path.open(encoding='utf-8', errors='replace') as f: return [l.split() for l in f.read(1 << 16).splitlines() if l.strip()]
    def listed(p): return len(p) >= 4 and p[0] == 'tier' and p[2] == 'driver' and p[1].isdigit() and p[3].isdigit()
    def write(path, lines):
        tmp = path.with_name(path.name + '.new')
        tmp.write_text(''.join(' '.join(l) + '\n' for l in lines), encoding='utf-8')
        os.replace(tmp, path)
    try:
        if not skip.is_file(): return []
        lines = read(skip)
        try: past = [p for p in read(note) if listed(p) and len(p) == 5 and p[4].isdigit() and 0 <= now - int(p[4]) < window]
        except FileNotFoundError: past = []
        again = [l for l in lines if listed(l) and len(l) == 4 and sum(p[:4] == l for p in past) < tries]
        left = [l for l in lines if l not in again]
        if again and hlx_helper_running():
            print('[Kyty launcher] HLX FSR 4 (Vulkan) skip list not changed: an HLX helper is running.', file=sys.stderr)
            return []
        if again:
            shutil.copy2(skip, skip.with_name(skip.name + '.bak'))
            write(note, (past + [l + [str(now)] for l in again])[-64:])  # first: a list left as it is only means no retry
            if left: write(skip, left)
            else: skip.unlink()
            print(f'[Kyty launcher] HLX FSR 4 (Vulkan) skip list: tier {", ".join(sorted({l[1] for l in again}, key=int))} given another try.', file=sys.stderr)
        if any(map(listed, left)):
            print(f'[Kyty launcher] HLX FSR 4 (Vulkan) leaves out tier {", ".join(sorted({l[1] for l in left if listed(l)}, key=int))}: '
                  'it ended the helper again. FSR 4 can take twice as long.', file=sys.stderr)
        return sorted({int(l[1]) for l in again})
    except OSError as error:
        print(f'[Kyty launcher] HLX FSR 4 (Vulkan) skip list {skip} not handled ({error}).', file=sys.stderr)
        return []


if __name__ == '__main__':
    if sys.argv[1:] == ['--init']: initialize()
    elif len(sys.argv) == 3 and sys.argv[1] == '--hlx-skip-guard': hlx_skip_guard(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == '--hlx-vk-skip-retry': hlx_vk_skip_retry(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == '--astro': astro(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == '--import-helix-zip':
        try: import_hlx_fsr4(Path(sys.argv[2]))
        except (OSError, ValueError, zipfile.BadZipFile, KeyError) as error: raise SystemExit(str(error))
    elif len(sys.argv) == 3 and sys.argv[1] == '--title': title(sys.argv[2])
    elif len(sys.argv) in (3, 4) and sys.argv[1] == '--zswap-policy':
        zswap_policy(sys.argv[2], sys.argv[3] if len(sys.argv) == 4 else '')
    elif len(sys.argv) == 3 and sys.argv[1] == '--archive-codec': archive_codec(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == '--gta-profile': gta_profile(sys.argv[2])
    elif sys.argv[1:] == ['--mako-config']: mako_config()
    elif sys.argv[1:] == ['--lossless']: print(lossless_dll() or '')
    elif len(sys.argv) == 3 and sys.argv[1] == '--setup-lossless': setup_lossless(sys.argv[2])
    elif sys.argv[1:] == ['--qssr']: print(qssr_prx() or '')
    elif len(sys.argv) == 3 and sys.argv[1] == '--setup-qssr': setup_qssr(sys.argv[2])
    else: raise SystemExit('Usage: prepare-runtime.py --init | --astro GAME | --title GAME | --gta-profile SCAN | --mako-config | --lossless | --setup-lossless DLL | --qssr | --setup-qssr PATH | --hlx-skip-guard HLX_HOME | --hlx-vk-skip-retry HLX_HOME')
