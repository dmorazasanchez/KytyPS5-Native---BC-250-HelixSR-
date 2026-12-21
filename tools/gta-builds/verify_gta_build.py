#!/usr/bin/env python3
"""Check one src/loader/gtaBuild.h entry against the game's own eboot.bin, read only.

usage: python3 -I verify_gta_build.py EBOOT_OR_ZAR [ENTRY]     (ENTRY: kPpsa01547 by default)

EBOOT_OR_ZAR: an extracted eboot.bin, or a game .zar (ZArchive/KYL4) holding one. Every field the PSSR route and its
resize executor rely on is checked: exact file (size, SHA-256), PT_LOAD sizes, the 22 Pro-flag compares, the size code,
each byte-verified site and the global its displacement reaches, the frame check, both reset callbacks registered with
the invoker, and a code reference to every renderer global. Exit status 0 only when everything matches.
"""
import ast
import hashlib
import re
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / 'tools' / 'upscaler-scan'))
from kyty_upscaler_scan.selfelf import SelfImage  # noqa: E402

FIELDS = ['title', 'version', 'profile', 'self_size', 'self_sha256', 'text_filesz', 'mapped_min', 'soc', 'pool', 'size',
          'checks', 'intact', 'support', 'mode', 'render', 'post', 'display_w', 'display_h', 'reset_flag', 'reset_busy',
          'reset_list', 'reset_count', 'renderer_ready', 'final_output', 'frame_check', 'reset_sites', 'pool_sites',
          'reset_callbacks', 'reset_invoker', 'scene_projection_cs', 'original']


def entry(name):
    text = (REPO / 'src' / 'loader' / 'gtaBuild.h').read_text()
    m = re.search(r'inline constexpr Build ' + name + r'\s*\{(.*?)\};', text, re.S)
    if not m:
        raise SystemExit(f'{name}: not in gtaBuild.h')
    body = re.sub(r'//[^\n]*', '', m.group(1))
    body = body.replace('{', '[').replace('}', ']').replace('true', 'True').replace('false', 'False')
    values = ast.literal_eval('[' + body + ']')
    if len(values) != len(FIELDS):
        raise SystemExit(f'{name}: {len(values)} values, the struct has {len(FIELDS)} fields')
    out = dict(zip(FIELDS, values))
    for key in ('reset_sites', 'pool_sites'):  # std::array of aggregates: one extra brace level
        if len(out[key]) == 1 and isinstance(out[key][0][0], list):
            out[key] = out[key][0]
    return out


def eboot_bytes(path):
    if path.suffix.lower() != '.zar':
        return path.read_bytes()
    from kyty_upscaler_scan.gamefs import Zar
    z = Zar(str(path))
    found = sorted((p for p, is_file in z.paths() if is_file and p.rsplit('/', 1)[-1].lower() == 'eboot.bin'),
                   key=lambda p: p.count('/'))
    return z.read_node(z.lookup(found[0])[0])


