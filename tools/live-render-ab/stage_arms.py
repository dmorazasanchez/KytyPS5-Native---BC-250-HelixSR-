#!/usr/bin/env python3
"""Stage isolated A/B arms for the GTA VI live render / Helix image tests (no game is started here).

Layout under OUT (btrfs reflink copies; nothing outside OUT is written):
  common/AppDir-public   the public v0.1.8 bundle as built (control backend)
  common/AppDir-test     the same bundle with emulator/elf/kyty_emulator_gta_vi (and, given, selector-relocated.sh)
                         replaced by the test build's
  template/              data, config, cache, state, home, control of an existing isolated arm (save copy included)
  template/save-pristine the title's save directory as staged; restored into every run
  arms/<name>.json       {"appdir": "public"|"test", "env": {...}, "args": [...], "patch_mods": [...]}: the switches of
                         that arm; args are appended to the launch command, patch_mods to the run's own copy of
                         the --game-patch file (a run directory only, never the template)
  effective.template.json the source arm's launch command and environment, with its paths as placeholders
  launch.py              launch.py ARM [--check]: a fresh run directory runs/<ARM>-<time>/ from template/,
                         the arm's switches, logs inside it. --check = the launcher's dry run (no game).

usage: stage_arms.py --out OUT --source-arm DIR --public-appdir DIR --test-elf FILE [--test-selector FILE]
                     [--set helix-image|pssr-inputs] [--game GAME.zar]
       --set pssr-inputs: the PSSR / temporal-input arms (pssr_arms); its PS5 Pro arms need --game (read only: the
       render-size pin's original bytes are read there and checked against PRO_PIN's hash, so no game bytes are
       kept in this file)
"""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys

TRACE_ONLY = ('KYTY_CRITICAL_PATH', 'KYTY_CRITICAL_PATH_DIR', 'KYTY_CRITICAL_PATH_GPU_EVERY', 'KYTY_CRITICAL_PATH_MIB',
              'KYTY_FRAMEGEN_TIMING', 'KYTY_NATIVE_UPSCALER_STALL', 'KYTY_NATIVE_GPU_FLIP_TRACE')

# Every arm: GTA VI live render menu and live FG on (as the packaged title defaults), 4K output, the run's logs.
BASE = {'KYTY_GTA_LIVE_RENDER': '1', 'KYTY_FRAMEGEN_LIVE': '1'}
PROBE = {'KYTY_GTA_IMAGE_PROBE': '1'}


def arms(kind='helix-image', pro_pin=None, selective=None):
    return pssr_arms(pro_pin, selective) if kind == 'pssr-inputs' else helix_image_arms()


# GTA VI 01.002.001 (f32c890c6adf), PS5 Pro renderer: 0x62e6b90 picks the render size for PSSR from the output size and
# a mode ({0.769, 0.667, 0.588, 0.5} x 4K, a mode outside 1..4 renders at the output size, 4K at mode 3 is 2240x1260).
# The pin replaces that choice (13 bytes at 0x62e6bc5, from the output-size compare on) with a fixed 1920x1080 and a
# jump to the function's store of the height: the PSSR route renders at the base TAA arms' Performance size and never
# above the 1440p memory scope. Original bytes: read from the game at staging, checked against this hash.
PRO_PIN = {'offset': '62e6bc5', 'bytes': 13, 'off_sha256': '97d5a341f600cf15de8cdf45290951b73c0bb909989d2940d63ef00725938f0b',
           # mov dword [rsi], 1920; mov eax, 1080; jmp 0x62e6c22 (mov [rdx], eax; epilogue)
           'on': 'c70680070000b838040000eb50'}


def pro_pin_mod(original_hex):
    return {'name': 'Kyty test only: PS5 Pro PSSR render size pinned to 1920x1080', 'enabled': True,
            'memory': [{'offset': PRO_PIN['offset'], 'off': original_hex, 'on': PRO_PIN['on']}]}


# Exploratory selective hook. The user's patch collection has "PS5 Preset on PS5 Pro with TAA" (disabled), which
# redirects 44 rel32 references of one global byte (compared with 1: the Pro preset) so a PS5 Pro runs the base preset.
# Four of those sites are in the renderer's upscaler functions (0x62e5ee0, 0x62e6750 and the PSSR call builder
# 0x62e6c60, which takes its PSSR branch only on that compare). The selective copy keeps every other site: base
# graphics elsewhere, the Pro flag on the upscaler path. Whether that is what it does is NOT known (only a run with the
# probes can say: PSSR packets present, TAA invocations, memory); it is built from the run's own patch file at staging,
# so no bytes are kept here.
SELECTIVE_SOURCE = 'PS5 Preset on PS5 Pro with TAA'
UPSCALER_PATH = (0x62e5ee0, 0x62e7200)


