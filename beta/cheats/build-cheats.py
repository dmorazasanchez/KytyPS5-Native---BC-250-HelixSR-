#!/usr/bin/env python3
"""Build the bundled per-game cheat files (beta/patches/<TITLE>_<VERSION>.json).

Sources, in this order (the first source wins a duplicate):
  curated/                 our own files (names kept as they shipped, so users' on/off choices carry over)
  hen-cheats-collection/   TeeKay87/HEN-Cheats-Collection: JSON, SHN (trainer XML) and MC4 (encrypted trainer XML)
  kytyps5-modules/         kytyps5.github.io/KytyPS5-Modules: JSON cheats and patches

Every mod ships switched off. A mod whose writes equal an earlier mod's is dropped as a duplicate. Mods whose
byte ranges overlap get a "conflicts" list (the emulator ignores the field; enable only one of them).

--verify TITLE=EBOOT checks every write against that executable: non-zero "off" bytes must equal the file's
bytes at the RVA, zero "off" bytes (code caves) must lie in zero-filled executable padding. A mod that fails is
left out of the bundle and reported, because one mismatching enabled mod stops the whole file from applying.

--reserve TITLE=FILE (a launcher render-preset JSON) leaves out every mod that writes the bytes such a preset
writes, so a cheat can never undo the resolution the launcher chose.

Usage: build-cheats.py --verify PPSA01341=eboot.bin [--verify ...] [--reserve PPSA21567=preset.json ...] [--out DIR]
A title built without --verify is reported as NOT verified.
"""
import argparse, base64, hashlib, json, re, struct, subprocess, sys
import xml.etree.ElementTree as ET
from pathlib import Path

HERE = Path(__file__).resolve().parent
MC4_KEY = b'304c6528f659c766110239a51cl5dd9c'  # fixed AES-256-CBC key and IV of the MC4 format
MC4_IV = b'u@}kzW2u[u(8DWar'

SOURCES = {
    'hen-cheats-collection': 'https://github.com/TeeKay87/HEN-Cheats-Collection/tree/master/cheats',
    'kytyps5-modules': 'https://kytyps5.github.io/KytyPS5-Modules/',
}

GAME_NAMES = {
    'PPSA01341': "Demon's Souls",
    'PPSA03671': "Marvel's Wolverine",
    'PPSA21567': 'ASTRO BOT',
    'PPSA26344': 'Ghost of Yōtei',
    'PPSA38500': 'Grand Theft Auto VI',
}


def hexbytes(s):
    s = re.sub(r'[\s-]', '', str(s))
    if len(s) % 2 or not re.fullmatch(r'[0-9A-Fa-f]*', s):
        raise ValueError(f'bad hex {s[:40]!r}')
    return s.upper()


def offset(s):
    return format(int(str(s).strip(), 16), 'X')


def decrypt_mc4(raw):
    data = base64.b64decode(raw)
    out = subprocess.run(['openssl', 'enc', '-d', '-aes-256-cbc', '-K', MC4_KEY.hex(), '-iv', MC4_IV.hex(), '-nopad'],
                         input=data, capture_output=True, check=True).stdout
    end = out.find(b'</Trainer>')
    if end < 0:
        raise ValueError('MC4 did not decrypt to a trainer')
    return out[:end + len(b'</Trainer>')]


def parse_trainer(xml_bytes):
    root = ET.fromstring(xml_bytes)
    if root.tag != 'Trainer':
        raise ValueError('not a trainer XML')
    mods, skipped = [], []
    for cheat in root.findall('Cheat'):
        name = cheat.get('Text', '').strip()
        memory, bad = [], None
        for line in cheat:
            fields = {child.tag: (child.text or '').strip() for child in line}
            if fields.get('Section', '0') not in ('', '0') or fields.get('Absolute', '').lower() == 'true':
                bad = 'section-relative or absolute write'
                break
            memory.append({'offset': offset(fields['Offset']), 'on': hexbytes(fields['ValueOn']),
                           'off': hexbytes(fields['ValueOff'])})
        if bad:
            skipped.append((name, bad))
        else:
            mods.append({'name': name, 'memory': memory})
    meta = {'name': root.get('Game', ''), 'id': root.get('Cusa', ''), 'version': root.get('Version', ''),
            'process': root.get('Process', ''), 'author': root.get('Moder', '')}
    return meta, mods, skipped


