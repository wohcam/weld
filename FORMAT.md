# The weld patch format, version 1

Weld 1.0 reads and writes version 1. Later Weld readers must continue to apply valid v1 patches,
including executable-aware patches with prediction rules 1, transformed patches with stream
rules 1 and tree patches with tree rules 1. Encoders can improve while keeping
that contract. Weld 1.0 returns `kUnsupported` for every other wire version.

To recover a version 0 update, apply it with the build that wrote it and its original old file.
With the original old and new files (or the recovered new file), run Weld 1.0's
`weld diff old.bin new.bin update.weld` to produce a version 1 patch.

A patch turns one file, the *old* file, into another, the *new* file. It can be read strictly
front to back, so it can be applied from a pipe or while it downloads, with the new file written
in order; or, where the patch can be read at offsets, its chunks can be rebuilt each on its own
and in any order. The old file is read at offsets.

## Conventions

- **uleb**: an unsigned integer of at most 64 bits in LEB128: seven bits per byte, least
  significant group first, the high bit set on every byte but the last. An encoding is invalid if
  it needs more than 10 bytes, if its value does not fit in 64 bits (the 10th byte may only be 0
  or 1), or if it has more than one byte and its last byte is 0. So every value has exactly one
  encoding.
- **sleb**: a signed 64-bit integer stored as the uleb of its zigzag form,
  `(v << 1) ^ (v >> 63)` with an arithmetic shift: 0, -1, 1, -2, 2 ... become 0, 1, 2, 3, 4 ...
- **hash**: a file's hash, built from BLAKE3 ([the BLAKE3 specification](https://github.com/BLAKE3-team/BLAKE3-specs))
  in its key derivation mode with 32-byte outputs. `leaf(x)`, `node(x)` and `root(x)` are BLAKE3 of `x` with the
  context strings `weld v1 blake3 leaf`, `weld v1 blake3 node` and `weld v1 blake3 root`, and `le64(v)` is `v` as 8
  little-endian bytes. The file is cut into leaves of 2^20 bytes, the last one shorter; an empty file has one empty
  leaf. Leaf `i` has the digest `leaf(le64(i) || bytes of leaf i)`. A file of one leaf hashes to that leaf's digest.
  Otherwise its hash is `root(tree(all leaf digests) || le64(file size))`, where `tree` of one digest is that digest
  and `tree` of n > 1 digests is `node(tree(first k) || tree(the rest))`, with k the largest power of two below n.
  The patch states all 32 bytes of each hash, or the first 16 when flags bit 1 is set.
- Byte values and the arithmetic on them are modulo 256. Nothing depends on the host's byte order
  or alignment.

## Layout

```
patch  = header index map_frame? (control_frame runs_frame others_frame literals_frame)*
header = magic version flags old_size new_size old_hash new_hash
         window_log chunk_size control_size group_size exe?
exe    = exe_rules (exe_format map_size map_blocks overlay_fields table_entries | element_count element{element_count})
         map_codec map_frame_size
element = offset_gap length exe_format map_size map_blocks overlay_fields table_entries
index  = group_count group_entry{group_count} chunk_entry{chunk count}
group_entry = chunks (codec frame_size){4}
chunk_entry = control_length runs_length others_length literals_length chunk_hash?
```

| Field | Encoding | Meaning |
|---|---|---|
| `magic` | 4 bytes | `57 45 4C 44`, `WELD` in ASCII |
| `version` | uleb | 1 |
| `flags` | uleb | Bit 0 (value 1): the patch is executable-aware and `exe` follows `group_size`. Bit 1 (value 2): the file hashes are 16 bytes instead of 32, and the chunks state no hash. Bits 2, 3 and 4 (values 4, 8 and 16): frames of codec 1, 2 and 3 may follow, so the applier holds a decoder for each. Bit 5 (value 32), only with bit 0: `exe` lists the executables inside old that the rules read, each an *element* with its own map, instead of reading old as one. Bit 6 (value 64), never with bit 0 or bit 5: the patch is *transformed* (section "Transformed patches"), and the header ends after `new_hash`. All other bits are reserved |
| `old_size` | uleb | Size of the old file in bytes |
| `new_size` | uleb | Size of the new file in bytes |
| `old_hash` | 32 or 16 bytes | Hash of the old file |
| `new_hash` | 32 or 16 bytes | Hash of the new file |
| `window_log` | uleb | 10 to 31; every zstd frame's window is at most `2^window_log` bytes, and every LZMA2 stream's dictionary at most `max(2^12, min(2^window_log, 2^30))` bytes |
| `chunk_size` | uleb | New bytes of every chunk but the last, which has the rest: from 1 to `chunk_size`. 0 exactly when `new_size` is 0, and never more than `new_size` |
| `control_size` | uleb | No chunk has more `control` bytes than this |
| `group_size` | uleb | No group's four streams hold more bytes than this together |
| `exe_rules` | uleb | 1: the rules the new file is produced with (appendix "Executable rules 1") |
| `exe_format` | uleb | 1: old is a PE32+ x86-64 image; 2: an ELF64 x86-64 file; 3: a PE32+ ARM64 image; 4: an ELF64 ARM64 file; 5: a 64-bit Mach-O ARM64 file; 6: a 64-bit Mach-O x86-64 file; 7: a PE32 x86 image; 8: an ELF32 x86 file; 9: an ELF32 ARM file, its code read as Thumb-2; 10: an ELF64 RISC-V 64 file; 11: a WebAssembly module; 12: a DEX file. A value is never reused or given another meaning; later readers may add values to rules 1 |
| `map_size` | uleb | Bytes of `map` |
| `map_blocks` | uleb | Blocks in `map`; at most `map_size / 2` |
| `overlay_fields` | uleb | Reference fields of old whose bytes the rules change; at most `old_size` |
| `element_count` | uleb | With flags bit 5: the elements, from 1 to 65536 |
| `offset_gap`, `length` | uleb, uleb | An element is `length` bytes of old, at least 1, from its offset: `offset_gap` bytes after the end of the element before it, or after the start of old for the first. It lies inside old. Its `exe_format`, `map_size`, `map_blocks`, `overlay_fields` (at most `length`) and `table_entries` are as above, for the element read as a file of its own. The elements' `map_size` values add up to less than 2^64, and so do their `table_entries` |
| `table_entries` | uleb | 8-byte units of memory the rules hold for old's headers and tables, counted as the appendix says |
| `map_codec`, `map_frame_size` | uleb, uleb | The codec and size of `map_frame`, as for a group's frame |
| `group_count` | uleb | Groups the chunks fall into: from 1 to the number of chunks, or 0 when there are none |
| `chunks` | uleb | Chunks of the group, the next ones after those of the groups before it; at least 1. The groups hold every chunk |
| `codec` | uleb | How a frame holds its content: 0, as it is; 1, as one zstd frame; 2, as one LZMA2 stream; 3, as one LZ4 frame. Any but 0 only when `flags` has its bit |
| `frame_size` | uleb | Bytes of the frame in the patch; at least 1 for a codec other than 0 |
| `control_length` | uleb | Bytes of the chunk's `control`; at most `control_size` |
| `runs_length`, `others_length`, `literals_length` | uleb | Bytes of the chunk's `runs`, `others` and `literals` |
| `chunk_hash` | 16 bytes | Present when there is more than one chunk and flags bit 1 is not set: the first 16 bytes of `chunk(le64(i) \|\| bytes of chunk i)`, BLAKE3 with the context string `weld v1 blake3 chunk`, where `i` counts chunks from 0 |

The new file is cut into *chunks*: `ceil(new_size / chunk_size)` of them, none when `new_size` is
0. Each chunk has four sections, `control`, `runs`, `others` and `literals`, and the chunks fall into
groups. The frames follow the index: the map's when the patch is executable-aware, then four for
each group, in the order of the index: its *streams* of `control`, `runs`, `others` and `literals`.
A stream's content is that section of each of the group's chunks, one after another, as long as
the index states. The patch ends where the last frame ends. Every frame stands alone and every
chunk too: an applier that can read the patch at offsets finds each frame and each chunk's place in
the streams from the index, and can decode frames and rebuild chunks on their own and in any order,
while one that reads the patch front to back, from a pipe or as it downloads, reads a group's
streams and then rebuilds its chunks.

An applier reads `magic`, `version` and `flags` first, and `exe_rules` before the rest of `exe`.
A different `magic` makes the patch invalid; a `version`, `flags`, `exe_rules` or codec value it
does not know makes it unsupported, as do an `exe_format` value, a `stream_rules` value (section
"Transformed patches") and, in a tree patch, a `flags` value other than 128, a `tree_rules` or
`manifest_codec` value or a reserved `manifest_flags` bit (section "Tree patches") it does not know. Flags bits
together that the table above rules out make the patch invalid. Either way it stops there.
Past these checks and the recipes' order (section "Transformed patches"), when a patch breaks more than one
rule the format does not fix which of them an applier reports.

`inspect` and `weld info` report the wire version, old and new sizes and hashes as far as the patch
states them, the number of chunks, the computed apply memory bound and whether bit 0 is set. For
executable-aware patches they also report `exe_rules`, old's format, `map_blocks` and
`overlay_fields`. Inspection reads the header. Applying the patch validates the index and the
frames and checks the reconstructed bytes.

