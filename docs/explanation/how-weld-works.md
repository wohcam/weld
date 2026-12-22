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
section lengths and, but in a patch under 4 KiB, a 16-byte hash of its bytes. Groups of chunks store each kind of
section in a frame of its own, stored as it is or compressed with zstd, LZMA2 or LZ4.

Because of that layout, a patch can be applied two ways:

- **Front to back**, from a pipe or as it downloads, writing the new file in order. The memory this needs is small and
  fixed by the header: see [Memory](memory.md).
- **Side by side**, when the whole patch and the old file are at hand: each chunk is rebuilt and checked on its own
  thread. `weld::apply` on spans, and `apply_file` on Linux and Windows, do this when there are several chunks and the
  memory limit allows.

Either way the new file is the same.

## How diff finds what the files share

The balanced profile, the default:

1. sets aside the runs of 1 KiB or more that both files share, and of each run of 4 MiB or more of equal 1 KiB blocks
   in the old file, such as zeroed free space in a disk image, all but its first and last block, and the old file's
   random-looking bytes that the new file holds no string of, such as another version's compressed members, and what
   the rest of the old file repeats when that is a quarter of it or more;
2. builds a suffix array of what is left of the old file, by induced sorting on every core;
3. searches what is left of the new file with a cover search that tries the continuation of the last copy first and,
   outside executables, prices literals by what zstd can match among them;
4. compresses the sections at level 19, in jobs on up to 32 workers.

The fast profile finds copies through a hash index of the old file instead, at level 3, and stores stretches of the
new file that look random and match nothing as they are. The max profile makes patch after patch of executables, each
predicted from the copies of the one before it, until two in a row are no smaller, and compresses the smallest at
level 22 with LZMA2. Whatever the profile, `diff` applies its own patch and compares the result before it returns, and
the patch does not depend on the thread count, the system or the compiler.

Two kinds of files get more than that:

- [executables](executables.md) are also coded against the old file with its addresses moved as the new file's moved,
  and `diff` keeps whichever patch is smaller, or makes only that one where they are most of a large file;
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
