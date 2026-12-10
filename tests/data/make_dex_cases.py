"""Builds the DEX files in exe/: a small program of classes whose methods load strings, read static fields, create
objects, call each other and catch exceptions, with debug info, a class annotation and static values, each with
edited versions, for the round-trip tests of executable-aware patches. The pools are sorted as the DEX format asks,
so a string, type, field or method added or removed moves the indexes of the ones after it.

usage: make_dex_cases.py
Run with Python 3.12 or newer."""

import hashlib
import struct
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "exe"
CLASSES = 16
METHODS = 4


def uleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def sleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        done = (v == 0 and not b & 0x40) or (v == -1 and b & 0x40)
        out.append(b | (0 if done else 0x80))
        if done:
            return bytes(out)


def string_data(s):
    return uleb(len(s)) + s.encode() + b"\0"


class Program:
    """Classes named by names, each with a static and an instance field and METHODS methods; salt changes the
    strings of the methods of the classes in edited; extra adds a long string that sorts first."""

    def __init__(self, names, edited=(), extra=False):
        self.names = names
        self.edited = set(edited)
        self.extra = extra
        self.classes = [f"Lapp/{n};" for n in names]

    def literal(self, c, m):
        salt = "x" if self.names[c] in self.edited else ""
        return f"text {self.names[c]} {m}{salt}"


