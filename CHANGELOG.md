# Changelog

## Unreleased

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
- The XXH3-128 hashes of the old and new files run xxHash's AVX2 code where the CPU and the
  system support it, chosen at run time; the hashes are the same either way.
- `diff` compresses in zstd jobs of 512 KiB, or a quarter of the window when that is larger, on up
  to eight workers, so compression no longer runs on one core for bodies under 4 MiB.
- `weld::diff`, `weld::apply` and `weld::inspect` for spans and for streams, with
  `std::expected` errors, a memory limit, old-file verification and cancellation.
- `weld::diff_file`, `weld::apply_file` and `weld::inspect_file`, which write through a temporary
  file and refuse to replace an existing output unless asked.
- The `weld` command-line tool: `diff`, `apply` and `info`.
- Patch format version 0 (unstable), described in `FORMAT.md`.
- Fuzz targets and committed test patches.
- Build scaffold: the `weld::weld` static library with its headers, the `weld::module` module,
  an installed CMake package, and `weld::version()`.
- CMake presets for MSVC, clang-cl, GCC and Clang, with debug, release, AddressSanitizer,
  UndefinedBehaviorSanitizer, libFuzzer and coverage builds.
