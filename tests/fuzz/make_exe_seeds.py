"""Writes small PE32+ x86-64 and ELF64 x86-64 files to corpus/pe and corpus/elf, and pairs of files that hold them
among other bytes to corpus/elements. Together they reach every table
the reference finder reads: PE base relocations, the function table, unwind data with handlers and chained entries;
ELF RELA and RELR relocations, .eh_frame with personality and LSDA pointers, .eh_frame_hdr, fixed-address code and
data, and a NOBITS section whose offset lies past the end of the file. Run with Python 3.12 or newer."""

import struct
from pathlib import Path

HERE = Path(__file__).resolve().parent


class Blob:
    def __init__(self, size):
        self.b = bytearray(size)

    def put(self, at, data):
        self.b[at:at + len(data)] = data

    def u8(self, at, v):
        self.put(at, struct.pack("<B", v))

    def u16(self, at, v):
        self.put(at, struct.pack("<H", v))

    def u32(self, at, v):
        self.put(at, struct.pack("<I", v & 0xFFFFFFFF))

    def u64(self, at, v):
        self.put(at, struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF))


def rel32(at_end, target):
    return struct.pack("<i", target - at_end)


def code(base, targets):
    """A few functions with calls, jumps, RIP-relative loads, a switch table and bytes that do not decode. base is
    the address of the first byte; targets holds 'data' (an address to load from). Returns the bytes and the
    function start addresses."""
    out = bytearray()
    starts = []

    def here():
        return base + len(out)

    def align(n):
        while len(out) % n:
            out.append(0xCC)

    starts.append(here())
    f0 = len(out)
    out += b"\x48\x83\xEC\x28"
    call_at = len(out)
    out += b"\xE8\0\0\0\0"
    out += b"\x48\x8D\x05" + rel32(here() + 7, targets["data"])
    out += b"\x48\x8B\x0D" + rel32(here() + 7, targets["data"] + 8)
    jcc_at = len(out)
    out += b"\x0F\x84\0\0\0\0"
    out += b"\x48\xC7\x05" + rel32(here() + 11, targets["data"] + 16) + b"\x11\0\0\0"
    out += b"\xFF\x24\xC5" + struct.pack("<I", targets["data"] & 0xFFFFFFFF)
    out += b"\x48\x83\xC4\x28\xC3"
    for k in range(3):
        out += struct.pack("<I", (base + f0 + 4 * k) & 0xFFFFFFFF)
    align(16)
    starts.append(here())
    f1 = len(out)
    out += b"\xBF" + struct.pack("<I", targets["data"] & 0xFFFFFFFF)
    out += b"\x8B\x04\x25" + struct.pack("<I", (targets["data"] + 24) & 0xFFFFFFFF)
    out += b"\xE9" + rel32(here() + 5, base + f0)
    align(16)
    starts.append(here())
    f2 = len(out)
    out += b"\x8B\x05" + rel32(here() + 6, targets["data"] + 4)
    out += b"\x74\x02\x31\xC0\xC3"
    out += b"\x06\x07\x0F\x04"
    out += b"\xE8" + rel32(here() + 5, base + f1)
    out += b"\xC3"
    align(16)
    out[call_at + 1:call_at + 5] = rel32(base + call_at + 5, base + f1)
    out[jcc_at + 2:jcc_at + 6] = rel32(base + jcc_at + 6, base + f2)
    return bytes(out), starts, [base + f0, base + f1, base + f2, base + len(out)]