def build(program):
    obj, string, exc, meta = "Ljava/lang/Object;", "Ljava/lang/String;", "Ljava/lang/Exception;", "Lapp/Meta;"
    classes = program.classes
    n = len(classes)
    types = sorted({obj, string, exc, meta, "I", "V", *classes})
    # (class, name, type)
    fields = sorted({(c, "count", "I") for c in classes} | {(c, "label", string) for c in classes})
    # protos: (shorty, return, params)
    protos = sorted({("II", "I", ("I",)), ("I", "I", ()), ("V", "V", ())}, key=lambda p: (p[1], p[2]))
    methods = {(string, "length", ("I", "I", ())), (obj, "<init>", ("V", "V", ()))}
    for c in classes:
        methods.add((c, "<init>", ("V", "V", ())))
        for m in range(METHODS):
            methods.add((c, f"m{m}", ("II", "I", ("I",))))
    strings = set(types) | {f[1] for f in fields} | {m[1] for m in methods} | {p[0] for p in protos}
    strings |= {"Meta.java", "d1", "value", "k"}
    for i in range(n):
        for m in range(METHODS):
            strings.add(program.literal(i, m))
    if program.extra:
        strings.add("A" + "long string " * 40)
    strings = sorted(strings)
    s_index = {s: i for i, s in enumerate(strings)}
    types = sorted(types, key=lambda t: s_index[t])
    t_index = {t: i for i, t in enumerate(types)}
    protos = sorted(protos, key=lambda p: (t_index[p[1]], [t_index[x] for x in p[2]]))
    p_index = {p: i for i, p in enumerate(protos)}
    fields = sorted(fields, key=lambda f: (t_index[f[0]], s_index[f[1]], t_index[f[2]]))
    f_index = {f: i for i, f in enumerate(fields)}
    methods = sorted(methods, key=lambda m: (t_index[m[0]], s_index[m[1]], p_index[m[2]]))
    m_index = {m: i for i, m in enumerate(methods)}

    header_size = 0x70
    ids = (4 * len(strings) + 4 * len(types) + 12 * len(protos) + 8 * len(fields) + 8 * len(methods) + 32 * n)
    data = bytearray()
    data_off = header_size + ids
    items = {}

    def at():
        return data_off + len(data)

    def align():
        while len(data) % 4:
            data.append(0)

    def item(kind):
        items.setdefault(kind, [at(), 0])
        items[kind][1] += 1
        return at()

    params = {}
    for p in protos:
        if p[2]:
            align()
            params[p] = item(0x1001)
            data.extend(struct.pack("<I", len(p[2])) + b"".join(struct.pack("<H", t_index[t]) for t in p[2]))
    # Code: each method loads a string, takes its length, reads a static field, calls the next class's method,
    # creates an object of it inside a try block, and returns.
    code = {}
    for i, c in enumerate(classes):
        nxt = classes[(i + 1) % n]
        for m in range(METHODS):
            align()
            code[(c, m)] = item(0x2001)
            insns = [0x001A | (0 << 8), s_index[program.literal(i, m)],
                     0x106E, m_index[(string, "length", ("I", "I", ()))], 0x0000,
                     0x010A,
                     0x0260, f_index[(c, "count", "I")],
                     0x1071, m_index[(nxt, f"m{(m + 1) % METHODS}", ("II", "I", ("I",)))], 0x0001,
                     0x010A,
                     0x0322, t_index[nxt],
                     0x031F, t_index[nxt],
                     0x12B0,
                     0x0138, 0x0003,
                     0x7112,
                     0x010F]
            tries = struct.pack("<IHH", 8, 8, 1)
            handlers = uleb(1) + sleb(1) + uleb(t_index[exc]) + uleb(20)
            code[(c, m)] = (code[(c, m)], insns, tries, handlers)
            data.extend(b"\0" * (16 + 2 * len(insns) + (2 if len(insns) % 2 else 0) + len(tries) + len(handlers)))
    code_items = code
    string_offsets = {}
    for s in strings:
        string_offsets[s] = item(0x2002)
        data.extend(string_data(s))
    debug = {}
    for i, c in enumerate(classes):
        for m in range(METHODS):
            debug[(c, m)] = item(0x2003)
            data.extend(uleb(10 + m) + uleb(1) + uleb(s_index["value"] + 1) + bytes([0x07]) +
                        bytes([0x03]) + uleb(1) + uleb(s_index["k"] + 1) + uleb(t_index["I"] + 1) + bytes([0x1A]) +
                        bytes([0x09]) + uleb(s_index["Meta.java"] + 1) + bytes([0x00]))
    annotation = item(0x2004)
    values = [program.literal(i, 0) for i in range(n)]
    data.extend(bytes([1]) + uleb(t_index[meta]) + uleb(1) + uleb(s_index["d1"]) + bytes([0x1C]) + uleb(len(values)) +
                b"".join(bytes([0x17 | (1 << 5)]) + struct.pack("<H", s_index[v]) for v in values))
    align()
    annotation_set = item(0x1003)
    data.extend(struct.pack("<II", 1, annotation))
    directories = {}
    for c in classes:
        align()
        directories[c] = item(0x2006)
        data.extend(struct.pack("<IIII", annotation_set, 0, 0, 0))
    class_data = {}
    for c in classes:
        class_data[c] = item(0x2000)
        out = uleb(1) + uleb(1) + uleb(1) + uleb(METHODS)
        out += uleb(f_index[(c, "count", "I")]) + uleb(0x9)
        out += uleb(f_index[(c, "label", string)]) + uleb(0x1)
        out += uleb(m_index[(c, "<init>", ("V", "V", ()))]) + uleb(0x10001) + uleb(0)
        previous = None
        for m in range(METHODS):
            index = m_index[(c, f"m{m}", ("II", "I", ("I",)))]
            out += uleb(index if previous is None else index - previous) + uleb(0x9) + uleb(code_items[(c, m)][0])
            previous = index
        data.extend(out)
    statics = {}
    for i, c in enumerate(classes):
        statics[c] = item(0x2005)
        data.extend(uleb(1) + bytes([0x04 | (1 << 5)]) + struct.pack("<H", 100 + i))
    align()
    map_off = at()
    # Code items, written now that the debug info's offsets are known.
    for (c, m), (off, insns, tries, handlers) in code_items.items():
        body = struct.pack("<HHHHII", 5, 1, 1, 1, debug[(c, m)], len(insns))
        body += b"".join(struct.pack("<H", u) for u in insns)
        if len(insns) % 2:
            body += b"\0\0"
        body += tries + handlers
        data[off - data_off:off - data_off + len(body)] = body

    out = bytearray(header_size)
    for s in strings:
        out += struct.pack("<I", string_offsets[s])
    for t in types:
        out += struct.pack("<I", s_index[t])
    for p in protos:
        out += struct.pack("<III", s_index[p[0]], t_index[p[1]], params.get(p, 0))
    for f in fields:
        out += struct.pack("<HHI", t_index[f[0]], t_index[f[2]], s_index[f[1]])
    for m in methods:
        out += struct.pack("<HHI", t_index[m[0]], p_index[m[2]], s_index[m[1]])
    for c in classes:
        out += struct.pack("<IIIIIIII", t_index[c], 1, t_index[obj], 0, s_index["Meta.java"], directories[c],
                           class_data[c], statics[c])
    out += data
    sections = [(0x0000, 1, 0), (0x0001, len(strings), header_size)]
    offset = header_size + 4 * len(strings)
    for kind, count, size in ((0x0002, len(types), 4), (0x0003, len(protos), 12), (0x0004, len(fields), 8),
                              (0x0005, len(methods), 8), (0x0006, n, 32)):
        sections.append((kind, count, offset))
        offset += count * size
    sections += [(kind, count, off) for kind, (off, count) in items.items()]
    sections.append((0x1000, 1, map_off))
    sections.sort(key=lambda x: x[2])
    out += struct.pack("<I", len(sections)) + b"".join(struct.pack("<HHII", k, 0, c, o) for k, c, o in sections)
    offset = header_size
    head = b"dex\n035\0" + bytes(24) + struct.pack("<IIIIII", len(out), header_size, 0x12345678, 0, 0, map_off)
    for count, size in ((len(strings), 4), (len(types), 4), (len(protos), 12), (len(fields), 8), (len(methods), 8),
                        (n, 32)):
        head += struct.pack("<II", count, offset if count else 0)
        offset += count * size
    head += struct.pack("<II", len(out) - data_off, data_off)
    out[:header_size] = head
    out[12:32] = hashlib.sha1(out[32:]).digest()
    out[8:12] = struct.pack("<I", zlib.adler32(bytes(out[12:])))
    return bytes(out)


def main():
    base = [f"C{i:02d}" for i in range(CLASSES)]
    edits = {
        "base": Program(base),
        "shifted": Program(["A00"] + base),
        "inserted": Program(base[:8] + ["C07a", "C07b"] + base[8:]),
        "removed": Program([c for c in base if c not in ("C06", "C07")]),
        "edited": Program(base, edited=base[::5]),
        "moved": Program(base, extra=True),
        "mixed": Program(["A00"] + [c for c in base if c != "C07"], edited=base[::6], extra=True),
    }
    OUT.mkdir(exist_ok=True)
    for name, program in edits.items():
        (OUT / f"dex-{name}.dex").write_bytes(build(program))


if __name__ == "__main__":
    main()
