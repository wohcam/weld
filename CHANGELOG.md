# Changelog

## 1.0.0

- Frozen patch format v1, including executable prediction rules 1. Weld 1.0 reports
  `kUnsupported` for v0 patches. Apply an old patch with its original Weld build or run
  `weld diff` on the original inputs to regenerate it.
- Permanent reader fixtures for every part of the format: general pairs at two chunk sizes, with
  whole and compact hashes, every codec and an empty new file; an executable of each format and
  instruction set; executables inside another file; a zip archive coded inflated; and a tree patch.
  A writer check compares the single-file patches across compilers and thread counts.

- Executable-aware patches for x64 Windows PE32+ images and Linux ELF64 files. `diff` also codes
  new against old with old's reference fields rewritten by an address map that the patch carries:
  relative calls and jumps, RIP-relative operands, relocated pointers, the unwind and exception
  tables and, in a PE file, the base relocation table. It keeps the smaller patch, and does not try
  when the general patch is under 0.1% of new. weld carries its own x86-64 instruction length
  decoder and PE and ELF parsers.
- The format gains `flags` bit 0, the `exe` header group and the address map in a zstd frame of its
  own before the body. The rules that turn old into what an executable-aware patch's copies read
  are part of the format as `exe_rules` 1. An applier refuses a flag or `exe_rules` value it does
  not know as unsupported.
- `apply` of an executable-aware patch finds old's reference fields on up to 16 threads and
  rewrites them through an overlay rather than a copy of old. The memory figure counts the map, the
  overlay and old's headers and tables.
- That search takes less time, on Linux most: its threads spin for a while between its many short
  jobs instead of sleeping, it cuts tables, code and sorts into smaller pieces, and it sorts the
  overlay by radix. Patches and what apply writes are the same.
- `DiffOptions::executable_aware` and `diff --no-exe` turn the mode off. `PatchInfo` and
  `weld info` show old's format, the map's blocks and how many fields apply rewrites.
- Fuzz targets for the PE and ELF parsers and for executable-aware round trips.

- Map overlapping matches in packed old data from each match's own starting segment. This keeps patch generation
  independent of equal-key sort ordering across platforms and avoids unnecessary difference bytes.
- `diff` on old and new files of 1 MiB or less starts its search on one thread and adds the others only when block
  matching leaves more than 64 KiB unmatched, which cuts the fixed cost of diffing small files. The patch does not
  change.
- `apply_file` and `diff_file` check whether the output is one of the inputs only when the output already exists,
  and on Windows rename the finished output into place through its open handle rather than opening it again by
  name. Applying a 0.3 MB file in process takes about 0.1 ms less on Windows.

- On Windows, `apply` decompresses the patch body with a second build of zstd 1.5.7's decoder,
  compiled for BMI2 from the sources in `third_party/zstd`, on CPUs with BMI1, BMI2 and LZCNT
  (with MSVC, also AVX2 and FMA), chosen at run time. Other CPUs, and Linux, where the zstd
  library chooses its BMI2 code itself, use the zstd library as before.
- On Linux, `apply_file` reads the old file through a memory mapping, with a `SIGBUS` handler
  that turns a truncated old file into an error.
  `FileOptions::map_old = false` and `apply --no-map-old` read it without the mapping.
- `DiffOptions::memory_budget` and `--memory MIB`: `diff` runs fewer search threads and zstd
  workers to stay within a memory budget; the patch does not depend on it. Off by default.
- `diff` runs on every core by default (`DiffOptions::threads`, `--threads`); the patch does not
  depend on the thread count. It sets aside the runs both files share before building a suffix
  array by induced sorting, and searches with two-byte prefix ranges
  and word-wise comparisons. From 1 MiB of old file the suffix array's counting, sorting and
  induced scans of the bytes run on up to eight threads.
- `apply` reads the old file once: each chunk's copies are gathered through a window that moves
  forward through the old file and feeds the old file's hash on the way, and copies or literals of
  1 MiB or more go to the output straight from their buffers. The window and the output buffer are
  counted in the patch's memory figure. `apply` on spans, and the check `diff` makes of its own
  patch, read the old file in place instead.
- `apply` hashes the new file a buffer at a time as it goes out, rather than copy by copy and
  literal by literal.
- `apply_file`, and `apply` with an old-file reader, read a chunk's copies from the old file as
  they are applied instead of gathering them first, when that reads at most a quarter more of the
  old file: the buffer the copies are gathered in then stays untouched but for its first 64 KiB,
  and short copies are not copied through it.
- `apply_file`, and `apply` on spans, decompress the patch body on a second thread that works
  ahead of the copies when the patch is 128 KiB or more. The thread writes only into the buffers
  the memory figure already counts; the figure grows by 4 KiB for starting it. `apply` with
  callbacks still calls them all on the calling thread.
