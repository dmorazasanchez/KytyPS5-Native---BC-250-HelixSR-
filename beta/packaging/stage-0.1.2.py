#!/usr/bin/env python3
"""Stage KytyPS5 Native BC-250 0.1.2 from the verified 0.1.1 AppDir.

Changes against 0.1.1:
- backends: kyty_emulator_native and kyty_emulator_gta_vi = kyty-0.1.2-fast,
  kyty_emulator_archive_compat = kyty-0.1.2-serial (built with KYTY_PORTABLE_LIBM=ON, GLIBC <= 2.38);
- C++ core: PS-button Hardware Centre (Page::Hardware), truthful BC-250 HostStats,
  extended performanceOverlay (Rendered vs Displayed FPS, p50/p95/p99, VA/Archive waits,
  measured Helix/FG GPU ms, opt-in 1 Hz CSV telemetry), Marvel's Wolverine (PPSA03671 01.001.005)
  13-setting live graphics menu, opt-in Superkeka aee64fc display vblank lead (KYTY_VBLANK_LEAD_MS,
  default 0 ms / Off), lazy-init 32 MiB shader patch arena, ASTRO BOT hardware LOD & 1440p->4K Quality
  default without FG, Linux 7.3 bc250-amdgpu patch, PlayGo chunk fix, audio CPU isolation, external
  mlock2, SAROS opt-in KFD map flush & atomic align, ACM reverb cache pruning + AcmPages mmap,
  ZArchive fast-KYL4 overflow guard & fixed zarchive-io-profile.patch;
- Rebuilt launcher: Auto-Update & HelixSR/DLSS GUI, Hardware Centre + bounded
  cyan-skillfish-governor D-Bus controls, Integrated Folder/ZAR/KYL4 Archive Converter,
  Automatic Trusted Patch Updater with provenance/rollback, Crash Diagnosis & Safe Recovery,
  Save Backup/Rollback & Sanitized Local Profile Share, BC-250 AutoTune & Graphics Lab,
  Marvel's Wolverine Graphics Settings profile, and Developer opt-in KYTY_VBLANK_LEAD_MS control;
- Updated AppRun, doctor.py (bc250-fixes 1-6 read-only audit), updater.py, setup-helix-dlss.sh,
  title defaults (incl. ASTRO BOT PPSA21567.json & SAROS PPSA07631.json), docs, and third-party license ledger.
"""
import hashlib
import json
import os
import shutil
import subprocess as sp
from pathlib import Path

HOME = Path.home()
BASE = Path(os.environ.get('KYTY_BETA_BASE') or (HOME / 'kyty/build/release-0.1.2-test-20261207'))
SRC_APPDIR = Path(os.environ.get('KYTY_SRC_APPDIR') or (HOME / 'kyty/build/release-0.1.1-final-20261206/work/KytyPS5-Beta.AppDir'))
APPDIR = Path(os.environ.get('KYTY_STAGE_APPDIR') or (BASE / 'work/KytyPS5-Beta.AppDir'))
REPO = Path(os.environ.get('KYTY_REPO') or Path(__file__).resolve().parents[2])
CORES = Path(os.environ.get('KYTY_CORES_DIR') or (BASE / 'cores'))
LAUNCHER_BUILD = Path(os.environ.get('KYTY_LAUNCHER_BUILD') or (BASE / 'launcher-work/artifacts/bin/Release/net10.0/linux-x64'))
VERSION = os.environ.get('KYTY_VERSION') or '0.1.2'


def digest(p: Path) -> str:
    with p.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def put(src: Path, dst: Path, mode=None):
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_symlink() or dst.exists():
        dst.unlink()
    shutil.copy2(src, dst)
    if mode is not None:
        dst.chmod(mode)