def load_source(path):
    """Return (meta, mods, skipped) for one source file."""
    raw = path.read_bytes()
    if path.suffix == '.mc4':
        return parse_trainer(decrypt_mc4(raw))
    if path.suffix == '.shn':
        return parse_trainer(raw[:raw.find(b'</Trainer>') + len(b'</Trainer>')])
    doc = json.loads(raw.decode('utf-8-sig'))
    credits = doc.get('credits') or doc.get('author') or ''
    if isinstance(credits, list):
        credits = ', '.join(str(c) for c in credits)
    credits = re.sub(r"[\[\]']", '', str(credits)).strip()
    mods = []
    for m in doc['mods']:
        mods.append({'name': m['name'].strip(),
                     'memory': [{'offset': offset(e['offset']), 'on': hexbytes(e['on']), 'off': hexbytes(e['off'])}
                                for e in m['memory']]})
    meta = {'name': doc.get('name', ''), 'id': doc['id'], 'version': doc['version'], 'process': doc.get('process', 'eboot.bin'),
            'author': credits}
    for key in ('source_base', 'relocate_console_immediates', 'restart_only'):
        if key in doc:
            meta[key] = doc[key]
    return meta, mods, []


class Elf:
    """A plain ELF or a decrypted (fake-signed) SELF, the way the emulator loads either."""

    def __init__(self, path):
        data = Path(path).read_bytes()
        self.sha256 = hashlib.sha256(data).hexdigest()
        elf_at, segs = 0, []
        if data[:4] in (bytes.fromhex('4f153d1d'), bytes.fromhex('5414f5ee')):
            count, = struct.unpack_from('<H', data, 0x18)
            for i in range(count):
                stype, soff, csize, dsize = struct.unpack_from('<QQQQ', data, 0x20 + i * 0x20)
                if stype & 0x800:
                    if csize != dsize:
                        raise ValueError(f'{path}: compressed SELF segment')
                    segs.append(((stype >> 20) & 0xFFF, soff))
            elf_at = 0x20 + count * 0x20
        if data[elf_at:elf_at + 4] != b'\x7fELF':
            raise ValueError(f'{path}: not an ELF or SELF')
        phoff, = struct.unpack_from('<Q', data, elf_at + 0x20)
        phentsize, phnum = struct.unpack_from('<HH', data, elf_at + 0x36)
        self.data, self.loads = data, []
        for i in range(phnum):
            p_type, p_flags, p_offset, p_vaddr, _pa, p_filesz, p_memsz, p_align = struct.unpack_from(
                '<IIQQQQQQ', data, elf_at + phoff + i * phentsize)
            if p_type != 1 or not p_memsz:
                continue
            if segs:
                where = [o for idx, o in segs if idx == i]
                if not where and p_filesz:
                    raise ValueError(f'{path}: no SELF segment for program header {i}')
                p_offset = where[0] if where else 0
            self.loads.append((p_vaddr, p_offset, p_filesz, p_memsz, p_flags, p_align))

    def read(self, rva, size):
        """Bytes the loaded image holds at rva (zeros past the file part), or None if unmapped/partly mapped."""
        for vaddr, off, filesz, memsz, flags, align in self.loads:
            if vaddr <= rva and rva + size <= vaddr + memsz:
                rel = rva - vaddr
                head = self.data[off + rel: off + min(rel + size, filesz)] if rel < filesz else b''
                return head + bytes(size - len(head))
        return None

    def in_exec_padding(self, rva, size):
        """Zero-filled page padding after an executable segment (where the emulator allows caves)."""
        for vaddr, off, filesz, memsz, flags, align in self.loads:
            end = vaddr + memsz
            if flags & 1 and align and rva >= end and rva + size <= (end + align - 1) & ~(align - 1):
                return True
        return False

    def flags_at(self, rva, size):
        for vaddr, off, filesz, memsz, flags, align in self.loads:
            if vaddr <= rva and rva + size <= vaddr + memsz:
                return flags
        return None


