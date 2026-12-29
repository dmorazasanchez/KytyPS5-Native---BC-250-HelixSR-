#!/usr/bin/env python3
"""Import or extract Sony's QSSR (libScePsmlMfsr2b.prx) from a user-supplied PRX or Control Resonant dump.

Usage:
  extract-qssr.py <libScePsmlMfsr2b.prx | source.lz4.zar | source.zar | game_dir> [--out DIR]

Default output directory: $KYTYPS5_DATA_ROOT/qssr (or ~/.local/share/KytyPS5-Beta/qssr)
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.util
import hashlib
import json
import os
import pathlib
import struct
import sys

BLOCK_SIZE = 64 * 1024
ZARCHIVE_MAGIC = 0x169F52D6
KYL4_VERSION = 0x4B594C34
ZSTD_VERSION = 0x61BF3A01
SELF_MAGIC = b"\x54\x14\xf5\xee"
TARGET_BASENAME = "libScePsmlMfsr2b.prx"


def _lz4_block_py(src: bytes, out_size: int) -> bytes:
    """Pure-Python raw LZ4 block decoder fallback when liblz4.so.1 is unavailable."""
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
        out += src[i : i + lit]
        i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        if off == 0 or off > len(out):
            raise ValueError("bad LZ4 match offset")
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
            out += out[start : start + mlen]
        else:
            for k in range(mlen):
                out.append(out[start + k])
    if len(out) != out_size:
        raise ValueError(f"LZ4 block decoded to {len(out)} bytes, expected {out_size}")
    return bytes(out)


def _try_load_lz4():
    for cand in (os.environ.get("KYL4_LZ4_LIB"), ctypes.util.find_library("lz4"), "liblz4.so.1"):
        if not cand:
            continue
        try:
            lib = ctypes.CDLL(cand)
            lib.LZ4_decompress_safe.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
            lib.LZ4_decompress_safe.restype = ctypes.c_int
            return lib
        except OSError:
            continue
    return None


def _try_load_zstd():
    for cand in (os.environ.get("KYL4_ZSTD_LIB"), ctypes.util.find_library("zstd"), "libzstd.so.1"):
        if not cand:
            continue
        try:
            lib = ctypes.CDLL(cand)
            lib.ZSTD_decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t]
            lib.ZSTD_decompress.restype = ctypes.c_size_t
            return lib
        except OSError:
            continue
    return None


def _zstd_decompress_py(raw: bytes) -> bytes:
    try:
        from compression import zstd  # Python 3.14+ stdlib (bundled in KytyPS5 AppImage)
        return zstd.decompress(raw)
    except ImportError as exc:
        raise RuntimeError("Neither libzstd.so.1 nor Python 3.14 compression.zstd is available") from exc


class ZarArchive:
    def __init__(self, path: pathlib.Path):
        self.path = path
        self.fp = open(path, "rb")
        self.fp.seek(0, os.SEEK_END)
        size = self.fp.tell()
        if size < 144:
            raise ValueError(f"{path}: file too small to be a ZArchive/KYL4")
        self.fp.seek(size - 144)
        footer = self.fp.read(144)
        vals = struct.unpack(">12Q32sQ2I", footer)
        self.sections = [(vals[i], vals[i + 1]) for i in range(0, 12, 2)]
        self.version = vals[14]
        magic = vals[15]
        if magic != ZARCHIVE_MAGIC or self.version not in (KYL4_VERSION, ZSTD_VERSION):
            raise ValueError(f"{path}: invalid ZArchive/KYL4 magic/version ({magic:#x}, {self.version:#x})")

        self.fp.seek(self.sections[1][0])
        self.records = self.fp.read(self.sections[1][1])
        self.fp.seek(self.sections[2][0])
        self.names = self.fp.read(self.sections[2][1])
        self.fp.seek(self.sections[3][0])
        self.tree = self.fp.read(self.sections[3][1])
        self.entries = list(struct.iter_unpack(">4I", self.tree))

        if self.version == KYL4_VERSION:
            self._lz4 = _try_load_lz4()
            self._zstd = None
        else:
            self._zstd = _try_load_zstd()
            self._lz4 = None

    def close(self) -> None:
        self.fp.close()

    def _name_at(self, off: int) -> str:
        if off == 0x7FFFFFFF or off >= len(self.names):
            return ""
        n = self.names[off]
        if n & 0x80:
            n = (n & 0x7F) | (self.names[off + 1] << 7)
            return self.names[off + 2 : off + 2 + n].decode("utf-8", "replace")
        return self.names[off + 1 : off + 1 + n].decode("utf-8", "replace")

    def list_files(self) -> list[tuple[str, int, int]]:
        out: list[tuple[str, int, int]] = []

        def walk(idx: int, prefix: str) -> None:
            flag, a, b, c = self.entries[idx]
            name = self._name_at(flag & 0x7FFFFFFF)
            path = f"{prefix}/{name}" if prefix else name
            if flag & 0x80000000:
                off = a | ((c & 0xFFFF) << 32)
                sz = b | ((c >> 16) << 32)
                out.append((path, off, sz))
            else:
                for child in range(a, a + b):
                    walk(child, path)

        walk(0, "")
        return out

    def _read_block(self, block_idx: int) -> bytes:
        rec_off = (block_idx // 16) * 40
        base = struct.unpack_from(">Q", self.records, rec_off)[0]
        sub = block_idx % 16
        for i in range(sub):
            base += struct.unpack_from(">H", self.records, rec_off + 8 + i * 2)[0] + 1
        comp_size = struct.unpack_from(">H", self.records, rec_off + 8 + sub * 2)[0] + 1
        self.fp.seek(self.sections[0][0] + base)
        raw = self.fp.read(comp_size)
        if comp_size == BLOCK_SIZE:
            return raw
        if self.version == KYL4_VERSION:
            if self._lz4 is not None:
                out = ctypes.create_string_buffer(BLOCK_SIZE)
                got = self._lz4.LZ4_decompress_safe(raw, out, comp_size, BLOCK_SIZE)
                if got != BLOCK_SIZE:
                    raise RuntimeError(f"LZ4 decompress failed at block {block_idx}: {got}")
                return out.raw
            return _lz4_block_py(raw, BLOCK_SIZE)
        if self._zstd is not None:
            out = ctypes.create_string_buffer(BLOCK_SIZE)
            got = self._zstd.ZSTD_decompress(out, BLOCK_SIZE, raw, comp_size)
            if got != BLOCK_SIZE:
                raise RuntimeError(f"ZSTD decompress failed at block {block_idx}: {got}")
            return out.raw
        dec = _zstd_decompress_py(raw)
        if len(dec) != BLOCK_SIZE:
            raise RuntimeError(f"ZSTD decompress failed at block {block_idx}: {len(dec)}")
        return dec

    def read_file(self, off: int, size: int) -> bytes:
        chunks = []
        pos = off
        left = size
        while left > 0:
            blk = self._read_block(pos // BLOCK_SIZE)
            in_blk = pos % BLOCK_SIZE
            take = min(BLOCK_SIZE - in_blk, left)
            chunks.append(blk[in_blk : in_blk + take])
            pos += take
            left -= take
        return b"".join(chunks)


def verify_mfsr2b_prx(data: bytes) -> dict:
    if len(data) < 64 or data[:4] != SELF_MAGIC:
        raise ValueError("Extracted file does not have a valid PS5 SELF header")
    required_strings = [
        b"libScePsmlMfsr2b",
        b"sce::Psml::Mfsr2b::dispatch: ",
        b"sce::Psml::Mfsr2b::createContext: ",
    ]
    for s in required_strings:
        if s not in data:
            raise ValueError(f"Missing expected MFSR2b marker {s!r}")
    weight_sets = []
    for cand in (b"r44_eoie_3d_2p_171", b"r44_eoie_02"):
        if cand in data:
            weight_sets.append(cand.decode("ascii"))
    return {
        "sha256": hashlib.sha256(data).hexdigest(),
        "size": len(data),
        "weight_sets": weight_sets,
        "default_weight_set": "r44_eoie_3d_2p_171" if "r44_eoie_3d_2p_171" in weight_sets else (weight_sets[0] if weight_sets else ""),
        "exports": {
            "init": "qK6Ll0jePDs",
            "getSharedResourcesInitRequirement": "P8Nv6GNg6Ik",
            "createSharedResources": "xzuzGRZyEtc",
            "releaseSharedResources": "gSu+8EdfrVI",
            "getContextInitRequirement": "+f2lu7RLR8w",
            "createContext": "TYJO30eBgDU",
            "releaseContext": "SRRwSchoJ8Q",
            "dispatch": "PZazHznDmRk",
            "dispatchEx": "CnQ0Rc59TBY",
            "dispatchAsync": "YunkoDVGHH4",
        },
    }


def extract_from_source(source: pathlib.Path) -> tuple[bytes, dict]:
    param_info = {}
    if not source.exists():
        raise FileNotFoundError(f"Source not found: {source}")
    if source.is_dir():
        hits = list(source.rglob(TARGET_BASENAME))
        if not hits:
            raise FileNotFoundError(f"{TARGET_BASENAME} not found under {source}")
        prx_bytes = hits[0].read_bytes()
        param_hits = list(source.rglob("param.json"))
        if param_hits:
            try:
                p = json.loads(param_hits[0].read_text(encoding="utf-8", errors="ignore"))
                param_info = {
                    "title_id": p.get("titleId", ""),
                    "content_version": p.get("contentVersion", ""),
                    "title_name": p.get("localizedParameters", {}).get("en-US", {}).get("titleName", ""),
                }
            except Exception:
                pass
        return prx_bytes, param_info

    with source.open("rb") as fh:
        head = fh.read(4)
    if head == SELF_MAGIC:
        return source.read_bytes(), param_info

    zar = ZarArchive(source)
    try:
        files = zar.list_files()
        prx_match = [f for f in files if f[0].lower().endswith("/" + TARGET_BASENAME.lower()) or f[0].lower() == TARGET_BASENAME.lower()]
        if not prx_match:
            raise FileNotFoundError(f"{TARGET_BASENAME} not found inside {source}")
        path, off, sz = prx_match[0]
        prx_bytes = zar.read_file(off, sz)
        param_match = [f for f in files if f[0].lower().endswith("/sce_sys/param.json") or f[0].lower() == "sce_sys/param.json"]
        if param_match:
            try:
                p = json.loads(zar.read_file(param_match[0][1], param_match[0][2]).decode("utf-8", "ignore"))
                param_info = {
                    "title_id": p.get("titleId", ""),
                    "content_version": p.get("contentVersion", ""),
                    "title_name": p.get("localizedParameters", {}).get("en-US", {}).get("titleName", ""),
                }
            except Exception:
                pass
        return prx_bytes, param_info
    finally:
        zar.close()


def _default_out_dir() -> pathlib.Path:
    data_root = os.environ.get("KYTYPS5_DATA_ROOT")
    if data_root:
        return pathlib.Path(data_root) / "qssr"
    xdg = os.environ.get("XDG_DATA_HOME") or str(pathlib.Path.home() / ".local/share")
    return pathlib.Path(xdg) / "KytyPS5-Beta/qssr"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "source",
        type=pathlib.Path,
        help="User-supplied libScePsmlMfsr2b.prx, Control Resonant .lz4.zar/.zar archive, or unpacked directory",
    )
    ap.add_argument(
        "--out",
        type=pathlib.Path,
        default=_default_out_dir(),
        help="Destination directory for QSSR PRX and manifest",
    )
    args = ap.parse_args()

    try:
        prx_bytes, param_info = extract_from_source(args.source.expanduser().resolve())
        meta = verify_mfsr2b_prx(prx_bytes)
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    meta["source_name"] = args.source.name
    if param_info:
        meta["game"] = param_info

    args.out.mkdir(parents=True, exist_ok=True)
    prx_path = args.out / TARGET_BASENAME
    tmp_path = args.out / (TARGET_BASENAME + ".tmp")
    tmp_path.write_bytes(prx_bytes)
    os.replace(tmp_path, prx_path)

    manifest_path = args.out / "qssr.json"
    tmp_manifest = args.out / "qssr.json.tmp"
    tmp_manifest.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp_manifest, manifest_path)

    print(f"Installed QSSR -> {prx_path}")
    print(f"  Size:       {meta['size']} bytes")
    print(f"  SHA-256:    {meta['sha256']}")
    if param_info:
        print(f"  Source:     {param_info.get('title_name')} ({param_info.get('title_id')} {param_info.get('content_version')})")
    print(f"  Weights:    {', '.join(meta['weight_sets'])} (default: {meta['default_weight_set']})")
    print(f"  Manifest:   {manifest_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
