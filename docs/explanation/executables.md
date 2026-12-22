# Executables

A new build of a program moves most of its code and data, so the addresses and offsets that refer to them change all
over the file even where the code did not. A general diff sees those changed bytes as differences. When old and new are
executables of one format and instruction set that weld reads, `diff` also codes new against old with these reference
fields rewritten:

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
copies most from, and gives each pair an address map of its own, so a bundle costs about what its executables would
alone. It leaves them to the general coding when their address fields could not save a 64th of the patch, as for the
few executables of a disk image whose patch is mostly new compressed data.

`diff` keeps the smaller of the two patches, telling large ones apart by what they take at a fast compression level,
and does not try when the general patch is under 0.1% of the new file. Where executables are at least half of a file
of 16 MiB or more, it makes no general patch: a quick search, as the fast profile's, finds copies enough for the
first address map, and one more, or three in the max profile, against old as that map predicts it improve it.
Patches of other files are the same either way. `DiffOptions::executable_aware = false` and `weld diff --no-exe`
select the general coding only. The max profile goes on coding executables against old as predicted until a map
repeats the one before it or two patches in a row are no smaller, for a smaller patch in more time.

## What it costs and gains

On the five ARM64 pairs of the benchmark corpus the default patch was 1.03 to 3.4 times smaller than the general one,
and smaller than Zucchini's on each. On 22 of 35 public updates of NuGet packages, npm WebAssembly packages and F-Droid
apps the default patch was under half the general one.

On the 14 executable pairs of the release corpus, the median default patch was 0.632 times the size of its general
patch. For the 11 pairs that selected executable coding, `weld apply`, process start included, took a median 1.40
times as long as with the general patch on a 20-thread Windows laptop (worst pair 1.73) and 1.25 times in a Linux
container on the same laptop (worst pair 1.75); apply first finds old's reference fields on up to 32 threads.
An executable-aware patch's apply also needs more memory: see [Memory](memory.md).

These figures were measured with [weld-benchmark](https://github.com/wohcam/weld-benchmark) during development, on
corpora beyond its public pairs; its published run is on the [Performance](performance.md) page.
