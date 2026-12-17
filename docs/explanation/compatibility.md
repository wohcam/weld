# Compatibility

weld follows semantic versioning. What each 1.x release keeps:

- **Wire format.** Patch format version 1 (`FORMAT.md`), executable prediction rules 1 included, is frozen, and every
  1.x release applies the patches it defines. A later 1.x release may add codecs, executable formats or instruction
  sets to it, which earlier releases report as `kUnsupported`; the format version stays 1.
- **Patches written.** Which patch `diff` writes for a given pair may change between releases, but by default every
  1.x release writes only patches that 1.0.0 applies: a codec, executable format or instruction set added after 1.0.0
  is used only when the caller asks for it. Within one release, built with the same compression libraries, the patch
  does not depend on the thread count, the system or the compiler.
- **Source.** The public headers under `include/weld/`, the `weld` module, and the `weld` tool's options and exit codes
  keep working across 1.x (`find_package(weld 1.0 CONFIG REQUIRED)` accepts any 1.x). `weld::detail` is not part of
  that interface.
- **Binary.** The C++ library ships as a static library built from source (`weld::weld` and `weld::module`), with no
  binary compatibility across toolchains: build it with the compiler, standard library and runtime linkage of the
  program that uses it. The C interface of `weld::shared` is the stable binary interface: its functions keep their
  signatures across 1.x, and the structs that start with their size only grow at the end (`weld_error` and
  `weld_progress` stay as they are).

## What 1.x may add

New enumerators of `ErrorCode`, `Phase`, `Profile`, `Codec`, `ExecutableFormat` and `InstructionSet` (and their C
constants), new members of the option and result structs, and new functions. So:

- accept enumerator values you do not know, and treat an error code you do not know as a failure;
- set option structs by member name (`{.memory_limit = 32 << 20}`), not by position;
- in C, zero option structs or call the `_init` functions before setting fields.

The `detail` of an error and what `weld info` prints are for people and may change in any release.

## Deprecation

Nothing is removed within 1.x. An API that a 1.x release replaces is marked `[[deprecated]]` with the name of its
replacement and keeps working until 2.0; the release notes say what replaces it and show the change.

## Patches from before 1.0

Weld 1.0 reports `kUnsupported` for format version 0 patches, written by builds before 1.0. To recover such an update,
apply it with the build that wrote it and its original old file. With the original old and new files, or the recovered
new file, run Weld 1.0's `weld diff old new update.weld` to produce a version 1 patch.