def selective_mod(patch_mods):
    src = next((m for m in patch_mods if m.get('name') == SELECTIVE_SOURCE), None)
    if src is None:
        return None
    keep = [e for e in src['memory'] if not UPSCALER_PATH[0] <= int(e['offset'], 16) < UPSCALER_PATH[1]]
    if len(keep) == len(src['memory']) or not keep:
        return None  # not the layout analysed (no site on the upscaler path, or only those)
    return {'name': f'Kyty test only: PS5 preset except the upscaler path (from "{SELECTIVE_SOURCE}")', 'enabled': True,
            'memory': keep}


def pssr_arms(pro_pin=None, selective=None):
    """Temporal-input evidence at one render size (1920x1080 -> 4K, FG off): the base TAA route with the new probes,
    its input A/B knobs, the live step to the same size, the 8-phase control, and (with --game) the PS5 Pro PSSR route
    probed / spatially written on the GPU, with the title's own upscaler setting (no HLX composite in those)."""
    out = {}
    for up, upn in (('hlx_dlss_e', 'dlss'), ('hlx_fsr4', 'fsr4')):
        common = dict(BASE, KYTY_UPSCALER=up, KYTY_FRAMEGEN='off', KYTY_UPSCALE_PRESET='performance')
        out[f'pub-{upn}-1080'] = {'appdir': 'public', 'env': dict(common)}
        out[f'taa-{upn}-1080'] = {'appdir': 'test', 'env': dict(common, **PROBE)}
        out[f'taa-{upn}-1080-maskoff'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_GTA_TAA_MASK='0')}
        out[f'taa-{upn}-1080-nodespeckle'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_HLX_DESPECKLE='0')}
        # the base renderer's own jitter (KYTY_GTA_JITTER32=0): the phase evidence's control
        out[f'taa-{upn}-1080-jitter-base'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_GTA_JITTER32='0')}
        # start at Quality 1440, step live to Performance 1080 (same output): in place
        out[f'taa-{upn}-1440-inplace'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_UPSCALE_PRESET='quality',
                                                                         KYTY_GTA_LIVE_INPLACE='1')}
    if pro_pin is not None:
        pro = dict(BASE, KYTY_UPSCALER='game', KYTY_FRAMEGEN='off', KYTY_UPSCALE_PRESET='performance', **PROBE)
        for mode in ('probe', 'linear'):
            out[f'pro-{mode}-1080'] = {'appdir': 'test', 'env': dict(pro, KYTY_NATIVE_PSSR=mode), 'args': ['--trinity'],
                                       'patch_mods': [pro_pin_mod(pro_pin)]}
        if selective is not None:
            out['pro-selective-probe-1080'] = {'appdir': 'test', 'env': dict(pro, KYTY_NATIVE_PSSR='probe'), 'args': ['--trinity'],
                                               'patch_mods': [pro_pin_mod(pro_pin), selective]}
    return out


def read_pro_pin(game):
    """The pin's original bytes from the game's executable (read only), checked against PRO_PIN."""
    import hashlib as h
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'upscaler-scan'))
    from kyty_upscaler_scan import game as g, selfelf
    gi = g.load(game)
    if gi.sha256[:12] != 'f32c890c6adf':
        sys.exit(f'{game}: executable {gi.sha256[:12]}, the pin is for f32c890c6adf (GTA VI 01.002.001)')
    raw = selfelf.SelfImage(gi.eboot).read(int(PRO_PIN['offset'], 16), PRO_PIN['bytes'], relocated=False)
    if h.sha256(raw).hexdigest() != PRO_PIN['off_sha256']:
        sys.exit('the pin location does not hold the expected instructions: not staging the PS5 Pro arms')
    return raw.hex()