def pe():
    image_base = 0x140000000
    file = Blob(0xA00)
    file.put(0, b"MZ")
    file.u32(0x3C, 0x40)
    file.put(0x40, b"PE\0\0")
    sections = [(".text", 0x1000, 0x200, 0x60000020), (".rdata", 0x2000, 0x400, 0x40000040),
                (".pdata", 0x3000, 0x600, 0x40000040), (".reloc", 0x4000, 0x800, 0x42000040)]
    coff = 0x44
    file.u16(coff, 0x8664)
    file.u16(coff + 2, len(sections))
    file.u16(coff + 16, 240)
    file.u16(coff + 18, 0x22)
    opt = coff + 20
    file.u16(opt, 0x20B)
    file.u32(opt + 16, 0x1000)
    file.u64(opt + 24, image_base)
    file.u32(opt + 32, 0x1000)
    file.u32(opt + 36, 0x200)
    file.u32(opt + 56, 0x5000)
    file.u32(opt + 60, 0x200)
    file.u32(opt + 108, 16)
    text, starts, ends = code(0x1000, {"data": 0x2000})
    data = Blob(0x200)
    pointers = [0x1000, 0x1010, 0x1020]
    for k, rva in enumerate(pointers):
        data.u64(8 * k, image_base + rva)
    # Unwind data: plain, with an exception handler, with a termination handler, and chained to the first.
    plain, handler, chained, termination = 0x40, 0x50, 0x70, 0x90
    data.put(plain, bytes([0x01, 0x04, 0x02, 0x00, 0x04, 0x42, 0x00, 0x00]))
    data.put(handler, bytes([0x09, 0x00, 0x00, 0x00]))
    data.u32(handler + 4, 0x1020)
    data.u32(handler + 8, 0x2000 + 0xC0)
    data.put(chained, bytes([0x21, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00]))
    data.put(chained + 8, struct.pack("<3I", 0x1000, 0x1010, 0x2000 + plain))
    data.put(termination, bytes([0x11, 0x00, 0x03, 0x00]) + bytes(8))
    data.u32(termination + 12, 0x1010)
    data.u32(termination + 16, 0x12345678)
    pdata = Blob(0x200)
    entries = [(starts[0], ends[1], plain), (starts[1], ends[2], handler), (starts[2], ends[3], chained),
               (ends[3] - 4, ends[3], termination), (ends[3], ends[3] + 4, 0xF000)]
    for k, (begin, end, unwind) in enumerate(entries):
        pdata.put(12 * k, struct.pack("<3I", begin, end, 0x2000 + unwind if unwind < 0x1000 else unwind))
    reloc = Blob(0x200)
    places = [8 * k for k in range(len(pointers))]
    block = struct.pack("<II", 0x2000, 8 + 2 * (len(places) + 2))
    block += b"".join(struct.pack("<H", (10 << 12) | p) for p in places)
    block += struct.pack("<H", (3 << 12) | 0x20) + struct.pack("<H", 0)
    reloc.put(0, block)
    reloc.put(len(block), struct.pack("<II", 0x1000, 8) + struct.pack("<II", 0x5000, 4))
    file.u32(opt + 112 + 8 * 3, 0x3000)
    file.u32(opt + 116 + 8 * 3, 12 * len(entries))
    file.u32(opt + 112 + 8 * 5, 0x4000)
    file.u32(opt + 116 + 8 * 5, len(block) + 16)
    contents = [text, bytes(data.b), bytes(pdata.b), bytes(reloc.b)]
    table = opt + 240
    for k, ((name, rva, raw, flags), body) in enumerate(zip(sections, contents)):
        h = table + 40 * k
        file.put(h, name.encode().ljust(8, b"\0"))
        file.u32(h + 8, 0x200)
        file.u32(h + 12, rva)
        file.u32(h + 16, 0x200)
        file.u32(h + 20, raw)
        file.u32(h + 36, flags)
        file.put(raw, body[:0x200])
    return bytes(file.b)


def uleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def entry(body):
    body += b"\0" * (-(len(body) + 4) % 8)
    return struct.pack("<I", len(body)) + body


def eh_frame(address, functions, lsda, personality, absolute_lsda):
    """CIEs with zPLR, zR and zLR (udata4 LSDA) augmentations and an FDE for each function."""
    out = bytearray()
    cies = []
    for aug, extra in ((b"zPLR", None), (b"zR", None), (b"zLR", 0x03)):
        at = len(out)
        body = struct.pack("<I", 0) + b"\x01" + aug + b"\0" + uleb(1) + b"\x78" + b"\x10"
        augdata = bytearray()
        for ch in aug[1:]:
            if ch == ord("P"):
                augdata += b"\x9B" + rel32(address + at + 4 + len(body) + 2, personality)
            elif ch == ord("L"):
                augdata += bytes([extra if extra is not None else 0x1B])
            elif ch == ord("R"):
                augdata += b"\x1B"
        body += uleb(len(augdata)) + augdata + b"\x0C\x07\x08\x90\x01"
        out += entry(body)
        cies.append((at, aug))
    fdes = []
    for k, (begin, end) in enumerate(functions):
        cie_at, aug = cies[k % len(cies)]
        at = len(out)
        body = bytearray(struct.pack("<I", at + 4 - cie_at))
        body += rel32(address + at + 8, begin) + struct.pack("<i", end - begin)
        if b"L" in aug:
            if aug == b"zLR":
                body += uleb(4) + struct.pack("<I", absolute_lsda)
            elif k == 0:
                body += uleb(4) + rel32(address + at + 4 + len(body) + 1, lsda)
            else:
                body += uleb(4) + bytes(4)
        else:
            body += uleb(0)
        body += b"\x41\x0E\x10"
        out += entry(bytes(body))
        fdes.append((begin, address + at))
    out += struct.pack("<I", 0)
    return bytes(out), fdes


def eh_frame_hdr(address, eh_address, fdes):
    out = bytearray(b"\x01\x1B\x03\x3B")
    out += rel32(address + 4, eh_address)
    out += struct.pack("<I", len(fdes))
    for begin, fde in sorted(fdes):
        out += struct.pack("<ii", begin - address, fde - address)
    return bytes(out)


