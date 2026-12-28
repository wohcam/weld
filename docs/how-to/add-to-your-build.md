# Add weld to your build

weld needs a C++23 compiler (MSVC 14.51 from Visual Studio 2026, GCC 16 or Clang 22) and CMake 4.5, and links BLAKE3,
liblzma, LZ4, xxHash and zstd, which must be version 1.6.0. Each way below gives you the targets `weld::weld` (the C++
library), `weld::module` (`import weld;`, with Ninja), `weld::c` (the C interface, statically) and, when built with
`-DWELD_BUILD_SHARED=ON`, `weld::shared`.

## As an installed package

Build and install weld once, then find it like any other package:

```sh
git clone https://github.com/wohcam/weld
cd weld
cmake --preset gcc-release            # or msvc-release; see BUILDING.md
cmake --build --preset gcc-release
cmake --install build/gcc-release --prefix <prefix>
```

```cmake
find_package(weld 1.0 CONFIG REQUIRED)
target_link_libraries(app PRIVATE weld::weld)
```

Configure your project with `-DCMAKE_PREFIX_PATH=<prefix>` and with weld's dependencies findable too: the folder
`build/gcc-release/vcpkg_installed/<triplet>` of the weld build holds them. weld is a static library, so build it with
the same compiler, standard library and runtime linkage as your program. On Windows the presets link the static CRT
(`x64-windows-static`); a program that uses the DLL CRT, CMake's default, configures weld without the presets, with
vcpkg's `x64-windows` triplet.

## With FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(weld GIT_REPOSITORY https://github.com/wohcam/weld GIT_TAG v1.0.1)
FetchContent_MakeAvailable(weld)
target_link_libraries(app PRIVATE weld::weld)
```

weld then finds its dependencies with `find_package`, so give your project a vcpkg manifest that lists them and
configure it with vcpkg's toolchain file:

```json
{
  "dependencies": ["blake3", "liblzma", "lz4", "xxhash", "zstd"]
}
```

or install them from your system's packages. As a subproject weld builds neither its tests nor its tool, and its
warnings are not errors.

## With add_subdirectory

Copy weld into your tree or add it as a git submodule, then:

```cmake
add_subdirectory(third_party/weld)
target_link_libraries(app PRIVATE weld::weld)
```

The dependencies are found as with FetchContent.

## Through a package manager

The vcpkg registry [vcpkg-ports](https://github.com/wohcam/vcpkg-ports) has weld; its README says how to use it. A
Conan recipe is planned.

## Check that it works

```cpp
#include <weld/weld.hpp>
#include <print>

int main()
{
    std::println("weld {}", weld::version());
}
```
