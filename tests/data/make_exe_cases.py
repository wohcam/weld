"""Builds the executables in exe/: one small C program as a PE32+ file, an ELF64 PIE, a fixed-address ELF64 file and
a Mach-O file for x86-64 and for ARM64, an ARM64 Mach-O file with chained fixups, a Universal file of both Mach-O
files, a PE32 file, an ELF32 PIE and a fixed-address ELF32 file for x86, an ELF32 PIE and a fixed-address ELF32 file
of Thumb-2 code for ARM, an ELF64 PIE and a fixed-address ELF64 file for RISC-V 64, and a WebAssembly module with
its LEB128 numbers as short as they go and one with them padded to 5 bytes, each with edited versions, for the
round-trip tests of executable-aware patches.

usage: make_exe_cases.py <clang> [kind...]
clang must have lld beside it (Visual Studio's or LLVM's). Run with Python 3.12 or newer. With kinds, only those are
built (for example wasm wasm-padded).

Each program has calls between functions, a switch per function, RIP-relative data, a function pointer table, a
string pointer table and unwind data. A function's body depends only on its id, so each edit leaves the rest of the
program as it was: shifted (a function placed first moves every other), inserted and removed functions, edited bodies,
moved sections (a read-only array added before the later sections), all of these at once, and for the PIE the same
program linked with a page-aligned code segment."""

import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "exe"
FUNCTIONS = 32
GLOBALS = 128
WORDS = 256


def function(i, calls, salt=0):
    r = random.Random(i * 7919 + salt)
    a, b, c, d, m = (r.randrange(1, 1 << 16) for _ in range(5))
    lines = [f"__attribute__((noinline)) int f{i}(int x) {{", f"  int r = x * {a} + {b};",
             f"  switch ((x + {c}) & 7) {{"]
    for case in range(7):
        match r.randrange(5):
            case 0:
                lines.append(f"  case {case}: r += g[{r.randrange(GLOBALS)}]; break;")
            case 1:
                lines.append(f"  case {case}: r ^= f{r.choice(calls)}(r); break;")
            case 2:
                lines.append(f"  case {case}: r -= tbl[{r.randrange(64)}](x); break;")
            case 3:
                lines.append(f"  case {case}: r += names[{r.randrange(32)}][{r.randrange(4)}]; break;")
            case _:
                lines.append(f"  case {case}: g[{r.randrange(GLOBALS)}] = r; r += data[{r.randrange(WORDS)}]; break;")
    lines += [f"  default: r += {d};", "  }", f"  if (r & {m}) r += f{r.choice(calls)}(x - 1);",
              f"  return r + data[{r.randrange(WORDS)}];", "}"]
    return "\n".join(lines)


def program(ids, edited=(), pad=0, extra=0):
    """ids: the functions in order; edited: ids whose bodies change; pad: stores in a function placed first; extra:
    words of a read-only array placed before the other read-only data."""
    out = ["typedef int (*fn)(int);"]
    out += [f"int f{i}(int x);" for i in ids]
    out.append(f"int g[{GLOBALS}] = {{" + ",".join(str((k * 37) % 1000) for k in range(GLOBALS)) + "};")
    if extra:
        out.append(f"const int extra[{extra}] = {{" + ",".join(str(k) for k in range(extra)) + "};")
    out.append(f"const int data[{WORDS}] = {{" + ",".join(str((k * 101) % 9973) for k in range(WORDS)) + "};")
    r = random.Random(1)
    out.append("fn const tbl[64] = {" + ",".join(f"f{ids[r.randrange(len(ids))]}" for _ in range(64)) + "};")
    out.append("const char *const names[32] = {" + ",".join(f'"name{k:04d}"' for k in range(32)) + "};")
    if pad:
        out.append("volatile int sink;")
        out.append("__attribute__((noinline)) void pad(void) {" + "".join(f" sink = {k};" for k in range(pad)) + " }")
    out += [function(i, ids, salt=1 if i in edited else 0) for i in ids]
    out.append("volatile int out;")
    out.append("void start(void) { int s = 0; for (int k = 0; k < 64; ++k) s += tbl[k](k);" +
               (" s += extra[s & 7];" if extra else "") + (" pad();" if pad else "") + " out = s; }")
    return "\n".join(out) + "\n"


