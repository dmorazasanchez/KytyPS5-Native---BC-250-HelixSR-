#!/usr/bin/env python3
"""Stage KytyPS5 Native BC-250 0.1.1 from the published 0.1.0 AppImage (extracted in work/AppDir-0.1.0).

Changes against 0.1.0:
- backends: kyty_emulator_native and kyty_emulator_gta_vi = kyty-0.1.1-fast, kyty_emulator_archive_compat =
  kyty-0.1.1-serial (build-release-0.1.1.py); compatibility upscaler backends stay for legacy/compat routes;
- Helix helper with the hand-off (early release and early start);
- Rebuilt launcher with per-game zswap shrinker setting/UI and Developer CPU/VA/memory controls;
- Narrowly scoped per-game zswap shrinker lease client (bin/kyty-zswap-lease) and opt-in helper (system/kyty-zswap-helper);
- Updated upscaler scanner (including KYL4 pure-Python LZ4 fallback), scripts, patches, title profiles, docs, and notices.
"""
import hashlib, json, os, shutil, subprocess as sp
from pathlib import Path

HOME = Path.home()
BASE = Path(__file__).resolve().parent
SRC_APPDIR = Path(os.environ.get('KYTY_SRC_APPDIR') or (BASE / 'work/AppDir-0.1.0'))
APPDIR = Path(os.environ.get('KYTY_STAGE_APPDIR') or (BASE / 'work/KytyPS5-Beta.AppDir'))
REPO = Path(os.environ.get('KYTY_REPO') or Path(__file__).resolve().parents[2])
BUILD = Path(os.environ.get('KYTY_BUILD') or (HOME / 'kyty/build/rc-0.1.1-integrated-20261206'))
HELPER = Path(os.environ.get('KYTY_HLX_HELPER') or (HOME / 'kyty/build/hlx-handoff-20261205/helper-start'))
LAUNCHER_BUILD = Path(os.environ.get('KYTY_LAUNCHER_BUILD') or (HOME / 'kyty/build/rc-0.1.1-integrated-20261206/launcher'))
ZSWAP_BUILD = Path(os.environ.get('KYTY_ZSWAP_BUILD') or (HOME / 'kyty/build/rc-0.1.1-zswap-20261206/zswap'))
VERSION = '0.1.1'


