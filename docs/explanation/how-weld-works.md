# How weld works

A patch turns one file, the old file, into another, the new file. weld's patches are a format of their own, `.weld`,
which `FORMAT.md` sets out to the byte; this page is the overview.

## What a patch holds

A patch starts with a header that states the old and new sizes and their BLAKE3 hashes. The hashes are built as a
tree over 1 MiB leaves, so that they are worked out on every core; a patch under 4 KiB states only the first 16 of
their 32 bytes. The header also states which codecs the patch uses and how much memory its apply needs, so an applier
can refuse a patch that would need more than it allows before it allocates anything.

The new file is cut into chunks of 2 MiB, or a 64th of the file rounded up to a power of two when that is more. Each
chunk is coded on its own, as copies from the old file and bytes of its own, in four sections: the control that says
what to do, the runs of differences of the copied bytes, the other bytes and the literals. An index gives each chunk's
section lengths and, when there are several chunks and the patch is 4 KiB or more, a 16-byte hash of its bytes. Groups
of chunks store each kind of section in a frame of its own, stored as it is or compressed with zstd, LZMA2 or LZ4.

Because of that layout, a patch can be applied two ways:

- **Front to back**, from a pipe or as it downloads, writing the new file in order. The memory this needs is small and
  fixed by the header: see [Memory](memory.md).
- **Side by side**, when the whole patch and the old file are at hand: threads rebuild and check different chunks at
  once. `weld::apply` on spans, and `apply_file` on Linux and Windows, do this when there are several chunks, the
  memory limit allows and the patch rebuilds no compressed streams.

Either way the new file is the same.

## How diff finds what the files share

The balanced profile, the default:

1. sets aside the runs of 1 KiB or more that both files share, and of each run of 4 MiB or more of equal 1 KiB blocks in
   the old file, such as zeroed free space in a disk image, all but its first and last block, and the old file's
   random-looking bytes that the new file holds no string of, such as another version's compressed members, and what the
   rest of the old file repeats when that is 16 MiB or more and a quarter of it repeats. It looks for the runs at a
   sample of the positions, as the fast profile does, and at every position when the old file is 1 MiB or less or the
   sample misses a stretch of the new file. Outside executables up to 1 KiB of the old file stays in at each end of a
   run, for copies that reach past it;
2. builds a suffix array of what is left of the old file, by induced sorting on up to 16 threads;
3. searches what is left of the new file for the longest matches and, of those equally long, the one nearest to where
   the old file goes on after the last copy or run, since a short distance takes fewer bytes;
4. lengthens the copies and the runs over bytes that differ for as long as that saves more than it costs, and drops the
   copies that cost more than their bytes would as literals. Text's literals cost less than code's: outside
   executables, a quick compression of each 256 KiB of what is left tells which it holds, and the search also counts
   what zstd can match among the literals;
5. compresses the sections at level 19, in jobs on up to 32 workers a frame.

The fast profile looks at a sample of the positions of both files instead: those whose four bytes hash to one of a few
values, which a string holds wherever it is, so that two files meet at the samples of what they share. It

1. in an old file over 1 MiB, indexes one position in 128 by the 32 bytes there and finds the runs of 512 bytes or more
   that both files share;
2. indexes one position in 8 of what those runs leave of the old file by the 8 bytes there, and fewer in data that looks
   random or when that would be more than 20 million;
3. searches what they leave of the new file, first where the old file goes on after the last copy or run, then at the
   indexed places nearest to that;
4. lengthens the copies as the balanced profile does, drops those that save less than they cost, going by how often
   each byte occurs in the 64 KiB around, and compresses the sections at level 3, small ones at up to level 12.

The max profile makes up to eight patches of executables, each predicted from the copies of the one before it, until its
addresses move no further or two in a row are no smaller, and compresses the smallest at level 22 with LZMA2. Of other
files it leaves up to 16 KiB of the old file in at each end of a run. Whatever the profile, `diff` applies its own patch
and compares the result before it returns, and the patch does not depend on the thread count, the system or the
compiler.

In the balanced and max profiles two kinds of files get more than that:

- [executables](executables.md) are also coded against the old file with its addresses moved as the new file's moved,
  and `diff` keeps whichever patch is smaller, or usually makes only that one where they are most of a large file;
- [compressed archives](compressed-archives.md) have their changed compressed members coded inflated, where a quick
  look at those members says that this makes the patch smaller.

## How apply checks its work

The old file's hash is checked as its bytes are read (unless `verify_old` is off), each chunk's hash as the chunk is
rebuilt, and the new file's hash at the end, always. A patch that breaks any rule of the format is refused with
`kInvalidPatch`, a patch for another old file with `kOldMismatch`. See [Safety](safety.md).

## Files and folders

`apply_file` writes the new file under a temporary name beside it and renames it into place on success.
`apply_in_place` rebuilds a file over itself with a small journal (see
[Update a file in place](../how-to/update-in-place.md)). A tree patch wraps one inner patch, from the old files the
update reads to the new files it rebuilds, in a manifest of the folder's entries (see
[Update a folder](../how-to/update-a-folder.md)).