- `apply_file`, and `apply` on spans, write the new file and take its hash on a further thread
  when the new file is 2 MiB or more and the patch at least 1% of it, so that the writes overlap
  the decoding. The output buffer is split into four slots that the decoder fills while the thread
  writes the others, so the memory figure does not change.
- On Linux, `apply_file` and `apply` map their buffers of 2 MiB or more on their own and ask for
  transparent huge pages, which spares them most of the page faults of fresh memory. The buffers
  keep the sizes the memory figure counts; a huge page is resident whole once touched, so the
  resident size can come closer to the figure.
- `apply` on spans reserves its result before it writes it, up to the size of the old file and the
  patch, instead of growing it as it goes.
- On Linux the `weld` tool links libstdc++ and libgcc statically, which halves its start.
- The old and new files' hashes are BLAKE3 hashes built as a tree over 1 MiB leaves, so that diff
  works them out on all its threads. A patch under 4 KiB states the first 16 of their 32 bytes.
- The new file is cut into chunks of 2 MiB, or a 64th of the file when that is more, and the patch
  indexes them: each chunk's section lengths and, but in a patch under 4 KiB, a 16-byte hash of
  its bytes. Groups of chunks store each kind of section in a frame of its own, which makes patches
  about 1% smaller.
- `ApplyOptions::threads` and `weld apply --threads`: `apply` on spans and `apply_file` rebuild the
  chunks of a patch of several chunks side by side, from the patch read whole and the old and new
  files mapped, and check each chunk's hash. `apply` on a stream reads a group's frames, then
  rebuilds its chunks, as before.
- `DiffOptions::codec` and `weld diff --codec` compress a patch's frames with zstd, LZMA2 or LZ4,
  or store them as they are. The header's flags state the codecs its frames use, so the memory
  figure counts only their decoders.
- `weld::verify`, `verify_file` and `weld verify` check a patch without its old file: the header,
  the index, every frame and each chunk's sections. Given the old file, `verify_file` and
  `weld verify --old` also rebuild the new file without keeping it.
- `FileOptions::resume` and `weld apply --resume` keep an unfinished new file as
  `<new>.weld-partial`, and a later apply keeps those of its chunks that match their hashes.
- `diff` compresses in zstd jobs of 512 KiB, or a quarter of the window when that is larger, on up
  to eight workers, so compression no longer runs on one core for bodies under 4 MiB.
- `DiffOptions::profile` and `weld diff --fast` and `--max`. The fast profile finds copies through a
  hash index of the old file (an 8-byte key every 7 bytes) instead of a suffix array, tries the
  continuation of the last copy first, keeps a copy whose equal bytes outweigh its differences,
  codes executables the general way, compresses at level 3, and leaves stretches of the new file
  that look random and match nothing in the old file uncompressed and unsearched. It diffs the
  80 MB `node.exe` in about 0.3 s on four cores. The max profile codes executables against the old
  file as predicted until the map repeats, at level 22; `--max` also picks LZMA2. `level` 0, the new
  default, means the profile's level, so default patches do not change.
- `diff_file` with a memory budget drops the two files' pages from memory as it reads them, and
  keeps a diff whose files are larger than the budget within it: smaller chunks, no suffix search
  that would not fit, no executable candidates when old's copy would not fit.
- Executable-aware patches for more files: PE32+ ARM64 images, ELF64 ARM64 and RISC-V 64 files,
  64-bit Mach-O ARM64 and x86-64 files and the first ARM64 (else x86-64) slice of a Universal file,
  PE32 and ELF32 x86 files, and ELF32 ARM files, whose code is read as Thumb-2. ARM64 code gives
  its branches, ADR, and each ADRP with the ADD, load or store that takes its low 12 bits; Thumb-2
  code its 4-byte branches and the literal pools its ADDs of the PC use; RISC-V code its JAL,
  branches and AUIPC pairs; 32-bit x86 code its rel32 operands and, in position-independent ELF
  code, the operands the GOT's address is added to. Mach-O files give their rebased and chained
  pointers, symbols and `__unwind_info`, ARM files `.ARM.exidx`, and ELF files of every instruction
  set their symbol values, which makes default patches of unstripped x86-64 ELF files smaller.
  `exe_format` names a container and an instruction set together, and `PatchInfo::instruction_set`
  and `weld info` report the instruction set.
