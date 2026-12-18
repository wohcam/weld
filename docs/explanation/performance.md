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
patch.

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
| **weld** | `diff --fast` | **804.7 MB** | **19 pairs** | **11.5 s** | **2.64 s** | 3,129 MiB | 2,810 MiB |
| bidiff | defaults | 804.8 MB | 0 | 15.0 s | 3.04 s | 3,778 MiB | 2,770 MiB |
| zstd | `-3 --long=31` | 958.0 MB | 1 | 18.5 s | 6.42 s | 2,877 MiB | 2,747 MiB |
| HDiffPatch | `-s-64 -SD -c-zstd-3-23` | 965.7 MB | 13 | 42.0 s | 7.31 s | 569 MiB | 21 MiB |
| xdelta3 | `-1` | 1,165.2 MB | 1 | 364.9 s | 47.87 s | 182 MiB | 102 MiB |

### Standard

33 of the 34 pairs, 4.5 GB of new files: bsdiff, which holds about 17 times the old file, was not run on the 1.4 GB
Linux tarball.

| Tool | Settings | Patch size | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---|---:|---:|---:|---:|---:|---:|
| **weld** | defaults | **472.9 MB** | **28 pairs** | 418.5 s | 13.10 s | 6,616 MiB | 2,624 MiB |
| HDiffPatch | `-m-6 -SD -c-zstd-19-23` | 726.8 MB | 1 | 253.7 s | 7.26 s | 1,575 MiB | 21 MiB |
| bsdiff | bsdiff4 | 757.0 MB | 2 | 4,504.8 s | 65.29 s | 11,368 MiB | 1,904 MiB |
| zstd | `-19 --long=31` | 759.4 MB | 1 | 1,420.0 s | 5.33 s | 1,948 MiB | 1,270 MiB |
| bidiff | defaults | 797.7 MB | 0 | **13.1 s** | **2.44 s** | 1,789 MiB | 1,565 MiB |
| xdelta3 | `-9` | 952.9 MB | 1 | 597.2 s | 31.52 s | 423 MiB | 102 MiB |

### Max

| Tool | Settings | Patch size | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---|---:|---:|---:|---:|---:|---:|
| **weld** | `diff --max` | **469.0 MB** | **27 pairs** | 1,433.4 s | 18.63 s | 7,613 MiB | 2,770 MiB |
| zstd | `--ultra -22 --long=31` | 708.6 MB | 3 | 4,309.2 s | 6.40 s | 4,416 MiB | 2,747 MiB |
| HDiffPatch | `-m-6 -SD -c-lzma2-9-16m` | 718.4 MB | 3 | **249.2 s** | 24.54 s | 1,674 MiB | 29 MiB |
| bidiff | `--max` | 765.5 MB | 0 | 637.4 s | **3.04 s** | 3,810 MiB | 2,770 MiB |
| xdelta3 | `-9 -B <old size>` | 842.2 MB | 1 | 555.5 s | 31.55 s | 10,328 MiB | 2,067 MiB |

## Large pairs

The five pairs of 0.9 to 2.8 GB, one run each. bsdiff ran only on the first, the other old files being above
1 GiB, and zstd's `--patch-from` refuses files above 2 GB, so it has no result for the Raspberry Pi image. Patch size
and diff time at the standard settings, the smallest patch in bold:

| Pair | New file | weld | HDiffPatch | bidiff | zstd | xdelta3 | bsdiff |
|---|---:|---:|---:|---:|---:|---:|---:|
| Linux 5.3.13 to 5.4, bidiff's pair | 938 MB | **3.8 MB**, 3.4 s | 4.0 MB, 14.6 s | 7.1 MB, 1.2 s | 4.3 MB, 231 s | 4.7 MB, 13.8 s | 5.3 MB, 535 s |
| Linux 5.15.80 to 5.19.9, HDiffPatch's pair | 1,270 MB | 12.3 MB, 7.4 s | 12.4 MB, 29.6 s | 21.4 MB, 2.1 s | **12.0 MB**, 295 s | 139.5 MB, 209 s | |
| Ubuntu 22.04.3 to 22.04.4 server ISO | 2,104 MB | 1,192.3 MB, 798 s | 1,194.4 MB, 116 s | 1,203.2 MB, 7.8 s | **1,123.4 MB**, 499 s | 1,220.9 MB, 393 s | |
| Raspberry Pi OS Lite image | 2,756 MB | 14.1 MB, 44.5 s | **14.0 MB**, 25.6 s | 18.1 MB, 3.1 s | | 325.1 MB, 223 s | |
| Xonotic 0.8.5 to 0.8.6 | 1,355 MB | **85.9 MB**, 103 s | 115.4 MB, 31.0 s | 123.9 MB, 2.7 s | 118.6 MB, 137 s | 125.8 MB, 60.7 s | |

- weld made the smallest patch of bidiff's kernel pair and of Xonotic, whose game data are zip archives whose streams
  it rebuilds. zstd made the smallest of HDiffPatch's kernel pair, by 3%, and of the Ubuntu ISO, 1,123 MB against
  weld's 1,192 MB; HDiffPatch made the smallest of the Raspberry Pi image, by under 1%.
