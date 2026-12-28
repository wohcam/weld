<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/weld-dark.svg">
    <img alt="weld" src="docs/assets/weld.svg" width="280">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/wohcam/weld/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/wohcam/weld/actions/workflows/ci.yml/badge.svg"></a>
  <a href="https://github.com/wohcam/weld/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/wohcam/weld"></a>
  <a href="LICENSE"><img alt="Licence: MIT" src="https://img.shields.io/badge/licence-MIT-blue"></a>
  <a href="docs/how-to/add-to-your-build.md"><img alt="C++23" src="https://img.shields.io/badge/C%2B%2B-23-blue"></a>
</p>

**Ship smaller updates.**

weld lets you send your users only what changed between two versions of your software. It makes a patch that turns
the old file, or a whole folder, into the new one, and because it looks inside programs and the archives they ship
in, its patches come out over a third smaller than bsdiff's, HDiffPatch's or zstd's on real releases
([the numbers are below](#how-it-compares)). It works on any pair of files, too, like bsdiff or xdelta.

weld is a C++23 library and command-line tool. Its patches are safe to apply even when they come from somewhere you
don't trust, and an update that gets interrupted picks up where it left off or rolls back.

- **Programs:** PE, ELF and Mach-O executables for x86-64, ARM64, x86, ARM and RISC-V, plus .NET assemblies,
  WebAssembly and Android DEX, get their moved addresses rewritten, so a small code change stays a small patch, even
  when the program sits inside another file.
- **Archives:** zip, APK, JAR, NuGet, wheel and `.tar.gz` files have their changed members patched uncompressed and
  rebuilt bit for bit, so one changed file doesn't cost you the whole compressed archive.
- **Safe on hostile input:** every rule of the [format](FORMAT.md) and every hash is checked, memory is limited up
  front, and the reader is fuzzed and sanitized in CI.
- **Crash-safe updates:** update a file in place with a small journal, or a whole folder from a staging area, and
  resume or roll back after a crash.
- **Everywhere:** Windows, Linux, macOS, FreeBSD, Android and WebAssembly, with a C API and bindings for Python, Rust,
  C#, Go, Java, Node.js and Swift.

## Quick start

```sh
weld diff app-1.4.exe app-1.5.exe update.weld     # make a patch
weld apply app-1.4.exe update.weld app-1.5.exe    # rebuild the new version, checking every hash
```

```cpp
#include <weld/weld.hpp>

auto patch = weld::diff(old_bytes, new_bytes);      // std::expected<std::vector<std::byte>, weld::Error>
auto rebuilt = weld::apply(old_bytes, *patch);      // the new bytes, or why not
```

Start with the [tutorial](docs/tutorial.md), or see all the [documentation](docs/README.md).

## How it compares

On 34 public pairs, 5.9 GB of new files: program and library releases, and the source tarballs, browsers, Android
app, ISO, VM image and debug symbols that the other tools publish their own benchmarks on. Each tool ran at its own
fast, standard and max settings, on a 10-core laptop under Windows 11. Total patch size at each setting, and time and
memory at the standard one:

| Tool | Fast | Standard | Max | Diff time | Apply time | Peak diff memory | Peak apply memory |
|---|---:|---:|---:|---:|---:|---:|---:|
| **weld 1.0.0** | **760.0 MB** | **469.5 MB** | **465.9 MB** | 88 s | 7.1 s | 5,654 MiB | 1,376 MiB |
| HDiffPatch | 965.7 MB | 726.8 MB | 718.4 MB | 254 s | 7.5 s | 1,576 MiB | **22 MiB** |
| bsdiff | | 756.5 MB | | 4,629 s | 64 s | 11,369 MiB | 1,905 MiB |
| zstd `--patch-from` | 958.0 MB | 759.4 MB | 708.6 MB | 1,405 s | 7.1 s | 1,947 MiB | 1,269 MiB |
| bidiff | 804.8 MB | 797.7 MB | 765.5 MB | **13 s** | **2.6 s** | 1,790 MiB | 1,565 MiB |
| xdelta3 | 1,165.2 MB | 952.9 MB | 842.2 MB | 602 s | 32 s | **424 MiB** | 102 MiB |

The standard column covers 33 of the pairs: bsdiff cannot hold the 1.4 GB Linux tarball in memory. weld's patches are
the smallest in total at every setting, and the smallest on 31 of the 33 pairs at standard; the gap is widest on
programs and on the archives and images it reads inside, 9 times smaller than any other tool's on the Android app. At
standard only bidiff diffs faster, 6.5 times as fast for patches 1.7 times the size. weld needs more memory than every
tool but bsdiff, up to 5.5 GiB to diff a 660 MB ISO. On five pairs of 0.9 to 2.8 GB it made the smallest patch of four,
and zstd a smaller one of a 2.1 GB Ubuntu ISO, which weld took 33 seconds and 12 GiB to diff.
[Performance](docs/explanation/performance.md) has every setting, the large pairs, the losses and how to check it: the
run and its harness are public in [weld-benchmark](https://github.com/wohcam/weld-benchmark).

## Install

The [latest release](https://github.com/wohcam/weld/releases/latest) has the `weld` tool ready to run, for x64 and
ARM64: on Windows, on Linux with glibc 2.28 or newer, and on macOS 15 or newer (Apple silicon only). The macOS program
is not notarised, so clear the download mark first: `xattr -d com.apple.quarantine weld`.

To use the library, build weld and use it as a CMake package. It needs a C++23 compiler, MSVC 14.51 (Visual Studio
2026), GCC 16 or Clang 22, and CMake 4.5; vcpkg brings its dependencies:

```sh
cmake --workflow --preset gcc-release        # or msvc-release; see BUILDING.md
cmake --install build/gcc-release --prefix <prefix>
```

```cmake
find_package(weld 1.0 CONFIG REQUIRED)
target_link_libraries(app PRIVATE weld::weld)  # or weld::module for import weld;
```

FetchContent and `add_subdirectory` work too, and [vcpkg-ports](https://github.com/wohcam/vcpkg-ports) has weld for
vcpkg: see [Add weld to your build](docs/how-to/add-to-your-build.md). [BUILDING.md](BUILDING.md) has the presets, the
options, the dev container and the other platforms.

## What it does

- [Ship an update to a program](docs/how-to/update-a-program.md), with
  [executable-aware](docs/explanation/executables.md) and [archive-aware](docs/explanation/compressed-archives.md)
  patches.
- [Apply a patch as it downloads](docs/how-to/apply-while-downloading.md), front to back, in memory that the patch
  states up front ([Memory](docs/explanation/memory.md)).
- [Update a file in place](docs/how-to/update-in-place.md) when there is no room for a second copy.
- [Update a folder](docs/how-to/update-a-folder.md), with resume after a crash and rollback.
- [Resume an interrupted apply](docs/how-to/resume-an-apply.md), and
  [cancel a call or show its progress](docs/how-to/cancel-and-show-progress.md).
- Use it from [C](docs/how-to/use-from-c.md) or [other languages](docs/how-to/use-from-other-languages.md).

## Compatibility

Patch format version 1 is frozen: every 1.x release applies every valid version 1 patch, and by default writes only
patches that 1.0.0 applies. The C++ API follows semantic versioning, and the C interface of the shared library keeps
its binary interface across 1.x. Patches from builds before 1.0 are not read by 1.0: apply them with the build that
wrote them, or diff the files again. See [Compatibility](docs/explanation/compatibility.md).

## Contributing and security

Questions and ideas go to [Discussions](https://github.com/wohcam/weld/discussions), bugs to
[issues](https://github.com/wohcam/weld/issues). [CONTRIBUTING.md](CONTRIBUTING.md) says how to build, test and send a
change, AI-assisted ones included. Report vulnerabilities privately, as [SECURITY.md](SECURITY.md) says.

## Licence

MIT; see [LICENSE](LICENSE). The zstd sources in `third_party/zstd/` are zstd's, under its BSD licence
(`third_party/zstd/LICENSE`).
