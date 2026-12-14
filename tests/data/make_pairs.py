"""Writes the small old/new file pairs and folder pair in this folder. Run with Python 3.12 or newer after
make_exe_cases.py. The output is the same everywhere, except the archive and recipes pairs' DEFLATE streams, which are
what the zlib Python links writes."""

import io
import random
import shutil
import struct
import zipfile
import zlib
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


def noise_pair(rng):
    # Enough fresh bytes that the patch states whole hashes and a hash for each chunk.
    old = rng.randbytes(16384)
    blocks = [old[i:i + 1024] for i in range(0, len(old), 1024)]
    rng.shuffle(blocks)
    blocks[5] = rng.randbytes(5000)
    return old, b"".join(blocks)


def exe(name):
    return (HERE / "exe" / name).read_bytes()


def filler(rng, size):
    # Lowercase letters, like a tar header's text, hold no executable format's magic number.
    return bytes(rng.choice(b"abcdefghijklmnopqrstuvwxyz") for _ in range(size))


def bundle_pair(rng):
    # Executables one after another between filler, as an archive that stores them uncompressed holds them.
    files = (("pe-base.exe", "pe-shifted.exe"), ("arm64-elf-pie-base.elf", "arm64-elf-pie-shifted.elf"),
             ("dex-base.dex", "dex-shifted.dex"))
    pads = [filler(rng, rng.randint(100, 500)) for _ in files]
    tail = filler(rng, 1000)
    old = b"".join(pad + exe(base) for pad, (base, _) in zip(pads, files)) + tail
    new = b"".join(pad + exe(edited) for pad, (_, edited) in zip(pads, files)) + tail
    return old, new


def zip_of(members):
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        for name, data in members:
            info = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
            info.create_system = 3
            archive.writestr(info, data, zipfile.ZIP_DEFLATED, 6)
    return out.getvalue()


def archive_pair(rng):
    notes_old, notes_new = text_pair(rng)
    return (zip_of([("notes.txt", notes_old), ("app.exe", exe("pe-base.exe"))]),
            zip_of([("notes.txt", notes_new), ("app.exe", exe("pe-shifted.exe"))]))


def gzip_member(data, mem_level, flush_every):
    deflater = zlib.compressobj(6, zlib.DEFLATED, -15, mem_level)
    body = b""
    for at in range(0, len(data), flush_every):
        body += deflater.compress(data[at:at + flush_every]) + deflater.flush(zlib.Z_SYNC_FLUSH)
    body += deflater.flush()
    return b"\x1f\x8b\x08\0\0\0\0\0\0\xff" + body + struct.pack("<II", zlib.crc32(data), len(data))


def recipes_pair(rng):
    # Streams that zlib's level 6 alone does not make, so that their recipes hold token fixes, block fixes and
    # checkpoints: one of over 2 MiB flushed every 64 KiB, and one deflated with a larger hash and token buffer.
    notes_old, notes_new = text_pair(rng)
    pattern = text_pair(rng)[0][:4096]
    copies = [b"%06d " % i + pattern for i in range(540)]
    long_old = b"".join(copies)
    for at in rng.sample(range(len(copies)), 3):
        copies[at] = copies[at].replace(b"patch", b"PATCH", 1)
    long_new = b"".join(copies)
    return (gzip_member(long_old, 8, 65536) + gzip_member(notes_old, 9, 8192),
            gzip_member(long_new, 8, 65536) + gzip_member(notes_new, 9, 8192))


def tree_pair(rng):
    readme_old, readme_new = text_pair(rng)
    table_old, table_new = table_pair(rng)
    same = filler(rng, 3000)
    old = {"readme.txt": readme_old, "lib/table.bin": table_old, "bin/app.exe": exe("pe-base.exe"),
           "same.txt": same, "gone.txt": filler(rng, 700)}
    new = {"readme.txt": readme_new, "lib/table.bin": table_new, "bin/app.exe": exe("pe-shifted.exe"),
           "same.txt": same, "docs/readme-before.txt": readme_old, "added/data.bin": rng.randbytes(2000)}
    return old, new


PAIRS = {"text": text_pair, "table": table_pair, "random": random_pair, "sparse": sparse_pair, "noise": noise_pair,
         "bundle": bundle_pair, "archive": archive_pair, "recipes": recipes_pair}


def main():
    for name, make in PAIRS.items():
        old, new = make(random.Random(name))
        (HERE / f"{name}.old").write_bytes(old)
        (HERE / f"{name}.new").write_bytes(new)
    (HERE / "empty.new").write_bytes(b"")
    for side, files in zip(("old", "new"), tree_pair(random.Random("tree"))):
        shutil.rmtree(HERE / "tree" / side, ignore_errors=True)
        for path, data in files.items():
            (HERE / "tree" / side / path).parent.mkdir(parents=True, exist_ok=True)
            (HERE / "tree" / side / path).write_bytes(data)


if __name__ == "__main__":
    main()
