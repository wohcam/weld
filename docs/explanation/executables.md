# Executables

A new build of a program moves most of its code and data, so the addresses and offsets that refer to them change all
over the file even where the code did not. A general diff sees those changed bytes as differences. When old and new are
executables of one format and instruction set that weld reads, `diff` in its balanced and max profiles also codes new
against old with these reference fields rewritten:

- relative calls and jumps, 2-byte Thumb and compressed RISC-V ones too;
- RIP-relative and GOT-relative operands, ARM64 ADRP pairs, RISC-V AUIPC pairs, ARM literal loads and pools;
- relocated and chained pointers, symbol values, and the fields of the unwind and exception tables;
- in a PE file, the base relocation table.

## What weld reads

| Format | Instruction sets |
|---|---|
| PE32+ | x86-64, ARM64 |
| PE32 | x86 |
| ELF64 | x86-64, ARM64, RISC-V 64 |
| ELF32 | x86, ARM (code read as Thumb-2) |
| Mach-O 64-bit | ARM64, x86-64; of a Universal file the first ARM64 slice, else the first x86-64 one |

weld also reads the .NET metadata and IL of PE images that have them (tokens, heap offsets and RVAs), WebAssembly
modules (function, type and global indexes and memory addresses) and Android DEX files (the indexes of their pools and
their file offsets).

## How it works

The patch carries an address map of how old's addresses moved. `apply` finds the same fields in old and rewrites them by
the map before the copies read them, by rules that `FORMAT.md` sets out to the byte. Finding a field wrongly costs only
patch size: the new file's hash is always checked.

Executables inside other files, such as the members of a tar, of a zip that stores them, or of any concatenation, get
the same: `diff` finds them by their headers, pairs each executable of the new file with the one of the old file it
copies most from, each old one at most once, and gives each pair an address map of its own, so a bundle costs about what
its executables would alone. It leaves them to the general coding when their address fields could not save a 64th of the
patch, as for the few executables of a disk image whose patch is mostly new compressed data.

`diff` keeps the smaller of the two patches, telling large ones apart by what they take before compression or at a fast
compression level, and does not try when the general patch is under 0.1% of the new file. Where both files are 16 MiB
or more, differ by more than a little and executables are at least half of the new one, it usually makes no general
patch: a quick search, as the fast profile's, finds copies enough for the first address map, and one more, or three in
the max profile, against old as that map predicts it improve it.
Patches of other files are the same either way. `DiffOptions::executable_aware = false` and `weld diff --no-exe`
select the general coding only. The max profile goes on coding executables against old as predicted until a map
repeats the one before it, two patches in a row are no smaller or it has made eight, for a smaller patch in more time.

## What it costs

Applying an executable-aware patch takes longer than applying a general one, since apply first finds old's reference
fields, on as many threads as it may use, and it needs more memory: see [Memory](memory.md). The
[Performance](performance.md) page has the sizes and times on public programs.