A frame of codec 0 is its content, `frame_size` bytes. A frame of any other codec is exactly
`frame_size` bytes, and its content is what it decompresses to. Codec 1 is one zstd frame
([RFC 8878](https://www.rfc-editor.org/rfc/rfc8878)) without its magic number, whose header states a
window of at most `2^window_log` bytes and no dictionary ID other than 0; skippable frames are not allowed, and a content size
or content checksum the frame states must match its content. Codec 2 is one LZMA2
stream as the xz format's LZMA2 filter defines it ([the .xz file format](https://tukaani.org/xz/xz-file-format.txt)),
with no container, from its first chunk, which resets the dictionary, to its end marker; it refers no
further back than the dictionary that `window_log` gives. The xz document names the filter but not its chunks: they
are what liblzma 5.8.4's raw LZMA2 decoder reads. Codec 3 is one LZ4 frame
([the LZ4 frame format](https://github.com/lz4/lz4/blob/dev/doc/lz4_Frame_format.md)) with its magic
number and a maximum block size of 64 KiB, not a skippable frame; a dictionary ID it states is ignored, its blocks
being decoded with no dictionary, and a content size other than 0, content checksum or block checksum it states must match.

## Frames

`map_frame` holds exactly the map; with flags bit 5, the maps of the elements one after another, each `map_size`
bytes of its element. Chunk `i` produces `chunk_size` bytes of the new file, or for
the last chunk the rest; call that its *length*. Its sections are the next bytes of its group's
streams, as long as its `chunk_entry` states.

```
map_frame = map
map       = block*
block     = gap shift_change
control   = entry*
entry     = old_delta copy_length literal_length
runs      = run*
run       = zero_count other_count
```

| Field | Encoding | Meaning |
|---|---|---|
| `old_delta` | sleb | Moves the old position before the copy |
| `copy_length` | uleb | New bytes made from old bytes plus a difference |
| `literal_length` | uleb | New bytes taken from `literals` as they are |
| `zero_count` | uleb | Copied bytes whose difference is 0 |
| `other_count` | uleb | Copied bytes whose difference is the next byte of `others` |
| `others` | bytes | Differences that are not covered by a `zero_count` |
| `literals` | bytes | New bytes taken as they are: the chunk's length minus the sum of all `copy_length` |
| `gap` | uleb | Old addresses from the start of the block before (from 0 before the first block) to this block's start |
| `shift_change` | sleb | This block's shift minus the shift of the block before (minus 0 before the first block) |

`map` holds exactly `map_blocks` blocks in exactly `map_size` bytes. Every block after the first
starts after the block before it, so its `gap` is at least 1, and the gaps add up to less than
2^64. A block's shift is new address minus old address modulo 2^64.

The rules for a chunk:

- `control` holds whole entries and nothing else. Every entry has
  `copy_length + literal_length > 0`, and over all entries `copy_length + literal_length` adds up
  to the chunk's length. Call the sum of all `copy_length` the chunk's *copied* bytes.
- `runs` holds whole runs and nothing else. Every run has `zero_count + other_count > 0`. Over all
  runs, `zero_count + other_count` adds up to *copied*, and `other_count` adds up to the length of
  `others`.
- `literals` is exactly the chunk's length minus *copied* bytes long.

The runs describe the differences of all of the chunk's copies as one sequence, in order: a run
gives `zero_count` differences of 0, then `other_count` differences taken from `others`. A run may
continue from one copy into the next.

### Producing the new file

The copies read *old'*: the old file itself, or for an executable-aware patch the old file with
some of its reference fields rewritten. The applier works old' out before the first chunk:

1. Read `map`.
2. Apply rules `exe_rules` (appendix "Executable rules 1") to the old file and the map: parse old
   as an `exe_format` file, find its reference fields, and compute each field's bytes as the map
   predicts them. old' is old with those bytes in place. If old does not parse as `exe_format`, if
   the rules hold more than `table_entries` units, or if more than `overlay_fields` fields change,
   the applier stops before it writes anything. With flags bit 5, each element is such a file of
   its own, read with its own map, counts and format, its offsets counted from its start; old' is
   old with the changed bytes of every element in place.

Each chunk has an *old position* that starts at 0. Within a chunk, cursors start at the first run,
the first byte of `others` and the first byte of `literals`. For each entry in order:

1. Add `old_delta` to the old position. The result must be from 0 to `old_size`.
2. The old position plus `copy_length` must not exceed `old_size`. Write `copy_length` bytes:
   each is the byte of old' at the old position plus the next difference from the runs (modulo
   256). Advance the old position by `copy_length`.
3. Write the next `literal_length` bytes of `literals`.

The bytes a chunk writes must hash to its `chunk_hash` when there is one. After the last chunk the
bytes written are the new file: exactly `new_size` of them, and their hash must equal `new_hash`
in the bytes the patch states.

## Transformed patches

A transformed patch codes compressed streams of the files as their plaintext. Its header ends after `new_hash`;
then come:

```
transform  = stream_rules window_log old_count old_stream{old_count} new_count new_stream{new_count}
             recipes_codec recipes_frame_size recipes_frame inner
old_stream = gap compressed_size plain_size
new_stream = gap compressed_size plain_size recipe_size
```

| Field | Encoding | Meaning |
|---|---|---|
| `stream_rules` | uleb | 1: the recipes are the ones below |
| `window_log` | uleb | As in a header, for `recipes_frame` |
| `old_count`, `new_count` | uleb | Streams of old and of new |
| `gap` | uleb | Bytes of the file from the end of the stream before (from 0 for the first) to this stream's start |
| `compressed_size` | uleb | The stream's bytes in the file, at least 1; the stream lies inside the file |
| `plain_size` | uleb | Bytes the stream inflates to |
| `recipe_size` | uleb | Bytes of the stream's recipe, at least 1 |
| `recipes_codec`, `recipes_frame_size` | uleb, uleb | The codec and size of `recipes_frame`, as for a group's frame, its codec's bit set in the header's `flags`; its content is every recipe in order |
| `inner` | patch | A patch whose flags bit 6 is clear, from old' to new'; its `old_hash` is old''s, and an applier that checks the old file checks it too, a mismatch making the patch invalid |

Each stream is a raw DEFLATE stream ([RFC 1951](https://www.rfc-editor.org/rfc/rfc1951)), read as zlib 1.3.1's
inflate reads one with 15 window bits and no dictionary: what that inflate refuses is not a stream, among it an
incomplete code (a code length code always; a literal/length or distance code unless its longest code is 1 bit, or a
distance code has no codes), a symbol or distance code the block's code does not assign, a distance before the start
of the stream and a repeat past the end of the code lengths. old' is old with each old
stream replaced by what it inflates to, which must be exactly `plain_size` bytes from exactly `compressed_size`
bytes, with the bits that pad a stored block's header to a byte all 0; an old stream that does not inflate so means
the old file is not the one the patch was made from. new' is new with each new stream replaced by what it inflates to; the inner patch rebuilds new' from old'. new
is new' with each new stream's plaintext, `plain_size` bytes at its place in new', replaced by the stream its recipe
rebuilds from it, which must be exactly `compressed_size` bytes; new must then hash to `new_hash`. weld's applier
holds the recipes and old's streams inflated, reads the rest of old' from old, and writes new as the inner patch makes
new', holding the new streams it has yet to rebuild and the bytes of new after them. It reads the transform, checking
each stream's share as it reads it, then the recipes and the inner patch's header, and refuses a patch whose sizes
exceed its memory limit before it inflates old's streams; the inner patch gets what is left of the limit, and none left
is no room for it;
`inspect` reports the most it holds at once (see [Memory](#memory)), the inner patch's chunks and executables, and the
count of new streams.

A recipe of rules 1 is `level token_fixes block_fixes tail checkpoints`: a byte, from 1 to 9 the level it starts from (a recipe
whose first byte is from 10 to 255 names a baseline that later readers may define, which makes the patch unsupported,
and one whose first byte is 0 is invalid), then a uleb count of fixes and each
fix as `gap length distance?` (ulebs: `gap` at most the stream's `plain_size`, `length` 0 for a literal, else 3 to
258 followed by the distance less 1, below 2^15), then a uleb count of block fixes and each as `gap kind value?
header?` (a uleb at most `plain_size`, a byte, then a uleb when the
kind's low 2 bits are 1 or 2, then a uleb count of at most 400 and as many bytes when its bits 2 and 3 are 2), and a
byte of tail bits. The stream is what zlib 1.3.1's deflate makes of the plaintext at `level`, with 15 window bits,
memory level 8 and the default strategy, in one call that finishes it, but for the fixes. Counting the tokens deflate
emits from 0, the first token fix replaces token `gap` and each later one token `p + 1 + gap`, where `p` is the token
the fix before replaced, with its own token: `gap` counts the tokens deflate emits as it decides between two fixes.
A token fix whose token is the one deflate would have emitted there makes the patch invalid. Deflate then goes on after that token with no literal or match pending, its hash chains holding the positions it
would have inserted had it chosen that token itself. Counting blocks from 0 in the same way, the first block fix applies to
block `gap` and each later one to block `p + 1 + gap`, where `p` is the block the fix before applied to; the other
blocks end and are coded as deflate decides. The low 2 bits of `kind` say where the block ends: 0 as deflate decides; 1 after `value` tokens;
2 after `value` bytes of plaintext, a token that would cross that end being cut there, to a literal when under 3
bytes are left, and deflate going on after the cut token as after a token fix (a token fix is not cut: one whose
token would cross that end makes the patch invalid); 3 only at the end of the plaintext, as the last block. Its bits 2 and 3 say how it is coded, and its
bits 4 to 7 are 0, else the patch is invalid: 0 as deflate decides; 1 with the fixed codes; 2 with dynamic codes, the header given as its
numbers in order (HLIT, HDIST, HCLEN, the HCLEN + 4 code length code lengths, then each code length symbol followed,
for 16, 17 and 18, by the value of its extra bits); 3 stored. A block fix whose `kind` is 0, which changes nothing, or whose end
after a count of tokens or bytes the plaintext does not reach, makes the patch invalid. The bits after the last block, up to a byte boundary,
are the low bits of `tail`. A recipe that names no token or block of the stream, a `tail` with a bit set above those
bits, a recipe with bytes left over after
its last field, or a stream that does not come out of the recipe, makes the patch invalid. The stream a recipe makes
inflates back to the plaintext: a token fix whose match does not repeat the bytes it copies, or a dynamic header
whose codes zlib 1.3.1's inflate refuses (see above), makes the patch invalid too. Baselines 1 to 9 also
limit what a recipe may make: no block for which deflate tallies more than 65535 tokens, a stored block included, and
no new stream whose `plain_size` is 2^31 or more; a recipe past either limit makes the patch invalid, and a later
baseline states its own limits. An applier reads every recipe before it applies the inner patch, and a recipe's first
byte before these limits; the first recipe, in stream order, that is malformed or names a later baseline decides
whether the patch is invalid or unsupported. Reading a recipe checks its fields and their ranges, the caps on its
checkpoints, that only levels 4 to 9 have checkpoints, and the `plain_size` limit; what only rebuilding finds (a
block of more than 65535 tokens, a fix that does not fit, `tail` bits, a checkpoint's state, a stream that does not
come out of its recipe) makes the patch invalid but never outranks a recipe that names a later baseline.

A uleb count of checkpoints follows `tail` in every recipe, each `step back flags match_length match_back base
emissions blocks` (ulebs but `flags`, a byte); at levels 1 to 3 the count is 0, and a count above 0 there makes the
patch invalid. A checkpoint is a point where deflate is about to look at its
next position just after a block began, and holds deflate's state there: that position (`step` after the
checkpoint before, or after 0), less `back` (0 or 1) where the block began; `flags` bit 0 when a literal is
pending, bit 1 when the hash chains also hold that position, and bits 2 to 4 the stream's bit count modulo 8;
the length of the pending match, 2 without one, and how far before that position the last match that deflate found
starts (`match_back`: the pending match's distance plus 1, or the position itself when none was found yet), the start of zlib's window (`base` times 32768),
and the tokens emitted and blocks begun before it (each counted from the checkpoint before). Every position before
it, or up to it with bit 1, is then in the hash chains, as deflate's slow levels insert them all, so the chains are
those of the last 32768 of them inserted in order. An applier may rebuild the stream from its start or from any
checkpoint up to the next, side by side, and join the pieces' bits. Every field of a checkpoint must be deflate's
state there as a rebuild from the start finds it, where it next looks at a position just after a block began with
that position and as many tokens emitted and blocks begun; a checkpoint that differs in any field, or a stream that
does not come out the same either way, makes the patch invalid, as does a count of checkpoints above `plain_size`, and a checkpoint whose `step` or
`blocks` is 0, whose `back` is above 1, `flags` above 31, `match_length` above 258 or `emissions` or `blocks` above
`plain_size`, whose `back`, `match_back`, or `base` times 32768, goes past its position, whose position is past the
end of the plaintext, or that has `flags` bit 1 at the end of the plaintext.

## Checks

An applier treats each of these as an error and stops: a field that is not a valid uleb or sleb;
a header value out of its range; a frame of a codec that `flags` does not state; an empty frame of a
codec other than 0; an `old_size` that is not the old file's size; an `old_hash` that does not match
the old file, when it checks the old file; a compressed frame with a larger window or dictionary,
of larger LZ4 blocks, that its decoder rejects, or that is not exactly `frame_size` bytes; a
frame whose content is more or less than the map or the stream it holds; groups whose streams hold
more than `group_size`; a map that does not hold
`map_blocks` blocks in `map_size` bytes, with a `gap` of 0 after the first block, or with gaps that
add up to 2^64 or more; an old file that the rules cannot work old' out of within the header's
counts; a chunk, entry or run that breaks a rule above; a chunk whose bytes do not match its
`chunk_hash`; patch bytes after the last frame; a patch that ends early; and a `new_hash` that does
not match. `old_hash` is the hash of the old file itself, not of old'. It never writes more than
`new_size` bytes. On any error, what it wrote is to be discarded.

## Memory

An applier can know everything it must hold from the header alone (from the header, the transform,
the recipes and the inner patch's header, for a transformed patch), and refuse a patch before it allocates: a decoder for each codec that `flags` states, for the window or dictionary that
`window_log` gives; one group's streams, at most `group_size` bytes; the index; plus whatever it
needs of its own. weld may read a chunk's copies
from the old file in old order before it writes the chunk, so it also holds the old bytes they
cover (at most `chunk_size`) and a 1 MiB window it reads old through, and a 36-byte record per
possible control entry (one per 3 bytes of `control_size`). It adds, for flags bit 2,
`ZSTD_estimateDStreamSize(2^window_log)`; for bit 3, `lzma_raw_decoder_memusage` of the LZMA2
dictionary plus 4 KiB; for bit 4, 400 KiB; then `group_size`, `chunk_size`,
`36 * (control_size / 3 + 1)`, 128 bytes per chunk for the index, a 64 KiB patch buffer, the 1 MiB
window, a 1 MiB output buffer and 4 KiB for starting threads: up to 32 that find old's reference
fields or start those, and end before the first chunk, then those that decompress ahead of the
copies and write behind them. For an executable-aware patch it adds 16 bytes per map block, 16
bytes per overlay field, 8 bytes per unit of `table_entries` and 128 bytes per listed element; while it works old' out it also
holds one bit per byte of old and a 1 MiB window it reads old through, in the source buffers it does
not use yet, and adds only what does not fit in them: `ceil(old_size / 8)` plus 1 MiB, less
`chunk_size` and 1 MiB, when that is more than 0. A sum or product above
2^64 - 1 counts as 2^64 - 1. For a transformed patch, weld counts as held throughout the sum of the
`recipe_size` values, 64 bytes per old and new stream and the sum of the old streams' `plain_size`.
Before the inner patch it also holds the larger of `recipes_frame_size` plus the decoder of
`recipes_codec` for the transform's `window_log` as above (nothing for codec 0), and the sum of the
old streams' `compressed_size` plus 1 MiB. While the inner patch runs it holds instead the inner
patch's total, the new streams it has yet to write with the bytes of new between them, and the
threads that rebuild. A new stream counts its `plain_size` plus 524 bytes (its plaintext, with room
for the reads zlib's matcher makes past its end), 32 bytes per byte of its recipe, its
`compressed_size` plus 1/1024 of it and 512 bytes until it is rebuilt, and the last two until it is
written. weld keeps the streams not yet written within 256 MiB, or one stream's count when that is
more, and the bytes of new it holds between them within 64 MiB, and counts the smaller of the first
and the counts of every new stream, plus the smaller of 64 MiB and the bytes of new outside the new
streams. Each thread that rebuilds counts 516 KiB plus 4 bytes for each token a block can hold
(65535, or the largest new stream's `plain_size` plus 1 when less), for at most 32 threads and at
most the count of new streams plus an eighth of the recipes' bytes; the inner patch gets the limit
less what is held throughout and these. It reports what it holds throughout plus the larger of the two as the patch's
memory need, and refuses
a patch that needs more than `ApplyOptions::memory_limit` (or a safe share of physical memory when
`memory_limit` is 0).

## What weld writes

weld's differ cuts the new file into chunks of the smallest power of two bytes, from 2 MiB, that
makes at most 64 of them, puts chunks in a group until its streams reach 32 MiB, and its runs leave
single zero bytes among `others`. It compresses every frame with one codec, zstd, or LZMA2 with
`DiffOptions::profile` set to max, unless `DiffOptions::codec` says otherwise, stores a frame's content as it is
when the codec does not make it smaller, sets the flags bit of the codec when a frame has it, and sets flags bit 1
when the patch is under 4096 bytes that way.

When old and new are executables of one format and the general patch is at least a thousandth of new, it also writes
up to two executable-aware patches and keeps the smallest, the earlier on a tie. Large ones, and all with LZMA2, are
compared at a fast zstd level, and a general patch whose sections take 32 KiB or more and over a twentieth more than
the first executable-aware patch's is left out. Otherwise it looks inside old and new for executables of the formats
the rules read, each as long as its headers say, pairs each of new with the one of old of its format that the general
patch copies the most bytes from (one of new per one of old), and, when the reference fields of the paired executables
of old hold at least a 256th of the general patch's sections, writes the executable-aware patches with an element per
pair whose map is not empty. When old and new are both 16 MiB or more and executables make up at least half of new,
the copies of a quick search can stand in for the general patch, which is then not written.

When new holds the DEFLATE streams of zip or gzip members and no memory budget smaller than old and new together
bounds `diff_file`, it first codes the streams of new whose bytes old does not hold as a stream both as they are and
inflated, as a quick diff would. When inflating looks to save more than a 64th of what they take and more than a 512th
of the whole patch's likely size, it writes a transformed patch instead of the others. The patch's new streams are
those that are larger inflated, look less than 2.5 times as large that way with their recipe and have a recipe that
rebuilds them; its old streams are those that these copy more from than the streams left as they are do. Streams that
inflate to more than 2^30 bytes stay as they are.

Each map comes from votes: in each copy of the patch or quick search before it, a reference field of old, but for
those of some kinds such as RISC-V `cj` and `auipc`, ARM64 `adrp` and Mach-O symbols, and the bytes at the same place
in new name an old and a new target; each old target moves to the new target named most often, targets in a row that
move alike form a block, and a block named fewer than twice is left out. With `DiffOptions::profile` set to fast it finds
copies at a sample of the positions of old and new and writes the general patch only; set to max, it writes
executable-aware patches until a map repeats the one before it or two in a row are no smaller, up to eight. With a
memory budget smaller than old and new together, `diff_file` cuts smaller chunks, searches with the fast profile as
with the balanced one, and may leave out the search or the executable-aware patches. None of this is part of the format: an applier accepts any
`chunk_size`, any grouping of the chunks, any valid runs and any valid map.

## Tree patches

A tree patch turns one folder, the *old tree*, into another, the *new tree*: their files, folders and links. It is
`magic` and `version` as above, then:

```
tree     = flags tree_rules manifest_codec manifest_frame_size manifest_size manifest_hash manifest_frame inner
manifest = manifest_flags old_count old_entry{old_count} new_count new_entry{new_count} copies_hash
old_entry = path kind attributes roles size?
new_entry = path kind attributes source (size from? time? holes? | target_length target)?
holes    = hole_count (gap length){hole_count}
path     = shared rest_length rest
```

| Field | Encoding | Meaning |
|---|---|---|
| `flags` | uleb | 128 exactly: bit 7 marks a tree patch, which no patch of one file sets |
| `tree_rules` | uleb | 1: the manifest and the update are the ones below |
| `manifest_codec`, `manifest_frame_size` | uleb, uleb | 0: `manifest_frame` is the manifest as it is; 1: exactly one zstd frame of it, with its magic number, whose header states a window of at most 2^31 bytes and no dictionary ID other than 0, and whose content size and checksum, when stated, match; and the frame's size in bytes |
| `manifest_size` | uleb | Bytes of the manifest |
| `manifest_hash` | 32 bytes | The hash of the manifest, as a file's hash is defined |
| `inner` | patch | A patch of one file, to the end of the tree patch: from the *old files*, the bytes of the old entries whose `roles` have bit 0 set one after another in manifest order, to the *new files*, the bytes of the new files of source 1 one after another in manifest order |
| `manifest_flags` | uleb | Bit 0: new files of a source other than 0 state a `time`; bit 1: they state their `holes`. All other bits are reserved: a reader that does not know one makes the patch unsupported |
| `old_count`, `new_count` | uleb | Entries of each list; each list is sorted by path, byte by byte as unsigned values, with no path twice |
| `shared`, `rest_length`, `rest` | uleb, uleb, bytes | The path is the first `shared` bytes of the path before it in the list (none for the first) followed by `rest`. Paths are UTF-8, which an applier does not check, with `/` between components, relative to the tree, at most 4096 bytes and each component at most 255 |
| `kind` | uleb | 0 a file, 1 a folder, 2 a symbolic link; any other value makes the patch invalid |
| `attributes` | uleb | Bits 0 to 8: POSIX permissions, stated when bit 9 is set; bits 10, 11 and 12: Windows' read-only, hidden and system attributes, stated when bit 13 is set. Below 2^14; a permission bit without bit 9, or a Windows bit without bit 13, makes the patch invalid |
| `roles` | uleb | Of an old entry: bit 0, its bytes are part of the old files (files only); bit 1, the update removes it; bit 2, it stays but its attributes change to its new entry's. Bits 1 and 2 are never set together; any other bit makes the patch invalid |
| `size` | uleb | Bytes of a file, stated for every file, old or new, of any source |
| `source` | uleb | Of a new entry: 0, the old tree holds it at its place as it is; 1, a file is the next `size` bytes of the new files, a folder or a link is made; 2, a file is a copy of old entry `from`; 3, a file is a copy of new entry `from`, an earlier one. Folders and links are 0 or 1; any other value makes the patch invalid |
| `from` | uleb | The entry a copy copies: a file of the same size |
| `time` | sleb | Nanoseconds since 1970-01-01 UTC: the file's modification time |
| `hole_count`, `gap`, `length` | uleb | Ranges of the file that the file system keeps no data for, in order: each starts `gap` bytes after the end of the one before (after the start of the file for the first), is `length` bytes long, at least 1, and lies inside the file. Its bytes must be zeros |
| `target_length`, `target` | uleb, bytes | A link's target, for a link of source 1 |
| `copies_hash` | 32 bytes | The hash, as a file's hash is defined, of the 32-byte hashes of the old files that new files of source 2 copy, one after another in the order of those new files |

The old list names only the old entries an update touches: those it removes, those whose bytes it reads and those
whose attributes change; every other entry of the old tree that the new tree holds is a new entry of source 0. An old
entry that stays must be a new entry of its kind with source 0, one that is removed must not be, and a new entry of
another source may take the place of an old entry only when that one is removed. Every new entry inside a folder follows a new entry for that folder.
An old entry that the update neither removes, reads, restyles nor copies makes the patch invalid. Removing a folder
removes nothing inside it: every old entry inside a removed folder is in the old list and removed too, so a new entry
of source 0 inside a removed old folder makes the patch invalid, and an applier refuses to start an update while a
folder it removes holds any entry the old list does not remove.

An applier holds the tree patch, the manifest and what the manifest's entries decode to. weld takes from its memory
limit, less the patch's and the manifest's bytes, a fixed size per old and per new entry as it reads each count, and
each path's, link target's and file's holes' size as it reads them, having allocated at most one path or link target
of at most 4096 bytes before it takes that one's size; a manifest that needs
more than is left makes it refuse the patch with `kLimits`.
No path is empty, absolute or has an empty, `.` or `..` component, a backslash or a control character (a byte below
0x20, or 0x7F), or a first component that starts with `.weld-update-`; a link's target is 1 to 4096 bytes, relative
(it does not start with `/`, and its second byte is not `:`), holds no backslash or NUL and no empty component but
after a final `/`, and never goes above the tree when it is taken component by component from the link's folder, each
`..` going up one folder and no link along the way followed. A manifest that breaks any
of this makes the patch invalid, as does an inner patch whose `old_size` or `new_size` is not the size of the old
files or the new files. An applier on Windows also refuses paths with `:`, `*`, `?`, `"`, `<`, `>` or `|`, with a
component that ends in a dot or a space or whose part before its first dot is, in any ASCII case, the name of a
Windows device (`con`, `prn`, `aux`, `nul`, `conin$`, `conout$`, `com1` to `com9`, `lpt1` to `lpt9`), and two new
paths that differ in ASCII case alone: such a patch is unsupported there.

weld's updater builds every new file other than kept ones in `<tree>/.weld-update-<id>`, `<id>` being the first 8
bytes of `manifest_hash` in lowercase hexadecimal, checking the hash of the old files, the new files and the copies.
It then removes the old entries with role bit 1, children before their folders, keeping files and links in that
folder's `backup` when asked, after making the stated holes of each file it built where its file system can; makes
the new folders and links and moves the new files into place, folders before
what they hold; and sets changed attributes. It never follows a link or a Windows junction inside the tree. That
folder's `manifest` and `journal` record how far it got, so that it can go on or be undone after a crash; none of
this is part of the format. weld's differ makes a new file a copy when another file of either tree has its bytes,
preferring an old one, and its old files are those the update removes and does not copy whole.

## Appendix: Executable rules 1

Rules 1 turn the old file and the map into old'. The differ and the applier must follow them to
the byte: any change to them is a new value of `exe_rules`, but for a new value of `exe_format`,
which leaves the rules of the others as they are. Values in old are little-endian. A range is
*inside the file* when it starts at most at old's end and every byte of it lies in old, so that an empty range
past the end is not. Addresses are PE RVAs, ELF virtual addresses,
Mach-O virtual addresses, WebAssembly memory addresses or DEX file offsets. The targets of a format
are addresses, and only a format with index spaces (.NET metadata in a PE file, WebAssembly and DEX)
also has targets `s * 2^40 + i`, index `i` of its space `s` from 1; its addresses are all below 2^40,
so that no address is an index. A new `exe_format` keeps to this.

### Parsing

Old is a PE file when its first two bytes are `4D 5A` (`MZ`), a Mach-O file when its first four
bytes are `CF FA ED FE`, a Universal file when they are `CA FE BA BE`, a WebAssembly module when
they are `00 61 73 6D`, a DEX file when they are `64 65 78 0A`, and an ELF file otherwise. A
Universal file's big-endian slice count (4 bytes at 4) is followed by 20-byte slice entries: cputype
(4 bytes at 0), offset (at 8) and size (at 12). The rules read the first slice of cputype 0x0100000C
whose entry and bytes lie inside the file, or with none the first such slice of cputype 0x01000007,
as a Mach-O file whose offsets count from the slice's offset; addresses are the slice's own.

**PE32+ and PE32.** The 4 bytes at 0x3C give the offset of the PE header, whose 24 bytes lie inside
the file, start with `50 45 00 00` and have Machine 0x8664 (x86-64, `exe_format` 1), 0xAA64 (ARM64,
`exe_format` 3) or 0x14C (x86, `exe_format` 7, a PE32 file). The optional header follows it:
SizeOfOptionalHeader is at least 112 (96 for PE32), the optional header lies inside the file, its
magic is 0x20B (0x10B for PE32), and NumberOfRvaAndSizes (the 4 bytes at 108, at 92 for PE32) is at
most 16 with its directories, which follow it, inside the optional header. ImageBase is the 8
bytes at offset 24 of the optional header (the 4 at 28 for PE32), SizeOfImage the 4 at 56,
SizeOfHeaders the 4 at 60. The *targets* are the addresses from SizeOfHeaders up to SizeOfImage. The 40-byte section
headers follow the optional header and lie inside the file; each section's raw data lies inside
the file. A section's size is the smaller of SizeOfRawData and VirtualSize, or SizeOfRawData when
VirtualSize is 0; it is *code* when its characteristics have both 0x20 and 0x20000000. If any of
this fails, old does not parse.

An address *maps* to the offset that the first section in header order (for ELF, the first
allocated one) with a size of more than 0 gives it; an offset maps back to an address the same
way.

A directory is used when its index is below NumberOfRvaAndSizes, its size is more than 0, its first
and last addresses map to offsets, and as many bytes as its size, from the first one's offset, lie
inside the file; those bytes are the directory. The base relocation directory (index 5) holds
blocks, read while 8 bytes of it remain: a 4-byte page address and a 4-byte block size, which ends
the table when it is under 8 or runs past the directory. Each 2-byte entry of type 10 (`DIR64`), or
of type 3 (`HIGHLOW`) in PE32, names the page address plus its low 12 bits; when that address maps
to an offset with a pointer's bytes (8, or 4 in PE32) inside the file, the offset is a *relocated
place*. The exception directory (index 3) holds function entries of 12 bytes for x86-64 and 8 for
ARM64, as many as fit in it; x86 files have none.

A PE file has *.NET metadata* when its CLI directory (index 14) is used and has at least 72 bytes
(the CLI header), and these hold; otherwise it has none. The metadata (4-byte address at 8 of the
CLI header, size at 12) maps to an offset as a directory does and has at least 20 bytes, starting
with `42 53 4A 42`; its version length `v` (4 bytes at 12) is at most its size less 20, and the
2-byte stream count is at `18 + v`. The stream headers follow it, each 8 bytes (an offset from the
metadata's start and a size, whose stream lies inside the metadata) and a name of at most 31 bytes
and a 0 byte, rounded up to a multiple of 4, every header lying inside the metadata: `#~` or `#-`
holds the tables, and `#Strings`, `#US` and `#Blob` give the heaps' sizes (0 without them). The
tables stream has at least 24 bytes; its heap sizes byte is at 6 and its 8-byte mask of present
tables at 8, which names no table above 0x2C. A 4-byte row count, below 2^24, follows from 24 for
each present table in order, then 4 bytes more when the heap sizes have 0x40, then the tables' rows
in order, which lie inside the stream. Rows have the columns ECMA-335 partition II, chapter 22,
gives each table, in `src/exe/cil.hpp` as of v1.0.0: fixed-size numbers; offsets into `#Strings`, `#GUID` and
`#Blob` of 4 bytes when the heap sizes have 1, 2 and 4 (2 otherwise); indexes of a table of 2 bytes
while it has fewer than 65536 rows (4 otherwise); and coded indexes, a row shifted left by the
family's tag bits plus a tag naming the row's table (II.24.2.6), of 2 bytes while every table of
the family has fewer than `2^(16 - tag bits)` rows. The image has *native code* unless the CLI
header's flags (4 bytes at 16) have bit 0 and its native header size (4 bytes at 68) is 0. A token
`t` of a table with `r` rows, `r` more than 0, row `t & FFFFFF` from 1 to `r + 1`, and of the `#US` heap (`t >> 24`
is 0x70), offset `t & FFFFFF` from 1 to the heap's size, is the target `2^40 + t`; an offset `o`
from 1 to the `#Strings` or `#Blob` heap's size is the target `2 * 2^40 + o` or `3 * 2^40 + o`.

**ELF64 and ELF32.** The file starts with `7F 45 4C 46`, byte 5 is 1, and the 2 bytes at 18 are 62
(x86-64, `exe_format` 2), 183 (ARM64, `exe_format` 4) or 243 (RISC-V, `exe_format` 10) with byte 4
2 (ELF64), or 3 (x86, `exe_format` 8) or 40 (ARM, `exe_format` 9) with byte 4 1 (ELF32). The header, program headers, section headers, symbols and
relocations are laid out as the ELF specification lays them out for the class; addresses, offsets
and sizes in them have 8 bytes in ELF64 and 4 in ELF32, and a pointer has as many. A file of type 2
(`ET_EXEC`, at 16) has *fixed addresses*. When there are program headers, their entry size is at
least 56 (32 in ELF32) and they lie inside the file; when there are section headers, their entry
size is at least 64 (40 in ELF32) and they lie inside the file. Each `PT_LOAD` with a
memory size of more than 0 that does not wrap adds its addresses to the targets; the last
`PT_GNU_EH_FRAME` gives a range of its offset and file size. Section names are read from section
`e_shstrndx` when it lies inside the file. Every section but an `SHT_NOBITS` one, which has no
bytes in the file, lies inside the file, and no section's address plus its size (`sh_size`, also for an
`SHT_NOBITS` one) wraps, in 64 bits for ELF32 as for ELF64; everywhere else but for section `e_shstrndx` an `SHT_NOBITS` section's size is 0. A
section is
code when it is `SHT_PROGBITS` with `SHF_EXECINSTR`, and *allocated* with `SHF_ALLOC`. `.eh_frame`
and `.eh_frame_hdr` are the last sections of those names with a size of more than 0; with no
`.eh_frame_hdr` section, the `PT_GNU_EH_FRAME` range stands for it when it lies inside the file.
The relocation tables are the `SHT_RELA` sections with 24-byte entries in ELF64, the `SHT_REL` (9)
sections with 8-byte entries in ELF32, and the `SHT_RELR` sections with entries of a pointer's
size, whose bitmaps cover 63 pointers in ELF64 and 31 in ELF32. The relocated places come from the
addresses every `SHT_RELR` entry relocates and the `r_offset` of every entry of type
`R_X86_64_RELATIVE` (8) for x86-64, `R_AARCH64_RELATIVE` (1027) for ARM64, `R_RISCV_RELATIVE` (3)
for RISC-V, or, from the low byte of `r_info`, `R_386_RELATIVE` (8) for x86 or `R_ARM_RELATIVE` (23)
for ARM: each that maps to an offset with a pointer's bytes inside the file gives that offset. In
an ARM file, the last `SHT_ARM_EXIDX` (0x70000001) section of at least 8 bytes gives `.ARM.exidx`,
its size rounded down to a multiple of 8. In an x86 file, each `SHT_DYNAMIC` (6) section is read in
8-byte entries while 8 bytes of it remain, up to its first entry whose tag (4 bytes) is 0 or 3
(`DT_PLTGOT`); the value (4 bytes at 4) of the last tag-3 entry so read is the *GOT address*, 0
when there is none.

**Mach-O (64-bit).** The file's first 32 bytes lie inside it, and its cputype (4 bytes at 4) is
0x0100000C (ARM64, `exe_format` 5) or 0x01000007 (x86-64, `exe_format` 6). The `ncmds` load
commands (count at 16) follow the header within its `sizeofcmds` bytes (at 20), which lie inside the
file; each has a size (4 bytes at its 4) of at least 8 that stays within them. An `LC_SEGMENT_64`
(0x19) command is at least 72 bytes and holds its `nsects` 80-byte section headers (count at 64).
Each segment's file bytes (offset at 40, size at 48) lie inside the file and its address (at 24)
plus memory size (at 32) does not wrap; a segment with a memory size of more than 0 and an initial
protection (at 60) other than 0 adds its addresses to the targets, and the first segment with file
offset 0 and a file size of more than 0 gives the *header address*. A section's address is at 32,
its size at 40 and its file offset at 48 (4 bytes); a section whose type (low byte of its flags at
64) is 1, 0xC or 0x12 has no bytes in the file, though its offset is not past the file's end, and every other one's
bytes lie inside the file. No
section's address plus size wraps. A section is code when its flags have 0x80000000 or 0x400; every
section is allocated. `__eh_frame` and `__unwind_info` are the last sections of those names with
bytes. `LC_SYMTAB` (0x2, at least 24 bytes) gives the symbol table, `nsyms` (at 12) 16-byte entries
from `symoff` (at 8), when they lie inside the file. The last `LC_DYLD_INFO` or `LC_DYLD_INFO_ONLY`
(0x22, 0x80000022, at least 48 bytes) gives the rebase opcodes (offset at 8, size at 12), and the
last `LC_DYLD_CHAINED_FIXUPS` (0x80000034, at least 16 bytes) the chains of fixups (offset at 8,
size at 12), each used when it lies inside the file.

The rebase opcodes are read in order, an opcode byte's high 4 bits naming it and its low 4 bits
`imm`, with uleb128 values of at most 10 bytes, taken modulo 2^64, that end inside the opcodes: 0x10 sets the type to
`imm`; 0x20 picks the `imm`-th segment and sets the offset to a value; 0x30 adds a value to the
offset; 0x40 adds `imm * 8`; 0x50 rebases `imm` times; 0x60 rebases a value's count of times; 0x70
reads a value, then rebases and adds it; 0x80 reads a count and a skip, then that many times rebases and adds the
skip. A rebase of type 1 at the segment's file offset plus the offset is a relocated place; every
rebase then adds 8 to the offset. The walk ends at the end of the opcodes, at any other opcode, at a
value that does not end inside them or in 10 bytes, at a segment that does not exist, at a rebase before a
segment is picked or whose 8 bytes do not lie inside its segment's file bytes, and after as many
rebases as the whole file, a Universal one included, has whole 8-byte words.

The chains of fixups start with a 28-byte header inside them; the 4 bytes at 4 give the offset of
the starts, whose first 4 bytes, inside the fixups, are a segment count; one 4-byte offset per
segment follows, read for the segments that exist and while inside the fixups. An offset other than
0 names, from the starts, a 22-byte record inside the fixups: the page size (2 bytes at 4), pointer
format (2 at 6) and page count (2 at 20), then 2 bytes per page, which must all lie inside the
fixups, else the segment is passed over, as is one whose page size is 0, without reading its page starts. Formats 2 and 6 have 4-byte strides and 12-bit
`next` fields at bit 51 and bind at bit 63; the ARM64e formats 1, 9 and 12 have 8-byte strides,
11-bit `next` at bit 51 and bind at bit 62; other formats are passed over. A page start with bit
15 set has no chain. A chain runs from its page start, the first position, while the position is below the page size:
the pointer at the segment's file offset plus the page's index times the page size plus the position must have 8 bytes
inside the segment's file bytes, else the chain ends; when its bind bit is clear it is a *chained place* of the
segment's format; a `next` of 0 ends the chain, and otherwise the position moves on `next` strides. Every page start
read and every pointer read counts, and the walk of all the chains ends after as many of them as the
whole file, a Universal one included, has whole 4-byte words.

**WebAssembly.** The 4 bytes at 4 are 1 (`exe_format` 11). Sections follow from offset 8 to the
end of the file: an id byte, a size and as many bytes, which lie inside the file. Numbers in a
module are LEB128, as [the WebAssembly specification](https://webassembly.github.io/spec/core/binary/values.html)
encodes them: unsigned ones (u) and signed ones (s) of at most 5 bytes, 10 where a value has 64
bits, each ending at its first byte below 0x80; a number that does not end within its limit and
the bytes being read stops that reading. Of each section id the last one is read, and counts as absent when it has 0 bytes: 2 (imports), 3
(functions), 5 (memories), 6 (globals), 7 (exports), 8 (start), 9 (elements), 10 (code) and 11
(data); and of the custom sections (id 0) whose name (a u size, then its bytes) is `name`, the
last one's bytes after its name. Old is not read as WebAssembly unless these read to their ends:
the imports, a count of entries of two names, a kind byte and its description (0: a u type index;
1: a reference type and limits; 2: limits; 3: a value type and a byte; 4: a byte and a u type
index); the first u of the function, global and memory sections; the memory section's first
limits, when no memory is imported; and the data section's count of segments, each a u flag of 0, 1 or 2, for 2 a u memory
index, for 0 and 2 an offset expression, then a u byte count and as many bytes. A value type is a
byte, followed by an s heap type when it is 0x63 or 0x64; limits are a flag byte of at most 7, a
minimum and, with flag bit 0, a maximum, u of at most 10 bytes with flag bit 2.

The *function* space has as many indexes as the imports of kind 0 and the function section's
count together, the *global* space the imports of kind 3 and the global section's count, and the
*type* space 2^32. A data segment of memory 0 whose offset expression is `41` (i32.const), an s
value `v` from 0 to 2^31 - 1, and `0B` is *placed* at memory address `v`. When some placed segment holds at least one
byte, the memory *addresses* run from the lowest of the placed addresses to the highest of each placed segment's address plus its
byte count and the first memory's minimum, an imported one before a defined one, times 65536,
below 2^40. The targets are the addresses and, for index `i` of the function, type and global
spaces, `2^40 + i`, `2 * 2^40 + i` and `3 * 2^40 + i`.

**DEX.** The header's first 0x70 bytes lie inside the file, bytes 4 to 6 are the digits of a
version from 035 to 041, byte 7 is 0, the endian tag (4 bytes at 0x28) is 0x12345678 and the header
size (at 0x24) is at least 0x70 (`exe_format` 12). From 0x38 the header gives a 4-byte count and a
4-byte offset of each of six tables, which lie inside the file: string ids (4-byte entries), type
ids (4), proto ids (12), field ids (8), method ids (8) and class definitions (32). When the map's
4-byte count, at the offset at 0x34, and its 12-byte items after it lie inside the file, each item
gives a kind (2 bytes at 0), a count (4 bytes at 4) and an offset (4 bytes at 8), and the last item
of each of these kinds gives a section: 0x0007 call site ids, 0x0008 method handles, 0x1001 type
lists, 0x1002 annotation set ref lists, 0x1003 annotation sets, 0x2000 class data, 0x2001 code,
0x2003 debug info, 0x2004 annotations, 0x2005 encoded arrays and 0x2006 annotations directories.
The *offset* space holds the file's offsets, an offset `o` being the target `o`; the *string*,
*type*, *proto*, *field*, *method*, *call site* and *method handle* spaces, numbered 1 to 7 in that
order, have as many indexes as their tables have entries, the last two as many as their sections'
counts, and index `i` of space `s` is the target `s * 2^40 + i`.

For every format the relocated places, which are offsets, are then sorted, and repeated ones
dropped.

### Reference fields

A *field* is 4 or 8 bytes of old (2 for the 2-byte instructions below, the low half of a 4-byte word) whose value
is `sign * (target - anchor)` modulo 2^64. A 4-byte
value is sign-extended to 64 bits in pc-relative and `ehhdr` fields, and zero-extended in the
others. A pc-relative field's anchor is counted from its own address: its offset mapped back to an
address, without which the field is not found (an instruction's fields, below, are the exception).
An instruction's field whose predicted bytes depend on its own address (x86 `rel32` and `rip32`, ARM64 `b26`,
`b19`, `b14`, `adr` and `adrp`, every Thumb-2 field but `literal`, and every RISC-V field) is not found when its
offset maps back to an address other than the one the sweep gives it, which happens only where sections share file
bytes. A field is found only when it lies inside the file and its target is one of the targets; for a PE
code field, any address below SizeOfImage is. The rules find the fields in the order below, and
keep a field only when none of its bytes belongs to a field kept before it.

PE:

1. `abs64`: the 8 bytes at each relocated place, anchor minus ImageBase; in PE32 `abs32`, the 4
   bytes there.
2. `pdata`: the three 4-byte fields of each x86-64 function entry, anchor 0. For ARM64, the
   entry's first 4-byte field, and its second when that field's low 2 bits are 0.
3. `unwind`: the unwind information named by each function entry, sorted and once each, at an
   offset with 4 bytes inside the file: for x86-64 the address in its third field with bit 0
   cleared, for ARM64 the address in its second field when its low 2 bits are 0. An x86-64 one's
   flags are its first byte shifted right by 3, its code count is its third byte, and its fields
   start 4 bytes plus 2 bytes per code, the count rounded up to even, after it: three 4-byte fields
   when the flags have 4, otherwise two when they have 1 or 2. An ARM64 one (`.xdata`) starts with a
   4-byte header `h`; its epilog count is bits 22 to 26 of `h` and its code words bits 27 to 31,
   unless both are 0, when 4 more header bytes `e`, which must lie inside the file, give them in
   bits 0 to 15 and 16 to 23. When bit 20 of `h` is set, two 4-byte fields follow, after the header, one
   4-byte word per epilog unless bit 21 of `h` is set, and 4 bytes per code word. Anchor 0.

4. In a file with .NET metadata, `index`, `coded` and `rva` fields of 4-byte words inside the file,
   whose own bytes are those of their numbers: the CLI header's 4-byte addresses at 8, 24, 32, 48
   and 64 (`rva`, anchor 0, when they are targets) and its entry point token at 20; then each
   table's rows in order, each column in order: an `rva` (4 bytes, anchor 0); a `#Strings` or
   `#Blob` offset; an index of a table, as the token of its row; and a coded index, whose tag must
   name a table of its family, as its row's token (`coded`). An offset, index or row of 0 is not a
   field, and none is one unless it is a target. Then the method bodies: the offsets the MethodDef
   rows' addresses map to, other than 0, sorted, each a tiny body (first byte `b` with `b & 3` 2:
   that byte and `b >> 2` bytes of IL) or a fat one (first 2 bytes `f` with `f & 3` 3 and
   `f >> 12` 3, 12 bytes inside the file: a header with the IL's size at 4 and a token at 8, then
   the IL, then, when `f` has 8, sections from each multiple of 4 after the IL or the section before,
   each a kind byte and a size of 1 byte, or 3 when the kind has 0x40, counted as at least 4, read
   while the section before has 0x80); a body that does not lie inside the file or starts inside the one kept
   before it is left out. A body's fields: a fat body's token; the token operand of each IL
   instruction, read from the IL's start while operands fit in it, as ECMA-335 partition III
   gives one- and two-byte (`FE`) opcodes their operands, in `src/exe/cil.hpp` as of v1.0.0, until an opcode it
   does not give, which also ends the body's fields, its sections included (an operand that does not fit ends only
   the IL); and in each section of a fat body whose kind has bit 0, each exception clause
   (24 bytes when the kind has 0x40, else 12) whose flags (its first 4 bytes, or 2) are 0, its
   class token in its last 4 bytes.
ELF:

1. `ehframe`: the records of `.eh_frame`, read while 8 bytes remain: a 4-byte length, where 0,
   `FFFFFFFF` or a record past the section ends the walk, and a 4-byte id; the record is the
   length's 4 bytes and `length` bytes after them. The id is read even when `length` is under 4;
   nothing else past the record is read for it. A CIE (id 0) is read after its id and a version
   byte, which is not checked: an augmentation string up to a 0 byte, two LEB128 numbers (each ends
   at its first byte below 0x80) and one byte. When the string starts with `z`, a LEB128 length
   follows, then one item for each of the string's letters after `z`, in order: `R` and `L` are one
   byte each, the FDE and the LSDA pointer encodings; `P` is an encoding byte, then 4 bytes when its
   low 4 bits are 3 or 0xB, or 0 in ELF32, and 8 otherwise; any other letter, or the end of the record, ends the
   reading. A CIE without `R` has FDE encoding 0, and one without `L` no LSDA encoding. An FDE is a
   record whose id is not 0 and at most the distance from the start of the section to the id; other
   records are passed over. An FDE's id is its CIE pointer, a negated pc-relative field whose anchor
   is its own address. When a CIE starts `id` bytes before the FDE's id and has FDE encoding 0x1B,
   and the FDE's length is at least 12: `pc_begin`, the 4 bytes after the id (pc-relative, anchor
   its own address); and when the CIE's string starts with `z` and the 4 bytes after the LEB128
   augmentation length that follows `pc_begin` and `pc_range` lie inside the record and are not 0,
   the LSDA pointer there: pc-relative for LSDA encoding 0x1B, anchor 0 for 0x03.
2. `abs64`: the 8 bytes at each relocated place, anchor 0; in ELF32 `abs32`, the 4 bytes there.
3. `symbol`: in the last `SHT_DYNSYM` (11) section with entries of 24 bytes (16 in ELF32) and a size
   of more than 0, then in the last such `SHT_SYMTAB` (2) one, each entry's value (8 bytes at 8; 4 at 4 in ELF32) when its
   section index (2 bytes at 6; at 14) is from 1 to 0xFEFF and its type (the low 4 bits of byte 4;
   of byte 12) is not 6, anchor 0.
4. `rela`: `r_offset` and `r_addend` of every entry of the relocation tables (`r_offset` only in
   ELF32), anchor 0.
5. `ehhdr`: when `.eh_frame_hdr` has at least 12 bytes, version 1 and the encodings 0x1B, 0x03 and
   0x3B: `eh_frame_ptr` (pc-relative, anchor its own address), then both 4-byte fields of each table
   entry, as many as its count and the section hold, signed, anchor the address that the offset of
   `.eh_frame_hdr` maps back to (no table fields when it maps back to none).
6. `prel31`, in an ARM file: for each 8-byte entry of `.ARM.exidx`, its first word, and its second
   when that is neither 1 nor has bit 31 set: a pc-relative field (anchor its own address) of
   which only the low 31 bits hold the value, sign-extended from bit 30.

Mach-O:

1. `abs64`: the 8 bytes at each relocated place, anchor 0.
2. `chained`: the 8 bytes at each chained place, in the order of the chains, of which only the low
   bits hold the value: 36 for formats 2 and 6, and for the ARM64e formats 32 when bit 63 is set
   and 43 otherwise. The anchor is 0 for format 2 and for format 1 when bit 63 is clear, and the
   header address otherwise.
3. `symbol`: the 8-byte value (at 8) of each symbol table entry whose section number (byte 5) is not
   0, anchor 0.
4. `unwind`: when `__unwind_info` has at least 28 bytes and starts with version 1, its 4-byte fields
   anchored at the header address, each where 4 bytes lie inside it (offsets inside it count from
   its start): the `personalityArrayCount` (at 16) fields from `personalityArraySectionOffset` (at
   12); the index, `indexCount` (at 24) 12-byte entries from `indexSectionOffset` (at 20), as many
   of them as lie inside it, each giving its function offset (its first 4 bytes) as a field; for
   each entry but the last with a second-level page offset (its next 4 bytes) other than 0 whose
   8-byte page header lies inside: a page of kind 2 (its first 4 bytes) has, from the page plus 2
   bytes at 4, as many 8-byte entries as 2 bytes at 6 say, whose first 4 bytes are fields; a page of
   kind 3 has as many 4-byte entries there, each a field `unwind24` whose low 24 bits hold the value,
   anchored at the header address plus the index entry's function offset; the second-level entries
   read in all, in index order, are at most a quarter of `__unwind_info`'s size; then the LSDA index, the
   8-byte entries from the first index entry's LSDA offset (its last 4 bytes) up to the last one's,
   each two fields.
5. `ehframe`, from `__eh_frame`, as ELF rule 1.

WebAssembly, whose fields are numbers of `n` bytes, at most 8, at an offset `o`: unsigned (`leb`)
or signed (`sleb`), as the instruction or entry has them. A field's value, below 2^40, plus its space's base,
0 for an address and as above for an index, must be a target, and the 4 bytes from `o`, or 8 when
`n` is more than 4, must lie inside the file; its own bytes, the ones a field kept after it may not
share, are the `n` bytes of the number. The sections are read in the order below; the reading of
one stops where a number, a byte or a count of bytes it needs does not lie inside it, but a function body of the
code section and a subsection of the `name` section are each read within their own size, a failure ending only
that body or subsection.

1. The type index (u) of each import of kind 0, as the parsing above reads them.
2. Each type index (u) of the function section, as many as its count.
3. Each global of the global section (a value type, a byte and an expression): the fields of its
   expression.
4. Each export (a name, a kind byte and a u index): the index, of a function for kind 0 and of a
   global for kind 3.
5. The function index (u) of the start section.
6. Each element segment: a u flag above 7 ends the reading; flags 2 and 6 have a u table index;
   flags 0, 2, 4 and 6 an offset expression, whose fields are read; flags 1, 2 and 3 a byte and 5,
   6 and 7 a value type; then a u count and as many function indexes (u, flags 0 to 3) or
   expressions (flags 4 to 7), whose fields are read.
7. Each function body of the code section, a u byte count and as many bytes: a u count of
   groups of locals, each a u count and a value type, then instructions to the body's end.
8. Each data segment's offset expression, whose fields are read. Then in each placed segment, the
   4 bytes of its data at each address that is a multiple of 4 and whose 4 bytes are in the
   segment: a `data32` field, anchor 0, when their value is an address.
9. The name section's subsections, each an id byte, a u size and as many bytes: for ids 1, 4 and
   7, a u count of entries, each an index (u) of the function, type or global space and a name;
   for ids 2 and 3, a u count of entries, each a function index (u), then a u count of pairs of a
   u index and a name.

Instructions are read as `src/exe/wasm.hpp` as of v1.0.0 reads them, from the WebAssembly specification with the
threads, exception handling, tail call, typed function reference, garbage collection, SIMD and
relaxed SIMD extensions: an expression up to and with its first `0B`, a body to its end, either
one stopping at a byte that does not begin an instruction it knows or whose immediates do not end
in time. The fields among their immediates: the function index (u) of `call` (10),
`return_call` (12) and `ref.func` (D2); the type index (u) of `call_indirect` (11),
`return_call_indirect` (13), `call_ref` (14) and `return_call_ref` (15), and (s) of a block type
that is not a value type; the global index (u) of `global.get` (23) and `global.set` (24); and
addresses: the value (s) of `i32.const` (41) and `i64.const` (42), and the offset (u) of a memory
access.

DEX, whose fields are numbers of a space at an offset `o`: an `index` of `b` bytes, from 1 to 4,
little-endian, or a uleb128 number (`leb`) of `n` bytes, at most 4; some ulebs hold their value
plus 1 (uleb128p1), and are not fields when they hold 0. A field's value (less 1 for uleb128p1) plus
its space's base must be a target, and not 0 for the offset space, and the 4 bytes from `o` must lie
inside the file; its own bytes are its `b` or `n` bytes. A `lebdelta` field is a uleb that holds the
distance of its index from the index of the entry before it in its list: that index is its anchor,
and its target the anchor plus its value. Ulebs and slebs here have at most 5 bytes. In order:

1. The header's offsets at 0x34 and at 0x3C to 0x6C in steps of 8 (4 bytes each).
2. The offset (at 8) of each map item.
3. Each string id (an offset).
4. Each type id (a string).
5. Each proto id: its shorty (a string, at 0), return type (a type, at 4) and parameters (an
   offset, at 8).
6. Each field id: its class (a type, 2 bytes at 0), type (a type, 2 bytes at 2) and name (a string,
   at 4).
7. Each method id: its class (a type, 2 bytes at 0), proto (a proto, 2 bytes at 2) and name (a
   string, at 4).
8. Each class definition: its class (a type, at 0), superclass (a type, at 8), interfaces (an
   offset, at 12), source file (a string, at 16), annotations (an offset, at 20), class data (an
   offset, at 24) and static values (an offset, at 28).
9. Each call site id with 4 bytes inside the file (an offset), then each method handle with 8
   bytes inside it: the 2 bytes at 4, a field when the 2 bytes at 0 are below 4, else a method.
10. The type lists, annotation set ref lists and annotation sets: from their section's offset, as
    many lists as its count, each a 4-byte count and as many entries (2-byte types, or 4-byte
    offsets), the next list starting at the next multiple of 4; a list whose count or entries do
    not lie inside the file ends its section.
11. The annotations directories: from the section's offset, as many as its count, each with 16
    bytes inside the file, the next one following its entries: a class annotations offset (at 0),
    then 8-byte entries, as many as the counts at 4, 8 and 12 give, each an index (a field for the
    first count, a method for the others) and an offset; entries that do not lie inside the file
    end the section.
12. The class data: from the section's offset, as many items as its count, one after another: four
    ulebs counting static fields, instance fields, direct methods and virtual methods, then the
    four lists, each entry a uleb index (a field in the first two lists, a method in the others;
    the first entry of a list `leb`, the others `lebdelta`), a uleb of flags and, for methods, a uleb
    offset of code. A uleb that does not end inside the file ends the reading.
13. The debug info: from the section's offset, as many items as its count, one after another: a
    uleb, a uleb count of uleb128p1 strings, then opcodes up to one of 0: 1, 5 and 6 are followed
    by a uleb; 2 by an sleb; 3 by a uleb, a uleb128p1 string and a uleb128p1 type; 4 by these and a
    uleb128p1 string; 9 by a uleb128p1 string; any other by nothing.
14. The annotations, from their section's offset, as many as its count, each a byte and an
    encoded annotation; then the encoded arrays, likewise. An encoded annotation is a uleb type,
    a uleb count and as many pairs of a uleb string and an encoded value; an encoded array is a
    uleb count and as many encoded values. An encoded value is a byte whose low 5 bits give its
    kind and whose top 3 bits plus 1 give `b`: kinds 0x15 (a proto), 0x16 (a method handle), 0x17
    (a string), 0x18 (a type), 0x19 and 0x1B (a field) and 0x1A (a method) are followed by an index
    of `b` bytes, a field when `b` is at most 4; kinds 0, 2, 3, 4, 6, 0x10 and 0x11 by `b` bytes;
    0x1C by an encoded array; 0x1D by an encoded annotation; 0x1E and 0x1F by nothing. Any other
    kind, bytes past the file, or values nested more than 32 deep end the reading.
15. The code items: from the section's offset, as many as its count, each starting at a multiple
    of 4 after the one before: a 16-byte header inside the file, its code units (as many as the 4
    bytes at 12 give) from 16, and, when the try count (2 bytes at 6) is not 0, that many 8-byte
    tries from the next multiple of 4, then a uleb count of handler lists, each an sleb `c`, `|c|`
    pairs of a uleb type and a uleb address, and a uleb address when `c` is at most 0. An item whose
    handlers do not read or that does not lie inside the file ends the list. Each item's fields: the
    offset of its debug info (at 8); the indexes of its instructions; and the type of each handler
    pair. Its instructions are read from its first code unit while they fit in its code units: a
    unit 0x0100 or 0x0200 followed by a unit `s` starts a payload of `4 + 2s` or `2 + 4s` units, and
    a unit 0x0300 followed by a unit `w` and 4 bytes `s` one of `4 + (s * w + 1) / 2` units, the
    reading ending at a payload whose first 4 units do not fit; any other unit's low byte is an
    opcode whose length in units Dalvik's instruction formats give, as `src/exe/dex.hpp` as of v1.0.0 lists them. An instruction's index is 2 bytes at its second unit (4 bytes for
    0x1B): a string for 0x1A and 0x1B; a type for 0x1C, 0x1F, 0x20, 0x22 to 0x25; a field for 0x52
    to 0x6D; a method for 0x6E to 0x72, 0x74 to 0x78, 0xFA and 0xFB; a call site for 0xFC and 0xFD;
    a method handle for 0xFE; a proto for 0xFF; and 0xFA and 0xFB also have a proto at their fourth
    unit.

All formats but WebAssembly and DEX, and PE files with .NET metadata without native code:

7. x86-64: `rel32`, `rip32` and `abs32`: each code section with bytes in the file is swept from its
   start. At each offset one instruction is decoded from at most 15 bytes, which stop at the
   section's end and at the next function start. The function starts are the address in the first
   field of every PE function entry and the address each `pc_begin` read above names, whether or
   not those fields are kept, each mapped to an offset; an address that maps to none is not a
   start. Bytes that are not an instruction move the sweep on by one. An instruction's address is
   the swept section's address plus the instruction's distance from the section's start. Its rel32
   or RIP-relative disp32 is a pc-relative field whose anchor is the end of the instruction. In a
   file with fixed addresses, a 4-byte immediate and a disp32 that is not RIP-relative are fields
   with anchor 0.
7. x86: `rel32` and `abs32`, as x86-64 but with the decoder in 32-bit mode: there is no REX prefix
   and no RIP-relative operand (ModRM mod 0 with r/m 5 is a disp32 that is not RIP-relative), the
   67 prefix selects 16-bit addressing, a moffs has 4 bytes, and with the 66 prefix a near branch
   has a 2-byte displacement, which is not a field. In a file without fixed addresses whose GOT
   address `G` is not 0, also `gotoff` and `gotpc`: a disp32 that is not RIP-relative, when its
   value, signed, plus `G` is a target, is a field anchored at `G`; and the 4-byte immediate of an
   instruction whose first byte is 81 and whose next byte has its top 5 bits 11000 (ADD to a
   register), when its value, signed, plus the instruction's address `a`, or else plus `a - 1`, is
   `G`, is a field whose target is `G`, whether or not `G` is a target, anchored at that address.
7. ARM64: each code section is read as 4-byte words `w` from its start, as many as fit in it; a
   word's address is the section's address plus its distance from the section's start. Fields are
   whole words, kept only when the address they name, for a word at address `a`, is one of the
   targets (for PE, below SizeOfImage):
   - `b26` (B and BL, `w & 7C000000` is `14000000`): `a + 4 * sext(w & 3FFFFFF, 26)`.
   - `b19` (B.cond, `w & FF000010` is `54000000`; CBZ and CBNZ, `w & 7E000000` is `34000000`;
     literal loads, `w & 3B000000` is `18000000`): `a + 4 * sext(bits 5 to 23, 19)`.
   - `b14` (TBZ and TBNZ, `w & 7E000000` is `36000000`): `a + 4 * sext(bits 5 to 18, 14)`.
   - `adr` (`w & 9F000000` is `10000000`): `a + sext(imm, 21)`, where `imm` is bits 5 to 23 of `w`
     shifted left by 2 plus bits 29 and 30.
   - `adrp`, `add12` and `ldst12`: an ADRP (`w & 9F000000` is `90000000`) with `Rd` (bits 0 to 4)
     other than 31 makes register `Rd` hold the page `(a & ~FFF) + 4096 * sext(imm, 21)`. An ADD
     (immediate) of 64 bits without shift (`w & FFC00000` is `91000000`) or a load or store of a
     register with an unsigned offset (`w & 3B000000` is `39000000`) whose base register `Rn`
     (bits 5 to 9) holds a page from an ADRP at most 64 words before it names the page plus its
     offset: bits 10 to 21 of `w`, for a load or store shifted left by its scale (bits 30 and 31 of
     `w`, or 4 when bit 26 is set, bits 30 and 31 are 0 and bit 23 is set), when the offset is below
     4096. When that address is a target, the word is an `add12` or `ldst12` field, and the ADRP an
     `adrp` field for the first word that names a target through it. Each word of the sweep then changes what the registers
     hold, in order: a B or BL empties them all; an ADRP sets `Rd` as above; an ADD (immediate) of
     the form above empties `Rd`, after it is read as above; a load or store of the form above
     empties `Rt` (bits 0 to 4) when bit 26 is clear and bits 22 and 23 are not both 0; a literal
     load empties `Rt` when bit 26 is clear; B.cond, CBZ, CBNZ, TBZ and TBNZ change nothing; any
     other word, `adr` included, empties register `w & 1F`. Each code section's sweep starts with no
     register holding a page.
7. ARM: `t24`, `blx`, `t20`, `t11`, `t8`, `tcb`, `tldr`, `tadr` and `literal`: each code section with bytes in the file is read in
   blocks of 16 KiB from its start (the last one shorter), each block from its own start and
   finding fields only inside itself. A 2-byte halfword `h` at an offset is an instruction of 4
   bytes, `w` = `h` plus the next halfword times 65536, when its top 5 bits are 11101, 11110 or
   11111 and the 4 bytes lie in the block (otherwise the block's sweep ends), and of 2 bytes
   otherwise; the sweep moves past it. An instruction's address `a` is the section's address plus
   its distance from the section's start. Fields, kept only when the address they name is a target:
   instructions of 4 bytes, and instructions of 2 bytes `h` whose 4 bytes from their offset lie in
   the block, each the low 2 bytes of that 4-byte word, whose other 2 bytes are not its own:
   - `t24` (BL and B.W, `w & F800` is `F000` and `w & 90000000` is `90000000`) and `blx` (BLX,
     `w & F800` is `F000` and `w & D0010000` is `C0000000`): `S:I1:I2:imm10:imm11:0` sign-extended
     from 25 bits, where `S` is bit 10 of `w`, `imm10` bits 0 to 9, `imm11` bits 16 to 26, and `I1`
     and `I2` are bits 29 and 27 each exclusive-ored with `S` and inverted; added to `a + 4`, or for
     `blx` to `a + 4` with its low 2 bits cleared.
   - `t20` (B<c>.W, `w & F800` is `F000`, `w & D0000000` is `80000000` and bits 7 to 9 are not all
     set): `S:J2:J1:imm6:imm11:0` sign-extended from 21 bits, `J1` and `J2` being bits 29 and 27 and
     `imm6` bits 0 to 5, added to `a + 4`.
   - `literal`: an LDR (literal) of 2 bytes (`h & F800` is `4800`) loads register `h >> 8 & 7`
     from `(a + 4) & ~3` plus 4 times its low 8 bits, and one of 4 bytes (`w & FF7F` is `F85F`)
     register `w >> 28` from `(a + 4) & ~3` plus or minus (as bit 7 is set or clear) bits 16 to 27;
     an ADD of the PC of 2 bytes (`h & FF78` is `4478`) to register `(h & 7) | (h >> 4 & 8)` that
     such a load last loaded at most 64 bytes before it makes the loaded 4 bytes, when they lie in
     the block, a field whose value, signed, is the target minus the anchor, `a + 4` of the ADD; the
     ADD then clears the register. Each block's sweep starts with no register loaded.
   - Of 2 bytes, `t11` (B, `h & F800` is `E000`): `a + 4` plus bits 0 to 10 of `h` times 2,
     sign-extended from 12 bits; `t8` (B<c>, `h & F000` is `D000` and bits 9 to 11 not all set):
     `a + 4` plus bits 0 to 7 times 2, sign-extended from 9 bits; `tcb` (CBZ and CBNZ, `h & F500`
     is `B100`): `a + 4` plus bits 3 to 7 times 2 plus bit 9 times 64; `tldr` (LDR (literal),
     `h & F800` is `4800`) and `tadr` (ADR, `h & F800` is `A000`): `(a + 4) & ~3` plus bits 0 to 7
     times 4. An LDR (literal) of 2 bytes is both a `tldr` field and the load of a `literal` above.
7. RISC-V: `jal`, `bcc`, `auipc`, `lo12i`, `lo12s`, `cj` and `cb`: each code section with bytes in the file is
   read in blocks of 16 KiB from its start, each from its own start and finding fields only inside
   itself. A 2-byte parcel `p` whose low 2 bits are 3 starts an instruction of 4 bytes `w`, which
   must lie in the block (otherwise the block's sweep ends); any other is a compressed instruction
   of 2 bytes. Fields are whole 4-byte instructions, and compressed ones whose 4 bytes from their
   offset lie in the block, each the low 2 bytes of that 4-byte word as in an ARM file, kept only
   when the address they name, for an instruction at address `a`, is a target:
   - `jal` (`w & 7F` is `6F`): `a` plus the J-type immediate.
   - `bcc` (`w & 7F` is `63`, bits 12 to 14 not 2 or 3): `a` plus the B-type immediate.
   - `cj` (C.J, `p & E003` is `A001`): `a` plus the CJ-format offset, bits 12, 11, 10 and 9, 8, 7,
     6, 5 to 3 and 2 of `p` being bits 11, 4, 9 and 8, 10, 6, 7, 3 to 1 and 5 of it, sign-extended
     from 12 bits; `cb` (C.BEQZ and C.BNEZ, `p & C003` is `C001`): `a` plus the CB-format offset,
     bits 12, 11 and 10, 6 and 5, 4 and 3, and 2 of `p` being bits 8, 4 and 3, 7 and 6, 2 and 1, and
     5 of it, sign-extended from 9 bits.
   - `auipc`, `lo12i` and `lo12s`: an AUIPC (`w & 7F` is `17`) with `rd` (bits 7 to 11) other than
     0 makes `rd` hold `a + sext(w & FFFFF000, 32)`. An ADDI or JALR (`w & 707F` is `13` or `67`),
     an integer load (`w & 7F` is `3`) or a floating-point load with bits 12 to 14 from 1 to 4 (`w &
     7F` is `7`) is `lo12i`, its offset the I-type immediate; an integer store (`w & 7F` is `23`) or
     a floating-point store with bits 12 to 14 from 1 to 4 (`w & 7F` is `27`) is `lo12s`, its offset
     the S-type immediate. When its base register `rs1` (bits 15 to 19) holds an address from an
     AUIPC at most 256 bytes before it, it names that address plus its offset, and is a field when
     that is a target, and so is the AUIPC, for the first instruction that names a target through
     it. Each instruction then changes what the registers hold: JAL, JALR, C.J (`p & E003` is
     `A001`), and C.JR, C.JALR and C.EBREAK (`p & E07F` is `8002`) empty them all, after a `lo12i` JALR is
     read; an AUIPC sets `rd`; a store, a branch, and a `lo12i` instruction before it is read change
     nothing more, and a `lo12i` instruction then empties its `rd`; any other instruction of 4 bytes
     empties its `rd`; a compressed one empties `8 + (p >> 2 & 7)` in quadrant 0 (`p & 3` is 0),
     `8 + (p >> 7 & 7)` when `p & E003` is `8001`, and `p >> 7 & 1F` otherwise. Each block's sweep
     starts with no register holding an address.
8. `data64`, in a file with fixed addresses: each pointer's bytes (`data32` in ELF32) that start at
   an offset that is a multiple of the pointer's size and lie inside an allocated section that is not code and whose name does not
   start with `.eh_frame` or `.rela`, anchor 0.

The x86 instruction decoder is weld's own, in `src/exe/x86_decode.hpp` and `x86_decode.cpp` as of v1.0.0, with a table of one-byte
opcodes for each mode. Its tables are part of these rules: which bytes form an instruction, its
length, and where its rel32, RIP-relative disp32, 4-byte immediate and other disp32 lie.

### Predicted bytes

`project(a)` is `a` plus the shift of the last block that starts at or before `a`, or of the first
block when all of them start after `a`; with no blocks it is `a`. A kept field's predicted value is
`sign * (project(target) - anchor')`, where `anchor'` is `project` of the address the anchor is
counted from plus the same offset as before. For a pc-relative field that address is its offset
mapped back to an address, an instruction's fields included, and a pc-relative field whose offset
maps back to none keeps its bytes; for `ehhdr` it is the address of `.eh_frame_hdr` above; anchors
of 0, of minus ImageBase and of a Mach-O file's header address stay as they are. A 4-byte field takes the low 4 bytes of its predicted
value when the value fits: from -2^31 to 2^31 - 1 for pc-relative and `ehhdr` fields, up to
2^32 - 1 for the others; otherwise it keeps its bytes. A field whose value lies in its low bits
takes the predicted value there when it is from 0 to 2^bits - 1, its other bits staying as they
are, and otherwise keeps its bytes; the anchor of an `unwind24` field is `project` of its function.

A WebAssembly or DEX `leb` or `sleb` field takes `project(target)` less its space's base (plus 1
for uleb128p1) as a number of its own `n` bytes, every byte but the last with bit 7 set, when it
fits them: below `2^(7n)` for `leb`, from `-2^(7n - 1)` to `2^(7n - 1) - 1` for `sleb`; a `lebdelta`
field takes `project(target) - project(anchor)` that way; an `index` field takes `project(target)`
less its space's base, or for an index of a .NET table less the base of that table's tokens, in its own `b` bytes when
it is below `2^(8b)`; a `coded` field takes its
row, `project(target)` less the base of its table's tokens, when that is from 1 to `2^24 - 1`,
shifted left by its family's tag bits with its tag in them, when that fits its own bytes. Otherwise
a field keeps its bytes.

An ARM `prel31` field takes its predicted value, a signed difference, in its low 31 bits when it
is from -2^30 to 2^30 - 1, bit 31 staying as it is; a `literal` field's anchor is `project(a + 4)`,
where `a` is the ADD's address, its value signed. An x86 `gotoff` or `gotpc` field's anchor is `project` of its
anchor, its value signed.

An ARM64 field's predicted bytes are its word with the immediate recoded, where `T` is
`project(target)` and `A` is `project` of the word's address (its offset mapped back to an address;
a field whose offset maps back to none keeps its bytes, but for `add12` and `ldst12`, which do not depend on it): for `b26`, `b19` and `b14`, `(T - A) / 4`
in the field's bits, when `T - A` is a multiple of 4 and the quotient fits them signed; for `adr`,
`T - A` in its 21 bits; for `adrp`, `((T & ~FFF) - (A & ~FFF)) / 4096` in its 21 bits; for
`add12`, `T & FFF` in bits 10 to 21; for `ldst12`, `(T & FFF)` shifted right by the scale in bits 10
to 21, when the bits shifted out are 0. A value that does not fit keeps the field's bytes.

A Thumb-2 field's predicted bytes recode its offset `T - B`, where `B` is `A + 4`, for `blx` with
its low 2 bits cleared: in 25 bits for `t24` and `blx` (`J1` and `J2` from `I1`, `I2` and `S` as
above, H, bit 16, 0 for `blx`), in 21 bits for `t20`, when it is a multiple of 2 (4 for `blx`) and
fits them signed; for a field of 2 bytes, only its own 2 bytes change: `T - B` in its offset bits for
`t11`, `t8` and `tcb`, when it is a multiple of 2 and fits 12 or 9 bits signed, or for `tcb` is from 0
to 126, and for `tldr` and `tadr` `T - ((A + 4) & ~3)` when it is a multiple of 4 from 0 to 1020. A
RISC-V field's predicted bytes recode `T - A` in its J-type or B-type immediate for `jal` and `bcc`,
and in the offset bits of its own 2 bytes for `cj` and `cb`, when it is a multiple of 2 and fits 21,
13, 12 or 9 bits signed; for `auipc`, `lo12i`
and `lo12s`, `A` is `project` of the AUIPC's address, the field's own address less twice its
pair distance for a low instruction, and `D = T - A`: an AUIPC takes `(D + 800) & FFFFF000` in its
upper 20 bits when `D + 800` fits 32 bits signed, and a low instruction `D & FFF` as its immediate.

old' is old with every kept field's
predicted bytes and, in a PE file, the rebuilt base relocation table below; `overlay_fields` counts
the fields and the table's words whose bytes change.

### The base relocation table

In a PE file whose base relocation directory is used, the rules rebuild that directory. Each
relocated place maps back to an address `a`, and the values `project(a)` modulo 2^32 are
sorted, repeated ones kept. Values in a row with the same page, the value with its low 12 bits
cleared, form a block: the page (4 bytes), the block's size in bytes (4 bytes, 8 plus 2 per
entry), a 2-byte entry `A000` (`3000` in PE32) plus the low 12 bits for each value, and a 2-byte entry of 0 when
there is an odd number of them. The blocks follow each other from the directory's first byte. A
4-byte word that starts a multiple of 4 bytes after the directory's first byte takes the blocks'
bytes when it lies inside the directory and the blocks, and none of its bytes belongs to a kept
field.

### Table entries

`table_entries` counts what the rules hold while they read old: 5 units per section header, 2 per
program header (2 for a PE file's target range, even when it is empty), 1 per possible relocated
place, whether it maps or not (every `DIR64` entry of a PE file, `HIGHLOW` in PE32; every place an ELF `SHT_RELR`
entry relocates and every RELATIVE entry), 1 per PE function entry, x86-64 or ARM64, and 1 more per
entry of an x86-64 file, unless it has .NET metadata and no native code, whose instruction sweep holds each entry's
start, and for ELF 2 per
CIE, 1 per FDE, and, in an x86 or x86-64 file only, 1 per `pc_begin` read above whose own offset maps
back to an address, for the sweep, counted before repeated starts and starts that map to no offset
are dropped. A PE file whose base
relocation directory is used adds 1 per relocated place after repeated ones are dropped, for the
rebuilt table. A Mach-O file counts 5 per section header, 4 per segment, 1 per rebase of type 1 and 2
per chained place, and for `__eh_frame` as ELF does. A WebAssembly module counts 2 per function
body of the code section and 3 per placed data segment of at least one byte, and a DEX file 2 per
code item. A PE file with .NET metadata adds 2 per table with rows and 6 more for its heaps and
`#US` tokens, 1 per MethodDef row whose address is not 0 and maps to an offset, and 2 per method
body kept.
