#!/usr/bin/env python3
"""Build the 0.1.1 consolidated backend (fast = native / PPSA38500, serial = archive-compat) from the update worktree.

Same recipe as the Helix hand-off test builds (build-start2.py): the 0.1.0 relink (K2 recipe, build-k2-emu.py) with
U1/K2 objects, and every translation unit whose source or headers changed since K2 (365762d89) recompiled from the
update worktree.

  build-release.py control       relink 0.1.0 with no source changes: fast must give 26fe829e, serial 90f133fe
  build-release.py verify-base   compile each unit this build recompiles from pristine 0.1.0 source and compare its
                                 code (.text sections) with the object 0.1.0 linked: recompiling must not drop code
  build-release.py build         compile and link both variants
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib, json, os, runpy, shlex, shutil, struct, subprocess as sp, sys
from pathlib import Path

HOME = Path.home()
OUT = Path(os.environ.get('KYTY_BUILD_OUT') or Path(__file__).resolve().parent)
REPO = Path(os.environ.get('KYTY_REPO') or Path(__file__).resolve().parents[2])
BASE_REPO = HOME / 'kyty/work/base-0.1.0-check-20261206'  # pristine 5a15cd932
K2 = HOME / 'kyty/build/k2-gemva2-20261203'
BASE = '365762d89584cb0dfd4e44d6d5a573894cf5bbe3'
recipe = runpy.run_path(str(K2 / 'build-k2-emu.py'))
COMPILE = recipe['NEON_BUILD']
REL = recipe['REL']
PREFIX = 'CMakeFiles/kyty_emulator.dir/'
EXPECT = {'fast': '26fe829ebe408cdf07bd92a10d3013b10affccb87fd8f93107054bc2a5205de8',
          'serial': '90f133feee404765'}
SERIAL_LIBS = {'common/libcommon.a': REL / 'serial-libcommon.a',
               '3rdparty/libzarchive.a': COMPILE / '3rdparty/libzarchive.a'}


def digest(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def compdb():
    return json.loads(sp.check_output(['ninja', '-t', 'compdb', '-x', 'CXX_COMPILER__kyty_emulator_unscanned_Release',
                                       'CXX_EXECUTABLE_LINKER__kyty_emulator_Release'], cwd=COMPILE))


def rebuilds(db):
    changed = set(sp.check_output(['git', 'diff', '--name-only', BASE], cwd=REPO, text=True).split())
    changed |= set(sp.check_output(['git', 'ls-files', '--others', '--exclude-standard'], cwd=REPO, text=True).split())
    objects = {row['output']: row for row in db if row['output'].startswith(PREFIX)}
    touched = {k for k in objects if k.removeprefix(PREFIX).removesuffix('.o') in changed}
    headers = {p for p in changed if p.endswith(('.h', '.hpp')) and p.startswith('src/')}
    key = ''
    for line in sp.check_output(['ninja', '-t', 'deps'], cwd=COMPILE, text=True).splitlines():
        if not line.startswith(' '):
            key = line.partition(':')[0]
        elif key in objects and any(line.strip().endswith('/' + h) for h in headers):
            touched.add(key)
    for header in sorted(headers):
        r = sp.run(['rg', '-l', '-F', f'#include "{header.removeprefix("src/")}"', 'src'], cwd=REPO,
                   capture_output=True, text=True)
        if r.returncode not in (0, 1):
            raise RuntimeError(r.stderr)
        touched.update(PREFIX + s + '.o' for s in r.stdout.split() if PREFIX + s + '.o' in objects)
    outside = sorted(p for p in changed if p.startswith('src/') and p.endswith('.cpp')
                     and PREFIX + p + '.o' not in objects
                     and not p.startswith('src/common/'))
    if outside:
        raise SystemExit('changed sources outside kyty_emulator/common (a prebuilt library would be stale): ' + ', '.join(outside))
    common_changed = sorted(p for p in changed if p.startswith('src/common/') and p.endswith('.cpp'))
    return sorted(touched), common_changed


def build_patched_libcommon(common_changed, repo, out_dir):
    if not common_changed:
        return {}, {}
    full_db = json.loads(sp.check_output(['ninja', '-t', 'compdb', '-x', 'CXX_COMPILER__common_unscanned_Release'], cwd=COMPILE))
    patched_objs = []
    out_dir.mkdir(parents=True, exist_ok=True)
    for rel_src in common_changed:
        key = 'common/CMakeFiles/common.dir/' + rel_src.removeprefix('src/common/') + '.o'
        row = next(r for r in full_db if r['output'] == key)
        src = repo / rel_src
        cmd = shlex.split(row['command'])
        cmd[cmd.index(row['file'])] = str(src)
        cmd[1:1] = ['-iquote', str(src.parent), '-I' + str(repo / 'src')]
        for flag in ('-o', '-MF', '-MT'):
            if flag in cmd:
                at = cmd.index(flag)
                del cmd[at:at + 2]
        if '-MD' in cmd:
            cmd.remove('-MD')
        target = out_dir / (src.name + '.o')
        with target.with_suffix('.log').open('w') as log:
            r = sp.run(cmd + ['-o', str(target)], cwd=COMPILE, stdout=log, stderr=sp.STDOUT)
        if r.returncode:
            raise SystemExit(f'compile failed: {key}\n' + target.with_suffix('.log').read_text()[-4000:])
        print('compiled', key, flush=True)
        patched_objs.append(target)
    fast_lib = out_dir / 'fast-libcommon.a'
    serial_lib = out_dir / 'serial-libcommon.a'
    shutil.copy2(COMPILE / 'common/libcommon.a', fast_lib)
    shutil.copy2(REL / 'serial-libcommon.a', serial_lib)
    for lib in (fast_lib, serial_lib):
        sp.run(['ar', 'r', str(lib), *[str(o) for o in patched_objs]], check=True)
    return {'common/libcommon.a': fast_lib}, {'common/libcommon.a': serial_lib}


def compile_cmd(db, key, repo, out_dir):
    row = next(r for r in db if r['output'] == key)
    src = repo / key.removeprefix(PREFIX).removesuffix('.o')
    cmd = shlex.split(row['command'])
    cmd[cmd.index(row['file'])] = str(src)
    cmd[1:1] = ['-iquote', str(src.parent), '-I' + str(repo / '3rdparty/fidelityfx/include'), '-I' + str(repo / 'src')]
    for flag in ('-o', '-MF', '-MT'):
        if flag in cmd:
            at = cmd.index(flag)
            del cmd[at:at + 2]
    if '-MD' in cmd:
        cmd.remove('-MD')
    target = out_dir / (src.name + '.o')
    return cmd + ['-o', str(target)], target


def compile_all(db, keys, repo, out_dir, jobs=6):
    out_dir.mkdir(parents=True, exist_ok=True)
    plan = {k: compile_cmd(db, k, repo, out_dir) for k in keys}

    def one(item):
        key, (cmd, target) = item
        if os.environ.get('KYTY_REUSE_OBJ') == '1' and target.is_file():
            return key, target
        with target.with_suffix('.log').open('w') as log:
            r = sp.run(cmd, cwd=COMPILE, stdout=log, stderr=sp.STDOUT)
        if r.returncode:
            raise SystemExit(f'compile failed: {key}\n' + target.with_suffix('.log').read_text()[-4000:])
        print('compiled', key.removeprefix(PREFIX), flush=True)
        return key, target

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        return dict(pool.map(one, plan.items())), {k: c for k, (c, _t) in plan.items()}


def link(db, overrides, exe):
    original = sp.run

    def capture(cmd, *a, **kw):
        if str(exe) in cmd and cmd[0] != str(exe):
            (OUT / (exe.name + '.link.json')).write_text(json.dumps(cmd, indent=2) + '\n')
            with (OUT / (exe.name + '.link.log')).open('w') as log:
                return original(cmd, *a, **kw, stdout=log, stderr=sp.STDOUT)
        return original(cmd, *a, **kw)

    sp.run = capture
    try:
        recipe['link'](db, overrides, exe)
    finally:
        sp.run = original
    sha = digest(exe)
    (OUT / (exe.name + '.sha256')).write_text(f'{sha}  {exe.name}\n')
    print(f'{sha}  {exe}', flush=True)
    return sha


def linked_object(exe_name, key):
    """The object a link (from its captured argv) used for `key`."""
    args = json.loads((OUT / (exe_name + '.link.json')).read_text())
    if key in args:
        return COMPILE / key
    renamed = {PREFIX + 'src/libs/acm.cpp.o': str(recipe['ACM_OBJ']),
               PREFIX + 'src/libs/dualSenseHaptics.cpp.o': str(recipe['HAPTICS_OBJ'])}
    if key in renamed and renamed[key] in args:
        return Path(renamed[key])
    name = Path(key).name
    hits = [a for a in args if a.endswith('/' + name)]
    if len(hits) != 1:
        raise SystemExit(f'cannot tell which object {key} was linked from: {hits}')
    return Path(hits[0])


def text_digest(obj):
    data = Path(obj).read_bytes()
    shoff, = struct.unpack_from('<Q', data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3a)
    secs = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    strtab = secs[shstrndx]
    names = data[strtab[4]:strtab[4] + strtab[5]]
    h, count = hashlib.sha256(), 0
    for name_off, typ, flags, _a, off, size, *_ in secs:
        name = names[name_off:names.index(b'\0', name_off)]
        if name.startswith(b'.text') and typ == 1:  # PROGBITS code
            h.update(name + b'\0' + data[off:off + size])
            count += 1
    return h.hexdigest()[:16], count


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else 'build'
    db = compdb()
    k2_objs = {PREFIX + src + '.o': K2 / 'emu/obj-k2' / (Path(src).name + '.o') for src in recipe['U1_TUS']}
    if mode == 'control':
        for variant, extra in (('fast', {}), ('serial', SERIAL_LIBS)):
            sha = link(db, dict(extra), OUT / f'control-0.1.0-{variant}')
            print(variant, 'reproduces 0.1.0' if sha.startswith(EXPECT[variant]) else 'DIFFERS from 0.1.0')
        return
    OUT.mkdir(parents=True, exist_ok=True)
    keys, common_changed = rebuilds(db)
    (OUT / 'rebuild-units.txt').write_text('\n'.join(keys + common_changed) + '\n')
    if mode == 'verify-base':
        if not (OUT / 'control-0.1.0-fast.link.json').is_file():
            raise SystemExit('run control first')
        objs, _ = compile_all(db, keys, BASE_REPO, OUT / 'obj-base')
        bad = 0
        for key in keys:
            used = k2_objs.get(key) or linked_object('control-0.1.0-fast', key)
            a, b = text_digest(objs[key]), text_digest(used)
            same = a == b
            bad += not same
            print(('same ' if same else 'DIFF ') + key.removeprefix(PREFIX), a, b, '<-', used)
        print('verify-base:', 'all units reproduce the linked code' if not bad else f'{bad} units differ')
        return
    objs, cmds = compile_all(db, keys, REPO, OUT / 'obj-release')
    (OUT / 'release-compile-commands.json').write_text(json.dumps(cmds, indent=2) + '\n')
    fast_common, serial_common = build_patched_libcommon(common_changed, REPO, OUT / 'obj-common')
    overrides = dict(k2_objs)
    overrides.update(objs)
    for variant, extra in (('fast', fast_common), ('serial', {**SERIAL_LIBS, **serial_common})):
        link(db, {**overrides, **extra}, OUT / f'kyty-0.1.1-{variant}')


if __name__ == '__main__':
    main()
