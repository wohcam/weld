# Changelog

## 1.0.1

- weld links with LZ4 as a Windows DLL, as vcpkg's `x64-windows` triplet builds it. LZ4's state then comes from the C
  heap, since the DLL does not export the functions that take an allocator.
- `pip install weld-patch` installs the Python binding with the library in it, on Windows and on Linux with glibc 2.28
  or newer, both x64 and ARM64, and on macOS 15 or newer on Apple silicon.
- Releases have the `weld` tool ready to run on macOS on Apple silicon and on Windows and Linux on ARM64 too.

## 1.0.0

The first release. Patch format version 1 (`FORMAT.md`) is frozen: later 1.x releases apply every valid version 1
patch, executable-aware patches of prediction rules 1 included, and may write smaller ones; a later 1.x release may
add codecs, executable formats or instruction sets, which earlier releases report as unsupported, but by default diff
writes only patches 1.0.0 applies and uses an addition only when the caller asks for it. Weld 1.0 reports
`kUnsupported` for version 0 patches; apply an old patch with the build that wrote it, or diff its original inputs
again.

### Patches

- A patch states the old and new sizes and their BLAKE3 hashes, built as a tree over 1 MiB leaves so that they are
  worked out on every core; a patch under 4 KiB states the first 16 of their 32 bytes.
- The new file is cut into chunks of 2 MiB, or a 64th of the file rounded up to a power of two when that is more,
  and the patch indexes them: each chunk's section lengths and, when there are several and the patch is 4 KiB or more, a
  16-byte hash of its bytes, so that each chunk can be rebuilt and checked on its own. Groups of chunks store each kind
  of section in a frame of its own.
- Frames are stored as they are or compressed with zstd, LZMA2 or LZ4 (`DiffOptions::codec`, `weld diff --codec`);
  the header states the codecs a patch uses, so an applier holds only their decoders.
- Executable-aware patches carry an address map and the rules that turn old into what the copies read; transformed
  patches carry recipes that rebuild compressed streams around an inner patch; tree patches carry a manifest of a
  folder's entries around an inner patch.
- Every patch of one file can be applied front to back, from a pipe or as it downloads, writing the new file in
  order, and states the memory its apply needs, which an applier checks before it allocates.

### Diff

- `weld::diff` on spans and `weld::diff_file` on files, which writes through a temporary file and refuses to replace
  an existing output unless asked. `diff` applies its own patch and compares the result before it returns.
- The balanced profile, the default, sets aside the runs both files share, the inside of the old file's runs of 4 MiB or
  more of equal 1 KiB blocks, its random-looking bytes that share nothing with the new file, and what the rest repeats
  when that is much of it, builds a suffix array of the rest of the old file by induced sorting on up to 16 threads,
  searches the rest of the new file for the longest matches nearest to where the old file goes on after the last copy or
  run, weighs copies against literals by how far the bytes around compress and, outside executables, by what zstd can
  match among the literals, and compresses at level 19 in jobs on up to 32 workers a frame.
- The fast profile (`DiffOptions::profile`, `weld diff --fast`) finds copies at a sample of both files' positions, first
  the long runs they share and then what lies between, and compresses at level 3, small parts at up to level 12: it
  diffs two 900 MB Linux source tarballs in about 0.6 s on ten cores. The max profile (`--max`) codes executables
  against the old file as predicted until two patches in a row are no smaller, eight at most, at level 22, with LZMA2 as
  its default codec, in parts on every thread.
- The patch does not depend on the thread count (`DiffOptions::threads`, `--threads`; every core by default).
- `DiffOptions::memory_budget` (`--memory`) runs fewer threads and zstd workers to stay within a budget; `diff_file`
  drops the files' pages as it reads them and, for files larger together than the budget, cuts smaller chunks and
  leaves out what would not fit.

### Apply

- `weld::apply` on spans, or on an old-file object, a patch callable and an output callable; `weld::apply_file`,
  which writes through a temporary file and on Linux, and on Windows for chunks rebuilt side by side or an
  executable-aware patch, reads the old file through a memory mapping guarded against truncation; `weld::inspect` and
  `inspect_file` for the header.
