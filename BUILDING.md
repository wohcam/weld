# Building weld

## Requirements

- Windows: Visual Studio 2026 with the C++ and ClangCL workloads (MSVC 14.51, clang-cl 22),
  CMake 4.5 or newer, Ninja, ccache on `PATH` (the presets launch the compilers through it), and
  vcpkg at `%VCPKG_ROOT%`.
- Linux: GCC 16 or Clang 22 with libstdc++ and its static library (the tool links it statically;
  `libstdc++-static` on Fedora), clang-tidy, compiler-rt and llvm (for the sanitiser, fuzz and
  coverage presets), CMake 4.5 or newer, Ninja, and vcpkg at `$VCPKG_ROOT`.

vcpkg installs BLAKE3, liblzma, LZ4, xxHash and zstd, and for the tests GoogleTest and zlib, into the build
folder from `vcpkg.json`.
`third_party/zstd/` holds the decoder sources of the same zstd release, which the build compiles a
second time for BMI2. When vcpkg's zstd moves to a new release, replace those files with the new
release's copies, run `python third_party/zstd/names.py`, and update the version check in
`src/format/zstd_decoder.cpp`.

## Dev container

`.devcontainer/` describes a Fedora 44 image with the tools of CI's Linux jobs (GCC 16, Clang 22 with clang-tidy,
CMake 4.5.0, Ninja and ccache) and weld's vcpkg dependencies built ahead into a binary cache. Open the repository in
VS Code with the Dev Containers extension or in GitHub Codespaces and run any Linux preset, or use it by hand:

```sh
docker build -t weld-dev -f .devcontainer/Dockerfile .
docker run --rm --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$PWD:/weld" -w /weld weld-dev cmake --workflow --preset gcc-debug
```

`clang-tsan` also needs `--security-opt seccomp=unconfined`, which ThreadSanitizer needs to turn off address randomization.

Before a commit, `scripts/check.sh` (in the dev container or on Linux) and `scripts/check.ps1` (on Windows) run the
presets that catch most problems. A CI job for a preset prints, when it fails, the command that reproduces it.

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
| `clang-tsan` | Clang | Release with ThreadSanitizer |
| `clang-fuzz` | Clang | libFuzzer instrumentation with AddressSanitizer |
| `clang-coverage` | Clang | Debug with source-based coverage |

Each name is a configure, build, test and workflow preset; build folders are `build/<preset>`.
`tidy` is only a configure and build preset: a clang-cl debug configuration without the module,
whose `build/tidy/compile_commands.json` is for a whole-tree
`run-clang-tidy -p build/tidy -extra-arg=/EHsc`.
The presets make warnings in weld's own targets errors (`WELD_WARNINGS_AS_ERRORS`); a build configured without them,
such as a package manager's, reports warnings without failing. Debug and fuzz builds turn on the standard library's
precondition checks (`_MSVC_STL_HARDENING` or `_GLIBCXX_ASSERTIONS`). Windows builds link the static CRT, as the
`x64-windows-static` triplet does.

Outside the sanitiser, fuzz and coverage presets, the `consumer_*` tests install the build into
`build/<preset>/consumer/prefix` and build `tests/consumer` against it: with the headers (including
standalone compilation of each public header with every warning on, as errors) and with `import weld` through Ninja,
and in the MSVC presets also with the headers through the Visual Studio 2026 generator. `consumer_header_subdirectory`
and `consumer_header_fetchcontent` build weld itself inside `tests/consumer`, through `add_subdirectory` and through
FetchContent, with its dependencies from the build's vcpkg folder. `layout_checks` verifies
header guards, public-surface isolation, include spelling and include-graph acyclicity.

`clang-coverage` writes the line coverage of `src/` to `build/clang-coverage/coverage/report.txt`
and prints it in the `coverage_report` test.

The `tool` and `consumer_cli` tests run the build-tree and installed tools. The `DataPairs` reader
test applies every committed v1 fixture and compares all output bytes. Most general pairs have
default and 1 KiB chunk variants. The executable pairs cover every format and instruction set the
prediction rules read, and the bundle, archive and recipes pairs cover several files, zip members
and recipes. The v0 rejection test uses the pre-1.0 v0 format text patch.

`writer_determinism` generates the same cases at 1, 2 and 32 requested threads in the build
directory. Each compiler checks the same SHA-256 list in `tests/unit/writer.sha256`. To review a
deliberate writer change, run `build/<preset>/tests/unit/weld_fixture_writer <scratch-dir> 1`
and update the writer digests after comparing the outputs. Preserve the original v1 reader
fixtures. To refresh the general fuzz seeds run `python tests/fuzz/make_corpus.py`. For executable
seeds run `python tests/fuzz/make_exe_patches.py <weld_exe_predict> <weld_exe_patch>` using the
development tools in a release build's `tests/exe` directory.

## Fuzzing

The fuzz presets build the fifteen targets `tests/fuzz/CMakeLists.txt` lists, from `fuzz_apply` to
`fuzz_cil` (in `build/<preset>/tests/fuzz`), and run each for a few thousand inputs as a
test. A longer run, with new inputs kept in the build folder and the committed seeds read from
`tests/fuzz/corpus`:

```sh
cd build/clang-fuzz/tests/fuzz
./fuzz_apply -max_total_time=600 apply ../../../../tests/fuzz/corpus/apply
```

## Options