def helix_image_arms():
    out = {}
    for up, upn in (('hlx_dlss_e', 'dlss'), ('hlx_fsr4', 'fsr4')):
        for fg, fgn in (('off', 'fgoff'), ('fsr3', 'fgon')):
            for start, sn in (('performance', '1080'), ('quality', '1440')):
                common = dict(BASE, KYTY_UPSCALER=up, KYTY_FRAMEGEN=fg, KYTY_UPSCALE_PRESET=start)
                # control: the public v0.1.8 core, exactly as shipped
                out[f'pub-{upn}-{fgn}-{sn}'] = {'appdir': 'public', 'env': dict(common)}
                # test build, default behaviour (+ the read-only probe for evidence)
                out[f'test-{upn}-{fgn}-{sn}'] = {'appdir': 'test', 'env': dict(common, **PROBE)}
                # test build, in-place live resize
                out[f'inplace-{upn}-{fgn}-{sn}'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_GTA_LIVE_INPLACE='1')}
            # the title's history-control image as HLX's reactive / bias mask (KYTY_GTA_TAA_MASK, on in the launcher's
            # GTA VI defaults) off: its meaning is not proven (nativeUpscaler.cpp: "not a proven alpha mask")
            for start, sn in (('performance', '1080'), ('quality', '1440')):
                common = dict(BASE, KYTY_UPSCALER=up, KYTY_FRAMEGEN=fg, KYTY_UPSCALE_PRESET=start)
                out[f'maskoff-{upn}-{fgn}-{sn}'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_GTA_TAA_MASK='0')}
                # the 3x3 neighbour clamp on HLX's jittered colour input (KYTY_HLX_DESPECKLE, on by default) off: it also
                # clamps legitimate single-pixel detail, more of it at lower render sizes
                out[f'nodespeckle-{upn}-{fgn}-{sn}'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_HLX_DESPECKLE='0')}
            if up == 'hlx_fsr4':
                for start, sn in (('performance', '1080'), ('quality', '1440')):
                    common = dict(BASE, KYTY_UPSCALER=up, KYTY_FRAMEGEN=fg, KYTY_UPSCALE_PRESET=start)
                    out[f'srgb-{upn}-{fgn}-{sn}'] = {'appdir': 'test', 'env': dict(common, **PROBE, KYTY_HLX_COLOR_TRANSFER='srgb')}
    return out