def elf(kind):
    """kind: 'pie' (ET_DYN with RELA and RELR), 'exec' (ET_EXEC at 0x400000) or 'nobits' (ET_EXEC with a NOBITS
    section past the end of the file and the frame header found only through PT_GNU_EH_FRAME)."""
    base = 0 if kind == "pie" else 0x400000
    layout = {".text": 0x200, ".eh_frame_hdr": 0x300, ".eh_frame": 0x340, ".rela.dyn": 0x480, ".relr.dyn": 0x540,
              ".data": 0x580, ".shstrtab": 0x600}
    size = 0x700
    file = Blob(size)
    data = base + layout[".data"]
    text, starts, ends = code(base + layout[".text"], {"data": data})
    file.put(layout[".text"], text)
    functions = list(zip(starts, ends[1:]))
    eh, fdes = eh_frame(base + layout[".eh_frame"], functions, data + 0x40, data + 0x30, data + 0x48)
    file.put(layout[".eh_frame"], eh)
    hdr = eh_frame_hdr(base + layout[".eh_frame_hdr"], base + layout[".eh_frame"], fdes)
    file.put(layout[".eh_frame_hdr"], hdr)
    rela = bytearray()
    for k in range(4):
        rela += struct.pack("<QQq", data + 8 * k, 8, starts[k % 3] - base if kind == "pie" else starts[k % 3])
    rela += struct.pack("<QQq", data + 0x20, (1 << 32) | 6, 0)
    rela += struct.pack("<QQq", data + 0x28, (2 << 32) | 7, 0)
    file.put(layout[".rela.dyn"], rela)
    relr = struct.pack("<QQ", data + 0x40, (0b101 << 1) | 1)
    file.put(layout[".relr.dyn"], relr)
    for k in range(8):
        file.u64(layout[".data"] + 8 * k, starts[k % 3])
    sections = [("", 0, 0, 0, 0, 0)]
    sections.append((".text", 1, 6, layout[".text"], len(text), 0))
    if kind != "nobits":
        sections.append((".eh_frame_hdr", 1, 2, layout[".eh_frame_hdr"], len(hdr), 0))
        sections.append((".eh_frame", 1, 2, layout[".eh_frame"], len(eh), 0))
    sections.append((".rela.dyn", 4, 2, layout[".rela.dyn"], len(rela), 24))
    if kind == "pie":
        sections.append((".relr.dyn", 19, 2, layout[".relr.dyn"], len(relr), 8))
    sections.append((".data", 1, 3, layout[".data"], 0x80, 0))
    sections.append((".bss", 8, 3, size + 0x10000 if kind == "nobits" else size, 0x100, 0))
    names = bytearray(b"\0")
    offsets = []
    for s in sections + [(".shstrtab",)]:
        offsets.append(len(names) if s[0] else 0)
        if s[0]:
            names += s[0].encode() + b"\0"
    file.put(layout[".shstrtab"], names)
    sections.append((".shstrtab", 3, 0, layout[".shstrtab"], len(names), 0))
    shoff = size
    file.b += bytes(64 * len(sections))
    for k, (name, sh_type, flags, offset, length, entsize) in enumerate(sections):
        h = shoff + 64 * k
        file.u32(h, offsets[k])
        file.u32(h + 4, sh_type)
        file.u64(h + 8, flags)
        file.u64(h + 16, base + offset if flags & 2 else 0)
        file.u64(h + 24, offset)
        file.u64(h + 32, length)
        file.u64(h + 56, entsize)
    file.put(0, b"\x7FELF\x02\x01\x01")
    file.u16(16, 3 if kind == "pie" else 2)
    file.u16(18, 62)
    file.u32(20, 1)
    file.u64(24, starts[0])
    file.u64(32, 64)
    file.u64(40, shoff)
    file.u16(52, 64)
    file.u16(54, 56)
    file.u16(56, 2)
    file.u16(58, 64)
    file.u16(60, len(sections))
    file.u16(62, len(sections) - 1)
    file.put(64, struct.pack("<IIQQQQQQ", 1, 5, 0, base, base, size, size + 0x100, 0x1000))
    file.put(120, struct.pack("<IIQQQQQQ", 0x6474E550, 4, layout[".eh_frame_hdr"], base + layout[".eh_frame_hdr"],
                              base + layout[".eh_frame_hdr"], len(hdr), len(hdr), 4))
    return bytes(file.b)


def elements(old, new):
    """fuzz_elements' input: old's size as 2 little-endian bytes, old, then new."""
    return len(old).to_bytes(2, "little") + old + new


def main():
    for target in ("pe", "elf", "elements"):
        (HERE / "corpus" / target).mkdir(parents=True, exist_ok=True)
    (HERE / "corpus" / "pe" / "tables").write_bytes(pe())
    for kind in ("pie", "exec", "nobits"):
        (HERE / "corpus" / "elf" / kind).write_bytes(elf(kind))
    old = b"a" * 300 + pe() + b"b" * 120 + elf("pie")
    new = b"c" * 200 + elf("pie") + b"d" * 50 + pe()
    (HERE / "corpus" / "elements" / "moved").write_bytes(elements(old, new))
    (HERE / "corpus" / "elements" / "same").write_bytes(elements(elf("exec") + b"e" * 64, b"f" * 64 + elf("exec")))


if __name__ == "__main__":
    main()