- The Ubuntu ISO is mostly a compressed file system that no tool reads inside, so every patch is over half the new
  file. weld took 13 minutes to diff it, HDiffPatch 2 minutes and bidiff 8 seconds.
- At these sizes weld needs far more memory than the others. Its standard diff peaked at 20.8 GiB on the Ubuntu ISO,
  against HDiffPatch's 4.2 GiB, and at 15.6 and 18.5 GiB on the Raspberry Pi image and Xonotic; its max diff of the
  ISO at 23.5 GiB.
- At the other settings zstd came out ahead in total, on the four pairs it ran: its fast patches came to 1,285 MB
  against weld `--fast`'s 1,749 MB, the largest, and its max patches to 1,254 MB against weld `--max`'s 1,290 MB,
  most of the difference being the Ubuntu ISO. weld's max diff of the ISO took 46 minutes.

## What this shows, losses included

- At its standard and max settings, weld's patches were the smallest in total by a wide margin: 473 MB against
  HDiffPatch's 727 MB, and 469 MB against zstd's 709 MB at max. That holds on the other tools' own data: on the field
  pairs alone, 459 MB against HDiffPatch's 707 MB.
- The gap is widest where weld reads inside the files. On Chrome, `chrome.dll`, Firefox's `libxul` and Courgette's
  test programs its patches were 2.1 to 4.5 times smaller than HDiffPatch's, through
  [executable-aware](executables.md) coding. On the Android APK it made 9.3 MB where every other tool made about
  80 MB, and on the Debian ISO 159 MB against 227 to 292 MB, by rebuilding the
  [compressed streams](compressed-archives.md) inside.
- Where there is nothing inside to read, the tools are close, and other tools won pairs: at standard settings bsdiff
  on the LLVM and WordPress tarballs (by 1.4 and 1.2 times), HDiffPatch on the CMake build that barely changed
  (108 bytes against 231), xdelta3 on `sqlite3.c` and zstd on `zstd.tar` (by 9% and 1%); at max, also zstd on the
  PostgreSQL and FFmpeg tarballs and HDiffPatch on curl and MicroPython, by 1 to 3%.
- `--fast` diffs faster than bidiff (11.5 s against 15.0 s), for the same total (805 MB each), and made the smallest
  fast patch on 19 pairs. On source tarballs, though, its hash index finds less than HDiffPatch's fast mode: 13.8 MB
  against 5.1 MB on the Linux tarball, and 1.3 to 5.3 times larger on all 10 source tarballs. It also codes
  compressed streams as they are, so the APK and ISO gains need the standard setting.
- weld is not the fastest to diff at its standard and max settings. bidiff diffed the 33 pairs in 13 s, for patches
  1.7 times the size; HDiffPatch in 254 s against weld's 419 s, 215 s of it on the Debian ISO. `--max` took 24
  minutes for patches 1.6% smaller than the standard setting's.
- weld applied the core pairs about as fast as any tool (0.38 s against bidiff's 0.35 s and HDiffPatch's 0.68 s), but
  over all 33 it was slower than three of the others, 13.1 s against bidiff's 2.4 s and HDiffPatch's 7.3 s: the
  Debian ISO and the APK, whose streams it rebuilds, took 7.6 and 2.0 s of that.
- weld uses the most memory. Its diff peaked at 6.5 GiB, on the Debian ISO, where HDiffPatch's peaked at 1.5 GiB,
  and HDiffPatch applied everything in 21 MiB, where weld's apply by default rebuilds chunks side by side on every
  core: see below.

## Apply memory

weld's apply maps the old file, so the pages of it that apply reads count in its working set, and by default it
holds the whole patch to rebuild chunks side by side on every core. A memory limit (`--memory`,
`ApplyOptions::memory_limit`) of what the patch states makes it read the patch front to back instead. On the pairs
where that changes how weld applies:

| Pair | The patch states | Default apply | Default peak | Limited apply | Limited peak |
|---|---:|---:|---:|---:|---:|
| `node-linux` | 61 MiB | 0.09 s | 270 MiB | 0.21 s | 174 MiB |
| `chrome.dll` | 189 MiB | 0.29 s | 709 MiB | 0.50 s | 390 MiB |
| Linux 6.6 to 6.7 tarball | 65 MiB | 0.49 s | 2,770 MiB | 1.97 s | 69 MiB |
| Linux 5.15.80 to 5.19.9 tarball | 80 MiB | 0.44 s | 2,388 MiB | 2.50 s | 83 MiB |
| Debian cloud VM image | 55 MiB | 0.22 s | 1,224 MiB | 0.69 s | 59 MiB |
| OBS Studio PDBs | 43 MiB | 0.10 s | 527 MiB | 0.62 s | 47 MiB |

The limit cut weld's peak 1.6 to 40 times, for an apply 1.7 to 6 times as long.

A patch that rebuilds compressed streams states far more, since it holds each rebuilt stream whole: 787 MiB for the
APK, 1.2 GiB for VS Code, 2.7 GiB for the Debian ISO, 4.5 GiB for Xonotic, 6.3 GiB for the Ubuntu ISO and 7.8 GiB for
the Raspberry Pi image. By default apply refuses a patch that states more than a safe share of the machine's
memory. `--no-streams` codes the streams as they are, for a larger patch.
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
