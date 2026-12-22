#!/usr/bin/env python3
"""Build scripts/setup.exe: our own single-file installer.

The installer used to be an IExpress package, but IExpress always launches an
extra, empty command line after the payload has run, so every install ended
with an "Error creating process <>. Reason: The parameter is incorrect." box
even when everything had worked. Nothing in the SED switches that off -- the
fields that look like the cause (`PostInstallCmd`, `UserQuietInstCmd`,
`AdminQuietInstCmd`) were all given real values and the box stayed.

So the payload ships in a trivially simple container appended to a small
Win32 stub (tools/setup_stub.cpp). The stub unpacks it, makes the desktop
shortcut, starts the app and exits 0, with no helper processes at all.

Container layout (little-endian):

    magic    8 bytes  b"NYXOPKG1"
    count    u32      number of files
    entries  count x { nameLen u32, rawSize u64, compSize u64,
                       name (UTF-8, nameLen bytes) }
    blobs    count x compSize bytes, in entry order

Each blob is one MSZIP stream produced by the Windows compression API, which
is the same API the stub decompresses with (cabinet.dll -- present on every
Windows since 8), so no third-party decompressor is involved.

The finished setup.exe is the stub with the container and an 16-byte trailer
appended:

    trailer  8 bytes  b"NYXOTLR1"
    length   u64      byte length of the container

Appending rather than embedding an RCDATA resource keeps the build to plain
`cl` + this script: no .rc file, no resource compiler, and no chance of the
resource being silently dropped by the linker.
"""
from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import os
import struct
import sys
from pathlib import Path

MAGIC = b"NYXOPKG1"
TRAILER = b"NYXOTLR1"
# Files that are part of the program the user runs; everything in the staging
# folder is included, since windeployqt put the exact set there.
SKIP_NAMES = {"config.txt"}

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
cabinet = ctypes.WinDLL("cabinet", use_last_error=True)

COMPRESS_ALGORITHM_MSZIP = 2
ERROR_INSUFFICIENT_BUFFER = 122


class Compressor:
    def __init__(self) -> None:
        self._handle = ctypes.c_void_p()
        if not cabinet.CreateCompressor(COMPRESS_ALGORITHM_MSZIP, None,
                                        ctypes.byref(self._handle)):
            raise OSError("CreateCompressor failed",
                          ctypes.get_last_error())

    def compress(self, data: bytes) -> bytes:
        needed = ctypes.c_size_t(0)
        # A NULL output buffer asks for the required size.
        cabinet.Compress(self._handle, data, len(data), None, 0,
                         ctypes.byref(needed))
        buf = ctypes.create_string_buffer(needed.value)
        written = ctypes.c_size_t(0)
        if not cabinet.Compress(self._handle, data, len(data), buf,
                                needed.value, ctypes.byref(written)):
            raise OSError("Compress failed", ctypes.get_last_error())
        return buf.raw[:written.value]

    def close(self) -> None:
        if self._handle:
            cabinet.CloseCompressor(self._handle)
            self._handle = ctypes.c_void_p()


def collect(staging: Path) -> list[Path]:
    files = []
    for item in sorted(staging.rglob("*")):
        if item.is_file() and item.name not in SKIP_NAMES:
            files.append(item)
    return files


def read_all(path: Path) -> bytes:
    with open(path, "rb") as fh:
        return fh.read()


def build_container(staging: Path, files: list[Path]) -> bytes:
    comp = Compressor()
    try:
        blobs = []
        entries = []
        for path in files:
            raw = read_all(path)
            blob = comp.compress(raw)
            name = path.relative_to(staging).as_posix().encode("utf-8")
            entries.append((name, len(raw), len(blob)))
            blobs.append(blob)
    finally:
        comp.close()

    out = bytearray()
    out += MAGIC
    out += struct.pack("<I", len(entries))
    for name, raw_len, comp_len in entries:
        out += struct.pack("<IQQ", len(name), raw_len, comp_len)
        out += name
    for blob in blobs:
        out += blob
    return bytes(out)


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print("usage: make_payload.py <staging-dir> <stub.exe> <out.exe>")
        return 2
    staging = Path(argv[1])
    stub = Path(argv[2])
    out = Path(argv[3])
    if not stub.is_file():
        print(f"error: stub not found: {stub}")
        return 1

    files = collect(staging)
    if not files:
        print(f"error: no payload files in {staging}")
        return 1

    container = build_container(staging, files)
    out.parent.mkdir(parents=True, exist_ok=True)
    data = read_all(stub) + container + TRAILER + struct.pack("<Q", len(container))
    with open(out, "wb") as fh:
        fh.write(data)

    raw_total = sum(p.stat().st_size for p in files)
    print(f"payload files : {len(files)}")
    print(f"raw bytes     : {raw_total:,}")
    print(f"container     : {len(container):,}")
    print(f"setup.exe     : {out}  ({len(data):,} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
