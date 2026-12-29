#!/usr/bin/env python3
"""Offline source identity + notice inventory. No license grant inferred from a missing header."""
from pathlib import Path
import collections
import hashlib
import json
import re
import subprocess
import sys

pins = {
    'ps5-framegen': '64362101757cdd6f7df9eeb984cb53f03f1fbfca',
    'ps5-mvfg': '13e23e119eef00b4016abd2c0dcf2557c5007d61',
    'ps5-helixsr': 'b9866ecae8452e51cae3860f3f6471b14882f6d9',
    'ps5-fsr4': 'f1c441a967a41fc034c32434d86c31deba8fdfef',
    'HelixSR': '25b6e5cec4c6db3f470886f7c4b60a2cf307629b',
}


def notice(repo, name, data):
    explicit = re.search(rb'SPDX-License-Identifier:\s*([\w.+-]+)', data)
    if explicit:
        return 'SPDX ' + explicit[1].decode()
    if repo == 'ps5-framegen':
        if name.startswith('shaders/') or name == 'src/framegen/fg_shaders.inc':
            return 'MIT per README (shaders)'
        if name.startswith('tools/stb/'):
            return 'MIT/public domain (stb)'
    if repo == 'ps5-mvfg':
        if name.startswith('third_party/dejavu-fonts/'):
            return 'DejaVu notices'
        if name.startswith(('driver/', 'third_party/lsfg-vk/')):
            return 'GPL-3 per README'
        if name.startswith('native/m3b3/fsr3/') or name.endswith(('post_rcas.comp', 'fsr3.inc', 'fsr3_spv.h')):
            return 'AMD MIT ancestry, adaptations excluded'
    if repo == 'ps5-helixsr' and name.startswith('third_party/helixsr/'):
        return 'Apache-2.0 per THIRD_PARTY_NOTICES'
    if repo == 'HelixSR':
        if name.startswith('timing-kit/'):
            if name.startswith(('timing-kit/third_party/', 'timing-kit/windows/zstd/', 'timing-kit/windows/miniz/')):
                return 'timing-kit third party, excluded'
            return 'GPL-2.0-or-later per SOURCE'
        return 'Freeware per LICENSE'
    return 'no SPDX, GPL-3 repository, excluded'


def audit(repo, folder):
    def git(*args):
        return subprocess.check_output(['git', '-C', folder, *args])
    if git('rev-parse', 'HEAD').decode().strip() != pins[repo]:
        raise SystemExit(f'{repo}: wrong commit')
    counts = collections.Counter()
    for entry in git('ls-tree', '-rz', 'HEAD').split(b'\0')[:-1]:
        fields, raw = entry.split(b'\t', 1)
        name = raw.decode()
        path = folder / name
        oid = fields.split()[2].decode()
        if path.suffix.lower() in {'.png', '.svg', '.dds', '.mp4', '.at9', '.a', '.map', '.o',
                                   '.html', '.xml', '.json'} or fields.startswith(b'160000'):
            evidence = 'asset/data/gitlink excluded'
        elif not path.is_file() and (name.startswith('.') or path.name.startswith('.')):
            evidence = 'unmaterialized metadata excluded'
        else:
            data = path.read_bytes()
            if hashlib.sha1(f'blob {len(data)}\0'.encode() + data).hexdigest() != oid:
                raise SystemExit(f'{path}: modified or missing')
            evidence = notice(repo, name, data)
        counts[evidence] += 1
        print(repo, name, oid, evidence, sep='\t')
    if repo == 'ps5-helixsr':
        for name, digest in json.loads(git('show', 'HEAD:sources.json'))['helixsr']['files'].items():
            if hashlib.sha256((folder / name).read_bytes()).hexdigest() != digest:
                raise SystemExit(f'{name}: setup digest mismatch')
    print(repo, sum(counts.values()), dict(counts), file=sys.stderr)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit('usage: native-provenance.py AUDIT_ROOT HELIX_CHECKOUT')
    for project in pins:
        audit(project, Path(sys.argv[2]) if project == 'ps5-helixsr' else Path(sys.argv[1]) / project)
