"""Writes the seeds of fuzz_tree_manifest to corpus/tree_manifest: manifests of tree patches as the manifest section
of FORMAT.md lays them out. Run with Python 3.12 or newer."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
FILE, FOLDER, LINK = 0, 1, 2
KEEP, MAKE, OLD, NEW = 0, 1, 2, 3
DONOR, REMOVED, RESTYLED = 1, 2, 4


def uleb(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def prefix_path(prefix):
    return prefix_path.paths[prefix]


prefix_path.paths = {}


def paths(entries):
    out, before = bytearray(), b""
    for entry in entries:
        path = entry[0].encode()
        shared = 0
        while shared < min(len(path), len(before)) and path[shared] == before[shared]:
            shared += 1
        out += uleb(shared) + uleb(len(path) - shared) + path[shared:]
        before = path
        prefix_path.paths[bytes(out)] = entry[0]
        yield bytes(out), entry
        out = bytearray()


def manifest(olds, news, times=False, holes=None):
    out = bytearray(uleb((1 if times else 0) | (2 if holes is not None else 0))) + uleb(len(olds))
    for prefix, (_, kind, attributes, roles, size) in paths(olds):
        out += prefix + uleb(kind) + uleb(attributes) + uleb(roles)
        if kind == FILE:
            out += uleb(size)
    out += uleb(len(news))
    for prefix, (_, kind, attributes, source, extra) in paths(news):
        out += prefix + uleb(kind) + uleb(attributes) + uleb(source)
        if kind == FILE:
            size, origin, time = extra
            out += uleb(size)
            if source in (OLD, NEW):
                out += uleb(origin)
            if times and source != KEEP:
                out += uleb((time << 1) ^ (time >> 63))
            if holes is not None and source != KEEP:
                ranges = holes.get(prefix_path(prefix), [])
                out += uleb(len(ranges))
                end = 0
                for start, length in ranges:
                    out += uleb(start - end) + uleb(length)
                    end = start + length
        elif kind == LINK and source == MAKE:
            out += uleb(len(extra)) + extra.encode()
    return bytes(out + bytes(range(32)))


def main():
    out = HERE / "corpus" / "tree_manifest"
    out.mkdir(parents=True, exist_ok=True)
    olds = [
        ("a.txt", FILE, 0x200 | 0o644, DONOR | REMOVED, 3000),
        ("gone", FOLDER, 0x200 | 0o755, REMOVED, 0),
        ("gone/x", FILE, 0x200 | 0o644, DONOR | REMOVED, 900),
        ("same.txt", FILE, 0x200 | 0o600, RESTYLED, 5000),
    ]
    news = [
        ("a.txt", FILE, 0x200 | 0o644, MAKE, (3010, 0, 0)),
        ("copy", FILE, 0x200 | 0o644, OLD, (5000, 3, 0)),
        ("dir", FOLDER, 0x200 | 0o755, MAKE, None),
        ("dir/link", LINK, 0, MAKE, "../a.txt"),
        ("dir/twin", FILE, 0x200 | 0o644, NEW, (5000, 1, 0)),
        ("same.txt", FILE, 0x200 | 0o755, KEEP, (5000, 0, 0)),
    ]
    (out / "posix").write_bytes(manifest(olds, news))
    (out / "times").write_bytes(manifest(olds, news, times=True))
    (out / "holes").write_bytes(manifest(olds, news, holes={"a.txt": [(0, 1024), (2048, 900)], "copy": [(4096, 904)]}))
    windows = [("a.txt", FILE, 0x2000 | 0x400, MAKE, (10, 0, 0)), ("d", FOLDER, 0x2000 | 0x800, MAKE, None)]
    (out / "windows").write_bytes(manifest([], windows))


if __name__ == "__main__":
    main()