def digest(p):
    with open(p, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def put(src, dst, mode=None):
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_symlink() or dst.exists():
        dst.unlink()
    shutil.copy2(src, dst)
    if mode is not None:
        dst.chmod(mode)


def main():
    assert (SRC_APPDIR / 'VERSION').read_text().strip() == '0.1.0'
    if APPDIR.exists():
        shutil.rmtree(APPDIR)
    sp.run(['cp', '-a', '--reflink=auto', str(SRC_APPDIR), str(APPDIR)], check=True)
    for d in [APPDIR, *[p for p in APPDIR.rglob('*') if p.is_dir() and not p.is_symlink()]]:
        d.chmod(0o755)  # --appimage-extract leaves 0700 directories; appimagetool refuses them

    commit = sp.check_output(['git', 'rev-parse', 'HEAD'], cwd=REPO, text=True).strip()
    if sp.run(['git', 'diff', '--quiet', 'HEAD', '--', 'src', 'beta', 'tools'], cwd=REPO).returncode:
        raise SystemExit('release worktree has uncommitted src/beta/tools changes')

    elf = APPDIR / 'emulator/elf'
    fast, serial = BUILD / 'kyty-0.1.1-fast', BUILD / 'kyty-0.1.1-serial'
    for name, src in (('kyty_emulator_native', fast), ('kyty_emulator_gta_vi', fast), ('kyty_emulator_archive_compat', serial)):
        put(src, elf / name, 0o755)
    put(HELPER / 'hlx_server.exe.so', APPDIR / 'upscalers/helper/hlx_server.exe.so', 0o755)
    put(HELPER / 'hlx_server.exe', APPDIR / 'upscalers/helper/hlx_server.exe', 0o755)

    pk = REPO / 'beta/packaging'
    for name in ('AppRun', 'install-system.py', 'doctor.py', 'selector-relocated.sh', 'prepare-runtime.py',
                 'runtime-implementation.py', 'runtime-selector.sh', 'runtime-settings.json',
                 'updater.py', 'setup-helix-dlss.sh'):
        put(pk / name, APPDIR / name, 0o755 if (name == 'AppRun' or name.endswith(('.sh', '.py'))) else 0o644)
    put(pk / 'THIRD-PARTY.md', APPDIR / 'licenses/THIRD-PARTY.md', 0o644)

    # Sync upscaler scanner verbatim from repo (excludes tests/pycache/.gitignore)
    scan_src = REPO / 'tools/upscaler-scan'
    scan_dst = APPDIR / 'tools/upscaler-scan'
    for f in sorted(scan_src.rglob('*')):
        rel = f.relative_to(scan_src)
        if f.is_file() and rel.parts[0] != 'tests' and '__pycache__' not in rel.parts and f.name != '.gitignore':
            mode = 0o755 if (f.name in ('kyty-upscaler-scan', 'kyty-render-preset') or os.access(f, os.X_OK)) else 0o644
            put(f, scan_dst / rel, mode)

    # Rebuilt launcher with per-game zswap shrinker setting/UI and Developer CPU/VA/memory controls
    assert (LAUNCHER_BUILD / 'KytyPS5.dll').is_file(), f'Missing launcher build at {LAUNCHER_BUILD}'
    for name in ('KytyPS5', 'KytyPS5.dll', 'KytyPS5.deps.json', 'KytyPS5.runtimeconfig.json'):
        src = LAUNCHER_BUILD / name
        if src.is_file():
            put(src, APPDIR / 'launcher' / name, 0o755 if name == 'KytyPS5' else 0o644)
    if (LAUNCHER_BUILD / 'KytyPS5.deps.json').is_file():
        put(LAUNCHER_BUILD / 'KytyPS5.deps.json', APPDIR / 'licenses/KytyPS5.deps.json', 0o644)

    # Narrowly scoped per-game zswap shrinker lease client & opt-in helper
    zswap_lease = ZSWAP_BUILD / 'kyty-zswap-lease'
    zswap_helper = ZSWAP_BUILD / 'kyty-zswap-helper'
    if not (zswap_lease.is_file() and zswap_helper.is_file()):
        sp.run(['make', '-C', str(REPO / 'tools/bc250-zswap'), 'all'], check=True)
        zswap_lease = REPO / 'tools/bc250-zswap/kyty-zswap-lease'
        zswap_helper = REPO / 'tools/bc250-zswap/kyty-zswap-helper'
    put(zswap_lease, APPDIR / 'bin/kyty-zswap-lease', 0o755)
    put(zswap_helper, APPDIR / 'system/kyty-zswap-helper', 0o755)

    shutil.rmtree(APPDIR / 'patches')
    for f in sorted((REPO / 'beta/patches').glob('*.json')):
        put(f, APPDIR / 'patches' / f.name, 0o644)
    for f in sorted((REPO / 'beta/title-profiles').iterdir()):
        put(f, APPDIR / 'upscalers/title-profiles' / f.name, 0o755 if f.suffix == '.py' else 0o644)
    for f in sorted((REPO / 'beta/title-defaults').glob('*.json')):
        put(f, APPDIR / 'title-defaults' / f.name, 0o644)

    for name in ('README.md', 'CHANGELOG.md', 'RELEASE-NOTES.md', 'VALIDATION-0.1.1.md'):
        put(REPO / name, APPDIR / name, 0o644)
    (APPDIR / 'VERSION').write_text(VERSION + '\n')

    m = json.loads((APPDIR / 'BUILD-MANIFEST.json').read_text())
    m['version'] = VERSION
    m['emulator_commit'] = commit
    m['previous_release'] = {'version': '0.1.0', 'manifest_backends': {k: v['sha256'] for k, v in m['backends'].items()}}
    for name, src, origin in (
            ('kyty_emulator_native', fast, 'build-release-0.1.1.py fast: integrated 0.1.1 core (Helix hand-off, Superkeka #53/#61 AMM/VA batching, MastaG 0040/0039 huge-PDE fallback, ACM/audio fixes, 16-CPU thread layout + opt-in RT)'),
            ('kyty_emulator_gta_vi', fast, 'same executable as kyty_emulator_native'),
            ('kyty_emulator_archive_compat', serial, 'build-release-0.1.1.py serial: integrated 0.1.1 core with serial archive reader')):
        m['backends'][name] = dict(m['backends'].get(name, {}), sha256=digest(src), origin=origin)
    m['launcher_dll_sha256'] = digest(APPDIR / 'launcher/KytyPS5.dll')
    m['hlx_helper_sha256'] = digest(HELPER / 'hlx_server.exe.so')
    m['zswap_helper_sha256'] = digest(APPDIR / 'system/kyty-zswap-helper')
    m['zswap_lease_sha256'] = digest(APPDIR / 'bin/kyty-zswap-lease')
    m['changes_0_1_1'] = [
        'Every game on the consolidated backend for Helix/FG where verified (KYTYPS5_LEGACY_UPSCALER_BACKEND=1: 0.1.0 routing)',
        'Helix hand-off: early release and early start (KYTYPS5_HLX_EARLY=0: off)',
        'Superkeka #53/#61: AMM GTT reclamation, deferred VA sync batching (KYTY_AMM_VA_BATCH=1, U1 selectable, K2 off), fail-closed waits, fixed AMM stats telemetry',
        'MastaG 83ea9ef/0a77a67: automatic kernel bc250_prt_remainder_huge detection with safe kept-part remap fallback on older kernels',
        'Superkeka 68b5d8f/e150394/611075a: 16-CPU thread layout guard, KYTY_THREAD_LAYOUT=1 default, KYTY_THREAD_RT opt-in (0 default)',
        'MastaG b80e0b8/7a9d909 + Superkeka 23f827df/d61859794 + g_acm_fft_slots fix: ACM spectral decoding, LRU caps, ITU-R BS.775 stereo fold-down',
        'Per-game zswap shrinker control (Auto/Enabled/Disabled) with opt-in kyty-zswap-helper lease service and UI status',
        'Developer settings for CPU scheduling, VA batching, AMM memory management, kept-part remap, PlayGo, and live kernel capabilities',
        'Bundled, executable-verified cheats (all off by default) for 5 titles including 12 verified VI-Patch 1.9.4 entries',
        'KYL4 archive scanner pure-Python LZ4 fallback (ff208a4) and upstream stability fixes (gamepad remap, SDL pad stall, save sync, POSIX rename, CPU limits)',
    ]
    (APPDIR / 'BUILD-MANIFEST.json').write_text(json.dumps(m, indent=2) + '\n')
    for p in list(APPDIR.rglob('__pycache__')):
        shutil.rmtree(p)
    print('staged', APPDIR, 'from', commit[:12])


if __name__ == '__main__':
    main()
