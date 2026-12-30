#!/usr/bin/env python3
"""Stage a release AppDir from the previous release's AppDir and a clean source tree.

    stage-release.py --previous AppDir --previous-ref v0.2.0 --core kyty_emulator --taa-core kyty_emulator \
                     --taa-ref release/v0.2.0-taa-core --launcher launcher-publish \
                     --zswap-lease kyty-zswap-lease --libstdcxx libstdc++.so.6 --version 0.2.1 --out AppDir

Every file of the previous package that is a file of the previous release's source is replaced by the same file of this
source (compared by content, so nothing is forgotten and nothing is guessed). The folders in WHOLE are taken as they are
now, with their new files. The main core, the TAA core (HelixSR and frame generation in games without PSSR), the launcher
and the zswap lease client come from this release's builds; the older cores, helpers and bundled runtimes stay byte for
byte. beta/packaging/release-info.json supplies the change list, the limits and the validation results, and has to be this
version's. Nothing outside --out is written.
"""
from pathlib import Path
import argparse, collections, hashlib, json, os, re, shutil, subprocess

SOURCE = Path(__file__).resolve().parents[2]
# package folder: (source folder, file types)
WHOLE = {
    'patches': ('beta/patches', ('.json', '.md', '.xml', '.enabled')),
    'assets/end-screen': ('assets/end-screen', ('.png', '.svg', '.md')),
    'assets/pad-glyphs': ('assets/pad-glyphs', ('.md',)),
    'assets/pad-glyphs/PPSA38500': ('assets/pad-glyphs/PPSA38500', ('.bc7',)),
    'tools/upscaler-scan/kyty_upscaler_scan/discovered': ('tools/upscaler-scan/kyty_upscaler_scan/discovered', ('.json',)),
    'title-defaults': ('beta/title-defaults', ('.json', '.md')),
    # (each core reads its own: the TAA core's keep what 0.1.9 took from them, taa-core/README.md)
    'upscalers/title-profiles': ('beta/packaging/taa-core/title-profiles', ('.json', '.py', '.md', '.patch', '.xml')),
    'title-profiles': ('beta/title-profiles', ('.json', '.py', '.md', '.patch', '.xml')),
    'tools/upscaler-scan/kyty_upscaler_scan': ('tools/upscaler-scan/kyty_upscaler_scan', ('.py',)),
}
# files the package gets although the previous one had none, or a generated one, under that name
ALWAYS = {
    'patches/LICENSE-GT7Patcher': 'beta/patches/LICENSE-GT7Patcher',
    'licenses/pyrowave/LICENSE': '3rdparty/pyrowave/LICENSE',
    'runtime/run-elf': 'beta/packaging/run-elf',
    'main-core-env.py': 'beta/packaging/main-core-env.py',
    'tools/qssr/extract-qssr.py': 'tools/qssr/extract-qssr.py',
    'README.md': 'README.md',
    'CHANGELOG.md': 'CHANGELOG.md',
    'docs/BUILD.md': 'docs/BUILD.md',
    'RELEASE-NOTES.md': 'RELEASE-NOTES.md',
    'SOURCE-PROVENANCE.md': 'SOURCE-PROVENANCE.md',
    'RELEASE-BUILD.md': 'RELEASE-BUILD.md',
    'docs/BC250-CHANGES.md': 'docs/BC250-CHANGES.md',
    'docs/taa-core/README.md': 'beta/packaging/taa-core/README.md',
    'tools/kyty-lsfg/README.md': 'tools/kyty-lsfg/README.md',
}
MAIN_CORES = ('kyty_emulator_native', 'kyty_emulator_gta_vi')
TAA_CORE = 'kyty_emulator_taa'


def git(*args, binary=False):
    out = subprocess.run(['/usr/bin/git', '-C', str(SOURCE), *args], capture_output=True, check=True).stdout
    return out if binary else out.decode()


def tree(ref):
    files = {}
    for line in git('ls-tree', '-r', ref).splitlines():
        meta, path = line.split('\t', 1)
        mode, kind, blob = meta.split()
        if kind == 'blob':
            files[path] = (blob, mode)
    return files


def blob_id(path):
    data = path.read_bytes()
    return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest()