- `ApplyOptions::threads` (`weld apply --threads`): `apply` on spans and `apply_file` rebuild the chunks of a patch of
  several chunks that rebuilds no compressed streams side by side and check each chunk's hash, or else write the new
  file behind the copies on a thread of its own. The old file's hash is checked as it is read (`verify_old`), and the
  new file's always.
- `ApplyOptions::memory_limit` refuses a patch that states more memory before that memory is allocated; by default it is
  three quarters of physical memory.
- `weld::verify`, `verify_file` and `weld verify` check a patch without its old file, or with it rebuild the new file
  without keeping it.
- `FileOptions::resume` (`weld apply --resume`) keeps an unfinished new file and, next time on Linux and Windows,
  the chunks of it that match their hashes.
- `weld::apply_in_place` (`weld apply --in-place`) rebuilds a file over itself with a journal beside it instead of a
  second copy: nothing is written until the whole new file is checked, chunks are written in an order that reads old
  bytes before they are overwritten, and an apply that stops goes on from the journal when called again.
  `InPlaceOptions::scratch_limit` (`--scratch-limit`) bounds the journal and `flush` (`--flush`) makes each step
  durable.

### Executables

- Executable-aware patches for PE32+ images of x86-64 and ARM64 and PE32 images of x86; ELF64 files of x86-64, ARM64
  and RISC-V 64 and ELF32 files of x86 and of ARM, whose code is read as Thumb-2; 64-bit Mach-O files of ARM64 and
  x86-64 and the first ARM64, else x86-64, slice of a Universal file; .NET metadata and IL in PE images;
  WebAssembly modules; and DEX files. weld carries its own x86 instruction length decoder and its own parsers.
- The rules rewrite old's reference fields by the address map before the copies read them: relative branches and calls
  (the 2-byte Thumb and compressed RISC-V ones too), RIP-relative and GOT-relative operands, ARM64 ADRP pairs, RISC-V
  AUIPC pairs and ARM literal pools, relocated, rebased and chained pointers, symbol values, unwind and exception
  tables, the PE base relocation table, the function, type and global indexes and memory addresses of WebAssembly code,
  the pool indexes and offsets of a DEX file, and the tokens, heap offsets and RVAs of .NET metadata and IL.
- Executables inside other files, such as the members of a tar, of a zip that stores them or of any concatenation, are
  found by their headers, paired with the executable of the old file that they copy the most from, and coded each with
  an address map of its own, unless their address fields are too few to save a 64th of the patch.
- `diff` keeps the smallest of the general and executable-aware patches, or usually makes only the latter where
  executables are most of large files, and does not try when the general patch is
  under a thousandth of the new file. `DiffOptions::executable_aware` and `weld diff --no-exe` turn it off.
  `PatchInfo` and `weld info` report old's format and instruction set, the executables, the map's blocks and the
  fields apply rewrites.

### Compressed archives

- Patches of zip and gzip archives (APKs, JARs, NuGet packages, wheels, `.tar.gz`) code the changed DEFLATE streams
  inflated, against the old file with its streams inflated, and rebuild each stream bit for bit from a recipe: the
  level of zlib's deflate that made it and where the stream departs from it, nothing for a stream zlib made. weld
  uses its own DEFLATE decoder and re-encoder and rebuilds long streams in pieces side by side. Apply holds the old
  file's streams inflated and writes the new file as it rebuilds its streams, holding up to 256 MiB of them unless one
  is larger and 64 MiB of the bytes between them, rather than holding both files.
  Executables inside the streams get their own executable-aware coding.
- `diff` compares the changed streams on their own first and makes this patch only when it would be smaller.
  `DiffOptions::transform_streams` and `weld diff --no-streams` turn it off, and
  `PatchInfo::compressed_streams` and `weld info` report the streams apply rebuilds.

### Folders

