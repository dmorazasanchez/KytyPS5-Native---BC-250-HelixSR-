#!/usr/bin/env python3
from pathlib import Path
import hashlib, json, os, shutil, subprocess, tempfile
# KYTY_BETA_BASE: the release work directory (work/KytyPS5-Beta.AppDir, validation/) when it is not this tree.
base = Path(os.environ.get('KYTY_BETA_BASE') or Path(__file__).resolve().parent.parent)
repo = Path(__file__).resolve().parents[2]
bundle = base / 'work/KytyPS5-Beta.AppDir'
checks = []
def check(ok, name):
    if not ok:
        if os.environ.get('KYTY_CHECK_CONTINUE') == '1':  # compare two packages: list every failure
            print('FAIL ' + name, flush=True)
            return
        raise AssertionError(name)
    checks.append(name)
    print('PASS ' + name, flush=True)

manifest = json.loads((bundle / 'BUILD-MANIFEST.json').read_text())
for name, info in manifest['backends'].items():
    check(hashlib.file_digest((bundle / 'emulator/elf' / name).open('rb'),'sha256').hexdigest() == info['sha256'], 'Unchanged backend: ' + name)
for f in bundle.rglob('*'):
    if f.is_symlink():
        check(not os.path.isabs(os.readlink(f)) and f.exists(), 'Relocatable symlink: ' + str(f.relative_to(bundle))) if os.path.isabs(os.readlink(f)) or not f.exists() else None
check(all(not os.path.isabs(os.readlink(f)) and f.exists() for f in bundle.rglob('*') if f.is_symlink()), 'All runtime symlinks are relative and resolve')
for f in (bundle / 'patches').glob('*.json'):
    p = json.loads(f.read_text())
    check(all(not m.get('enabled') for m in p['mods']), 'Cheats initially disabled: ' + f.name)
for f in [bundle/'AppRun', bundle/'runtime-selector.sh', bundle/'selector-relocated.sh']:
    check('/home/david' not in f.read_text(), 'No developer path in ' + f.name)
    subprocess.run(['bash','-n',str(f)],check=True)
# Every text file this project ships (not the bundled third-party trees): no home folder of the machine that built it.
own_text = [f for f in bundle.rglob('*') if f.is_file() and not f.is_symlink() and f.suffix in ('.json', '.sh', '.py', '.md', '.txt', '.desktop', '.ini')
            and not any(p in ('python', 'proton', 'dotnet', 'runtime', 'licenses', 'launcher', 'framegen', 'system') for p in f.relative_to(bundle).parts[:1])]
leaks = [str(f.relative_to(bundle)) for f in own_text if '/home/' in f.read_text(errors='replace')]
check(not leaks, 'No home-folder path in the package\'s own text files (' + str(len(own_text)) + ' files)' + (': ' + ', '.join(leaks[:5]) if leaks else ''))
# The upscaler backends carry the developer's HLX folder and Proton only as fallbacks: the selector must always set both.
selector_text = (bundle / 'selector-relocated.sh').read_text()
check('export KYTY_HLX_HOME="$beta_data/upscalers"' in selector_text and
      'export KYTY_HLX_PROTON="${KYTY_HLX_PROTON:-$KYTY_HLX_HOME/proton}"' in selector_text,
      'The selector gives the emulator the package\'s HLX folder and Proton')