def main():
    assert (SRC_APPDIR / 'VERSION').read_text().strip() == '0.1.1', f'Expected 0.1.1 base AppDir at {SRC_APPDIR}'
    if APPDIR.exists():
        shutil.rmtree(APPDIR)
    APPDIR.parent.mkdir(parents=True, exist_ok=True)
    sp.run(['cp', '-a', '--reflink=auto', str(SRC_APPDIR), str(APPDIR)], check=True)
    for d in [APPDIR, *[p for p in APPDIR.rglob('*') if p.is_dir() and not p.is_symlink()]]:
        d.chmod(0o755)

    commit = sp.check_output(['git', 'rev-parse', 'HEAD'], cwd=REPO, text=True).strip()
    dirty = sp.run(['git', 'diff', '--quiet', 'HEAD', '--', 'src', 'beta', 'tools', '3rdparty'], cwd=REPO).returncode != 0
    if dirty and os.environ.get('KYTY_ALLOW_DIRTY') != '1':
        raise SystemExit('worktree has uncommitted src/beta/tools/3rdparty changes (set KYTY_ALLOW_DIRTY=1 for test staging)')

    elf = APPDIR / 'emulator/elf'
    fast = CORES / 'kyty-0.1.2-fast'
    serial = CORES / 'kyty-0.1.2-serial'
    assert fast.is_file(), f'Missing fast core: {fast}'
    assert serial.is_file(), f'Missing serial core: {serial}'
    for name, src in (
        ('kyty_emulator_native', fast),
        ('kyty_emulator_gta_vi', fast),
        ('kyty_emulator_archive_compat', serial),
    ):
        put(src, elf / name, 0o755)

    pk = REPO / 'beta/packaging'
    for name in (
        'AppRun', 'install-system.py', 'doctor.py', 'selector-relocated.sh', 'prepare-runtime.py',
        'runtime-implementation.py', 'runtime-selector.sh', 'runtime-settings.json',
        'updater.py', 'setup-helix-dlss.sh',
    ):
        put(pk / name, APPDIR / name, 0o755 if (name == 'AppRun' or name.endswith(('.sh', '.py'))) else 0o644)
    # Sync Dedicated PS5 Gaming Mode session templates (includes fixed-refresh default & opt-in compositor config)
    sess_src = pk / 'system/session'
    sess_dst = APPDIR / 'system/session'
    if sess_src.is_dir():
        for f in sorted(sess_src.iterdir()):
            if f.is_file():
                put(f, sess_dst / f.name, 0o755 if os.access(f, os.X_OK) else 0o644)
    put(pk / 'THIRD-PARTY.md', APPDIR / 'licenses/THIRD-PARTY.md', 0o644)
    if (REPO / 'docs/THIRD-PARTY-LICENSES-0.1.2.md').is_file():
        put(REPO / 'docs/THIRD-PARTY-LICENSES-0.1.2.md', APPDIR / 'licenses/THIRD-PARTY-LICENSES-0.1.2.md', 0o644)
    if (REPO / 'docs/DEV-0.1.2-FEATURES.md').is_file():
        put(REPO / 'docs/DEV-0.1.2-FEATURES.md', APPDIR / 'DEV-0.1.2-FEATURES.md', 0o644)

    # Sync upscaler scanner verbatim from repo
    scan_src = REPO / 'tools/upscaler-scan'
    scan_dst = APPDIR / 'tools/upscaler-scan'
    for f in sorted(scan_src.rglob('*')):
        rel = f.relative_to(scan_src)
        if f.is_file() and rel.parts[0] != 'tests' and '__pycache__' not in rel.parts and f.name != '.gitignore':
            mode = 0o755 if (f.name in ('kyty-upscaler-scan', 'kyty-render-preset') or os.access(f, os.X_OK)) else 0o644
            put(f, scan_dst / rel, mode)

    # Rebuilt 0.1.2 launcher
    assert (LAUNCHER_BUILD / 'KytyPS5.dll').is_file(), f'Missing launcher build at {LAUNCHER_BUILD}'
    for name in ('KytyPS5', 'KytyPS5.dll', 'KytyPS5.deps.json', 'KytyPS5.runtimeconfig.json'):
        src = LAUNCHER_BUILD / name
        if src.is_file():
            put(src, APPDIR / 'launcher' / name, 0o755 if name == 'KytyPS5' else 0o644)
    if (LAUNCHER_BUILD / 'KytyPS5.deps.json').is_file():
        put(LAUNCHER_BUILD / 'KytyPS5.deps.json', APPDIR / 'licenses/KytyPS5.deps.json', 0o644)

    # Patches, title profiles, and title defaults (includes SAROS PPSA07631.json)
    shutil.rmtree(APPDIR / 'patches')
    for f in sorted((REPO / 'beta/patches').glob('*.json')):
        put(f, APPDIR / 'patches' / f.name, 0o644)
    for f in sorted((REPO / 'beta/title-profiles').iterdir()):
        put(f, APPDIR / 'upscalers/title-profiles' / f.name, 0o755 if f.suffix == '.py' else 0o644)
    for f in sorted((REPO / 'beta/title-defaults').glob('*.json')):
        put(f, APPDIR / 'title-defaults' / f.name, 0o644)

    for name in ('README.md', 'CHANGELOG.md', 'RELEASE-NOTES.md', 'VALIDATION-0.1.2.md'):
        if (REPO / name).is_file():
            put(REPO / name, APPDIR / name, 0o644)
    for doc_name in ('INSTALLATION.md', 'GRAPHICS.md', 'PERFORMANCE.md', 'COMPATIBILITY.md', 'TROUBLESHOOTING.md', 'BUILD.md'):
        if (REPO / 'docs' / doc_name).is_file():
            put(REPO / 'docs' / doc_name, APPDIR / 'docs' / doc_name, 0o644)
    # Remove stale 0.1.0/0.1.1 validation report if inherited from base AppDir
    for stale_val in ('VALIDATION.md', 'VALIDATION-0.1.1.md'):
        p_stale = APPDIR / stale_val
        if p_stale.exists():
            p_stale.unlink()
    (APPDIR / 'VERSION').write_text(VERSION + '\n')

    m = json.loads((APPDIR / 'BUILD-MANIFEST.json').read_text())
    prev_version = m.get('version', '0.1.1')
    prev_backends = {k: v['sha256'] for k, v in m['backends'].items()}
    branch = sp.check_output(['git', 'rev-parse', '--abbrev-ref', 'HEAD'], cwd=REPO, text=True).strip()
    full_commit = commit + ('-dirty' if dirty else '')
    m['version'] = VERSION
    m['display_name'] = f'KytyPS5 Native BC-250 {VERSION}'
    m['development_line'] = os.environ.get('KYTY_DEVELOPMENT_LINE') or branch
    m['status'] = os.environ.get('KYTY_MANIFEST_STATUS') or 'pre-release candidate (local BC-250 validation)'
    m['source_commit'] = full_commit
    m['emulator_commit'] = full_commit
    m['upstream'] = 'https://github.com/superkeka/KytyPS5-Native'
    m['fork_repository'] = 'https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-'
    m['build_method'] = (
        'Consolidated fast (KYTY_ZARCHIVE_FAST=ON) and serial (KYTY_ZARCHIVE_FAST=OFF) cores compiled '
        'from committed source with Clang + KYTY_PORTABLE_LIBM=ON (max GLIBC_2.38); Avalonia launcher '
        'rebuilt with .NET 10 SDK (framework-dependent against bundled runtime); compatibility upscaler, '
        'legacy fast/audio, reference engines, zswap/lodhw/hlx helpers, .NET, Python, and MAKO layer '
        'inherited unchanged from verified 0.1.1 AppDir.'
    )
    m['previous_release'] = {
        'version': prev_version,
        'manifest_backends': prev_backends,
    }

    # Update rebuilt consolidated cores; keep inherited backend origins strictly truthful (never claim rebuilt).
    rebuilt_backends = {
        'kyty_emulator_native': (
            fast,
            f'{VERSION} fast core rebuilt from {full_commit[:12]} (KYTY_ZARCHIVE_FAST=ON, KYTY_PORTABLE_LIBM=ON): '
            'PS Hardware Centre, extended performanceOverlay + CSV telemetry, Marvel\'s Wolverine live graphics menu, '
            'opt-in Superkeka aee64fc vblank lead, VRR/FG pacing coexistence, AudioOut2 pad-speaker & DualSense L->R '
            'speaker fixes, lazy-init 32 MiB shader patch arena, Linux 7.3 bc250-amdgpu, PlayGo, audio CPU isolation, '
            'external mlock2, SAROS opt-in flags, ACM pruning/mmap + FFT block-0 cap, ZArchive fast-KYL4 overflow guard',
        ),
        'kyty_emulator_gta_vi': (fast, 'same rebuilt executable as kyty_emulator_native'),
        'kyty_emulator_archive_compat': (
            serial,
            f'{VERSION} serial core rebuilt from {full_commit[:12]} (KYTY_ZARCHIVE_FAST=OFF, KYTY_PORTABLE_LIBM=ON): '
            'consolidated BC-250 core with serial ZArchive/KYL4 reader',
        ),
    }
    for name, (src, origin) in rebuilt_backends.items():
        m['backends'][name] = dict(m['backends'].get(name, {}), sha256=digest(src), origin=origin, provenance='rebuilt_in_0_1_2')

    # Recompute exact SHA-256 of every inherited backend on disk and label provenance explicitly.
    for name, meta in list(m['backends'].items()):
        if name in rebuilt_backends:
            continue
        p_elf = elf / name
        real_sha = digest(p_elf.resolve()) if p_elf.exists() else meta.get('sha256')
        meta['sha256'] = real_sha
        meta['provenance'] = 'inherited_unchanged_from_0_1_1'
        m['backends'][name] = meta

    # Recompute exact digests of all non-backend components from the actual staged files (never keep stale 0.1.0 hashes).
    m['launcher_sha256'] = digest(APPDIR / 'launcher/KytyPS5')
    m['launcher_dll_sha256'] = digest(APPDIR / 'launcher/KytyPS5.dll')
    m['hlx_helper_sha256'] = digest(APPDIR / 'upscalers/helper/hlx_server.exe.so')
    m['lod_helper_sha256'] = digest(APPDIR / 'system/kyty-lodhw')
    m['zswap_helper_sha256'] = digest(APPDIR / 'system/kyty-zswap-helper')
    m['zswap_lease_sha256'] = digest(APPDIR / 'bin/kyty-zswap-lease')
    m['updater_py_sha256'] = digest(APPDIR / 'updater.py')
    m['doctor_py_sha256'] = digest(APPDIR / 'doctor.py')
    runtime_env = os.environ.get('KYTY_APPIMAGE_RUNTIME')
    if runtime_env and Path(runtime_env).is_file():
        m['appimage_runtime_sha256'] = digest(Path(runtime_env))
    else:
        m['appimage_runtime_sha256'] = None

    m['component_provenance'] = {
        'rebuilt_in_0_1_2': {
            'kyty_emulator_native': m['backends']['kyty_emulator_native']['sha256'],
            'kyty_emulator_gta_vi': m['backends']['kyty_emulator_gta_vi']['sha256'],
            'kyty_emulator_archive_compat': m['backends']['kyty_emulator_archive_compat']['sha256'],
            'launcher/KytyPS5': m['launcher_sha256'],
            'launcher/KytyPS5.dll': m['launcher_dll_sha256'],
            'packaging_and_session_scripts': f'git {full_commit[:12]} (AppRun, selector-relocated.sh, install-system.py, system/session/*, doctor.py, updater.py, prepare-runtime.py)',
        },
        'inherited_unchanged_from_0_1_1': {
            'kyty_emulator_auto_upscaler_family': {
                'sha256': m['backends']['kyty_emulator_auto_upscaler']['sha256'],
                'aliases': ['kyty_emulator_auto_upscaler', 'kyty_emulator_astro', 'kyty_emulator_launcher_taa_fg', 'kyty_emulator_native_upscaler', 'kyty_emulator_upscaling'],
                'origin': 'Inherited unchanged from 0.1.1 / Beta 16 AppDir (pre-Nov-26 build; lacks yu17wG8L5FI)',
            },
            'kyty_emulator_legacy_beta11_family': {
                'kyty_emulator_fast': m['backends']['kyty_emulator_fast']['sha256'],
                'kyty_emulator_fast_guard': m['backends']['kyty_emulator_fast_guard']['sha256'],
                'kyty_emulator_audio': m['backends']['kyty_emulator_audio']['sha256'],
                'origin': 'Inherited unchanged from 0.1.1 / Beta 11 retained compatibility routes',
            },
            'reference_engines': {
                'kyty_emulator_mastag_reference': m['backends']['kyty_emulator_mastag_reference']['sha256'],
                'kyty_emulator_superkeka-dev_reference': m['backends']['kyty_emulator_superkeka-dev_reference']['sha256'],
                'origin': 'Inherited unchanged from 0.1.1 / Beta 16 reference executables',
            },
            'helpers_and_runtimes': {
                'upscalers/helper/hlx_server.exe.so': m['hlx_helper_sha256'],
                'system/kyty-lodhw': m['lod_helper_sha256'],
                'system/kyty-zswap-helper': m['zswap_helper_sha256'],
                'bin/kyty-zswap-lease': m['zswap_lease_sha256'],
                'note': 'Bundled .NET 10 runtime, Python 3.14, FFmpeg, MAKO 4.6.0 layer, and helper ELFs inherited unchanged from 0.1.1 AppDir',
            },
        },
    }
    m['abi'] = {
        'rebuilt_consolidated_cores_max_glibc': '2.38',
        'complete_package_max_glibc': '2.44',
        'complete_package_max_glibcxx': '3.4.35',
        'complete_package_max_cxxabi': '1.3.13',
        'note': 'Higher package floor comes from inherited compatibility/reference executables and bundled runtime libraries; see ELF-ABI.json.',
    }
    m['validation_status'] = {
        'report': 'VALIDATION-0.1.2.md',
        'host': 'AMD BC-250 (GFX1013), CachyOS kernel 7.3.7-2.481-cachyos-bc250, 16 GB unified RAM (512 MiB VRAM / 14 GiB GTT)',
        'automated_unit_and_package_checks': 'verified (see VALIDATION-0.1.2.md)',
        'live_bc250_validation': 'verified locally on isolated XDG with copied saves (see VALIDATION-0.1.2.md)',
    }
    m['publication_blockers'] = [
        'Unresolved exact source-to-object mapping and link inputs for the inherited Beta 16 compatibility graphics binary (kyty_emulator_auto_upscaler / astro / launcher_taa_fg / upscaling, sha256 ce11e3343764...)',
        'Unresolved exact source-to-object mapping for inherited Beta 11 legacy compatibility binaries (kyty_emulator_fast / fast_guard / audio / guard)',
        'Decky plugin distribution requires attaching the synchronized KytyPS5-Native-BC-250-0.1.2-Decky.zip alongside tag v0.1.2 (AppImage alone does not resolve DeckyHub version mismatch #6)',
    ]
    m['changes_0_1_2'] = [
        'ASTRO BOT (PPSA21567) performance fix: removed Dec-1 CPU LOD-bank scan override (restoring kyty-lodhw hardware LOD reports, ~2x in-level FPS recovery), lazy-init 32 MiB shader patch arena (0 MiB pinned when 0 shaders patched), fixed 1440p HLX output scaling guard, and set out-of-the-box default to HLX FSR 4 Quality (1440p -> 4K) with Frame Generation Off',
        'Demon\'s Souls (PPSA01341 01.007.000) promoted to consolidated 0.1.2 core by default: controlled BC-250 A/B verified locked 29.96 -> 59.94 FPS (fg_pct=49.98%, zswap N->Y->N, 0 faults) vs 0.1.0 compat FG memory pause (KYTYPS5_LEGACY_UPSCALER_BACKEND=1 preserves 0.1.0 fallback)',
        'Marvel\'s Wolverine (PPSA03671 01.001.005) consolidated 0.1.2 core promotion & live Graphics Settings menu: resolved AMM<->APR cross-queue deadlock (KYTY_AMM_APR_ORDER=0) unlocking Helix FSR 4 + FSR 3 FG (29.99 -> 59.99 FPS, 0 failures) alongside 13 verified live renderer controls across 4 categories, Hardware Centre, and extended overlay',
        'Presentation & VRR/Gaming Mode fixes: opt-in Superkeka aee64fc display vblank lead (KYTY_VBLANK_LEAD_MS, default 0 ms / Off), pause VRR pacing automatically while native FSR 3 FG is active (#3) + forward KYTY_VRR, and default Dedicated PS5 Gaming Mode Gamescope DRM to fixed refresh with opt-in --adaptive-sync/--force-composition/--disable-layers (#8)',
        'Audio & crash diagnostics fixes: AudioOut2 pad-speaker/vibration controller output state + DualSense left-to-right mono speaker mirror + ACM FFT block-0 cap (#7); classify exit-65 guest faults/unresolved imports ahead of missing_path in CrashDiagnostics (#5)',
        'Decky plugin metadata synchronization: plugin.json + package.json + RELEASE aligned to 0.1.2 with reproducible pnpm frozen-lockfile packager (#6)',
        'Upstream Superkeka/MastaG fixes: Linux 7.3 bc250-amdgpu, PlayGo missing chunk list, audio CPU isolation, external userptr mlock2, lazy-init 32 MiB shader patch arena, SAROS opt-in KFD map flush & atomic align (PPSA07631.json), ACM reverb pruning & AcmPages mmap, ZArchive overflow/patch hardening',
        'Auto-Update & HelixSR/HLX DLSS Build GUI (updater.py + AppRun relaunch handoff + Avalonia UI, SHA-256 verification, rollback, explicit DLSS consent)',
        'Hardware Centre in both Launcher GUI and PS-button in-game menu with truthful BC-250 sensor sanitization and read-only-by-default bounded cyan-skillfish-governor D-Bus integration',
        'Extended performanceOverlay: Rendered vs Displayed FPS, p50/p95/p99 frametimes, VA/Archive waits, measured Helix/FG GPU ms, opt-in 1 Hz CSV telemetry',
        'Integrated Folder/ZAR/KYL4 Archive Converter with SHA-256 verification, direct ZAR<->KYL4 transcode, cancellation, and profile/Steam shortcut migration preserving appid',
        'Automatic Trusted Patch Updater (allowlisted sources, Title ID/version/eboot SHA-256, preview, toggle preservation, rollback) & Crash Diagnosis / Per-Game Safe Launch / Redacted Local Reports',
        'Read-only MastaG bc250-fixes 1-6 audit in doctor.py (min_ttl_ms, compact_unevictable_allowed, memlock, governor, 12T/14T/16T CPU topology)',
        'Save Backup/Rollback (SHA-256 zip + pre-restore safety backup) & Sanitized Local Profile Export/Import',
        'BC-250 Game-Specific AutoTune (measured trace analysis, conservative reversible memory/preset recommendations respecting per-title policies) & Graphics Lab (A/B screenshot + frametime comparison)',
    ]
    (APPDIR / 'BUILD-MANIFEST.json').write_text(json.dumps(m, indent=2) + '\n')
    for p in list(APPDIR.rglob('__pycache__')):
        shutil.rmtree(p)
    print(f'staged {APPDIR} (version={VERSION}, commit={commit[:12]})')


if __name__ == '__main__':
    main()
