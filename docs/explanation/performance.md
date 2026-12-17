# Performance

How weld 1.0.0 compares with other binary diff tools, on the 12 public file pairs of
[weld-benchmark](https://github.com/wohcam/weld-benchmark): Windows and Linux programs and libraries from real
releases (Notepad++, Node.js, CMake, CPython, ripgrep, Ninja, the GitHub CLI), a source file (`sqlite3.c`) and a
source archive (`zstd.tar`), 361 MB of new files in all. Every tool ran with its defaults on an AMD Ryzen 9 5950X
(16 cores) with 32 GB of RAM under Windows 11.

| Tool | Patch bytes, 12 pairs | Smallest on | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---:|---:|---:|---:|---:|---:|
| **weld 1.0.0** | **13.5 MB** | **9 pairs** | 15.4 s | **0.39 s** | 1,408 MiB | 272 MiB |
| HDiffPatch | 19.8 MB | 1 pair | 22.2 s | 0.61 s | 452 MiB | 22 MiB |
| bsdiff | 22.5 MB | 0 | 131.2 s | 3.25 s | | |
| zstd `--patch-from` | 26.4 MB | 1 pair | 138.7 s | 0.49 s | 387 MiB | 236 MiB |
| bidiff | 29.4 MB | 0 | 1.1 s | 0.74 s | 309 MiB | 245 MiB |
| xdelta3 | 33.6 MB | 1 pair | 32.8 s | 2.12 s | 413 MiB | 90 MiB |

Times are the sums over the pairs of each tool's best of three runs, process start included; memory is the largest peak
working set over the pairs. weld, HDiffPatch and bidiff diff on every core; zstd, bsdiff and xdelta3 on one. bsdiff
runs through Python's bsdiff4, so its times include the interpreter's start and its memory was not measured.

What this shows, losses included:

- weld's patches were the smallest on 9 of the 12 pairs and 1.47 times smaller in total than HDiffPatch's, the next
  smallest; on the programs, where [executable-aware](executables.md) coding applies, by up to 6.6 times (`cmake.exe`).
  On a source file, a source archive and an unchanged-size CMake build, another tool's patch was smaller, by at most
  122 bytes on a 9 MB file (`sqlite3.c`, xdelta3), 616 bytes (`zstd.tar`, zstd) and 123 bytes (`cmake`, HDiffPatch).
- bidiff diffs about 14 times faster than weld, for patches 2.2 times larger in total. weld diffs faster than
  HDiffPatch on 10 of the 12 pairs.
- weld applies fastest in total, though HDiffPatch was faster on 3 small pairs, by up to 3.2 ms.
- weld uses the most memory. Its diff peaked at 1.4 GiB (on the 120 MB `node-linux`), three times HDiffPatch's. By
  default its apply rebuilds chunks side by side on every core and holds the whole patch to do so, 272 MiB at most,
  where HDiffPatch's applied in 22 MiB. A memory limit (`--memory`, `ApplyOptions::memory_limit`) makes weld read the
  patch front to back in what the patch states, at most 61 MiB here: see [Memory](memory.md).

## Patch size, in bytes

The smallest patch of each pair is in bold.

| Pair | Kind | New file | weld | HDiffPatch | bidiff | zstd | bsdiff | xdelta3 |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| notepad++ | PE | 8,370,008 | **1,853,194** | 2,059,231 | 2,317,187 | 2,239,314 | 2,164,091 | 2,460,636 |
| node | PE | 82,818,704 | **3,681,216** | 5,250,218 | 7,320,779 | 6,892,656 | 6,050,028 | 8,219,826 |
| cmake.exe | PE | 11,710,416 | **27,515** | 181,195 | 376,940 | 378,925 | 161,508 | 1,352,067 |
| python312.dll | PE | 6,921,072 | **220,643** | 532,989 | 845,389 | 641,866 | 627,840 | 886,228 |
| rg | ELF | 6,597,984 | **1,281,006** | 1,379,059 | 1,827,979 | 1,324,097 | 1,773,847 | 1,667,139 |
| ninja | ELF | 273,768 | **12,427** | 24,084 | 35,301 | 29,955 | 26,075 | 42,039 |
| cmake | ELF | 16,697,056 | 231 | **108** | 1,377 | 2,081 | 248 | 392 |
| node-linux | ELF | 119,801,632 | **5,222,489** | 7,686,624 | 10,906,923 | 9,992,418 | 8,475,132 | 11,633,013 |
| gh | ELF | 50,098,328 | **233,387** | 575,080 | 919,988 | 1,125,467 | 445,263 | 2,093,563 |
| libpython | ELF | 39,592,736 | **935,109** | 2,083,669 | 4,707,061 | 3,717,799 | 2,690,497 | 5,117,442 |
| sqlite3.c | text | 9,089,564 | 1,493 | 1,518 | 2,689 | 1,854 | 1,606 | **1,371** |
| zstd.tar | tar | 8,816,640 | 72,097 | 75,862 | 119,078 | **71,481** | 93,099 | 82,766 |
| **Total** | | 360,787,908 | 13,540,807 | 19,849,637 | 29,380,691 | 26,417,913 | 22,509,234 | 33,556,482 |

## Diff time, in seconds

Best of three runs.

| Pair | weld | HDiffPatch | bidiff | zstd | bsdiff | xdelta3 |
|---|---:|---:|---:|---:|---:|---:|
| notepad++ | 0.64 | 0.74 | 0.06 | 4.11 | 2.58 | 1.23 |
| node | 4.00 | 6.09 | 0.23 | 34.19 | 32.42 | 8.88 |
| cmake.exe | 0.40 | 0.57 | 0.05 | 7.43 | 2.23 | 1.28 |
| python312.dll | 0.42 | 0.34 | 0.05 | 2.42 | 1.44 | 0.70 |
| rg | 0.85 | 0.95 | 0.06 | 3.18 | 2.45 | 1.14 |
| ninja | 0.05 | 0.03 | 0.02 | 0.10 | 0.09 | 0.04 |
| cmake | 0.02 | 0.08 | 0.03 | 6.05 | 3.15 | 0.12 |
| node-linux | 5.97 | 8.87 | 0.32 | 41.02 | 53.24 | 11.58 |
| gh | 1.03 | 1.38 | 0.09 | 15.38 | 12.33 | 2.63 |
| libpython | 1.88 | 2.98 | 0.15 | 19.59 | 17.87 | 4.94 |
| sqlite3.c | 0.02 | 0.04 | 0.03 | 3.20 | 1.54 | 0.08 |
| zstd.tar | 0.11 | 0.16 | 0.03 | 2.00 | 1.82 | 0.14 |
| **Total** | 15.4 | 22.2 | 1.1 | 138.7 | 131.2 | 32.8 |

## Apply time, in seconds

Best of three runs, each patch applied to a new file and checked outside the timing.

| Pair | weld | HDiffPatch | bidiff | zstd | bsdiff | xdelta3 |
|---|---:|---:|---:|---:|---:|---:|
| notepad++ | 0.023 | 0.023 | 0.030 | 0.026 | 0.193 | 0.125 |
| node | 0.060 | 0.128 | 0.146 | 0.090 | 0.682 | 0.493 |
| cmake.exe | 0.022 | 0.019 | 0.031 | 0.025 | 0.105 | 0.088 |
| python312.dll | 0.019 | 0.017 | 0.024 | 0.019 | 0.101 | 0.060 |
| rg | 0.021 | 0.023 | 0.027 | 0.024 | 0.180 | 0.092 |
| ninja | 0.011 | 0.011 | 0.013 | 0.012 | 0.053 | 0.012 |
| cmake | 0.017 | 0.020 | 0.033 | 0.024 | 0.110 | 0.033 |
| node-linux | 0.093 | 0.235 | 0.223 | 0.128 | 1.018 | 0.704 |
| gh | 0.041 | 0.041 | 0.083 | 0.049 | 0.287 | 0.168 |
| libpython | 0.054 | 0.054 | 0.081 | 0.052 | 0.353 | 0.289 |
| sqlite3.c | 0.014 | 0.016 | 0.023 | 0.019 | 0.079 | 0.023 |
| zstd.tar | 0.015 | 0.019 | 0.025 | 0.019 | 0.086 | 0.028 |
| **Total** | 0.39 | 0.61 | 0.74 | 0.49 | 3.25 | 2.12 |

## Peak memory, in MiB

The peak working set of each tool's process. "weld stated" is the heap that weld's patch states its apply needs when
it reads the patch front to back, which `weld info` shows and `memory_limit` checks.

| Pair | weld diff | HDiffPatch diff | bidiff diff | zstd diff | xdelta3 diff | weld apply | HDiffPatch apply | bidiff apply | zstd apply | xdelta3 apply | weld stated |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| notepad++ | 186 | 75 | 34 | 111 | 99 | 31 | 17 | 25 | 24 | 28 | 12 |
| node | 1031 | 274 | 237 | 316 | 412 | 191 | 22 | 171 | 165 | 90 | 48 |
| cmake.exe | 119 | 66 | 44 | 120 | 170 | 34 | 13 | 31 | 30 | 33 | 8 |
| python312.dll | 79 | 52 | 31 | 107 | 95 | 27 | 15 | 22 | 22 | 23 | 9 |
| rg | 357 | 74 | 31 | 108 | 97 | 32 | 17 | 23 | 21 | 25 | 15 |
| ninja | 11 | 8 | 12 | 24 | 16 | 7 | 6 | 8 | 7 | 7 | 3 |
| cmake | 40 | 14 | 53 | 128 | 161 | 38 | 13 | 40 | 39 | 30 | 4 |
| node-linux | 1408 | 452 | 309 | 387 | 413 | 272 | 22 | 245 | 236 | 90 | 61 |
| gh | 264 | 135 | 143 | 220 | 410 | 108 | 15 | 105 | 105 | 82 | 15 |
| libpython | 393 | 187 | 123 | 201 | 412 | 125 | 21 | 88 | 85 | 86 | 32 |
| sqlite3.c | 25 | 13 | 39 | 113 | 161 | 23 | 12 | 25 | 25 | 30 | 4 |
| zstd.tar | 37 | 15 | 38 | 113 | 164 | 23 | 14 | 25 | 24 | 30 | 5 |

## How it was measured

[weld-benchmark](https://github.com/wohcam/weld-benchmark) fetches weld at a pinned commit, builds it as a user would,
and runs it and the other tools through their command-line tools on pinned public file pairs, checked against their
hashes. Its run for this page, with the commands, both commits, every sample and the tools' revisions, is
[`results/weld-1.0.0`](https://github.com/wohcam/weld-benchmark/tree/main/results/weld-1.0.0).

- Each tool diffed and applied every pair three times, in rotating order (`bench.py --protocol screen`).
- Every patch was applied and its output compared with the new file, outside the timing; weld's patch was the same
  byte for byte on every round and thread count.
- The inputs were read just before each timing, so they came from the file cache.

To check a claim, or to measure your own files, clone weld-benchmark and run it: its README says how, on Windows and
Linux, and `--pairs` takes a list of your own file pairs.