def build(clang, source, kind, path, work):
    c = work / (path.name + ".c")
    c.write_text(source)
    if kind.startswith("wasm"):
        short = ["-Wl,--compress-relocations,--strip-debug"] if kind == "wasm" else []
        subprocess.run([clang, "--target=wasm32-unknown-unknown", "-O2", "-ffreestanding", "-fno-builtin", "-w",
                        "-nostdlib", "-Wl,--no-entry,--export=start", *short, "-o", path, c], check=True)
        return
    common = ["-O2", "-fno-stack-protector", "-ffreestanding", "-fno-builtin", "-funwind-tables", "-w", "-fuse-ld=lld",
              "-nostdlib"]
    isa, _, rest = kind.partition("-")
    isa, kind = (isa, rest) if isa in ("arm64", "x86", "arm", "riscv64") else ("x86_64", kind)
    linux, windows = {"x86_64": ("x86_64-unknown-linux-gnu", "x86_64-pc-windows-msvc"),
                      "arm64": ("aarch64-unknown-linux-gnu", "aarch64-pc-windows-msvc"),
                      "x86": ("i686-unknown-linux-gnu", "i686-pc-windows-msvc"),
                      "arm": ("armv7a-unknown-linux-gnueabihf", None),
                      "riscv64": ("riscv64-unknown-linux-gnu", None)}[isa]
    arm64 = isa == "arm64"
    elf = [f"--target={linux}", *(["-mthumb"] if isa == "arm" else []), *common]
    args = {
        "pe": [f"--target={windows}", *common,
               "-Wl,/entry:start,/subsystem:console,/dynamicbase,/nodefaultlib,/Brepro"],
        "elf-pie": [*elf, "-fPIE", "-Wl,-pie,--no-dynamic-linker,--eh-frame-hdr,-e,start"],
        "elf-pie-separate": [*elf, "-fPIE", "-Wl,-pie,--no-dynamic-linker,--eh-frame-hdr,-e,start,-z,separate-code"],
        "elf-exec": [*elf, "-fno-pie", "-no-pie", "-static", "-Wl,--eh-frame-hdr,-e,start"],
        "macho": ["--target=arm64-apple-macos11" if arm64 else "--target=x86_64-apple-macos11", *common,
                  "-Wl,-e,_start,-platform_version,macos,11.0,11.0"],
        "macho-chained": ["--target=arm64-apple-macos11", *common,
                          "-Wl,-e,_start,-platform_version,macos,11.0,11.0,-fixup_chains"],
    }[kind]
    subprocess.run([clang, *args, "-o", path, c], check=True)


def universal(slices, path):
    """A Universal file of Mach-O files given as (cputype, path), each slice aligned to 16 KiB."""
    out = bytearray(struct.pack(">II", 0xCAFEBABE, len(slices)))
    at = 1 << 14
    entries, bodies = [], []
    for cputype, part in slices:
        body = part.read_bytes()
        entries.append(struct.pack(">IIIII", cputype, 0, at, len(body), 14))
        bodies.append((at, body))
        at = (at + len(body) + (1 << 14) - 1) & ~((1 << 14) - 1)
    out += b"".join(entries)
    for offset, body in bodies:
        out += bytes(offset - len(out)) + body
    path.write_bytes(bytes(out))


def main():
    clang, only = sys.argv[1], set(sys.argv[2:])
    base = list(range(FUNCTIONS))
    middle = base[14:16]
    edits = {
        "base": dict(ids=base),
        "shifted": dict(ids=base, pad=150),
        "inserted": dict(ids=base[:16] + [1000, 1001] + base[16:]),
        "removed": dict(ids=[i for i in base if i not in middle]),
        "edited": dict(ids=base, edited=set(base[::6])),
        "moved": dict(ids=base, extra=1024),
        "mixed": dict(ids=[1000] + [i for i in base if i not in middle], edited=set(base[::7]), pad=60, extra=512),
    }
    OUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        for kind, suffix in (("pe", ".exe"), ("elf-pie", ".elf"), ("elf-exec", ".elf"), ("arm64-pe", ".exe"),
                             ("arm64-elf-pie", ".elf"), ("arm64-elf-exec", ".elf"), ("macho", ".macho"),
                             ("arm64-macho", ".macho"), ("arm64-macho-chained", ".macho"), ("x86-pe", ".exe"),
                             ("x86-elf-pie", ".elf"), ("x86-elf-exec", ".elf"), ("arm-elf-pie", ".elf"),
                             ("arm-elf-exec", ".elf"), ("riscv64-elf-pie", ".elf"), ("riscv64-elf-exec", ".elf"),
                             ("wasm", ".wasm"), ("wasm-padded", ".wasm")):
            if only and kind not in only:
                continue
            for name, edit in edits.items():
                build(clang, program(**edit), kind, OUT / f"{kind}-{name}{suffix}", work)
        if only:
            return
        build(clang, program(ids=base), "elf-pie-separate", OUT / "elf-pie-separate-code.elf", work)
        for name in edits:
            universal([(0x01000007, OUT / f"macho-{name}.macho"), (0x0100000C, OUT / f"arm64-macho-{name}.macho")],
                      OUT / f"universal-{name}.macho")


if __name__ == "__main__":
    main()
