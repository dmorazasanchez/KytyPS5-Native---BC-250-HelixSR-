# Copied from the static-precompile tooling (KytyPS5-DemonsSouls-FrameGen-source/tools/local/static-precompile/gamefs.py),
# ZArchive reader only. Read-only: archives are never modified or extracted.
"""Read-only game file access over a directory or a ZArchive (.zar / KYL4 .lz4.zar) dump.

The seed tooling predates ZArchive dumps; this module lets precompile.py treat a
.zar archive exactly like the emulator does (a mounted app0), without extracting
tens of gigabytes first. Only pure reads are supported — archives are
stream-mounted read-only, like the emulator.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import io
import mmap
import struct
from compression import zstd
from pathlib import Path, PurePosixPath

_COMPRESSED_BLOCK_SIZE = 64 * 1024
_ENTRIES_PER_OFFSETRECORD = 16


def _lz4_block(src, out_size):
    """Decode one raw LZ4 block (no frame header), as kyl4conv writes them. Pure Python
    fallback when liblz4 is unavailable on the host."""
    out = bytearray()
    i, n = 0, len(src)
    while i < n:
        token = src[i]
        i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        out += src[i:i + lit]
        i += lit
        if i >= n:  # the last sequence has literals only
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        if off == 0 or off > len(out):
            raise ValueError('bad LZ4 match offset')
        mlen = token & 15
        if mlen == 15:
            while True:
                b = src[i]
                i += 1
                mlen += b
                if b != 255:
                    break
        mlen += 4
        start = len(out) - off
        if off >= mlen:
            out += out[start:start + mlen]
        else:  # overlapping copy repeats the last off bytes
            for k in range(mlen):
                out.append(out[start + k])
    if len(out) != out_size:
        raise ValueError(f'LZ4 block decoded to {len(out)} bytes, expected {out_size}')
    return bytes(out)


def _u16be(b, o):
    return struct.unpack_from('>H', b, o)[0]


def _u32be(b, o):
    return struct.unpack_from('>I', b, o)[0]


def _u64be(b, o):
    return struct.unpack_from('>Q', b, o)[0]


_lz4_lib = None
_lz4_checked = False


def _decode_lz4(comp):
    global _lz4_lib, _lz4_checked
    if not _lz4_checked:
        _lz4_checked = True
        bundled = Path(__file__).resolve().parents[3] / 'runtime/lib/liblz4.so.1'
        library = str(bundled) if bundled.is_file() else ctypes.util.find_library('lz4')
        if library:
            try:
                lib = ctypes.CDLL(library)
                lib.LZ4_decompress_safe.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
                lib.LZ4_decompress_safe.restype = ctypes.c_int
                _lz4_lib = lib
            except OSError:
                _lz4_lib = None
    if _lz4_lib is not None:
        dst = ctypes.create_string_buffer(_COMPRESSED_BLOCK_SIZE)
        got = _lz4_lib.LZ4_decompress_safe(comp, dst, len(comp), len(dst))
        if got != len(dst):
            raise ValueError('Damaged KYL4 compressed block')
        return dst.raw
    return _lz4_block(comp, _COMPRESSED_BLOCK_SIZE)


class Zar:
    """Minimal read-only reader for the ZArchive v1 container format (zstd, or KYL4 with LZ4 blocks)."""

    def __init__(self, path):
        self.path = Path(path)
        self._fh = open(self.path, 'rb')
        self._mm = mmap.mmap(self._fh.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            self._parse()
        except BaseException:
            self.close()
            raise

    def close(self):
        self._mm.close()
        self._fh.close()

    def _parse(self):
        mm = self._mm
        size = len(mm)
        if size <= 144:
            raise ValueError(f'{self.path}: not a ZArchive (too small)')
        version = _u32be(mm, size - 8)
        magic = _u32be(mm, size - 4)
        # 0x61BF3A01: ZArchive v1 (zstd blocks); 0x4B594C34 "KYL4": the same layout with LZ4 blocks (kyl4conv)
        if magic != 0x169F52D6 or version not in (0x61BF3A01, 0x4B594C34):
            raise ValueError(f'{self.path}: bad ZArchive footer magic')
        self._lz4 = version == 0x4B594C34
        total_size = _u64be(mm, size - 16)
        if total_size != size:
            raise ValueError(f'{self.path}: footer size mismatch {total_size} vs {size}')

        sections = []
        for i in range(6):
            sections.append((_u64be(mm, size - 144 + i * 16),
                             _u64be(mm, size - 144 + i * 16 + 8)))
        (self._comp_offset, self._comp_size), (off_offset, off_size), (names_offset, names_size), \
            (tree_offset, tree_size), _meta_dir, _meta_data = sections

        records = []
        for o in range(off_offset, off_offset + off_size, 8 + 2 * _ENTRIES_PER_OFFSETRECORD):
            base = _u64be(mm, o)
            sizes = [_u16be(mm, o + 8 + i * 2) for i in range(_ENTRIES_PER_OFFSETRECORD)]
            records.append((base, sizes))
        self._records = records
        self._names = mm[names_offset:names_offset + names_size]

        self._tree = []
        for o in range(tree_offset, tree_offset + tree_size, 16):
            name_type = _u32be(mm, o)
            a = _u32be(mm, o + 4)
            b = _u32be(mm, o + 8)
            c = _u32be(mm, o + 12)
            is_file = bool(name_type & 0x80000000)
            name_off = name_type & 0x7FFFFFFF
            if is_file:
                file_offset = a | ((c & 0xFFFF) << 32)
                file_size = b | (((c & 0xFFFF0000) << 16) & 0xFFFFFFFFFFFFFFFF)
                self._tree.append((is_file, name_off, file_offset, file_size, 0, 0))
            else:
                self._tree.append((is_file, name_off, 0, 0, a, b))
        self._block_cache = {}
        self._build_index()

    def _build_index(self):
        nodes = []  # (path, is_file)
        stack = []
        dir_children_start = self._tree[0][4]
        count = self._tree[0][5]

        def visit(idx, prefix):
            is_file, name_off, fo, fs, start, cnt = self._tree[idx]
            name = self._name(name_off)
            full = f'{prefix}/{name}' if prefix else name
            nodes.append((full, is_file, idx))
            if not is_file:
                for i in range(start, start + cnt):
                    visit(i, full)

        for i in range(dir_children_start, dir_children_start + count):
            visit(i, '')
        self._nodes = nodes
        self._bypath = {}
        for full, is_file, idx in nodes:
            self._bypath.setdefault(full.lower(), (idx, is_file, full))

    def paths(self):
        for full, is_file, _idx in self._nodes:
            yield full, is_file

    def lookup(self, path):
        """Return (node index, is_file, canonical path) or None."""
        key = str(path).strip('/').lower()
        return self._bypath.get(key)

    def _name(self, name_off):
        if name_off == 0x7FFFFFFF or name_off >= len(self._names):
            return ''
        first = self._names[name_off]
        length = first & 0x7F
        if first & 0x80:
            length |= self._names[name_off + 1] << 7
            name_off += 2
        else:
            name_off += 1
        if name_off + length > len(self._names):
            return ''
        return bytes(self._names[name_off:name_off + length]).decode('cp1252')

    # --- compressed block access ---

    def _block(self, block_index):
        # which record and offset within the record
        rec = block_index // _ENTRIES_PER_OFFSETRECORD
        idx = block_index % _ENTRIES_PER_OFFSETRECORD
        base, sizes = self._records[rec]
        offset = base + sum(s + 1 for s in sizes[:idx])
        comp = bytes(self._mm[self._comp_offset + offset:self._comp_offset + offset + sizes[idx] + 1])
        if block_index in self._block_cache:
            return self._block_cache[block_index]
        if len(comp) == _COMPRESSED_BLOCK_SIZE:
            raw = comp  # stored uncompressed
        else:
            if self._lz4:
                raw = _decode_lz4(comp)
            else:
                raw = zstd.ZstdDecompressor().decompress(comp, max_length=_COMPRESSED_BLOCK_SIZE)
        if len(raw) != _COMPRESSED_BLOCK_SIZE:
            raise ValueError(f'{self.path}: damaged compressed block {block_index}')
        if len(self._block_cache) > 64:
            self._block_cache.clear()
        self._block_cache[block_index] = raw
        return raw

    def read_node(self, index):
        is_file, _name_off, fo, fs, _s, _c = self._tree[index]
        if not is_file:
            raise IsADirectoryError(index)
        out = bytearray()
        offset = 0
        while offset < fs:
            b = (fo + offset) // _COMPRESSED_BLOCK_SIZE
            blk = self._block(b)
            start = (fo + offset) % _COMPRESSED_BLOCK_SIZE
            take = min(len(blk) - start, fs - offset)
            out += blk[start:start + take]
            offset += take
        return bytes(out)
