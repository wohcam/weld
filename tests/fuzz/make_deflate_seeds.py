"""Writes the seeds of fuzz_deflate_transform to corpus/deflate_transform: raw DEFLATE streams of a few kinds (mode
0), a plaintext with a recipe (mode 1) and a pair of plaintexts for gzip members (mode 2). Run with Python 3.12 or
newer."""

import random
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent


def raw(data, level, strategy=zlib.Z_DEFAULT_STRATEGY):
    c = zlib.compressobj(level, zlib.DEFLATED, -15, 8, strategy)
    return c.compress(data) + c.flush()


def main():
    out = HERE / "corpus" / "deflate_transform"
    out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(5)
    text = bytes(rng.choice(b"abcdefgh \n") for _ in range(3000)) * 2
    noise = bytes(rng.getrandbits(8) for _ in range(700))
    (out / "stream-6").write_bytes(b"\x00" + raw(text, 6))
    (out / "stream-1").write_bytes(b"\x03" + raw(text, 1))
    (out / "stream-stored").write_bytes(b"\x06" + raw(noise, 0))
    (out / "stream-huffman").write_bytes(b"\x09" + raw(text, 6, zlib.Z_HUFFMAN_ONLY))
    (out / "recipe").write_bytes(b"\x01" + (500).to_bytes(2, "little") + text[:500] + bytes([6, 0, 0, 0]))
    edited = text[:2000] + b"edited" + text[2000:4000]
    (out / "gzip-pair").write_bytes(b"\x02" + bytes([128]) + text[:4000] + edited)


if __name__ == "__main__":
    main()
