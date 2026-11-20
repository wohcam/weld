# Building weld

## Requirements

- Windows: Visual Studio 2026 with the C++ and ClangCL workloads (MSVC 14.51, clang-cl 22),
  CMake 4.4 or newer, Ninja, and vcpkg at `%VCPKG_ROOT%`.
- Linux: GCC 16 or Clang 22 with libstdc++ and its static library (the tool links it statically;
  `libstdc++-static` on Fedora), clang-tidy, compiler-rt and llvm (for the sanitiser, fuzz and
  coverage presets), CMake 4.4 or newer, Ninja, and vcpkg at `$VCPKG_ROOT`.
- CMake 4.5 for `import std`.

vcpkg installs zstd, xxHash and GoogleTest into the build folder from `vcpkg.json`.
`third_party/zstd/` holds the decoder sources of the same zstd release, which the build compiles a
second time for BMI2. When vcpkg's zstd moves to a new release, replace those files with the new
release's copies, run `python third_party/zstd/names.py`, and update the version check in
`src/zstd_decoder.cpp`.

## Presets

Every preset uses Ninja, so on Windows run them from an x64 Visual Studio 2026 developer shell
(Developer PowerShell for VS 2026, or `Common7\Tools\Launch-VsDevShell.ps1 -Arch amd64
-HostArch amd64` in the Visual Studio folder):

```powershell
cmake --workflow --preset msvc-debug      # configure, build, test
```

```sh
cmake --workflow --preset gcc-debug
```

| Preset | Compiler | Build |
|---|---|---|
| `msvc-debug`, `msvc-release` | MSVC | Debug, Release |
| `msvc-asan` | MSVC | Debug with AddressSanitizer |
| `clangcl-debug`, `clangcl-release` | clang-cl | Debug, Release, both with clang-tidy |
| `clangcl-fuzz` | clang-cl | libFuzzer instrumentation with AddressSanitizer, and clang-tidy |
| `gcc-debug`, `gcc-release` | GCC | Debug, Release |
| `clang-debug`, `clang-release` | Clang | Debug with clang-tidy, Release |
| `clang-asan` | Clang | Debug with AddressSanitizer and UndefinedBehaviorSanitizer |
| `clang-fuzz` | Clang | libFuzzer instrumentation with AddressSanitizer |
| `clang-coverage` | Clang | Debug with source-based coverage |

Each name is a configure, build, test and workflow preset; build folders are `build/<preset>`.
`tidy` is only a configure and build preset: a clang-cl debug configuration without the module,
whose `build/tidy/compile_commands.json` is for a whole-tree
`run-clang-tidy -p build/tidy -extra-arg=/EHsc`.
Warnings are errors. Debug and fuzz builds turn on the standard library's precondition checks
(`_MSVC_STL_HARDENING` or `_GLIBCXX_ASSERTIONS`). Windows builds link the static CRT, as the
`x64-windows-static` triplet does.

Outside the sanitiser, fuzz and coverage presets, the `consumer_*` tests install the build into
`build/<preset>/consumer/prefix` and build `tests/consumer` against it: with the headers and with
`import weld` through Ninja, and in the MSVC presets also with the headers through the
Visual Studio 2026 generator.

`clang-coverage` writes the line coverage of `src/` to `build/clang-coverage/coverage/report.txt`
and prints it in the `coverage_report` test.

The `tool` test drives the command-line tool (`build/<preset>/tools/weld/weld`). The `Committed`
data tests compare the patches weld makes for the pairs in `tests/data` with the committed `.weld`
files, so every compiler and system must write the same bytes; after a deliberate format change,
delete the `.weld` files, run the tests once to write them again, and rerun
`tests/fuzz/make_corpus.py`.

## Fuzzing

The fuzz presets build `fuzz_apply`, `fuzz_inspect`, `fuzz_roundtrip`, `fuzz_pe`, `fuzz_elf` and
`fuzz_exe_roundtrip` (in `build/<preset>/tests/fuzz`) and run each for a few thousand inputs as a
test. A longer run, with new inputs kept in the build folder and the committed seeds read from
`tests/fuzz/corpus`:

```sh
cd build/clang-fuzz/tests/fuzz
./fuzz_apply -max_total_time=600 apply ../../../../tests/fuzz/corpus/apply
```

## Options

| Option | Default | Effect |
|---|---|---|
| `WELD_BUILD_TESTS` | on when weld is the top-level project | Build the tests |
| `WELD_BUILD_TOOL` | on when weld is the top-level project | Build the `weld` tool (the tests build it too) |
| `WELD_BUILD_MODULE` | on with a Ninja generator and MSVC 19.51, Clang 22 or GCC 16 | Build `weld::module` |
| `WELD_IMPORT_STD` | on where `WELD_BUILD_MODULE` is, with CMake 4.5, except Windows sanitiser and fuzz builds | weld's own sources use `import std;` |
| `WELD_CLANG_TIDY` | off | Run clang-tidy on weld's sources |
| `WELD_HARDENED_STDLIB` | off | Standard library precondition checks |
| `WELD_SANITIZERS` | empty | `address`, `undefined` |
| `WELD_FUZZ` | off | libFuzzer instrumentation (Clang, clang-cl) |
| `WELD_COVERAGE` | off | Clang source-based coverage and the `coverage_report` test |

Turning `WELD_BUILD_MODULE` or `WELD_IMPORT_STD` on where its conditions do not hold stops the
configure step. The header library builds either way.

## Install

```sh
cmake --install build/msvc-release --prefix <prefix>
```

installs the headers, `weld` and (with the module) `weld_module` and `weld.cppm`, the `weld` tool,
and the CMake package `weld` with targets `weld::weld` and `weld::module`. A vcpkg port build (CMake 4.4,
Ninja) gets the module with `import std` off.