def verify_mod(elf, mod):
    for w in mod['memory']:
        rva, off = int(w['offset'], 16), bytes.fromhex(w['off'])
        if len(off) != len(bytes.fromhex(w['on'])):
            return f'on/off lengths differ at 0x{rva:x}'
        if any(off):
            if elf.read(rva, len(off)) != off:
                return f'original bytes differ at 0x{rva:x}'
        else:
            image = elf.read(rva, len(off))
            if image is None:
                if not elf.in_exec_padding(rva, len(off)):
                    return f'cave at 0x{rva:x} is outside the image'
            elif not elf.flags_at(rva, len(off)) & 3:
                return f'cave at 0x{rva:x} is in a segment that is neither code nor data'
            elif any(image):
                return f'cave at 0x{rva:x} is not empty in this executable'
    return None


def short_author(author):
    first = re.split(r'[,/(]', author)[0].strip()
    return first if first and first.lower() not in ('unknown', 'community') else 'community'


def short_name(name):
    # Drop parenthesised translations (non-Latin script) the collection appends to some names.
    return re.sub(r'\s*\([^()]*[\u0400-\u04ff][^()]*\)', '', name).strip()


# Extra words for entries whose effect depends on the launcher's choices.
LABELS = {
    ('PPSA38500', '1080p'): '1080p render, for the game\'s own TAA (Helix presets set the render size themselves)',
}


# A dependent entry needs another entry of the same file; without it, it is left out (and a pure enabler such as
# a Master Code is left out when none of its dependents remain).
DEPENDS = [
    (re.compile(r'^\u21b3'), re.compile(r'^Master Code')),
    (re.compile(r'\(MC Required\)'), re.compile(r'^Master Code')),
    (re.compile(r'needs Decouple|Decouple/deltatime'), re.compile(r'^Decouple gameplay timers')),
    (re.compile(r'needs the general fixes'), re.compile(r'^\[Fixes\]')),
]


def resolve_dependencies(mods, dropped, report, label):
    """mods: kept (name, mod) of one source in order; dropped: names left out. Returns the kept list."""
    changed = True
    while changed:
        changed = False
        names = [n for n, _ in mods]
        for dep, req in DEPENDS:
            have_req = any(req.search(n) for n in names)
            for n in names:
                if dep.search(n) and not have_req:
                    mods = [(a, b) for a, b in mods if a != n]
                    report.append(f'{label}: left out "{n}" (needs an entry that was left out)')
                    changed = True
            enablers = [n for n in names if req.search(n) and n.startswith('Master Code')]
            lost = any(dep.search(n) for n in dropped)
            if enablers and lost:
                for n in enablers:
                    mods = [(a, b) for a, b in mods if a != n]
                    report.append(f'{label}: left out "{n}" (its dependent entries were left out)')
                    dropped = dropped + [n]
                    changed = True
            if changed:
                break
    return mods


