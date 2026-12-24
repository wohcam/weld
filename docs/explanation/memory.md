# Memory

## Apply

`apply` reading the patch front to back needs what the patch header states, which `weld info` and
`PatchInfo::memory` report:

- a decoder for each codec the patch uses (zstd's for the patch's window, 8 MiB by default);
- one group of chunks' section streams (`diff` closes a group at 32 MiB of them);
- the old bytes one chunk copies (chunks are 2 MiB, or a 64th of the new file rounded up to a power of two when that is
  more), read in old order through a 1 MiB window so the reads are few and sequential and the old file is hashed in
  the same pass;
- a record per copy, 128 bytes per chunk for the index, a 1 MiB output buffer and a 64 KiB patch buffer;
- what it takes to start the threads that read an executable-aware patch's first group ahead of the copies and write the
  new file behind them.

An executable-aware patch adds the address map, 16 bytes per rewritten field, old's headers and tables, and one bit per
byte of old while the fields are found: a patch of the 83 MB `node.exe` states 48 MiB in all. Nothing else is allocated.

A patch that rebuilds compressed streams adds the recipes and the old file's streams inflated; the rest of the old file
is read as the inner patch copies it. The new file is written as it is made, each stream once it is rebuilt from its
plaintext, so apply holds only the streams it has yet to write: up to 256 MiB of them, or one stream with its recipe
when that is more, and up to 64 MiB of the bytes between them, besides what each thread that rebuilds needs.

Rebuilding chunks side by side holds the whole patch, every compressed frame's content and a decoder for each, and the
hashes of old's and new's 1 MiB leaves besides, and only runs when that fits in `memory_limit`; `apply_file` maps the
old file and the new one. `apply` on spans returns the new file in memory, and refuses one larger than the limit. A
patch that states more than `memory_limit` is refused with `kLimits` before the memory it states is allocated. By
default the limit is three quarters of physical memory, or of the control group's limit on Linux when that is lower, and
at least 64 MiB.

A folder update holds the old files its inner patch reads, and then the new files it rebuilds, in memory. The old files
count against `memory_limit` beside what the inner patch needs, so an update whose old files do not fit is refused with
`kLimits`.

## Diff

`diff` holds both files. It first finds the runs of 1 KiB or more that both files share and sets them aside, with all
but the first and last block of each run of 4 MiB or more of equal 1 KiB blocks in the old file, then builds a suffix
array of what is left of the old file (4 bytes per byte, 8 when that is 2 GiB or more) and searches what is left of the
new file. So it needs the two files plus the parts that differ, copied, plus the suffix array of the differing part of
the old file: about 6 bytes per byte of the old file plus twice the new file when next to nothing is shared, and much
less for similar files. The samples it finds the runs by take up to a seventh of the old file's size, and are gone
before the suffix array is built. The bytes at the ends of the runs that it leaves in add up to an eighth to the
differing part of the old file, or 128 KiB when that is more; the max profile leaves in up to 512 MiB of them. Where the
parts that differ look random, as compressed data does, it also holds a filter of the strings of the new file's before
it sorts and one of the old file's while it searches, of up to 2 bytes per byte.

Unless a `diff_file` cuts it to fit a budget (below), the fast profile holds no copies of the files and no suffix array,
only its samples: up to 12 bytes for each while it
indexes them, of which there are up to 20 million, or one per 64 bytes of what the files do not share when that is more,
and up to 64 MiB to find them by.

While it compresses, it holds the uncompressed patch and the patch instead, each at most about the size of the new file,
plus a zstd context per worker: up to 32 workers a frame, one per job of 2 MiB (1 MiB in a frame of 4 MiB or less), each
about 85 MB at level 19 and less for small patches. LZMA2 frames are made in parts of 2 or 4 MiB instead, one per thread
at a time, each about 100 MB at level 13 or more. For executables it also holds old's reference fields (40 bytes each),
a copy of old with them rewritten, and the smallest patch so far while it codes the next. For compressed archives it
holds the changed streams of both files, as they are, inflated and, until each recipe is found, parsed, and besides them
copies of both files with those streams inflated, which it diffs instead.

With `memory_budget` set, `diff` estimates these needs and runs fewer suffix search threads (about 3 MiB each) and zstd
workers or LZMA2 threads, down to one each, to stay within the budget; the patch is the same, but for the max
profile's, whose search then sees as little of the shared runs as the balanced profile's. The budget is a target, not a
ceiling: below what one thread and one worker need, and where the estimates fall short, `diff` uses more.

`diff_file` with a budget maps the two files without reading them ahead and drops their pages from memory as each pass
reads them, so they count for little. When the two files are larger together than the budget, it also cuts the new file
into chunks of a 256th of the budget (a power of two, 2 MiB at least and no larger than usual), leaves to the literals
what a suffix search that would not fit would have searched, looks for the runs without samples and leaves none of their
ends in, does without those filters when they would not fit, codes compressed streams as they are, and codes executables
the general way when a copy of the old file would not fit; the patch then depends on the budget. The uncompressed and
compressed patch are still held whole.