- Fuzz targets for Mach-O files and for ARM64, Thumb-2 and RISC-V code and its prediction.
- Executable-aware patches for WebAssembly modules, DEX files and .NET assemblies, whose references
  are indexes into tables and heaps as much as addresses. A WebAssembly module gives the function,
  type and global indexes and the memory addresses in its code, tables, data and names; a DEX file
  the indexes of its string, type, proto, field and method pools and its file offsets, in its
  tables, class data, annotations, debug info and code; a PE image with .NET metadata the tokens,
  heap offsets and RVAs in its metadata tables and the tokens in its IL, and an image of IL alone
  no longer has its IL read as x86 code. LEB128 numbers and short indexes keep their length, and the
  map moves each index space as well as the addresses. `PatchInfo` reports `kWasm` and `kDex`
  formats and the WebAssembly and Dalvik instruction sets. The header's count of changed fields may
  now reach the old file's size. Fuzz targets for each.
- Executable-aware patches for executables inside other files, such as the members of a tar, of a
  zip that stores them, or of any concatenation. `diff` finds the executables of each format it
  reads by their headers, pairs each of the new file with the one of the old file that the general
  patch copies the most bytes from, and codes each pair with an address map of its own. The format
  gains flags bit 5 and its list of executables; a patch of one executable does not change.
  `PatchInfo::executable_elements` and `weld info` report the count. A fuzz target for finding them.
- Patches of zip and gzip archives (APKs, JARs, NuGet packages, wheels, `.tar.gz`) that code the
  changed DEFLATE streams inflated against the old file with its streams inflated, and rebuild each
  stream bit for bit from a recipe: the level of zlib's deflate that made it and where the stream
  departs from it, nothing for a stream zlib made. weld uses its own DEFLATE decoder and
  re-encoder and rebuilds long streams in pieces side by side. Executables inside the
  streams get their own executable-aware coding. The format gains flags bit 6, the transform and the
  recipes' frame around an inner patch. `DiffOptions::transform_streams` and `diff --no-streams` turn
  it off, and `PatchInfo::compressed_streams` and `weld info` report the count. A fuzz target for the
  DEFLATE model and for round trips through gzip members.
- `apply_in_place` and `weld apply --in-place` rebuild a file over itself with a journal beside it
  instead of a second copy: nothing is written until the whole new file is checked, the chunks are
  written in an order that reads old bytes before they are overwritten, and an apply that stops goes
  on from the journal when called again. `InPlaceOptions::scratch_budget` (`--scratch-budget`)
  bounds the journal and `flush` (`--flush`) makes each step durable.
- Tree patches: `diff_tree`, `apply_tree`, `verify_tree`, `inspect_tree` and `rollback_tree`, and
  `weld tree-diff`, `tree-apply`, `tree-verify` and `rollback`, turn one folder into another: files
  kept at their place are only named, equal files copied, the rest rebuilt by one inner patch from
  the changed and removed files to the new ones, each side joined, with permissions or Windows
  attributes, links that stay inside the folder, the holes of sparse files and, when asked,
  modification times. The update is staged and checked in `.weld-update-<id>`, goes on after a
  crash, can be rolled back, and never follows links out of the folder. The format gains flags bit
  7 and the tree patch's manifest. A fuzz target for the manifest.
- Progress reports: `DiffOptions::progress` and `ApplyOptions::progress` receive `weld::Progress`
  with the phase (`kSearch`, `kEncode`, `kCheck`, `kRebuild`, `kWrite`, `kScan`, `kStage`,
  `kCommit`) and how far it has come. A stop request is now also seen while compressed streams are
  inflated and rebuilt, while trees are read and staged, and while an in-place apply checks its
  patch.
- A C interface, `weld/c.h`: every call, with caller-owned errors, options and results that carry
  their own size, progress callbacks that can stop a call and cancel objects for other threads.
  `weld::c` links it statically; `WELD_BUILD_SHARED` builds `weld::shared`, a shared library that
  exports the C functions alone, and `weld_set_allocator` sends all of its heap memory to the
  caller's allocator.
- Bindings over the shared library for Python, Rust, C#, Go, Java, Node.js and Swift, each with
  tests that `WELD_TEST_BINDINGS` runs through ctest.
- Builds for Linux on arm64 and RISC-V 64, Linux with musl, Android and WebAssembly, and CI jobs for
  them and for Windows on arm64, macOS and FreeBSD. A rename that must not replace goes through
  `renameat2` by its system call on Linux, `renameatx_np` on Apple systems and a check elsewhere.
- `weld::diff`, `weld::apply` and `weld::inspect` for spans and for streams, with
  `std::expected` errors, a memory limit, old-file verification and cancellation.
- `weld::diff_file`, `weld::apply_file` and `weld::inspect_file`, which write through a temporary
  file and refuse to replace an existing output unless asked.
- The `weld` command-line tool: `diff`, `apply` and `info`.
- Fuzz targets and committed test patches.
- Build scaffold: the `weld::weld` static library with its headers, the `weld::module` module,
  an installed CMake package, and `weld::version()`.
- CMake presets for MSVC, clang-cl, GCC and Clang, with debug, release, AddressSanitizer,
  UndefinedBehaviorSanitizer, libFuzzer and coverage builds.