def sha256(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def imports(path, prefix):
    out = subprocess.run(['objdump', '-T', str(path)], capture_output=True, text=True).stdout
    found = {tuple(map(int, v.split('.'))) for v in re.findall(prefix + r'_([0-9.]+)', out)}
    return '.'.join(map(str, max(found))) if found else None


def built_from(core, build):
    if subprocess.run(['strings', '-a', str(core)], capture_output=True, text=True).stdout.split('\n').count(build) == 0:
        raise SystemExit(f'{core} was not built from {build}')
    glibc, glibcxx = imports(core, 'GLIBC'), imports(core, 'GLIBCXX')
    if glibcxx or tuple(map(int, glibc.split('.'))) > (2, 38):
        raise SystemExit(f'{core} needs more than glibc 2.38: build with KYTY_PORTABLE_LIBM and KYTY_STATIC_CXX_RUNTIME')
    return glibc


def main():
    p = argparse.ArgumentParser()
    for name in ('previous', 'core', 'taa-core', 'launcher', 'out', 'zswap-lease', 'libstdcxx'):
        p.add_argument('--' + name, type=Path, required=True)
    for name in ('previous-ref', 'taa-ref', 'version'):
        p.add_argument('--' + name, required=True)
    a = p.parse_args()
    if git('status', '--porcelain').strip():
        raise SystemExit('the source tree is not clean: commit first')
    head = git('rev-parse', 'HEAD').strip()
    build = f'v{a.version}-{head[:8]}'
    glibc = built_from(a.core, build)
    taa_commit = git('rev-parse', a.taa_ref + '^{commit}').strip()
    previous = json.loads((a.previous / 'BUILD-MANIFEST.json').read_text())
    old_taa = previous['backends'].get(TAA_CORE, {})
    reused = old_taa.get('source_commit') == taa_commit and old_taa.get('sha256') == sha256(a.taa_core)
    taa_version = old_taa.get('build_version', previous['version']) if reused else a.version
    taa_build = f'v{taa_version}-taa-{taa_commit[:8]}'
    built_from(a.taa_core, taa_build)
    info = json.loads(git('show', f'{head}:beta/packaging/release-info.json'))
    if info['version'] != a.version:
        raise SystemExit(f"release-info.json is for {info['version']}")
    if a.out.exists():
        raise SystemExit(f'{a.out} exists')
    subprocess.run(['cp', '-a', '--reflink=auto', str(a.previous), str(a.out)], check=True)
    # exactly the published files: running the previous AppDir leaves files behind (compiled Python with this machine's paths)
    published = dict(reversed(line.split('  ', 1)) for line in (a.out / 'FILES.sha256').read_text().splitlines())
    for f in list(a.out.rglob('*')):
        if f.is_file() and not f.is_symlink() and f.name != 'FILES.sha256':
            rel = f.relative_to(a.out).as_posix()
            if rel not in published:
                f.unlink()
            elif sha256(f) != published.pop(rel):
                raise SystemExit(f'{rel} is not the published file')
    if published:
        raise SystemExit(f'missing from the previous package: {sorted(published)[:5]}')
    for d in sorted((d for d in a.out.rglob('__pycache__') if d.is_dir() and not any(d.iterdir())), reverse=True):
        d.rmdir()

    old, new = tree(a.previous_ref), tree(head)
    by_blob = collections.defaultdict(list)
    for path, (blob, _) in old.items():
        by_blob[blob].append(path)
    take = {}
    for f in a.out.rglob('*'):
        if f.is_symlink() or not f.is_file() or f.stat().st_size > 8 << 20:
            continue
        rel = f.relative_to(a.out).as_posix()
        if any(rel.startswith(d + '/') for d in WHOLE):
            continue
        candidates = by_blob.get(blob_id(f))
        if candidates:
            name = f.name
            take[rel] = min(candidates, key=lambda c: (Path(c).name != name, '3rdparty/' in c, len(c)))
    take.update({k: v for k, v in ALWAYS.items() if v in new})
    report = f'VALIDATION-{a.version}.md'
    if report not in new:
        raise SystemExit(f'{report} is missing')
    take[report] = report
    for folder, (source, types) in WHOLE.items():
        for f in (a.out / folder).glob('*'):
            if f.is_file() and f.suffix in types:
                f.unlink()
        for path in new:
            if os.path.dirname(path) == source and path.endswith(types):
                # This is input to patches/merge.py, not a runtime cheat file.
                if path == 'beta/patches/PPSA38500-01.003.001.json':
                    continue
                take[f'{folder}/{os.path.basename(path)}'] = path
    changed = gone = 0
    for rel, path in sorted(take.items()):
        dest = a.out / rel
        if path not in new:
            print('gone from the source, kept:', rel)
            gone += 1
            continue
        data = git('cat-file', 'blob', new[path][0], binary=True)
        if dest.exists() and dest.read_bytes() == data:
            continue
        mode = dest.stat().st_mode & 0o777 if dest.exists() else (0o755 if new[path][1] == '100755' else 0o644)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        dest.chmod(mode | (0o111 if new[path][1] == '100755' else 0))
        changed += 1
    print(f'{len(take)} files from the source, {changed} of them new or changed, {gone} gone')

    for name, source in ((MAIN_CORES[0], a.core), (MAIN_CORES[1], a.core), (TAA_CORE, a.taa_core)):
        dest = a.out / 'emulator/elf' / name
        shutil.copyfile(source, dest)
        dest.chmod(0o755)
    wrapper = (a.out / 'emulator' / MAIN_CORES[0]).read_text()
    (a.out / 'emulator' / TAA_CORE).write_text(wrapper.replace(MAIN_CORES[0], TAA_CORE))
    (a.out / 'emulator' / TAA_CORE).chmod(0o755)
    for f in a.launcher.rglob('*'):
        if f.is_file():
            dest = a.out / 'launcher' / f.relative_to(a.launcher)
            mode = dest.stat().st_mode & 0o777 if dest.exists() else 0o644
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(f, dest)
            dest.chmod(mode)
    shutil.copyfile(a.zswap_lease, a.out / 'bin/kyty-zswap-lease')
    (a.out / 'runtime/libstdcxx').mkdir(exist_ok=True)
    shutil.copyfile(a.libstdcxx, a.out / 'runtime/libstdcxx/libstdc++.so.6')
    (a.out / 'runtime/libstdcxx/libstdc++.so.6').chmod(0o644)
    # what the bundled libraries are, not what else is installed on the machine that built the package
    host = a.out / 'licenses/HOST-PACKAGES.txt'
    private = ('Required By', 'Optional For', 'Install Date', 'Install Reason', 'Install Script')
    host.write_text('\n'.join(line for line in host.read_text().split('\n') if not line.startswith(private)))
    (a.out / 'VERSION').write_text(a.version + '\n')
    for cache in list(a.out.rglob('__pycache__')):
        if 'python/' not in cache.relative_to(a.out).as_posix():
            shutil.rmtree(cache)
    # The AppImage is read-only: Python could not keep its compiled files there and would redo them at every start.
    # The standard library's compiled files are redone as well: they carried the path of the machine that made them.
    compiled = [c for c in (a.out / 'python/lib').rglob('*.pyc') if c.parent.name == '__pycache__']
    sources = {c.parent.parent / (c.name.split('.')[0] + '.py') for c in compiled}
    sources.update((a.out / 'tools/upscaler-scan/kyty_upscaler_scan').glob('*.py'))
    for c in compiled:
        c.unlink()
    subprocess.run([str(a.out / 'bin/python3'), '-I', '-B', '-m', 'compileall', '-q', '-f', '-s', str(a.out), '-p', '/app',
                    '--invalidation-mode', 'unchecked-hash', '-i', '-'], check=True, text=True,
                   input='\n'.join(sorted(str(s) for s in sources if s.is_file())) + '\n')

    m = json.loads((a.out / 'BUILD-MANIFEST.json').read_text())
    core = sha256(a.out / 'emulator/elf' / MAIN_CORES[0])
    runtime = os.environ.get('KYTY_APPIMAGE_RUNTIME')
    m['appimage_runtime_sha256'] = sha256(Path(runtime)) if runtime else None
    m['previous_release'] = m['version']
    m['version'] = a.version
    m['status'] = 'release'
    m['display_name'] = f'KytyPS5 Native BC-250 {a.version}'
    for k in ('source_commit', 'emulator_commit', 'packaging_commit', 'launcher_source_commit'):
        m[k] = head
    m['development_line'] = f'release/v{a.version}'
    m['build_method'] = (f'Clean Clang/lld Release CMake+Ninja build from {head} with -ffile-prefix-map; version header {build}; '
                         'KYTY_NATIVE_UPSCALER, KYTY_ZARCHIVE_FAST, KYTY_ZARCHIVE_LZ4, KYTY_PORTABLE_LIBM and '
                         'KYTY_STATIC_CXX_RUNTIME on; launcher published from the same commit; other routes, helpers and '
                         f'runtimes unchanged from {m["previous_release"]}.')
    for name in MAIN_CORES:
        m['backends'][name].update({'sha256': core, 'archive_reader': 'fast', 'origin': f'Rebuilt for v{a.version}',
                                    'provenance': f'rebuilt_for_v{a.version}', 'source_commit': head, 'public_source_commit': head,
                                    'zarchive_fast': True})
    m['backends'][TAA_CORE] = dict(old_taa) if reused else {
        **m['backends'][MAIN_CORES[0]], 'sha256': sha256(a.out / 'emulator/elf' / TAA_CORE), 'source_commit': taa_commit,
        'origin': f"{m['previous_release']}'s core, rebuilt with its GPU lock-up fixed and the portable build options",
        'used': 'HelixSR and native frame generation on a game\'s own TAA / FSR 3 inputs (every route but PSSR)'}
    m['backends'][TAA_CORE].update(public_source_commit=taa_commit, build_version=taa_version)
    m['optional_qssr_prx'] = {'filename': 'libScePsmlMfsr2b.prx', 'bundled': False,
                              'setup': '--setup-qssr PATH or Settings > Updates'}
    m['launcher_sha256'] = sha256(a.out / 'launcher/KytyPS5')
    m['launcher_dll_sha256'] = sha256(a.out / 'launcher/KytyPS5.dll')
    m['zswap_lease_sha256'] = sha256(a.out / 'bin/kyty-zswap-lease')
    m['updater_py_sha256'] = sha256(a.out / 'updater.py')
    m['doctor_py_sha256'] = sha256(a.out / 'doctor.py')
    if isinstance(m.get('integrated_trainer'), dict):
        m['integrated_trainer']['source_commit'] = head
    m['fallback_libstdcxx'] = {
        'path': 'runtime/libstdcxx/libstdc++.so.6', 'sha256': sha256(a.out / 'runtime/libstdcxx/libstdc++.so.6'),
        'used': 'only by the cores kept from earlier releases, only where the system has no GLIBCXX_3.4.35 (runtime/run-elf)',
        'license': 'GPL-3.0-or-later WITH GCC-exception-3.1 (licenses/libstdc++)'}
    m['minimum_core_glibc_import'] = glibc
    m['main_core_abi'] = {'glibc': glibc, 'glibcxx': 'none (linked in)'}
    subprocess.run(['/usr/bin/python3', '-I', str(SOURCE / 'beta/packaging/check-native-abi.py'), str(a.out), '--json',
                    str(a.out / 'ELF-ABI.json')], check=True, stdout=subprocess.DEVNULL)
    abi = json.loads((a.out / 'ELF-ABI.json').read_text())
    def needs(entry, family):
        found = [tuple(map(int, v.split('_')[1].split('.'))) for v in entry['imports'] if re.fullmatch(family + r'_[0-9.]+', v)]
        return max(found, default=(0,))
    newer = sorted(f for f, e in abi['files'].items() if needs(e, 'GLIBC') > tuple(map(int, glibc.split('.'))))
    most = abi['maximum_imports']
    m['minimum_complete_package_glibc_import'] = most['GLIBC']
    m['minimum_complete_package_glibcxx_import'] = most['GLIBCXX']
    m['minimum_complete_package_cxxabi_import'] = most['CXXABI']
    m['abi'] = {'rebuilt_consolidated_cores_max_glibc': glibc, 'complete_package_max_glibc': most['GLIBC'],
                'complete_package_max_glibcxx': most['GLIBCXX'], 'complete_package_max_cxxabi': most['CXXABI'],
                'needs_more_than_the_main_core': newer,
                'note': f'The launcher and every default route start with glibc {glibc}; runtime/libstdcxx covers GLIBCXX. Only the '
                        'files in needs_more_than_the_main_core (0.1.0 fallback and reference engines) need the newer glibc. '
                        'Direct ELF import versions from this AppDir; see ELF-ABI.json.'}
    m['changes_' + a.version.replace('.', '_')] = info['changes']
    m['limitations'] = info['limitations']
    m['validation_status'] = info['validation_status']
    (a.out / 'VALIDATION.json').write_text(json.dumps({'version': a.version, 'scope': 'public release', 'source_commit': head,
                                                       **info['validation']}, indent=2, ensure_ascii=False) + '\n')
    (a.out / 'BUILD-MANIFEST.json').write_text(json.dumps(m, indent=2, ensure_ascii=False) + '\n')
    home = str(Path.home()).encode()
    before = {rel: digest for digest, rel in (line.split('  ', 1) for line in (a.previous / 'FILES.sha256').read_text().splitlines())}
    leaks = [rel for f in a.out.rglob('*') if f.is_file() and not f.is_symlink() and home in f.read_bytes()
             and before.get(rel := f.relative_to(a.out).as_posix()) != sha256(f)]
    if leaks:
        raise SystemExit(f'paths of this machine in {leaks[:5]}')
    print(f'main core {build}: glibc {glibc}, sha256 {core}')
    print(f'TAA core {taa_build}: sha256 {m["backends"][TAA_CORE]["sha256"]}')


if __name__ == '__main__':
    main()