- `diff_tree`, `apply_tree`, `verify_tree`, `inspect_tree` and `rollback_tree`, and `weld tree-diff`, `tree-apply`,
  `tree-verify` and `rollback`, turn one folder into another: files kept at their place are only named, equal files
  copied, the rest rebuilt by one inner patch from the changed and removed files to the new ones, each side joined;
  with permissions or Windows attributes, links that stay inside the folder, the holes of sparse files on Linux and
  Windows and, when asked, modification times.
- The update is built and checked in `<folder>/.weld-update-<id>` before anything moves, goes on after a crash, can
  be rolled back, keeps what it replaced with `TreeOptions::backup`, and never follows a link out of the folder. The old
  files it reads count against the memory limit.

### Interfaces

- The C++ library `weld::weld` with `#include <weld/weld.hpp>`, and the module `weld::module` with `import weld;`. Every
  function is `noexcept`, and every one that can fail returns `std::expected` with a `weld::Error` (code, the failed
  system call's code, patch offset, detail), which `weld::error_name` names; an exception inside weld becomes one of
  those codes. The callbacks for the old file, the patch and the output must return exactly what they report, so a
  status code passed for a result does not compile.
- `DiffOptions::progress` and `ApplyOptions::progress` receive `weld::Progress` with the phase and how far it has
  come; a `std::stop_token` stops a call between chunks, streams, files and phases.
- A C interface, `weld/c.h`, to every call: errors the caller owns, written whole on every call; options and results
  in structs that start with their own size and may grow at the end, where every option field means its default at
  0 (so the flags on by default are negative in C); progress callbacks that can stop a call; cancel objects for
  other threads; and `weld/version.h` with the version and the patch format version. `weld::c` links it statically;
  `WELD_BUILD_SHARED` builds `weld::shared` (`weld-1.dll`, `libweld.so.1`, `libweld.1.dylib`), which exports the C
  functions alone and, on Windows with the static runtime and on Linux, where it carries its own C++ runtime, can
  send its allocations to the caller's allocator (the C library's own functions keep to the C heap).
- Bindings over the shared library for Python, Rust, C#, Go (module `github.com/wohcam/weld/bindings/go`), Java,
  Node.js and Swift, each with tests that `WELD_TEST_BINDINGS` runs through ctest; CI runs them on Linux, and the
  Node.js addon on Windows and macOS too. The Python, Node.js and Rust packages are named `weld-patch` and the .NET
  package `Weld.Patch`, while their code keeps the name `weld`.
- The `weld` tool: `diff`, `apply`, `info`, `verify`, `tree-diff`, `tree-apply`, `tree-verify` and `rollback`.

### Builds and tests

- CMake presets for MSVC, clang-cl, GCC and Clang, with debug, release, AddressSanitizer, UndefinedBehaviorSanitizer,
  ThreadSanitizer, libFuzzer and coverage builds, and an installed CMake package.
- Builds for Windows and Linux on x86-64, Linux on arm64 and RISC-V 64, Linux with musl, Android and 64-bit
  WebAssembly, and CI jobs for them and for Windows on arm64, macOS on arm64 and FreeBSD.
- The `weld` tool ready to run on Windows and Linux on x86-64, with every release.
- Unit tests; fuzz targets for the patch reader, every executable format and instruction set, executables inside
  files, the DEFLATE model, tree manifests and round trips; and examples that the tests run.
- Permanent reader fixtures for every part of the format: general pairs at two chunk sizes, with whole and compact
  hashes, every codec and an empty new file; an executable of each format and instruction set; executables inside
  another file; a zip archive coded inflated; and a tree patch. A writer check compares the single-file patches
  across compilers and thread counts.
- Consumer tests of the installed package and of weld as a subproject through `add_subdirectory` and FetchContent,
  which also compile each public header with every warning on, as errors.
- Warnings are errors in weld's own presets only (`WELD_WARNINGS_AS_ERRORS`), so a build from source outside them,
  such as a package manager's, warns instead of failing.
- A Fedora 44 dev container, `scripts/check.sh` and `scripts/check.ps1`, and CI on GitHub-hosted runners for every
  push and pull request, the failed job of a preset printing the command that reproduces it.
- User documentation in `docs/`: a tutorial, how-to guides, explanations and reference pages.
