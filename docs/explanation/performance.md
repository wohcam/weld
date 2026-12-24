# Performance

How weld 1.0.0 compares with other binary diff tools: on 39 public file pairs from
[weld-benchmark](https://github.com/wohcam/weld-benchmark), with each tool at its own fast, standard and max
settings, on an AMD Ryzen AI 9 365 laptop (10 cores, 20 threads) with 32 GB of RAM under Windows 11, on mains power.

## The pairs

- **Core**, 12 pairs, 361 MB of new files: Windows and Linux programs and libraries from real releases (Notepad++,
  Node.js, CMake, CPython, ripgrep, Ninja, the GitHub CLI), a source file (`sqlite3.c`) and a source archive
  (`zstd.tar`).
- **Field**, 22 pairs, 5.5 GB: what the other tools publish their own benchmarks on, as far as it is public. The
  Linux, LLVM, WordPress and zstd tarballs of zstd's `--patch-from` release notes; the Wine and Firefox tarballs and
  the Chrome binary of bidiff's benchmark; `chrome.dll` and Courgette's own test programs, which Courgette and Zucchini
  target; Firefox's `libxul`, which Mozilla compared Zucchini, Courgette and bsdiff on; the curl, PostgreSQL, FFmpeg,
  Go and VS Code releases of HDiffPatch's test set; the Python tarballs and MicroPython firmware that detools uses;
  and a Firefox Android APK, a Debian ISO, a Debian cloud VM image and OBS Studio's debug symbols.
- **Large**, 5 pairs of 0.9 to 2.8 GB: bidiff's and HDiffPatch's own Linux kernel pairs, an Ubuntu server ISO, a
  Raspberry Pi OS disk image and the Xonotic game.

## The settings

Each tool ran at three settings of its own: its fastest, the one it is usually run with, and the one for its smallest
patch. The others were the latest releases in December 2026: HDiffPatch 5.1.3, zstd 1.6.0, xdelta3 3.3.0 and bsdiff4
1.4.4, and bidiff's newest commit, since its only release is from 2020.

| Tier | weld | HDiffPatch | bidiff | zstd `--patch-from` | xdelta3 | bsdiff |
|---|---|---|---|---|---|---|
| Fast | `diff --fast` | `-s-64 -SD -c-zstd-3-23` | defaults | `-3 --long=31` | `-1` | |
| Standard | defaults | `-m-6 -SD -c-zstd-19-23` | defaults | `-19 --long=31` | `-9` | bsdiff4 |
| Max | `diff --max` | `-m-6 -SD -c-lzma2-9-16m` | `--max` | `--ultra -22 --long=31` | `-9 -B <old size>` | |

bidiff's defaults are already its fast setting, and bsdiff has only one. HDiffPatch's max uses its LZMA2 build with
the 16 MiB dictionary of its own benchmarks. weld, HDiffPatch and bidiff diffed on 20 threads, zstd (`-T1`), xdelta3
and bsdiff on one. weld and HDiffPatch apply each patch they make to check it before they finish, and that is part of
their diff time; the others do not check. bsdiff runs as the bsdiff4 Python package, so its times include the
interpreter's start.

## Core and field pairs

The 34 pairs of the core and field sets, 5.9 GB of new files. Times are the sums over the pairs of each tool's best
run, process start included: of three runs, except one run of zstd, xdelta3 and bsdiff on the field pairs. Apply
takes each tool's fastest thread count. Peak memory is the largest peak working set over the pairs, which counts the
pages of files a tool maps into memory as well as what it allocates.

### Fast

| Tool | Settings | Patch size | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---|---:|---:|---:|---:|---:|---:|
| **weld** | `diff --fast` | **760.0 MB** | **31 pairs** | **7.9 s** | **2.32 s** | 2,875 MiB | 2,769 MiB |
| bidiff | defaults | 804.8 MB | 0 | 15.3 s | 3.19 s | 3,779 MiB | 2,772 MiB |
| zstd | `-3 --long=31` | 958.0 MB | 1 | 19.7 s | 8.50 s | 2,876 MiB | 2,747 MiB |
| HDiffPatch | `-s-64 -SD -c-zstd-3-23` | 965.7 MB | 1 | 42.4 s | 7.49 s | 571 MiB | 22 MiB |
| xdelta3 | `-1` | 1,165.2 MB | 1 | 365.7 s | 47.57 s | 182 MiB | 103 MiB |

### Standard

33 of the 34 pairs, 4.5 GB of new files: bsdiff, which holds about 17 times the old file, was not run on the 1.4 GB
Linux tarball.

| Tool | Settings | Patch size | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---|---:|---:|---:|---:|---:|---:|
| **weld** | defaults | **469.5 MB** | **31 pairs** | 87.6 s | 7.14 s | 5,654 MiB | 1,376 MiB |
| HDiffPatch | `-m-6 -SD -c-zstd-19-23` | 726.8 MB | 1 | 254.4 s | 7.49 s | 1,576 MiB | 22 MiB |
| bsdiff | bsdiff4 | 756.5 MB | 1 | 4,629.5 s | 63.92 s | 11,369 MiB | 1,905 MiB |
| zstd | `-19 --long=31` | 759.4 MB | 0 | 1,405.5 s | 7.07 s | 1,947 MiB | 1,269 MiB |
| bidiff | defaults | 797.7 MB | 0 | **13.4 s** | **2.59 s** | 1,790 MiB | 1,565 MiB |
| xdelta3 | `-9` | 952.9 MB | 0 | 601.9 s | 31.59 s | 424 MiB | 102 MiB |

### Max

| Tool | Settings | Patch size | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---|---:|---:|---:|---:|---:|---:|
| **weld** | `diff --max` | **465.9 MB** | **33 pairs** | **219.7 s** | 12.31 s | 5,662 MiB | 2,767 MiB |
| zstd | `--ultra -22 --long=31` | 708.6 MB | 0 | 4,208.0 s | 8.97 s | 4,415 MiB | 2,747 MiB |
| HDiffPatch | `-m-6 -SD -c-lzma2-9-16m` | 718.4 MB | 1 | 250.5 s | 24.86 s | 1,675 MiB | 29 MiB |
| bidiff | `--max` | 765.5 MB | 0 | 636.6 s | **3.18 s** | 3,811 MiB | 2,772 MiB |
| xdelta3 | `-9 -B <old size>` | 842.2 MB | 0 | 563.5 s | 31.71 s | 10,328 MiB | 2,068 MiB |

## Large pairs

The five pairs of 0.9 to 2.8 GB, one run each. bsdiff ran only on the first, the other old files being above
1 GiB, and zstd's `--patch-from` refuses files above 2 GB, so it has no result for the Raspberry Pi image. Patch size
and diff time at the standard settings, the smallest patch in bold:

| Pair | New file | weld | HDiffPatch | bidiff | zstd | xdelta3 | bsdiff |
|---|---:|---:|---:|---:|---:|---:|---:|
| Linux 5.3.13 to 5.4, bidiff's pair | 938 MB | **3.1 MB**, 3.0 s | 4.0 MB, 14.6 s | 7.1 MB, 1.2 s | 4.3 MB, 217 s | 4.7 MB, 13.8 s | 5.2 MB, 537 s |
| Linux 5.15.80 to 5.19.9, HDiffPatch's pair | 1,270 MB | **11.5 MB**, 6.9 s | 12.4 MB, 29.7 s | 21.4 MB, 2.1 s | 12.0 MB, 291 s | 139.5 MB, 213 s | |
| Ubuntu 22.04.3 to 22.04.4 server ISO | 2,104 MB | 1,192.6 MB, 33.4 s | 1,194.4 MB, 117 s | 1,203.2 MB, 7.9 s | **1,123.4 MB**, 508 s | 1,220.9 MB, 395 s | |
| Raspberry Pi OS Lite image | 2,756 MB | **9.8 MB**, 8.8 s | 14.0 MB, 25.6 s | 18.1 MB, 3.1 s | | 325.1 MB, 226 s | |
| Xonotic 0.8.5 to 0.8.6 | 1,355 MB | **85.7 MB**, 26.3 s | 115.4 MB, 32.4 s | 123.9 MB, 2.7 s | 118.6 MB, 137 s | 125.8 MB, 61.3 s | |

- weld made the smallest patch of four of the five. Xonotic's game data are zip archives whose streams it rebuilds, and
  its patch of the Raspberry Pi image is 30% smaller than HDiffPatch's. zstd made the smallest of the Ubuntu ISO,
  1,123 MB against weld's 1,193 MB.
- The Ubuntu ISO is mostly a compressed file system that no tool reads inside, so every patch is over half the new
  file. weld took 33 seconds to diff it, HDiffPatch 2 minutes and bidiff 8 seconds.
- At these sizes weld needs far more memory than most. Its standard diff peaked at 11.7 GiB on the Ubuntu ISO, against
  HDiffPatch's 4.2 GiB, and at 8.0 and 9.6 GiB on the Raspberry Pi image and Xonotic.
- At the other settings zstd came out ahead in total, on the four pairs it ran, because of the Ubuntu ISO: its fast
  patches came to 1,285 MB against weld `--fast`'s 1,339 MB, and its max patches to 1,254 MB against weld `--max`'s
  1,287 MB. On each of the other pairs weld's patch was the smallest at every setting.

## What this shows, losses included

- weld's patches were the smallest in total at every setting: 470 MB against HDiffPatch's 727 MB at standard, and
  466 MB against zstd's 709 MB at max. That holds on the other tools' own data: on the field pairs alone, 456 MB
  against HDiffPatch's 707 MB.
- The gap is widest where weld reads inside the files. On Chrome, `chrome.dll`, Firefox's `libxul` and Courgette's
  test programs its patches were 2.2 to 4.6 times smaller than HDiffPatch's, through
  [executable-aware](executables.md) coding. On the Android APK it made 8.9 MB where every other tool made about
  80 MB, and on the Debian ISO 159 MB against 227 to 293 MB, by rebuilding the
  [compressed streams](compressed-archives.md) inside.
- Where there is nothing inside to read, the tools are close: on the Linux, PostgreSQL, FFmpeg, curl and Wine tarballs
  weld's standard patches were 5 to 12% smaller than HDiffPatch's. Other tools won two pairs there: bsdiff the LLVM
  tarball, by 1.1 times, and HDiffPatch the CMake build that barely changed, 108 bytes against 224. At max only the
  CMake build went to another tool.
- `--fast` diffs about twice as fast as bidiff (7.9 s against 15.3 s), for 6% less in total (760 MB against 805 MB),
  and made the smallest fast patch on 31 of the 34 pairs. It codes compressed streams as they are, so the APK and ISO
  gains need the standard setting: zstd's fast patch of the Debian ISO was smaller, 228 MB against 290 MB.
- At its standard setting weld diffed the 33 pairs in 88 s, against HDiffPatch's 254 s. Only bidiff was faster, 13 s for
  patches 1.7 times the size. `--max` took 2.4 times as long as the standard setting, for patches 1.5% smaller.
- weld applied the core pairs about as fast as any tool (0.41 s against bidiff's 0.39 s and HDiffPatch's 0.71 s). Over
  all 33 it took 7.1 s, as zstd did, against bidiff's 2.6 s and HDiffPatch's 7.5 s: the Debian ISO and the APK, whose
  streams it rebuilds, took 2.6 and 1.2 s of that.
- weld needs a lot of memory. Its standard diff peaked at 5.5 GiB, on the Debian ISO, where HDiffPatch's peaked at
  1.5 GiB; only bsdiff needed more. HDiffPatch applied everything in 22 MiB, where weld's apply by default rebuilds
  chunks side by side on every core: see below.

## Apply memory

weld's apply maps the old file, so the pages of it that apply reads count in its working set, and by default it
holds the whole patch to rebuild chunks side by side on every core. A memory limit (`--memory`,
`ApplyOptions::memory_limit`) of what the patch states makes it read the patch front to back instead. On the pairs
where that changes how weld applies:

| Pair | The patch states | Default apply | Default peak | Limited apply | Limited peak |
|---|---:|---:|---:|---:|---:|
| `node-linux` | 60 MiB | 0.09 s | 270 MiB | 0.21 s | 173 MiB |
| `chrome.dll` | 188 MiB | 0.28 s | 709 MiB | 0.50 s | 389 MiB |
| Linux 6.6 to 6.7 tarball | 64 MiB | 0.39 s | 2,769 MiB | 1.89 s | 68 MiB |
| Linux 5.15.80 to 5.19.9 tarball | 78 MiB | 0.36 s | 2,388 MiB | 2.09 s | 83 MiB |
| Debian cloud VM image | 55 MiB | 0.21 s | 1,225 MiB | 0.70 s | 59 MiB |
| OBS Studio PDBs | 43 MiB | 0.09 s | 527 MiB | 0.55 s | 48 MiB |

The limit cut weld's peak 1.6 to 40 times, for an apply 1.8 to 6 times as long.

A patch that rebuilds compressed streams usually states more, since apply holds the old file's streams inflated and
those of the new file it has yet to write: 299 MiB for VS Code, 671 MiB for the APK, 843 MiB for Xonotic and 916 MiB
for the Debian ISO. By default apply refuses a patch that states more than a safe share of the machine's memory.
`--no-streams` codes the streams as they are, for a larger patch.
[Memory](memory.md) has the details.

## Per pair

Every pair's patch sizes and diff and apply times, at each setting, are in the run's
[`tables.md`](https://github.com/wohcam/weld-benchmark/blob/main/results/weld-1.0.0/tables.md).

## How it was measured

[weld-benchmark](https://github.com/wohcam/weld-benchmark) fetches weld at a pinned commit, builds it as a user would,
and runs it and the other tools through their command-line tools on pinned public file pairs, checked against their
hashes. Its run for this page, with the commands, both commits, every sample and the tools' revisions, is
[`results/weld-1.0.0`](https://github.com/wohcam/weld-benchmark/tree/main/results/weld-1.0.0).

- weld, HDiffPatch and bidiff diffed and applied every core and field pair three times, in rotating order; zstd,
  xdelta3 and bsdiff three times on the core pairs and once on the field pairs; every tool once on the large pairs.
- Every patch was applied and its output compared with the new file, outside the timing; weld's patch was the same
  byte for byte on every round.
- The inputs were read just before each timing, so they came from the file cache.
- A tool that failed or ran out of memory on a pair is reported as such and left out of the totals for that pair.

To check a claim, or to measure your own files, clone weld-benchmark and run it: its README says how, on Windows and
Linux, and `--pairs` takes a list of your own file pairs.
