"""Writes executable-aware patches of the executable seeds in corpus/pe and corpus/elf as seeds for fuzz_apply and
fuzz_inspect, so that both reach the map and the reference finder, and each seed with its edited version and the map
as a seed for fuzz_exe_roundtrip.

usage: make_exe_patches.py <weld_exe_predict> <weld_exe_patch>
Both are development tools of a weld build (tests/exe)."""

import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SEEDS = ["pe/tables", "elf/pie", "elf/exec", "elf/nobits"]
# Addresses up to 0x2000 move by 0x10 and those from 0x400000 by 0x30: every kind of field in the seeds changes.
MAP = [(0, 0x10), (0x400000, 0x400030)]


def framed(flags, old, rest):
    return bytes([flags]) + len(old).to_bytes(2, "little") + old + rest


def uleb(value):
    out = bytearray()
    while value > 0x7F:
        out.append(value & 0x7F | 0x80)
        value >>= 7
    return bytes(out + bytes([value]))


def encoded_map(blocks):
    """The map as a patch holds it: per block, the gap from the previous block's start and the change of its shift,
    zigzag coded."""
    out, start, shift = b"", 0, 0
    for old, new in blocks:
        change = new - old - shift
        out += uleb(old - start) + uleb(2 * change if change >= 0 else -2 * change - 1)
        start, shift = old, new - old
    return out


def main():
    predict_tool, patch_tool = sys.argv[1:3]
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        map_path = work / "map"
        map_path.write_bytes(b"".join(struct.pack("<2q", *block) for block in MAP))
        (HERE / "corpus" / "exe_roundtrip").mkdir(exist_ok=True)
        for index, seed in enumerate(SEEDS):
            old_path = HERE / "corpus" / seed
            predicted = work / "predicted"
            subprocess.run([predict_tool, "apply", old_path, map_path, predicted], check=True, capture_output=True)
            new = bytearray(predicted.read_bytes())
            for at in (len(new) // 3, len(new) // 2, 2 * len(new) // 3):
                new[at] ^= 0x5A
            new_path = work / "new"
            new_path.write_bytes(new)
            patch_path = work / "patch"
            subprocess.run([patch_tool, old_path, new_path, map_path, patch_path], check=True, capture_output=True)
            name = "exe-" + seed.replace("/", "-")
            patch = patch_path.read_bytes()
            (HERE / "corpus" / "inspect" / name).write_bytes(patch)
            (HERE / "corpus" / "apply" / name).write_bytes(framed(1, old_path.read_bytes(), patch))
            # Levels 1, 3, 9 and 19 with chunks of 64 to 512 bytes.
            old, mapped = old_path.read_bytes(), encoded_map(MAP)
            sizes = len(old).to_bytes(2, "little") + bytes([len(mapped)])
            (HERE / "corpus" / "exe_roundtrip" / name).write_bytes(bytes([5 * index]) + sizes + mapped + old + new)


if __name__ == "__main__":
    main()