def ranges(mod):
    return [(int(w['offset'], 16), int(w['offset'], 16) + len(w['on']) // 2) for w in mod['memory']]


def signature(mod):
    return tuple(sorted((int(w['offset'], 16), w['on']) for w in mod['memory']))


def build(verify, reserved=None):
    reserved = reserved or {}
    groups = {}  # (id, version) -> list of (origin, file, meta, mods, skipped)
    order = ['curated', 'hen-cheats-collection', 'kytyps5-modules']
    for origin in order:
        for path in sorted((HERE / origin).iterdir()):
            if path.suffix not in ('.json', '.mc4', '.shn'):
                continue
            meta, mods, skipped = load_source(path)
            key = (meta['id'].upper(), meta['version'])
            groups.setdefault(key, []).append((origin, path, meta, mods, skipped))

    report, outputs = [], {}
    for (title, version), sources in sorted(groups.items()):
        elf = Elf(verify[title]) if title in verify else None
        merged, seen, credits, provenance, notes = [], {}, [], [], []
        for origin, path, meta, mods, skipped in sources:
            author = meta['author'] or 'unknown'
            if origin != 'curated' and any(k in meta for k in ('source_base', 'relocate_console_immediates')):
                raise SystemExit(f'{path.name}: per-file address options cannot be merged')
            kept_src, dropped = [], []
            for name, why in skipped:
                report.append(f'{title} {path.name}: skipped "{name}" ({why})')
                dropped.append(name)
            for mod in mods:
                sig = signature(mod)
                if sig in seen:
                    report.append(f'{title} {path.name}: "{mod["name"]}" duplicates "{seen[sig]}"')
                    continue
                if elf is not None:
                    why = verify_mod(elf, mod)
                    if why:
                        report.append(f'{title} {path.name}: left out "{mod["name"]}" ({why})')
                        dropped.append(mod['name'])
                        continue
                kept_src.append((mod['name'], mod))
            kept_src = resolve_dependencies(kept_src, dropped, report, f'{title} {path.name}')
            kept = 0
            earlier = [r for e in merged for r in ranges(e)]
            for orig_name, mod in kept_src:
                owned = [r for r in ranges(mod) if any(x0 < r[1] and r[0] < x1 for x0, x1 in reserved.get(title, []))]
                if owned:
                    report.append(f'{title} {path.name}: left out "{orig_name}" (the launcher\'s render presets write '
                                  f'these bytes, at 0x{owned[0][0]:x})')
                    continue
                clash = [r for r in ranges(mod) if any(x0 < r[1] and r[0] < x1 for x0, x1 in earlier)]
                if clash:
                    report.append(f'{title} {path.name}: left out "{orig_name}" (writes bytes an earlier file\'s '
                                  f'entry writes, at 0x{clash[0][0]:x})')
                    continue
                label = LABELS.get((title, mod['name']), short_name(mod['name']))
                name = mod['name'] if origin == 'curated' else f'{label} ({short_author(author)})'
                entry = {'name': name, 'enabled': False, 'memory': mod['memory']}
                merged.append(entry)
                seen[signature(mod)] = name
                kept += 1
            if origin == 'curated':
                with open(path, encoding='utf-8') as f:
                    cur = json.load(f)
                credits += [c for c in cur.get('credits', []) if c not in credits]
                if cur.get('notes'):
                    notes.append(cur['notes'])
            elif author not in credits:
                credits.append(author)
            provenance.append({'file': f'{origin}/{path.name}', 'author': author, 'mods_kept': kept,
                               'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                               **({'source': SOURCES[origin]} if origin in SOURCES else {})})
        for a in merged:
            ra = ranges(a)
            clash = [b['name'] for b in merged if b is not a and
                     any(x0 < y1 and y0 < x1 for x0, x1 in ra for y0, y1 in ranges(b))]
            if clash:
                a['conflicts'] = clash
        doc = {
            'name': f'{GAME_NAMES.get(title, title)} {version}: {len(merged)} cheats and patches (all off)',
            'id': title, 'version': version, 'process': 'eboot.bin',
            'credits': credits,
            'notes': ' '.join(notes + [
                'Bundled with KytyPS5 Native BC-250. Every entry starts off; turn entries on in the launcher\'s Cheats tab or '
                'with PS / F10 in game, then restart the game. Entries with a "conflicts" list write the same bytes: enable only '
                'one of them. Entries marked with an author come from the community collections listed in "sources".']),
            **({'verified_executable_sha256': elf.sha256} if elf else {}),
            'sources': provenance,
            'mods': merged,
        }
        outputs[f'{title}_{version}.json'] = json.dumps(doc, indent=2, ensure_ascii=False) + '\n'
        report.append(f'{title} {version}: {len(merged)} entries from {len(sources)} files'
                      + (' (verified)' if elf else ' (NOT verified)'))
    return outputs, report


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--verify', action='append', default=[], metavar='TITLE=EBOOT')
    ap.add_argument('--reserve', action='append', default=[], metavar='TITLE=FILE')
    ap.add_argument('--out', default=str(HERE.parent / 'patches'))
    args = ap.parse_args()
    verify = dict(v.split('=', 1) for v in args.verify)
    reserved = {}
    for item in args.reserve:
        title, file = item.split('=', 1)
        with open(file, encoding='utf-8') as f:
            for m in json.load(f).get('mods', []):
                reserved.setdefault(title, []).extend(ranges(m))
    outputs, report = build(verify, reserved)
    out = Path(args.out)
    print('\n'.join(report))
    out.mkdir(parents=True, exist_ok=True)
    for name, text in outputs.items():
        (out / name).write_text(text, encoding='utf-8')
    print('wrote', ', '.join(sorted(outputs)), 'to', out)


if __name__ == '__main__':
    main()
