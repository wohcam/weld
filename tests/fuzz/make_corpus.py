"""Writes the seed corpora in corpus/ from the pairs and patches in tests/data. Run with Python 3.12 or newer."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
DATA = HERE.parent / "data"


def framed(flags, old, rest):
    return bytes([flags]) + len(old).to_bytes(2, "little") + old + rest


def main():
    for target in ("apply", "inspect", "roundtrip"):
        (HERE / "corpus" / target).mkdir(parents=True, exist_ok=True)
    for patch_path in sorted(DATA.glob("*.weld")):
        name = patch_path.name.removesuffix(".weld")
        pair = name.removesuffix(".chunked")
        if not (DATA / f"{pair}.old").exists():
            continue
        old = (DATA / f"{pair}.old").read_bytes()
        new = (DATA / f"{pair}.new").read_bytes()
        patch = patch_path.read_bytes()
        (HERE / "corpus" / "inspect" / name).write_bytes(patch)
        (HERE / "corpus" / "apply" / name).write_bytes(framed(1, old, patch))
        if name == pair:
            (HERE / "corpus" / "roundtrip" / name).write_bytes(framed(0, old[:2048], new[:2048]))


if __name__ == "__main__":
    main()
