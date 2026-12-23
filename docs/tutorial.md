# Tutorial: ship your first update

In about fifteen minutes you build weld, make a patch between two versions of a program, check it, apply it, and then
do the same from C++ and for a whole folder.

## 1. Build weld

You need the tools of [BUILDING.md](../BUILDING.md): on Linux GCC 16 or Clang 22, CMake 4.5, Ninja and vcpkg, or just
the [dev container](../BUILDING.md#dev-container); on Windows Visual Studio 2026, from its developer shell, with ccache.

```sh
git clone https://github.com/wohcam/weld
cd weld
cmake --preset gcc-release          # msvc-release on Windows
cmake --build --preset gcc-release
export PATH="$PWD/build/gcc-release/tools/weld:$PATH"
weld --version
```

## 2. Get two versions of a program

Any two builds of one program will do. Here, two releases of ripgrep:

```sh
mkdir try && cd try
curl -LO https://github.com/BurntSushi/ripgrep/releases/download/14.1.0/ripgrep-14.1.0-x86_64-unknown-linux-musl.tar.gz
curl -LO https://github.com/BurntSushi/ripgrep/releases/download/14.1.1/ripgrep-14.1.1-x86_64-unknown-linux-musl.tar.gz
tar -xzf ripgrep-14.1.0-x86_64-unknown-linux-musl.tar.gz
tar -xzf ripgrep-14.1.1-x86_64-unknown-linux-musl.tar.gz
cp ripgrep-14.1.0-x86_64-unknown-linux-musl/rg rg-old
cp ripgrep-14.1.1-x86_64-unknown-linux-musl/rg rg-new
ls -l rg-old rg-new
```

## 3. Make a patch

```sh
weld diff rg-old rg-new rg.weld
ls -l rg.weld
```

The patch is about a fifth of the size of the new program. `weld diff` checks its own patch before it returns: it
applies it and compares the result with `rg-new`.

## 4. Look inside

```sh
weld info rg.weld
```

`info` reads only the header. It shows the sizes and BLAKE3 hashes of both files, the chunks the new file is cut
into, `apply memory`, the memory that applying it front to back takes, and `executable-aware  yes`: `rg` is an ELF
program, so weld also coded it with its addresses moved as the new build's moved, and kept that patch because it was
smaller. See [Executables](explanation/executables.md).

## 5. Check and apply it

On the machine that receives the update, check the patch, then apply it:

```sh
weld verify --old rg-old rg.weld
weld apply rg-old rg.weld rg-rebuilt
cmp rg-new rg-rebuilt && echo same
```

`verify` checks every part of the patch, and with `--old` rebuilds the new file without keeping it. `apply` checks the
old file's hash as it reads it and the new file's as it writes it, and writes `rg-rebuilt` under a temporary name that
it renames only at the end. Try it on the wrong file:

```sh
weld apply rg-new rg.weld wrong
```

It fails with "the old file's size does not match the patch" and exit status 1, and writes nothing.

## 6. The same from C++

Make a project beside `try`:

```cmake
# CMakeLists.txt
cmake_minimum_required(VERSION 4.5)
project(updater LANGUAGES CXX)
find_package(weld CONFIG REQUIRED)
add_executable(updater main.cpp)
target_link_libraries(updater PRIVATE weld::weld)
```

```cpp
// main.cpp
#include <weld/weld.hpp>

#include <filesystem>
#include <print>

int main()
{
    if (const auto made = weld::diff_file("rg-old", "rg-new", "rg.weld", {}, {.overwrite = true}); !made) {
        std::println(stderr, "diff failed: {}", made.error().detail);
        return 1;
    }
    const auto info = weld::inspect_file("rg.weld");
    std::println("patch of {} bytes for a {}-byte file, {} bytes to apply", std::filesystem::file_size("rg.weld"),
                 info->new_size, info->memory);
    if (const auto applied = weld::apply_file("rg-old", "rg.weld", "rg-rebuilt", {}, {.overwrite = true}); !applied) {
        std::println(stderr, "apply failed: {} ({})", applied.error().detail, weld::error_name(applied.error().code));
        return 1;
    }
}
```

Install weld from step 1 (`cmake --install build/gcc-release --prefix ~/weld`) and configure with
`-DCMAKE_PREFIX_PATH="$HOME/weld;<weld>/build/gcc-release/vcpkg_installed/x64-linux"`, or use one of the other ways in
[Add weld to your build](how-to/add-to-your-build.md). Run it in `try`, where the two files are. Every call returns a
`std::expected`: a value, or a `weld::Error` with a code, the patch offset where it was found and a sentence for people.

## 7. A whole folder

```sh
weld tree-diff ripgrep-14.1.0-x86_64-unknown-linux-musl ripgrep-14.1.1-x86_64-unknown-linux-musl rg-tree.weld
cp -r ripgrep-14.1.0-x86_64-unknown-linux-musl install
weld tree-apply --backup install rg-tree.weld
weld rollback install
```

`tree-apply` builds the new files beside the old ones, checks them, and only then moves them into place, journaling its
progress; `--backup` keeps what it replaced in `install/.weld-update-<id>`, so `rollback` can put the old folder
back. Delete that folder to keep the update. See [Update a folder](how-to/update-a-folder.md).

## Next

- [Ship an update to a program](how-to/update-a-program.md): profiles, signatures and swapping files in an updater.
- [How weld works](explanation/how-weld-works.md).
- The [C++ API](reference/cpp-api.md) and the [`weld` command](reference/cli.md).
