"""Prints the CRC-32 and size of what zlib 1.3.1's deflate makes of each input of the Deflate.ZlibLevels test, at
levels 1 to 9 with 15 window bits, memory level 8 and the default strategy, in one call that finishes it. Run with a
Python whose zlib module is 1.3.1 (zlib.ZLIB_RUNTIME_VERSION); the test's table is this script's output."""

import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
FILES = ["text.old", "table.old", "noise.old", "bundle.new"]


def inputs():
    named = [(name, (HERE / name).read_bytes()) for name in FILES]
    named.append(("zeros", bytes(100000)))
    named.append(("period251", bytes(i % 251 for i in range(300000))))
    joined = b"".join(data for _, data in named[:4])
    big = bytearray()
    while len(big) < 1_200_000:
        big += joined
        big += len(big).to_bytes(4, "little")
    named.append(("big", bytes(big)))
    return named


def main():
    if zlib.ZLIB_RUNTIME_VERSION != "1.3.1":
        sys.exit(f"zlib {zlib.ZLIB_RUNTIME_VERSION}, not 1.3.1")
    for name, data in inputs():
        cells = []
        for level in range(1, 10):
            deflater = zlib.compressobj(level, zlib.DEFLATED, -15, 8, zlib.Z_DEFAULT_STRATEGY)
            stream = deflater.compress(data) + deflater.flush()
            cells.append(f"{{0x{zlib.crc32(stream):08X}, {len(stream)}}}")
        print(f'\t{{"{name}", {{{{{", ".join(cells)}}}}}}},')


if __name__ == "__main__":
    main()
