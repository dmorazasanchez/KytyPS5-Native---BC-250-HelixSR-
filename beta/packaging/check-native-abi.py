#!/usr/bin/env python3
"""Inventory direct ELF dependencies and imported symbol versions for every AppDir ELF."""
import argparse
import concurrent.futures
import json
import re
import subprocess
from pathlib import Path


def required_versions(elf_info):
    versions = elf_info.split('Version needs section', 1)
    return sorted(set(re.findall(r'Name: (\S+)', versions[1]))) if len(versions) == 2 else []


def symbols_maximum(versions, family):
    pattern = re.compile(re.escape(family) + r'_(\d+(?:\.\d+)*)$')
    matches = [match.group(1) for version in versions if (match := pattern.fullmatch(version))]
    return max(matches, default=None, key=lambda version: tuple(int(part) for part in version.split('.')))


def inspect(root, path):
    with path.open('rb') as binary:
        if binary.read(4) != b'\x7fELF':
            return None
    data = subprocess.check_output(['readelf', '-hW', '-lW', '-dW', '-VW', '-nW', str(path)], text=True)
    return str(path.relative_to(root)), {
        'machine': re.search(r'Machine:\s+([^\n]+)', data).group(1).strip(),
        'interpreter': next(iter(re.findall(r'Requesting program interpreter: ([^\]]+)', data)), None),
        'needed': re.findall(r'\(NEEDED\).*?\[([^\]]+)\]', data),
        'search_paths': re.findall(r'\((?:RPATH|RUNPATH)\).*?\[([^\]]+)\]', data),
        'isa': re.findall(r'x86 ISA needed: ([^\n]+)', data),
        'imports': required_versions(data),
    }


def audit(root):
    paths = sorted(path for path in root.rglob('*') if path.is_file() and not path.is_symlink())
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
        files = dict(result for result in executor.map(lambda path: inspect(root, path), paths) if result)
    if not files:
        raise SystemExit('No ELF files in the AppDir')
    versions = {version for entry in files.values() for version in entry['imports']}
    return {'files': files, 'maximum_imports': {family: symbols_maximum(versions, family)
                                               for family in ('GLIBC', 'GLIBCXX', 'CXXABI', 'GCC')}}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('appdir', type=Path)
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    result = audit(args.appdir.resolve())
    if args.json:
        args.json.write_text(json.dumps(result, indent=2) + '\n')
    print(f"{len(result['files'])} ELF files examined")
    for family, version in result['maximum_imports'].items():
        print(f'{family}: {version or "none"}')
    for path, info in result['files'].items():
        if any(component.startswith('/') for runpath in info['search_paths'] for component in runpath.split(':')):
            print(f"Absolute ELF search path: {path}  {info['search_paths']}")
