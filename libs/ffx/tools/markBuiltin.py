#!/usr/bin/env python3
"""Marks a PE file as a Wine builtin: "Wine builtin DLL" right after the DOS header (offset 0x40), where Wine's loader
looks for it. Only a builtin can stand in for a native DLL through a DllOverrides "builtin" entry, which is how
crispier-ffx replaces a game's amd_fidelityfx_vk.dll without touching the game's copy."""
import struct
import sys

SIGNATURE = b"Wine builtin DLL\0"

path = sys.argv[1]
with open(path, "r+b") as f:
    data = bytearray(f.read())
    if data[:2] != b"MZ":
        sys.exit(f"{path}: not a PE file")
    peOffset = struct.unpack_from("<I", data, 0x3C)[0]
    if peOffset < 0x40 + len(SIGNATURE):
        sys.exit(f"{path}: no room for the builtin signature (PE header at 0x{peOffset:x})")
    data[0x40:0x40 + len(SIGNATURE)] = SIGNATURE
    f.seek(0)
    f.write(data)