with tempfile.TemporaryDirectory(prefix='kyty-beta-package-') as temp:
    temp = Path(temp)
    env = os.environ.copy()
    env.update(KYTYPS5_BUNDLE_ROOT=str(bundle),KYTYPS5_DATA_ROOT=str(temp/'data'),KYTYPS5_CONFIG_ROOT=str(temp/'config'),KYTYPS5_PROFILE_ROOT=str(temp/'profiles'),PATH=str(bundle/'bin')+':'+env['PATH'])
    subprocess.run([str(bundle/'bin/python3'),str(bundle/'prepare-runtime.py'),'--init'],env=env,check=True)
    profile = temp/'profile.json'
    scanner = temp/'scanner'
    scanner.write_text('import sys\nprint(' + repr(str(profile)) + ')\n')
    env.update(KYTYPS5_UPSCALER_SCANNER=str(scanner),KYTY_EMULATOR_SELECTOR_DRY_RUN='1',KYTY_NATIVE_GPU_PM4_MODE='upstream')
    def route(extra, name, binary, contains=(), absent=(), args=None):
        e = env.copy(); e.update(extra)
        r = subprocess.run([str(bundle/'selector-relocated.sh'),*(args or ['--game',str(temp/'missing/eboot.bin')])],env=e,text=True,capture_output=True)
        check(r.returncode == 0, name + ' exits successfully: ' + r.stderr[-200:] if r.returncode else name + ' exits successfully')
        check('Executable: '+str(bundle/'emulator'/binary) in r.stdout, name + ' selects ' + binary)
        missing = [s for s in contains if s not in r.stdout] + ['not ' + s for s in absent if s in r.stdout]
        check(not missing, name + ' settings propagate' + (': ' + ', '.join(missing) if missing else ''))
    route({}, 'Native', 'kyty_emulator_native', absent=['KYTY_FLIP_RATE='])
    route({'KYTY_FLIP_RATE': '0'}, 'Native opt-in flip divider', 'kyty_emulator_native', ['KYTY_FLIP_RATE=0'])
    route({'KYTY_FLIP_RATE': '01'}, 'Native invalid flip divider', 'kyty_emulator_native', absent=['KYTY_FLIP_RATE='])
    route({'KYTY_FLIP_RATE': '2', 'KYTYPS5_ARCHIVE_READER': 'compatibility'}, 'Serial opt-in flip divider',
          'kyty_emulator_archive_compat', ['KYTY_FLIP_RATE=2'])
    route({'KYTY_FLIP_RATE': '1', 'KYTYPS5_SAFE_LAUNCH': '1', 'KYTY_NATIVE_GPU_PM4_MODE': 'fast'},
          'Safe launch strips flip divider', 'kyty_emulator_archive_compat', absent=['KYTY_FLIP_RATE='])
    stream_options = {'KYTY_NATIVE_GPU_STREAM_SLICE_DW': '20480', 'KYTY_NATIVE_GPU_STREAM_SLICE_WORK': '240',
                      'KYTY_NATIVE_GPU_STREAM_SLICE_MS10': '40', 'KYTY_NATIVE_GPU_STREAM_YIELD': '1',
                      'KYTY_NATIVE_GPU_CTX_PRIORITY': 'very_low'}
    route(stream_options, 'Native opt-in stream controls', 'kyty_emulator_native',
          [f'{name}={value}' for name, value in stream_options.items()])
    route(dict.fromkeys(stream_options, 'invalid'), 'Native invalid stream controls', 'kyty_emulator_native',
          absent=[f'{name}=' for name in stream_options])
    route({'KYTY_TELEMETRY_LOG': '/tmp/tel.csv', 'KYTY_FRAME_TIMES': '/tmp/ft.csv', 'KYTY_HLX_TIMING': '1',
           'KYTY_VBLANK_LEAD_MS': '6',
           'KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP': '3', 'KYTY_NATIVE_GPU_ATOMIC_ALIGN': 'auto'},
          '0.1.2 opt-in telemetry, vblank lead & SAROS flags', 'kyty_emulator_native',
          ['KYTY_TELEMETRY_LOG=/tmp/tel.csv', 'KYTY_FRAME_TIMES=/tmp/ft.csv', 'KYTY_HLX_TIMING=1',
           'KYTY_VBLANK_LEAD_MS=6',
           'KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP=3', 'KYTY_NATIVE_GPU_ATOMIC_ALIGN=auto'])
    # Reproduce Gamescope's display property independently of the host compositor.
    test_bin = temp/'bin'
    test_bin.mkdir()
    xprop = test_bin/'xprop'
    xprop.write_text('#!/bin/sh\nprintf "GAMESCOPE_DISPLAY_HDR_ENABLED(CARDINAL) = %s\\n" "$TEST_HDR"\n')
    xprop.chmod(0o755)
    steam = {'PATH': str(test_bin)+':'+env['PATH'], 'DISPLAY': ':1', 'TEST_HDR': '1',
             'XDG_RUNTIME_DIR': str(temp), 'XDG_CONFIG_HOME': str(temp/'config'),
             'GAMESCOPE_WAYLAND_DISPLAY': 'gamescope-0', 'KYTYPS5_LABWC_CONFIG': '', 'KYTYPS5_HDR_MODE': 'auto'}
    hdr_arg = ['Argument: --hdr\n']
    route(steam, 'Gamescope HDR output', 'kyty_emulator_native', hdr_arg)
    route(dict(steam, TEST_HDR='0'), 'Gamescope SDR output', 'kyty_emulator_native', absent=hdr_arg)
    route(dict(steam, KYTYPS5_HDR_MODE='0'), 'Saved HDR Off', 'kyty_emulator_native', absent=hdr_arg)
    route(dict(steam, GAMESCOPE_WAYLAND_DISPLAY=''), 'Missing Gamescope socket name', 'kyty_emulator_native', absent=hdr_arg)
    (temp/'gamescope-environment').write_text('GAMESCOPE_WAYLAND_DISPLAY=gamescope-0\n')
    route(dict(steam, GAMESCOPE_WAYLAND_DISPLAY=''), 'Gamescope session socket discovery', 'kyty_emulator_native', hdr_arg)
    flags = temp/'config/KytyPS5-Native'
    flags.mkdir(parents=True)
    (flags/'hdr').touch()
    route(steam, 'Legacy HDR marker', 'kyty_emulator_native', hdr_arg)
    (flags/'sdr').touch()
    route(steam, 'Decky SDR opt-out', 'kyty_emulator_native', absent=hdr_arg)
    route(dict(steam, KYTYPS5_HDR_MODE='1'), 'Explicit game HDR On', 'kyty_emulator_native',
          hdr_arg, args=['--game', str(temp/'eboot.bin'), '--hdr'])
    route(dict(steam, KYTYPS5_LABWC_CONFIG='rc.xml'), 'Labwc automatic HDR', 'kyty_emulator_native', hdr_arg)
    route(dict(steam, KYTYPS5_LABWC_CONFIG='rc.xml', KYTYPS5_HDR_MODE='0'), 'Labwc saved HDR Off', 'kyty_emulator_native', absent=hdr_arg)
    route(steam, 'Gamescope non-game command', 'kyty_emulator_native', absent=hdr_arg, args=['--help'])
    route({'KYTY_NATIVE_GPU_PM4_MODE':'fast'}, 'Legacy Fast', 'kyty_emulator_fast')
    for adapter,legacy in [('fsr3_description_v1','kyty_emulator_auto_upscaler'),('taa_paths_v1','kyty_emulator_launcher_taa_fg')]:
        profile.write_text(json.dumps({'capabilities':{'upscaler':{'state':'available'},'frame_generation':{'state':'available'}},'runtime':{'adapter':adapter}}))
        extra={'KYTY_NATIVE_UPSCALER_BUILD':'1','KYTY_UPSCALER':'game','KYTY_FRAMEGEN':'fsr3'}
        route(extra, adapter, 'kyty_emulator_native', ['KYTY_FRAMEGEN=fsr3', 'KYTY_HLX_EARLY_RELEASE=1', 'KYTY_HLX_EARLY_START=1'])
        route(dict(extra, KYTYPS5_LEGACY_UPSCALER_BACKEND='1'), adapter + ' (0.1.0 routing)', legacy, ['KYTY_FRAMEGEN=fsr3'],
              ['KYTY_HLX_EARLY_RELEASE=1'])
        route(dict(extra, KYTYPS5_HLX_EARLY='0'), adapter + ' (Helix hand-off off)', 'kyty_emulator_native', absent=['KYTY_HLX_EARLY_START=1'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA01341'),
          "Demon's Souls default consolidated backend", 'kyty_emulator_native', ['KYTY_HLX_EARLY_START=1'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA01341', KYTY_DEMONS_SCREAM_ASSERT_RECOVERY='1'),
          'Recovery after TAA selection (consolidated)', 'kyty_emulator_native',
          ['KYTY_DEMONS_SCREAM_ASSERT_RECOVERY=1', 'KYTY_HLX_EARLY_START=1'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA01341', KYTY_DEMONS_SCREAM_ASSERT_RECOVERY='0'),
          'Recovery Off (consolidated)', 'kyty_emulator_native',
          ['KYTY_HLX_EARLY_START=1'], absent=['KYTY_DEMONS_SCREAM_ASSERT_RECOVERY=1'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA01341', KYTYPS5_LEGACY_UPSCALER_BACKEND='1'),
          "Demon's Souls optional 0.1.0 legacy routing fallback", 'kyty_emulator_launcher_taa_fg',
          ['KYTY_FRAMEGEN=fsr3'], ['KYTY_HLX_EARLY_START=1'])
    tested = next(p for p in (bundle/'upscalers/title-profiles').glob('PPSA03671-*.json') if not p.name.endswith('.calibration.json'))
    profile.write_bytes(tested.read_bytes())
    for width, height in [('2560', '1440'), ('3200', '1800')]:
        route(dict(extra, KYTY_BC250_TITLE_ID='PPSA03671', KYTY_UPSCALE_OUTPUT=height),
              f'Wolverine {height}p display (consolidated core + AMM/APR deadlock fix)', 'kyty_emulator_native',
              ['KYTY_AMM_APR_ORDER=0', 'KYTY_NATIVE_GPU_POPS_SLEEP=64', 'KYTY_NATIVE_GPU_SPIN_PACER=skip', 'KYTY_HLX_EARLY_START=1',
               f'Argument: --screen-width\nArgument: {width}', f'Argument: --screen-height\nArgument: {height}'],
              ['KYTY_UPSCALE_OUTPUT=', 'Argument: 3840', 'Argument: 2160'],
              args=['--game', str(temp/'eboot.bin'), '--screen-width', '3840', '--screen-height', '2160'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA03671', KYTY_AMM_APR_ORDER='1', KYTY_NATIVE_GPU_POPS_SLEEP='0', KYTY_NATIVE_GPU_SPIN_PACER='keep'),
          'Wolverine preserves explicit KYTY_AMM_APR_ORDER override', 'kyty_emulator_native',
          ['KYTY_AMM_APR_ORDER=1', 'KYTY_NATIVE_GPU_POPS_SLEEP=0', 'KYTY_NATIVE_GPU_SPIN_PACER=keep'], ['KYTY_AMM_APR_ORDER=0', 'KYTY_NATIVE_GPU_POPS_SLEEP=64'])
    route(dict(extra, KYTY_VRR='0'),
          'Consolidated core preserves explicit KYTY_VRR override', 'kyty_emulator_native',
          ['KYTY_VRR=0'])
    route(dict(extra, KYTY_BC250_TITLE_ID='PPSA03671', KYTYPS5_LEGACY_UPSCALER_BACKEND='1'),
          'Wolverine optional 0.1.0 legacy routing fallback', 'kyty_emulator_auto_upscaler',
          ['KYTY_FRAMEGEN=fsr3'], ['KYTY_HLX_EARLY_START=1'])
    # Stage temporary HLX/Proton stubs inside the test data root so HLX routes are exercised without bundling DLLs.
    hlx_stub_proton = temp/'data/upscalers/proton/bin'
    hlx_stub_proton.mkdir(parents=True, exist_ok=True)
    (hlx_stub_proton/'wine').write_text('#!/bin/sh\nexit 0\n')
    (hlx_stub_proton/'wine').chmod(0o755)
    hlx_stub_dlls = temp/'data/upscalers/dlls/hlx'
    hlx_stub_dlls.mkdir(parents=True, exist_ok=True)
    (hlx_stub_dlls/'amd_fidelityfx_upscaler_dx12.dll').write_bytes(b'stub')
    (hlx_stub_dlls/'amd_fidelityfx_upscaler_vk.dll').write_bytes(b'stub')
    tested_gta = bundle/'upscalers/title-profiles/PPSA38500-01.002.001-4a8b2d1dc72d.json'
    game = json.loads(tested_gta.read_text())['game']
    profile.write_text(json.dumps({'game': game}))
    gta = dict(extra, KYTY_BC250_TITLE_ID='PPSA38500', KYTY_UPSCALER='hlx_fsr4', KYTY_UPSCALE_PRESET='performance')
    route(gta, 'GTA VI Performance', 'kyty_emulator_gta_vi',
          ['KYTY_UPSCALER=hlx_fsr4', 'KYTY_FRAMEGEN=fsr3', 'KYTY_FRAMEGEN_WORKING_HEIGHT=1080',
           'PPSA38500-render-performance', 'KYTY_SAVEDATA_TRANSACTIONS=1', 'KYTY_HLX_EARLY_RELEASE=1',
           'KYTY_HLX_EARLY_START=1'])
    route(dict(gta, KYTY_UPSCALE_OUTPUT='1440'), 'GTA VI Performance 1440p HLX output (1280x720 -> 2560x1440)', 'kyty_emulator_gta_vi',
          ['KYTY_UPSCALER=hlx_fsr4', 'KYTY_UPSCALE_OUTPUT=1440', 'KYTY_FRAMEGEN_WORKING_HEIGHT=720', 'PPSA38500-render-performance-1440p'])
    route(dict(gta, KYTY_UPSCALE_PRESET='ultra_performance'), 'GTA VI 4K ultra_performance (1280x720 -> 3840x2160)', 'kyty_emulator_gta_vi',
          ['KYTY_UPSCALE_PRESET=ultra_performance', 'KYTY_FRAMEGEN_WORKING_HEIGHT=720', 'PPSA38500-render-ultra_performance-2160p'])
    route(dict(gta, KYTY_UPSCALE_PRESET='ultra_quality'), 'GTA VI 4K ultra_quality (2944x1656 -> 3840x2160)', 'kyty_emulator_gta_vi',
          ['KYTY_UPSCALE_PRESET=ultra_quality', 'KYTY_FRAMEGEN_WORKING_HEIGHT=1440', 'PPSA38500-render-ultra_quality-2160p'])
    for preset in ('balanced', 'quality'):
        route(dict(gta, KYTY_UPSCALE_PRESET=preset, KYTY_FRAMEGEN='off'), f'GTA VI {preset} without FG',
              'kyty_emulator_gta_vi', ['KYTY_FRAMEGEN=off', f'PPSA38500-render-{preset}'],
              ['KYTY_FRAMEGEN_WORKING_HEIGHT='])
    route(dict(gta, KYTY_UPSCALER='game'), 'GTA VI with Game TAA', 'kyty_emulator_gta_vi',
          ['KYTY_UPSCALER=game', 'KYTY_FRAMEGEN=off'], ['KYTY_RENDER_PRESET_PATCH='])
    game['sha256'] = '0' * 64
    profile.write_text(json.dumps({'game': game}))
    route(gta, 'GTA VI executable mismatch', 'kyty_emulator_native',
          absent=['KYTY_RENDER_PRESET_PATCH=', 'KYTY_SAVEDATA_TRANSACTIONS='])
    route({}, 'Native ray tracing and activity', 'kyty_emulator_native',
          ['Argument: --native-rt', 'Argument: --launch-activity', 'Argument: Mission'], args=['--native-rt', '--launch-activity', 'Mission'])
    route({'KYTY_NATIVE_GPU_PM4_MODE': 'fast'}, 'Fast with native RT enabled', 'kyty_emulator_fast',
          absent=['Argument: --native-rt'], args=['--native-rt'])
    legacy = subprocess.run([str(bundle/'selector-relocated.sh'), '--launch-activity', 'Mission'],
                            env=dict(env, KYTY_NATIVE_GPU_PM4_MODE='fast'), text=True, capture_output=True)
    check(legacy.returncode == 78 and 'legacy backend cannot launch activities' in legacy.stderr,
          'Legacy backends give an actionable error for an explicit activity launch')
    dlc = temp/'Installed DLC'/'package'/'sce_sys'
    dlc.mkdir(parents=True)
    (dlc/'param.json').write_text('{"contentId":"EP0000-PPSA26344_00-GHOST2LEGENDS000"}')
    route({'KYTY_BC250_TITLE_ID': 'PPSA26344'}, 'Yotei with installed DLC', 'kyty_emulator_native',
          ['Argument: --addcont-dir', 'Argument: GHOST2LEGENDSUPG'], ['Argument: GHOST2LEGENDS000'],
          args=['--addcont-dir', str(dlc.parent.parent)])
    # ASTRO BOT defaults: 1440p -> 4K HLX FSR 4 Quality, FrameGen off, no forced CPU LOD bank scan.
    astro_def = json.loads((bundle/'title-defaults/PPSA21567.json').read_text())
    check(astro_def.get('upscaler') == 'hlx_fsr4' and astro_def.get('upscale_preset') == 'quality' and astro_def.get('framegen') == 'off',
          'ASTRO BOT default is Quality 1440p->4K HLX FSR 4 with FrameGen off')
    sel_txt = (bundle/'selector-relocated.sh').read_text()
    check('KYTY_LOD_STATS_MODE=banks' not in sel_txt, 'Selector does not force CPU LOD bank scan on ASTRO BOT')
    # Read-only validation against the developer's current real archive when present; never execute the game.
    original = Path('/home/david/astro-helix-framegen-20261110/manual/astro-manual.json')
    if original.is_file():
        g = json.loads(original.read_text())['game']['location']
        if Path(g['archive']).is_file():
            archive = g['archive'] + '!/' + g['member'].rsplit('/',1)[0]
            route({'KYTY_BC250_TITLE_ID':'PPSA21567','KYTY_NATIVE_UPSCALER_BUILD':'1','KYTY_UPSCALER':'hlx_fsr4','KYTY_UPSCALE_PRESET':'quality','KYTY_UPSCALE_OUTPUT':'1440','KYTY_FRAMEGEN':'auto'},
                  'Astro Quality 4K route clears output mismatch and keeps auto FG off',
                  'kyty_emulator_native', ['KYTY_ASTRO_DECOUPLE=1','KYTY_FRAMEGEN=off'],
                  ['KYTY_LOD_STATS_MODE=banks','KYTY_UPSCALE_OUTPUT=1440'], args=['--game',archive])
            route({'KYTY_BC250_TITLE_ID':'PPSA21567','KYTY_NATIVE_UPSCALER_BUILD':'1','KYTY_UPSCALER':'game','KYTY_FRAMEGEN':'fsr3'},
                  'Astro exact-SHA relocation', 'kyty_emulator_native',
                  ['KYTY_ASTRO_DECOUPLE=1','KYTY_FRAMEGEN=fsr3'], ['KYTY_LOD_STATS_MODE=banks'], args=['--game',archive])
        else:
            print('SKIP Astro exact-SHA relocation (archive not visible in this environment)', flush=True)
    # Repeated package mounts must refresh beta-owned asset/helper copies even if a previous mount left a broken symlink.
    assetlink = temp/'data/runtime/assets'
    if assetlink.is_symlink(): assetlink.unlink()
    elif assetlink.exists(): shutil.rmtree(assetlink)
    assetlink.symlink_to('/tmp/kyty-previous-mount/assets')
    subprocess.run([str(bundle/'bin/python3'),str(bundle/'prepare-runtime.py'),'--init'],env=env,check=True)
    check(assetlink.exists() and (assetlink.resolve() == (bundle/'assets').resolve() or (assetlink.is_dir() and not assetlink.is_symlink())),
          'Asset files refresh after AppImage remount/update')
check(not (bundle/'upscalers/dlls').exists(), 'No generated Helix network/shader DLLs bundled')

# ---- The real scanner on the packaged Python (Beta 4 shipped a scanner that needed numpy, which the package lacks;
# the routing checks above use a stand-in scanner and could not notice). ------------------------------------------
py = str(bundle/'bin/python3')
scan_dir = bundle/'tools/upscaler-scan'
for f in sorted((repo/'tools/upscaler-scan').rglob('*')):
    rel = f.relative_to(repo/'tools/upscaler-scan')
    if f.is_file() and rel.parts[0] != 'tests' and '__pycache__' not in rel.parts and f.name != '.gitignore':
        check((scan_dir/rel).is_file() and (scan_dir/rel).read_bytes() == f.read_bytes(), 'Packaged scanner matches the source: ' + rel.as_posix())
r = subprocess.run([py, '-I', '-c', 'import numpy'], capture_output=True, text=True)
check(r.returncode != 0, 'Packaged Python has no numpy (so the tests below cover the path users run)')
r = subprocess.run([py, '-I', str(repo/'tools/upscaler-scan/tests/test_no_numpy.py')], capture_output=True, text=True)
check(r.returncode == 0 and 'OK' in r.stderr, 'Scanner byte-pattern indexes work without numpy: ' + r.stderr.strip().splitlines()[-1])
r = subprocess.run([py, '-I', '-c', 'import sys; sys.path.insert(0, sys.argv[1]); import kyty_upscaler_scan.__main__, kyty_upscaler_scan.scan, '
                    'kyty_upscaler_scan.ffx, kyty_upscaler_scan.psml, kyty_upscaler_scan.gamefs, kyty_upscaler_scan.x86; '
                    'from kyty_upscaler_scan import x86; import os; sys.exit(0 if os.path.exists(x86.OBJDUMP) else 3)', str(scan_dir)],
                   capture_output=True, text=True, env=dict(os.environ, PATH=str(bundle/'bin') + ':' + os.environ['PATH']))
check(r.returncode == 0, 'Scanner modules import on the packaged Python and find the packaged objdump' + ('' if r.returncode == 0 else ': ' + r.stderr[-300:]))
with tempfile.TemporaryDirectory(prefix='kyty-beta-scan-') as temp:
    temp = Path(temp)
    env = os.environ.copy()
    env.update(KYTYPS5_BUNDLE_ROOT=str(bundle), KYTYPS5_DATA_ROOT=str(temp/'data'), KYTYPS5_CONFIG_ROOT=str(temp/'config'),
               KYTYPS5_PROFILE_ROOT=str(temp/'profiles'), KYTYPS5_UPSCALER_PROFILE_DIR=str(temp/'upscaler-profiles'),
               XDG_CACHE_HOME=str(temp/'cache'), PATH=str(bundle/'bin') + ':' + env['PATH'])
    for name in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_UPSCALE_PRESET', 'KYTY_BC250_TITLE_ID'): env.pop(name, None)
    subprocess.run([py, str(bundle/'prepare-runtime.py'), '--init'], env=env, check=True)
    # An executable the scanner cannot analyse: a profile that says so, never a crash, and cached.
    odd = temp/'odd-game'; (odd/'sce_sys').mkdir(parents=True); (odd/'eboot.bin').write_bytes(b'not a SELF')
    r = subprocess.run([py, '-I', str(scan_dir/'kyty-upscaler-scan'), 'ensure', str(odd)], env=env, capture_output=True, text=True)
    made = Path(r.stdout.strip()) if r.stdout.strip() else None
    check(r.returncode == 0 and made is not None and made.is_file(), 'Unanalysable executable still gets a profile' + ('' if r.returncode == 0 else ': ' + r.stderr[-300:]))
    odd_profile = json.loads(made.read_text())
    check(odd_profile.get('runtime') is None and odd_profile['capabilities']['upscaler']['state'] != 'available', 'Unanalysable executable is marked unsupported')
    r = subprocess.run([py, '-I', str(scan_dir/'kyty-upscaler-scan'), 'status', str(odd)], env=env, capture_output=True, text=True)
    check(json.loads(r.stdout.strip().splitlines()[-1])['state'] not in ('available', 'error'), 'Launcher status line for an unanalysable executable is valid JSON')
    r = subprocess.run([py, '-I', str(scan_dir/'kyty-render-preset'), '--profile', str(made), '--preset', 'quality'], env=env, capture_output=True, text=True)
    check(r.returncode == 0 and not r.stdout.strip(), 'Render-preset tool accepts a profile without a runtime block')
    # The real scanner through the real selector: a failed or unsupported scan starts the native backend and says why.
    senv = dict(env, KYTY_EMULATOR_SELECTOR_DRY_RUN='1', KYTY_NATIVE_GPU_PM4_MODE='upstream', KYTY_NATIVE_UPSCALER_BUILD='1',
                KYTY_UPSCALER='auto', KYTY_UPSCALE_PRESET='quality', KYTY_FRAMEGEN='auto',
                KYTYPS5_UPSCALER_SCANNER=str(scan_dir/'kyty-upscaler-scan'))
    r = subprocess.run([str(bundle/'selector-relocated.sh'), '--game', str(odd)], env=senv, capture_output=True, text=True)
    check(r.returncode == 0 and 'Executable: ' + str(bundle/'emulator/kyty_emulator_native') in r.stdout, 'Unsupported game starts on the native backend')
    r = subprocess.run([str(bundle/'selector-relocated.sh'), '--game', str(temp/'missing')], env=senv, capture_output=True, text=True)
    check(r.returncode == 0 and 'upscaler scan of this game failed' in r.stderr, 'A failed scan is reported in the game log, not hidden')
    # A render preset the profile cannot provide falls back to the game's own upscaler instead of refusing the launch.
    fake = temp/'fake-profile.json'
    fake.write_text(json.dumps({'game': {'title_id': 'TEST00000', 'version': '01.000.000', 'sha256': '0' * 64},
        'capabilities': {'upscaler': {'state': 'available'}, 'frame_generation': {'state': 'available'}},
        'runtime': {'adapter': 'taa_paths_v1', 'taa': {'startup_render_presets': {'kind': 'mode_render_pair_v1', 'presets': {}}}}}))
    stand_in = temp/'stand-in-scanner'; stand_in.write_text('print(' + repr(str(fake)) + ')\n')
    shutil.copy2(scan_dir/'kyty-render-preset', temp/'kyty-render-preset')
    r = subprocess.run([str(bundle/'selector-relocated.sh'), '--game', str(odd)], env=dict(senv, KYTYPS5_UPSCALER_SCANNER=str(stand_in), KYTY_UPSCALER='hlx_fsr4'), capture_output=True, text=True)
    check(r.returncode == 0 and 'KYTY_UPSCALER=game' in r.stdout and "using the game's own upscaler" in r.stderr, 'Unavailable render preset falls back instead of refusing the launch')
    # Real games on this development PC, when present (read-only; never executed).
    for label, path, want in [
            ('Ghost of Yotei (FidelityFX FSR 3 route)', '/home/david/Downloads/Ghost of Yōtei Complete Edition/Ghost of Yōtei Complete Edition.zar', ('available', 'kyty_emulator_native')),
            ("Demon's Souls (TAA route)", '/home/david/Downloads/Demons Souls (v01.007) (Deluxe Edition) – BP 4.xx – PPSA01341 – FPKG/Demons Souls (v01.007) (Deluxe Edition) – BP 4.xx – PPSA01341 – FPKG.zar', ('available', 'kyty_emulator_native'))]:
        if not Path(path).is_file():
            print('SKIP real scan (game not on this PC): ' + label, flush=True); continue
        r = subprocess.run([str(bundle/'selector-relocated.sh'), '--game', path], env=dict(senv, KYTY_UPSCALER='hlx_fsr4'), capture_output=True, text=True)
        check(r.returncode == 0 and f'(upscaler {want[0]},' in r.stdout and 'Executable: ' + str(bundle/'emulator'/want[1]) in r.stdout and 'scan of this game failed' not in r.stderr,
              'Real scan on the packaged Python selects ' + want[1] + ': ' + label)
(base/'validation').mkdir(exist_ok=True)
(base/'validation/package-checks.json').write_text(json.dumps({'passed':len(checks),'checks':checks,'game_executed':False},indent=2)+'\n')
print(str(len(checks)) + ' package checks passed')
