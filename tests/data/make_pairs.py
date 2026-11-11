"""Writes the small old/new file pairs in this folder. Run with Python 3.12 or newer; the output is the same everywhere."""

import random
import struct
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORDS = ("apply block chunk copy delta diff entry file format frame hash header index literal match memory "
         "offset old patch range read size stream suffix table window write zero").split()


def text_pair(rng):
    lines = [" ".join(rng.choice(WORDS) for _ in range(rng.randint(3, 12))) for _ in range(400)]
    old = "\n".join(lines) + "\n"
    for _ in range(25):
        at = rng.randrange(len(lines))
        match rng.randrange(3):
            case 0:
                lines.insert(at, " ".join(rng.choice(WORDS) for _ in range(rng.randint(3, 12))))
            case 1:
                del lines[at]
            case _:
                lines[at] = lines[at].upper()
    return old.encode(), ("\n".join(lines) + "\n").encode()


def table_pair(rng):
    # Records hold 32-bit offsets into the file; inserting bytes moves every offset after the insertion.
    offsets = sorted(rng.sample(range(16384), 600))
    tags = [rng.getrandbits(32) for _ in offsets]
    payload = rng.randbytes(4096)
    shift = 48

    def table(values):
        return b"".join(struct.pack("<II", value, tag) for value, tag in zip(values, tags))

    old = table(offsets) + payload
    moved = [offset + shift if offset >= 8000 else offset for offset in offsets]
    return old, table(moved) + payload[:2000] + rng.randbytes(shift) + payload[2000:]


def random_pair(rng):
    old = rng.randbytes(12288)
    blocks = [old[i:i + 1024] for i in range(0, len(old), 1024)]
    rng.shuffle(blocks)
    blocks[3] = rng.randbytes(700)
    del blocks[7]
    return old, b"".join(blocks)


def sparse_pair(rng):
    old = bytearray(8192)
    for _ in range(300):
        old[rng.randrange(len(old))] = rng.randrange(1, 256)
    new = bytearray(old)
    for _ in range(40):
        new[rng.randrange(len(new))] ^= 1 << rng.randrange(8)
    return bytes(old), bytes(new)


PAIRS = {"text": text_pair, "table": table_pair, "random": random_pair, "sparse": sparse_pair}


def main():
    for name, make in PAIRS.items():
        old, new = make(random.Random(name))
        (HERE / f"{name}.old").write_bytes(old)
        (HERE / f"{name}.new").write_bytes(new)


if __name__ == "__main__":
    main()
