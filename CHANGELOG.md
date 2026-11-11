# Changelog

## Unreleased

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
