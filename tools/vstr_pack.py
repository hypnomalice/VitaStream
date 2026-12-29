#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack a directory of assets into a VitaStream .vpak indexed archive (FNV-1a sorted table + CRC-32)."""
import argparse
import re
import struct
import sys
import zlib
from pathlib import Path

VPAK_MAGIC = 0x4B415056  # 'VPAK'


def fnv1a_64(path_str: str) -> int:
    norm = re.sub(r"/+", "/", path_str.replace("\\", "/")).lstrip("/").lower()
    h = 0xCBF29CE484222325
    for b in norm.encode("utf-8"):
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def main() -> int:
    ap = argparse.ArgumentParser(description="Build a VitaStream .vpak archive from a directory.")
    ap.add_argument("input_dir", help="Root directory to pack")
    ap.add_argument("output_vpak", help="Output .vpak file path")
    args = ap.parse_args()

    root = Path(args.input_dir)
    files = sorted(p for p in root.rglob("*") if p.is_file())
    entries = []
    seen_hashes = {}
    for p in files:
        rel = p.relative_to(root).as_posix()
        h = fnv1a_64(rel)
        if h in seen_hashes:
            print(f"ERROR: duplicate VFS path hash 0x{h:016x}: {rel!r} vs {seen_hashes[h]!r}", file=sys.stderr)
            return 1
        seen_hashes[h] = rel
        raw = p.read_bytes()
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        entries.append((h, rel, raw, crc))

    entries.sort(key=lambda e: e[0])
    # Header: magic(4), version(4), count(4), reserved(4) = 16 bytes
    # Table: count * 32 bytes: hash(8), data_off(8), raw_size(4), stored_size(4), crc32(4), flags(4)
    header_size = 16
    table_size = len(entries) * 32
    cur_off = header_size + table_size

    table_bytes = bytearray()
    payload_bytes = bytearray()
    for h, _rel, raw, crc in entries:
        table_bytes += struct.pack("<QQIIII", h, cur_off, len(raw), len(raw), crc, 0)
        payload_bytes += raw
        cur_off += len(raw)

    out = Path(args.output_vpak)
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("wb") as f:
        f.write(struct.pack("<IIII", VPAK_MAGIC, 1, len(entries), 0))
        f.write(table_bytes)
        f.write(payload_bytes)
    print(f"Packed {len(entries)} files -> {out} ({cur_off:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