| Option | Default | Effect |
|---|---|---|
| `WELD_BUILD_TESTS` | on when weld is the top-level project | Build the tests and the examples, which the tests run |
| `WELD_BUILD_TOOL` | on when weld is the top-level project | Build the `weld` tool (the tests build it too) |
| `WELD_BUILD_MODULE` | on with a Ninja generator and MSVC 19.51, Clang 22 or GCC 16 | Build `weld::module` |
| `WELD_IMPORT_STD` | on where `WELD_BUILD_MODULE` is and CMake discovers stdlib module metadata (`CMAKE_CXX_STDLIB_MODULES_JSON`), except Windows sanitiser and fuzz builds | weld's own sources use `import std;` |
| `WELD_CLANG_TIDY` | off | Run clang-tidy on weld's sources |
| `WELD_HARDENED_STDLIB` | off | Standard library precondition checks |
| `WELD_WARNINGS_AS_ERRORS` | off; on in every preset | Warnings in weld's own targets are errors |
| `WELD_SANITIZERS` | empty | `address`, `undefined`, `thread` |
| `WELD_FUZZ` | off | libFuzzer instrumentation (Clang, clang-cl) |
| `WELD_COVERAGE` | off | Clang source-based coverage and the `coverage_report` test |
| `WELD_IPO` | off | Interprocedural optimisation (`CheckIPOSupported`) in release builds |
| `WELD_BUILD_SHARED` | off; on in the `msvc-debug`, `clangcl-debug`, `gcc-debug` and `clang-debug` presets | Build `weld::shared`, the C interface as a shared library; `weld` is then position-independent on ELF systems |
| `WELD_TEST_BINDINGS` | off | Add a ctest per language binding whose toolchain is found (label `bindings`); needs `WELD_BUILD_SHARED` |

Turning `WELD_BUILD_MODULE` or `WELD_IMPORT_STD` on where its conditions do not hold stops the
configure step. The header library builds either way.

The bindings' tests need, where they run: Python 3.9 or newer, Rust's cargo, the .NET 8 SDK (or a
later one), Go with cgo and a GNU-style C compiler (not on MSVC builds), a JDK 16 or newer with its JNI headers,
Node.js with its `node_api.h` headers (the addon links on Linux, Windows and macOS), and Swift 5.9 or
newer (not on Windows).

## Other platforms

The presets build for x86-64 Windows and Linux. These configurations were built and tested beside
them, each from a configure line of its own:

- Linux on arm64 and RISC-V 64: the `gcc-release` preset with `-DVCPKG_TARGET_TRIPLET` and
  `-DVCPKG_HOST_TRIPLET` set to `arm64-linux` or `riscv64-linux`, natively or in an emulated
  container (vcpkg needs `VCPKG_FORCE_SYSTEM_BINARIES=1` there).
- Linux with musl (Alpine): the `gcc-release` preset, with vcpkg bootstrapped by
  `bootstrap-vcpkg.sh -musl` and `VCPKG_FORCE_SYSTEM_BINARIES=1`, and Ninja from the package `ninja-is-really-ninja`,
  since Alpine's default, samurai, cannot build C++ modules.
- Android arm64 (build only): the NDK's toolchain chained from vcpkg's, triplet `arm64-android`,
  `-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DVCPKG_MANIFEST_FEATURES=tests`.
- WebAssembly with 64-bit memory (weld's sizes are 64-bit, so there is no wasm32 build):
  `-DVCPKG_OVERLAY_TRIPLETS=cmake/triplets -DVCPKG_TARGET_TRIPLET=wasm64-emscripten` and
  `-DVCPKG_CHAINLOAD_TOOLCHAIN_FILE=$PWD/cmake/triplets/wasm64-emscripten-toolchain.cmake` and `-DWELD_BUILD_TESTS=OFF`
  with Emscripten 7, and `-sNODERAWFS=1 -sALLOW_MEMORY_GROWTH=1` in the linker flags to run the tool under Node 24 with
  `--threads 1`.

`.github/workflows/ci.yml` also has jobs for Windows on arm64, Windows with the DLL CRT and the
dependencies as DLLs (the `x64-windows` triplet), macOS on arm64 (Homebrew's LLVM) and FreeBSD; see
there for their configure lines. macOS on Intel is not tested. FreeBSD 15's libc++ 19 offers
`std::jthread` and `std::stop_token` only as experimental features, so weld and every program that
includes its headers build there with `-D_LIBCPP_ENABLE_EXPERIMENTAL`.

## Install

```sh
cmake --install build/msvc-release --prefix <prefix>
```

installs the headers, `weld`, `weld_c` and (with the module) `weld_module` and `weld.cppm`, the
shared library when `WELD_BUILD_SHARED` is on, the `weld` tool, and the CMake package `weld` with
targets `weld::weld`, `weld::c`, `weld::module` and `weld::shared`.

Point a downstream project's `CMAKE_PREFIX_PATH` at the installation and at the matching
BLAKE3, liblzma, LZ4, xxHash and zstd installations, or resolve the dependencies through the
same vcpkg toolchain and triplet. Use one of the following targets:

```cmake
find_package(weld CONFIG REQUIRED)
target_link_libraries(app PRIVATE weld::weld)    # #include <weld/weld.hpp>
# For a Ninja consumer using import weld;
# target_link_libraries(app PRIVATE weld::module)
```

Visual Studio generator projects use the headers. Match the installed library's MSVC runtime.
Library consumers need BLAKE3, liblzma, LZ4, xxHash, zstd and platform threads. GoogleTest and
zlib are build-time dependencies of the tests.
