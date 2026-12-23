# C++ API

```cmake
find_package(weld CONFIG REQUIRED)
target_link_libraries(app PRIVATE weld::weld)    # #include <weld/weld.hpp>
target_link_libraries(app PRIVATE weld::module)  # import weld;
```

`<weld/weld.hpp>` includes every public header: `error.hpp`, `io.hpp`, `patch.hpp`, `file.hpp`, `tree.hpp` and
`version.hpp`. The `weld` module exports the same names. Everything is in namespace `weld`; `weld::detail` is not part
of the interface. Every function is `noexcept`, and every one that can fail returns `std::expected<T, weld::Error>`
(see [Errors](errors.md)).

## In memory

| Function | Does |
|---|---|
| `diff(old, new, options = {})` | Returns the patch from `old` to `new` (spans of `const std::byte`) as a `std::vector<std::byte>`, after applying it and comparing the result |
| `diff(old, new, out, options = {})` | Writes the patch through `out`, a [sink](#callables), on the calling thread, in order |
| `apply(old, patch, options = {})` | Returns the new file as a `std::vector<std::byte>` |
| `apply(old_file, patch, out, options = {})` | Reads old through an [old source](#callables) and the patch through a [patch source](#callables), front to back, and writes the new file through `out` in order |
| `inspect(patch)` | Reads and checks the header: a `PatchInfo` |
| `verify(patch, options = {})` | Checks what does not need the old file: the header, the index, the frames, the map of an executable-aware patch, and each chunk's sections; reads the patch once within `options.memory_limit` and returns what `inspect` does |

`inspect` and `verify` take the patch as a span or as a patch source.

## Files

| Function | Does |
|---|---|
| `diff_file(old, new, patch, options = {}, file_options = {})` | Maps both inputs and writes the patch |
| `apply_file(old, patch, new, options = {}, file_options = {})` | Rebuilds the new file |
| `apply_in_place(file, patch, options = {}, in_place = {})` | Rebuilds the new file over the old one with a journal beside it (see [Update a file in place](../how-to/update-in-place.md)) |
| `inspect_file(patch)` | `inspect` for a patch file |
| `verify_file(patch, old = {}, options = {})` | `verify` for a patch file; given the old file it also rebuilds the new file without keeping it, which checks the old file's hash, each chunk's and the new file's |

Outputs are written under a temporary name in their folder and renamed into place on success, and deleted on
failure. An output that is one of the inputs is refused.

## Folders

| Function | Does |
|---|---|
| `diff_tree(old_tree, new_tree, patch, options = {}, tree_options = {})` | Writes a patch between two folders |
| `apply_tree(tree, patch, options = {}, tree_options = {})` | Updates the folder (see [Update a folder](../how-to/update-a-folder.md)) |
| `rollback_tree(tree, tree_options = {})` | Undoes an unfinished update, or a finished one kept with `backup` |
| `inspect_tree(patch)` | Reads and checks the header and manifest: a `TreeInfo` |
| `verify_tree(patch, old_tree = {}, options = {})` | Checks the patch; given the old folder, also rebuilds what the update would without writing it |

## Options

`DiffOptions`:

| Field | Default | Meaning |
|---|---|---|
| `profile` | `Profile::kBalanced` | `kFast` looks for copies at a sample of both files' positions and codes every file the general way; `kMax` codes executables as predicted until two patches in a row are no smaller, eight at most, with LZMA2 |
| `level` | 0: 19, 3 to 12 for `kFast`, 22 for `kMax` | 1 to 22 for every codec; LZMA2 maps it onto xz's presets 0 to 9 (extreme from 19), and LZ4 runs fast below 3 and high-compression from it |
| `window_log` | 0: 23 | zstd's window or LZMA2's dictionary, a power of two from 10 to 31 |
| `codec` | `Codec::kDefault`: LZMA2 for `kMax`, else zstd | `kZstd`, `kLzma2`, `kLz4` or `kRaw`; a frame the codec does not shrink is stored as it is |
| `threads` | 0: every core | The patch does not depend on it |
| `memory_budget` | 0: none | A target, not a ceiling; see [Memory](../explanation/memory.md) |
| `executable_aware` | true | See [Executables](../explanation/executables.md) |
| `transform_streams` | true | Balanced and max profiles; see [Compressed archives](../explanation/compressed-archives.md) |
| `stop`, `progress` | none | See [Cancel and show progress](../how-to/cancel-and-show-progress.md) |

`ApplyOptions`:

| Field | Default | Meaning |
|---|---|---|
| `memory_limit` | 0: three quarters of physical memory, at least 64 MiB | A patch that states more is refused before that memory is allocated |
| `verify_old` | true | Hash the old file as its bytes are read and check it at the end |
| `threads` | 0: every core | With more than one, `apply` on spans, and `apply_file` on Linux and Windows with `map_old`, rebuild the chunks of a patch that has several and rebuilds no compressed streams side by side as `memory_limit` allows; the new file is the same either way |
| `stop`, `progress` | none | |

The new file's hash, and each chunk's, are always checked. On error, what the output received is to be discarded; it
never receives more than the new file's size.

`FileOptions`:

| Field | Default | Meaning |
|---|---|---|
| `overwrite` | false | Replace an existing output instead of failing with `kExists` |
| `flush` | false | Flush the output to disk before renaming it into place; outside Windows the rename is flushed too |
| `map_old` | true | `apply_file` reads the old file through a memory mapping on Linux, and on Windows when it rebuilds chunks side by side or applies an executable-aware patch; other systems ignore it. The mapping's pages count as resident memory up to the old file's size. On Linux the first such call installs a process-wide `SIGBUS` handler, so that an old file truncated during apply is an error rather than a crash; it hands every other `SIGBUS` to the handler that was in place before, and a handler installed later replaces it |
| `resume` | false | See [Resume an interrupted apply](../how-to/resume-an-apply.md) |

`InPlaceOptions`: `scratch_limit` (bytes the journal may take, 0 for no limit), `flush` (flush the file and the
journal at each step) and `journal` (empty for the file's name with `.weld-journal` added).

`TreeOptions`: `backup` (keep what is replaced or removed until `rollback_tree` undoes the update or its folder is
deleted), `flush` (flush each step), `times` (`diff_tree` records modification times, which `apply_tree` sets) and
`overwrite` (`diff_tree` replaces an existing patch file).

Set option structs by member name: a 1.x release may add members.

## Results

`PatchInfo`: `version` (the wire version), `old_size`, `new_size`, `old_hash` and `new_hash` (BLAKE3, as `Hash`, a
`std::array<std::byte, 32>`), `hash_size` (32, or 16 for a patch under 4 KiB, whose hashes are zero past it), `chunks`,
`memory` (heap bytes that applying it front to back allocates), `executable_aware`, and for an executable-aware patch
`executable_format`, `instruction_set`, `executable_elements`, `map_blocks`, `changed_fields` and `executable_rules`,
and for a patch of an archive `compressed_streams`.

`TreeInfo`: of the new tree `files`, `folders` and `links`; of its files `kept`, `copied` and `rebuilt`; `removed`
(old entries removed or replaced), `read` (old files the inner patch reads) and `patch`, the inner patch's
`PatchInfo`.

## Callables

`apply` with callables takes:

- an **old source** (`weld::OldSource`): an object with `size()`, returning an unsigned integer, and
  `read(offset, span)`, returning exactly `bool`: fill the whole span from the offset, or return false;
- a **patch source** (`weld::PatchSource`): a callable taking a `std::span<std::byte>` and returning exactly
  `std::optional<std::size_t>`: the count of bytes read, 0 at the end, or no value on failure;
- a **sink** (`weld::Sink`): a callable taking a `std::span<const std::byte>` and returning exactly `bool`, false on
  failure.

The exact return types make a status code passed for one of them a compile error. They are borrowed for the call and
called on the calling thread, one at a time. One that throws counts as a failed read or write.

## Threads

Concurrent calls are safe when their outputs, files, folders and callables are distinct and input buffers are not
changed during the call. Progress callbacks run on weld's threads, never twice at once for one call and never after
it returns; an exception one throws is ignored.

## Version

`weld::version()` returns the library's version as text; `kVersionMajor`, `kVersionMinor`, `kVersionPatch`,
`kVersionNumber` (major * 10000 + minor * 100 + patch) and `kFormatVersion` (1) are constants of the headers.