def main():
    path = Path(sys.argv[1])
    b = entry(sys.argv[2] if len(sys.argv) > 2 else 'kPpsa01547')
    raw = eboot_bytes(path)
    img = SelfImage(raw)
    text = next(s for s in img.segments if s.executable)
    T = text.data
    bad = []

    def check(ok, what):
        print(('ok   ' if ok else 'FAIL ') + what)
        if not ok:
            bad.append(what)

    def rip_target(rva, disp_at, length):
        return rva + length + struct.unpack_from('<i', T, rva + disp_at)[0]

    check(len(raw) == b['self_size'], f"file size {len(raw)} == {b['self_size']}")
    check(hashlib.sha256(raw).hexdigest() == b['self_sha256'], 'SHA-256 ' + b['self_sha256'][:12])
    check(text.vaddr == 0 and text.filesz == b['text_filesz'], f"text p_filesz {text.filesz:#x} == {b['text_filesz']:#x}")
    rw_end = max(h[3] + h[6] for h in img.phdrs if h[0] == 1 and h[1] & 2)
    check(rw_end == b['mapped_min'], f"end of the read-write PT_LOAD {rw_end:#x} == {b['mapped_min']:#x}")

    soc = b['soc']
    ok = [T[r] == 0x80 and T[r + 1] == 0x3d and T[r + 6] == 1 and rip_target(r, 2, 7) == soc for r in b['checks']]
    check(all(ok) and len(set(b['checks'])) == 22,
          f'22 distinct `cmp byte [{soc:#x}],1` sites' + ('' if all(ok) else f" (bad: {[hex(r) for r, o in zip(b['checks'], ok) if not o]})"))
    reads = sum(1 for m in re.finditer(rb'\x80\x3d', T) if rip_target(m.start(), 2, 7) == soc)
    check(reads >= 22, f'{reads} compares of the flag in the executable (22 patched)')

    size = b['size']
    check(T[size:size + 7] == bytes.fromhex('4181f870080000'), f'size code {size:#x}: cmp r8d,0x870')
    check(T[size + 0x42:size + 0x46] == bytes.fromhex('c5f22ac9'), f'size + 0x42 {size + 0x42:#x}: vcvtsi2ss xmm1,xmm1,ecx (resume)')
    check(T[size + 0x5d:size + 0x5f] == bytes.fromhex('8902'), f'size + 0x5d {size + 0x5d:#x}: mov [rdx],eax (height store)')
    check(all(0 < r < len(T) - 18 for r in b['intact']) and b['intact'][0] == size, 'intact ranges inside .text, first = size code')

    for name, s in zip(('RequestReset', 'consumer cmp', 'consumer clear', 'HDR trigger', 'callback loop'), b['reset_sites']):
        rva, want, n = s
        check(T[rva:rva + n] == bytes(want[:n]), f'{name} {rva:#x}: {n} bytes')
    # rip fields of the four flag sites: (disp offset, instruction length)
    for (rva, _, _), (at, length) in zip(b['reset_sites'][:4], ((2, 7), (2, 7), (2, 6), (2, 7))):
        check(rip_target(rva, at, length) == b['reset_flag'], f"site {rva:#x} reaches the reset flag {b['reset_flag']:#x}")
    for name, s in zip(('pool size', 'pool assert'), b['pool_sites']):
        rva, want, n = s
        check(T[rva:rva + n] == bytes(want[:n]), f'{name} {rva:#x}: {n} bytes')
    check(rip_target(b['pool_sites'][1][0], 3, 7) == b['pool'], f"pool assert reaches the pool {b['pool']:#x}")
    check(b['reset_busy'] == b['reset_flag'] + 1 and b['reset_count'] == b['reset_list'] + 4, 'busy = flag + 1, count = list + 4')

    fc = b['frame_check']
    check(T[fc:fc + 8] == bytes.fromhex('41f6c601751d803d') and T[fc + 12:fc + 15] == bytes.fromhex('007514') and
          rip_target(fc, 8, 13) == b['reset_flag'], f'frame check {fc:#x}')

    def leas(target):
        out = []
        for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', T):
            if rip_target(m.start(), 3, 7) == target:
                out.append(m.start())
        return out

    inv = set(leas(b['reset_invoker']))
    for cb in b['reset_callbacks']:
        regs = [a for a in leas(cb) if any(abs(i - a) < 0x40 for i in inv)]
        check(bool(regs), f'callback {cb:#x} registered next to the invoker {b["reset_invoker"]:#x} ({[hex(a) for a in regs[:3]]})')

    def referenced(target):
        for pat, imm in ((b'\x8b', 0), (b'\x89', 0), (b'\x80\x3d', 1), (b'\xf6\x05', 1), (b'\x83\x3d', 1), (b'\x3b', 0),
                         (b'\x48\x8b', 0), (b'\x44\x8b', 0), (b'\x0f\xb6', 0)):
            for m in re.finditer(re.escape(pat), T):
                a = m.start() + len(pat)
                if pat in (b'\x80\x3d', b'\xf6\x05', b'\x83\x3d'):
                    at = a
                else:
                    if T[a] & 0xc7 != 0x05:
                        continue
                    at = a + 1
                if at + 4 + imm + struct.unpack_from('<i', T, at)[0] == target:
                    return True
        return False

    for name in ('support', 'mode', 'render', 'post', 'display_w', 'display_h', 'renderer_ready', 'final_output'):
        check(referenced(b[name]), f'{name} {b[name]:#x} is read or written by the code')
    check(referenced(b['render'] + 4) and referenced(b['post'] + 4) and referenced(b['final_output'] + 4),
          'render/post/final heights at +4 referenced')
    print(f"\n{b['title']} {b['version']}: " + ('all checks passed' if not bad else f'{len(bad)} FAILED'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
