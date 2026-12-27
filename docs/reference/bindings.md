# Language bindings

`bindings/` holds bindings over the shared library, `weld::shared`, built with `-DWELD_BUILD_SHARED=ON`. Each finds
the library through an environment variable or the system's usual search, takes buffers without copying them where
its language allows, turns errors into the language's own, and offers progress and cancellation (Node.js in its
asynchronous calls). Each offers the C
API's calls under its language's names: diff, apply, inspect and verify on buffers, the file calls, the in-place call
and the folder calls.

| Language | Package | Finds the library | Notes |
|---|---|---|---|
| Python | `weld-patch`, imported as `weld` | `WELD_LIBRARY`, else beside the package, else the system's search | ctypes; calls release the GIL while weld works; the wheels on PyPI carry the library |
| Rust | `weld-patch`, used as `weld` | links `weld` (`weld_shared` on Windows) from `WELD_LIB_DIR` or the linker's search | |
| C# | `Weld.Patch`: class `Weld.Delta` (.NET 8) | `WELD_LIBRARY`, else the usual search for the file of major version 1 | |
| Go | `github.com/wohcam/weld/bindings/go` | cgo: `CGO_CFLAGS=-I<include folder of a build or install>`, `CGO_LDFLAGS=-L<folder of the library>` | Calls take a `context.Context` for cancellation; not on MSVC builds |
| Java | `weld.Weld` (JNI) | `WELD_JNI_LIBRARY`, else `System.loadLibrary("weld_jni")` | |
| Node.js | `weld-patch` | `WELD_NODE_ADDON`, else `build/weld.node` in the package's folder | N-API; `diffAsync` and `applyAsync` return promises |
| Swift | `Weld` (SwiftPM) | `swift build -Xcc -I<include folder> -Xlinker -L<folder of the library>` | |

With `-DWELD_TEST_BINDINGS=ON`, ctest runs the tests of each binding whose toolchain is installed (label
`bindings`). CI runs every binding on Linux, and the Node.js addon on Windows and macOS too: on Windows it links
against an import library of `node.exe` made from `bindings/js/node.def` and needs only the Node-API headers
(`-DWELD_NODE_API=<folder>`, or node-gyp's cache).

PyPI carries the [Python wheels](#python-wheels); the other registries do not carry their packages yet. Until they do,
and for Python on systems without a wheel, build the shared library and the binding from this repository.

## Python wheels

PyPI has wheels of `weld-patch` for Python 3.9 or newer. A wheel's version is that of the library in it.

| System | Processors | Needs |
|---|---|---|
| Windows | x64, ARM64 | |
| Linux | x64, ARM64 | glibc 2.28 or newer, pip 20.3 or newer |
| macOS | Apple silicon | macOS 15 or newer |