LAUNCH = r'''#!/usr/bin/env python3
"""launch.py ARM [--check]: run one staged arm in a fresh isolated directory (see stage_arms.py)."""
import json, os, pathlib, shutil, subprocess, sys, time
here = pathlib.Path(__file__).resolve().parent
if len(sys.argv) < 2 or not (here / 'arms' / (sys.argv[1] + '.json')).exists():
    print('arms:', ' '.join(sorted(p.stem for p in (here / 'arms').glob('*.json'))))
    sys.exit(2)
arm, check = sys.argv[1], '--check' in sys.argv
spec = json.loads((here / 'arms' / (arm + '.json')).read_text())
tpl = json.loads((here / 'effective.template.json').read_text())
run = here / 'runs' / (arm + ('-check-' if check else '-') + time.strftime('%Y%m%d-%H%M%S'))
run.parent.mkdir(exist_ok=True)
subprocess.run(['cp', '-a', '--reflink=always', str(here / 'template'), str(run)], check=True)
save = run / 'data/runtime/_SaveData' / 'PPSA38500'
if save.exists():
    shutil.rmtree(save)
shutil.copytree(run / 'save-pristine', save, symlinks=True)
# The run's own profile and menu files carry the arm's choices (the menu file would otherwise pin the source arm's).
e = spec['env']
for prof in (run / 'config/profiles').glob('PPSA38500-*.json'):
    d = json.loads(prof.read_text())
    d.update(upscale_preset=e['KYTY_UPSCALE_PRESET'], upscaler=e['KYTY_UPSCALER'], framegen=e['KYTY_FRAMEGEN'])
    prof.write_text(json.dumps(d, indent=2))
for menu in (run / 'config/profiles').glob('PPSA38500-*.json.menu.json'):
    menu.write_text(json.dumps({'upscaler': e['KYTY_UPSCALER'], 'framegen': e['KYTY_FRAMEGEN']}))
appdir = str(here / 'common' / ('AppDir-' + spec['appdir']))
sub = lambda s: s.replace('@RUN@', str(run)).replace('@APPDIR@', appdir)
cmd = [sub(a) for a in tpl['cmd']] + list(spec.get('args', []))
if spec.get('patch_mods'):
    # The run's own copy of the --game-patch file (under the run directory) gets the arm's test-only mods.
    patch = pathlib.Path(cmd[cmd.index('--game-patch') + 1])
    assert str(patch).startswith(str(run) + '/'), patch
    d = json.loads(patch.read_text())
    d['mods'] = list(d.get('mods', [])) + spec['patch_mods']
    patch.write_text(json.dumps(d, indent=1))
env = {k: sub(v) for k, v in tpl['env'].items()}
env.update(spec['env'])
env['KYTY_NATIVE_UPSCALER_LOG'] = str(run / 'upscaler-events.jsonl')
env['KYTY_FRAME_TIMES'] = str(run / 'frames.csv')
env['KYTY_EMULATOR_SELECTOR_DRY_RUN'] = '1' if check else '0'
(run / 'arm.json').write_text(json.dumps({'arm': arm, 'spec': spec, 'cmd': cmd, 'env': env}, indent=1))
log = run / ('dry-run.log' if check else 'game.log')
with log.open('xb') as f:
    rc = subprocess.call(cmd, env=env, cwd=run / 'data/runtime', stdout=f, stderr=subprocess.STDOUT)
print(f'{arm}: exit {rc}; log {log}')
sys.exit(rc)
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--source-arm', required=True)
    ap.add_argument('--public-appdir', required=True)
    ap.add_argument('--test-elf', required=True)
    ap.add_argument('--test-selector', help="this branch's beta/packaging/selector-relocated.sh (forwards the new switches)")
    ap.add_argument('--set', default='helix-image', choices=('helix-image', 'pssr-inputs'))
    ap.add_argument('--game', help='pssr-inputs: the GTA VI archive or folder (read only) for the PS5 Pro arms')
    a = ap.parse_args()
    pro_pin = read_pro_pin(a.game) if a.set == 'pssr-inputs' and a.game else None
    selective = None
    if pro_pin is not None:
        eff = json.loads((pathlib.Path(a.source_arm).resolve() / 'effective.json').read_text())
        patch = pathlib.Path(eff['cmd'][eff['cmd'].index('--game-patch') + 1])
        selective = selective_mod(json.loads(patch.read_text()).get('mods', [])) if patch.is_file() else None
    staged = arms(a.set, pro_pin, selective)
    out, src = pathlib.Path(a.out).resolve(), pathlib.Path(a.source_arm).resolve()
    if out.exists():
        sys.exit(f'{out} exists: stage into a new directory')
    out.mkdir(parents=True)
    (out / 'common').mkdir()
    cp = lambda s, d: subprocess.run(['cp', '-a', '--reflink=always', str(s), str(d)], check=True)
    cp(a.public_appdir, out / 'common/AppDir-public')
    cp(a.public_appdir, out / 'common/AppDir-test')
    elf = out / 'common/AppDir-test/emulator/elf/kyty_emulator_gta_vi'
    elf.unlink()
    shutil.copy2(a.test_elf, elf)
    if a.test_selector:
        sel = out / 'common/AppDir-test/selector-relocated.sh'
        sel.unlink()
        shutil.copy2(a.test_selector, sel)
    (out / 'template').mkdir()
    for d in ('data', 'config', 'cache', 'state', 'home', 'control', 'tmp'):
        if (src / d).exists():
            cp(src / d, out / 'template' / d)
    for d in ('trace',):
        (out / 'template' / d).mkdir(exist_ok=True)
    save = out / 'template/data/runtime/_SaveData/PPSA38500'
    if not save.exists():
        sys.exit('the source arm has no PPSA38500 save copy')
    shutil.copytree(save, out / 'template/save-pristine', symlinks=True)
    eff = json.loads((src / 'effective.json').read_text())
    s = str(src)
    sub = lambda v: v.replace(s + '/AppDir', '@APPDIR@').replace(s, '@RUN@')
    tpl = {'cmd': [sub(x) for x in eff['cmd']], 'env': {k: sub(v) for k, v in eff['env'].items() if k not in TRACE_ONLY}}
    for k in ('KYTY_UPSCALER', 'KYTY_FRAMEGEN', 'KYTY_UPSCALE_PRESET', 'KYTY_GTA_LIVE_INPLACE', 'KYTY_GTA_IMAGE_PROBE',
              'KYTY_HLX_COLOR_TRANSFER', 'KYTY_NATIVE_PSSR', 'KYTY_GTA_TAA_MASK', 'KYTY_HLX_DESPECKLE', 'KYTY_GTA_JITTER32'):
        tpl['env'].pop(k, None)
    (out / 'effective.template.json').write_text(json.dumps(tpl, indent=1))
    (out / 'arms').mkdir()
    for name, spec in staged.items():
        (out / 'arms' / f'{name}.json').write_text(json.dumps(spec, indent=1))
    (out / 'launch.py').write_text(LAUNCH)
    (out / 'launch.py').chmod(0o755)
    sha = lambda p: hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()
    manifest = {'source_arm': s, 'public_appdir': str(pathlib.Path(a.public_appdir).resolve()),
                'public_gta_elf_sha256': sha(out / 'common/AppDir-public/emulator/elf/kyty_emulator_gta_vi'),
                'test_elf': str(pathlib.Path(a.test_elf).resolve()), 'test_gta_elf_sha256': sha(elf),
                'test_selector_sha256': sha(out / 'common/AppDir-test/selector-relocated.sh'),
                'public_selector_sha256': sha(out / 'common/AppDir-public/selector-relocated.sh'),
                'save_pristine_files': sorted(str(p.relative_to(out / 'template/save-pristine'))
                                              for p in (out / 'template/save-pristine').rglob('*') if p.is_file()),
                'set': a.set, 'arms': sorted(staged)}
    (out / 'STAGE-MANIFEST.json').write_text(json.dumps(manifest, indent=1))
    print(json.dumps({k: manifest[k] for k in ('public_gta_elf_sha256', 'test_gta_elf_sha256')}, indent=1))
    print(f'{len(manifest["arms"])} arms staged in {out}')


if __name__ == '__main__':
    main()
