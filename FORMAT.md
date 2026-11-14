# The weld patch format, version 0

**Version 0 is unstable.** It changes without notice until weld 1.0 freezes it as version 1. A
version 0 patch is only guaranteed to apply with the weld build that wrote it.

A patch turns one file, the *old* file, into another, the *new* file. It is read strictly front
to back, so it can be applied from a pipe or while it downloads. The old file is read at
offsets; the new file is written strictly in order.

## Conventions

- **uleb**: an unsigned integer of at most 64 bits in LEB128: seven bits per byte, least
  significant group first, the high bit set on every byte but the last. An encoding is invalid if
  it needs more than 10 bytes, if its value does not fit in 64 bits (the 10th byte may only be 0
  or 1), or if it has more than one byte and its last byte is 0. So every value has exactly one
  encoding.
- **sleb**: a signed 64-bit integer stored as the uleb of its zigzag form,
  `(v << 1) ^ (v >> 63)` with an arithmetic shift: 0, -1, 1, -2, 2 ... become 0, 1, 2, 3, 4 ...
- **hash**: XXH3-128 with seed 0, as 16 bytes in its canonical form (big-endian: the high 64 bits
  first).
- Byte values and the arithmetic on them are modulo 256. Nothing depends on the host's byte order
  or alignment.

## Layout

```
patch  = header body
header = magic version flags old_size new_size old_hash new_hash
         window_log chunk_size control_size runs_size
body   = one zstd frame
```

| Field | Encoding | Meaning |
|---|---|---|
| `magic` | 4 bytes | `57 45 4C 44`, `WELD` in ASCII |
| `version` | uleb | 0 |
| `flags` | uleb | 0. Version 0 defines no flags |
| `old_size` | uleb | Size of the old file in bytes |
| `new_size` | uleb | Size of the new file in bytes |
| `old_hash` | hash | Hash of the old file |
| `new_hash` | hash | Hash of the new file |
| `window_log` | uleb | 10 to 31; the zstd frame's window size is at most `2^window_log` bytes |
| `chunk_size` | uleb | No chunk produces more new bytes than this. 0 exactly when `new_size` is 0, and never more than `new_size` |
| `control_size` | uleb | No chunk has more `control` bytes than this |
| `runs_size` | uleb | No chunk has more `runs` bytes than this |

An applier reads `magic`, `version` and `flags` first. A different `magic` makes the patch
invalid; a `version` or `flags` value it does not know makes it unsupported. Either way it stops
there.

The body is a single zstd frame ([RFC 8878](https://www.rfc-editor.org/rfc/rfc8878)). Its frame
header has the content checksum flag set and states a window of at most `2^window_log` bytes.
Skippable frames are not allowed. The patch ends where the frame ends.

## Body

The frame decompresses to a sequence of chunks, and nothing after the last one. Together the
chunks produce exactly `new_size` bytes of the new file, in order. When `new_size` is 0 there are
no chunks and the frame's content is empty.

```
chunk   = new_length control_length runs_length others_length control runs others literals
control = entry*
entry   = old_delta copy_length literal_length
runs    = run*
run     = zero_count other_count
```

| Field | Encoding | Meaning |
|---|---|---|
| `new_length` | uleb | New bytes this chunk produces: 1 to `chunk_size`, and no more than are still missing from `new_size` |
| `control_length` | uleb | Bytes of `control`; at most `control_size` |
| `runs_length` | uleb | Bytes of `runs`; at most `runs_size` |
| `others_length` | uleb | Bytes of `others` |
| `old_delta` | sleb | Moves the old position before the copy |
| `copy_length` | uleb | New bytes made from old bytes plus a difference |
| `literal_length` | uleb | New bytes taken from `literals` as they are |
| `zero_count` | uleb | Copied bytes whose difference is 0 |
| `other_count` | uleb | Copied bytes whose difference is the next byte of `others` |
| `others` | `others_length` bytes | Differences that are not covered by a `zero_count` |
| `literals` | bytes | The rest of the chunk: `new_length` minus the sum of all `copy_length` |

The rules for a chunk:

- `control` holds whole entries and nothing else. Every entry has
  `copy_length + literal_length > 0`, and over all entries `copy_length + literal_length` adds up
  to `new_length`. Call the sum of all `copy_length` the chunk's *copied* bytes.
- `runs` holds whole runs and nothing else. Every run has `zero_count + other_count > 0`. Over all
  runs, `zero_count + other_count` adds up to *copied*, and `other_count` adds up to
  `others_length`.
- `literals` is exactly `new_length` minus *copied* bytes long.

The runs describe the differences of all of the chunk's copies as one sequence, in order: a run
gives `zero_count` differences of 0, then `other_count` differences taken from `others`. A run may
continue from one copy into the next.

### Producing the new file

An *old position* starts at 0 before the first chunk and carries over from chunk to chunk. Within
a chunk, cursors start at the first run, the first byte of `others` and the first byte of
`literals`. For each entry in order:

1. Add `old_delta` to the old position. The result must be from 0 to `old_size`.
2. The old position plus `copy_length` must not exceed `old_size`. Write `copy_length` bytes:
   each is the old file's byte at the old position plus the next difference from the runs
   (modulo 256). Advance the old position by `copy_length`.
3. Write the next `literal_length` bytes of `literals`.

After the last chunk the bytes written are the new file: exactly `new_size` of them, and their
hash must equal `new_hash`.

## Checks

An applier treats each of these as an error and stops: a field that is not a valid uleb or sleb;
a header value out of its range; an `old_size` that is not the old file's size; an `old_hash` that
does not match the old file, when it checks the old file; a frame without a checksum, with a
larger window, or that zstd rejects; a chunk, entry or run that breaks a rule above; decompressed
content after the last chunk or patch bytes after the frame; a patch that ends early; and a
`new_hash` that does not match. It never writes more than `new_size` bytes. On any error, what it
wrote is to be discarded.

## Memory

An applier can know everything it must hold from the header alone, and refuse a patch before it
allocates: the zstd decoder for a `2^window_log` window; one chunk's `others` and `literals`, at
most `chunk_size` bytes; one `control` area of `control_size` bytes and one `runs` area of
`runs_size` bytes; plus whatever it needs of its own. weld may read a chunk's copies from the old
file in old order before it writes the chunk, so it also holds the old bytes they cover (at most
`chunk_size`) and a 1 MiB window it reads old through, and a 36-byte record per possible control
entry (one per 3 bytes of `control_size`). It adds `ZSTD_estimateDStreamSize(2^window_log)`,
twice `chunk_size`, `control_size`, `runs_size`, `36 * (control_size / 3 + 1)`, a 64 KiB patch
buffer, the 1 MiB window, a 1 MiB output buffer and 4 KiB for starting the threads that decompress
ahead of the copies and write behind them, reports the total as the patch's memory need, and by
default refuses a patch that needs more than 64 MiB.

## What weld writes

weld's differ cuts the new file into chunks of 8 MiB, and its runs leave single zero bytes among
`others`. Neither is part of the format: an applier accepts any chunk size up to `chunk_size` and
any valid runs.
