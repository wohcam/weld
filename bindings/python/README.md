# weld-patch

Binary diff and patch for Python: ship your users only what changed between two versions of your software.

weld makes a patch that turns an old file, or a whole folder, into the new one. It looks inside programs and the
archives they ship in, so its patches come out over a third smaller than bsdiff's, HDiffPatch's or zstd's on real
releases ([the comparison](https://github.com/wohcam/weld#how-it-compares)), and it works on any other pair of files
too. Every patch states the hashes of both files, and applying one is safe even when it comes from somewhere you don't
trust.

This package is the Python binding of [weld](https://github.com/wohcam/weld), a C++ library, with the library built in.

## Install

```sh
pip install weld-patch
```

The package is imported as `weld`. (The PyPI project named `weld` is a different one.)

There are wheels for Python 3.9 or newer on x64 and ARM64:

- Windows
- Linux with glibc 2.28 or newer (pip must be 20.3 or newer)
- macOS 15 or newer, on Apple silicon only

On other systems, [build the
library](https://github.com/wohcam/weld/blob/main/docs/how-to/use-from-other-languages.md) and install the binding from
the repository.

## Use

```python
import weld

# Bytes, or any other buffer
patch = weld.diff(old, new)
rebuilt = weld.apply(old, patch)

# Files
weld.diff_file("app-1.4.exe", "app-1.5.exe", "update.weld")
weld.apply_file("app-1.4.exe", "update.weld", "app-1.5.exe")

# Folders: the patch updates the folder in place, and the update can be rolled back
weld.diff_tree("app-1.4", "app-1.5", "update.weld")
weld.apply_tree("app", "update.weld", backup=True)
weld.rollback_tree("app")
```

- `diff` and `diff_file` take `profile="fast"`, `"balanced"` (the default) or `"max"`.
- `apply_in_place` updates a file without room for a second copy.
- `inspect` and `verify`, with their `_file` and `_tree` forms, read and check a patch without applying it.
- A call that fails raises `weld.WeldError`, with a `code` from `weld.ErrorCode`.
- `progress=` takes a function that is called with a `weld.Progress` and stops the call by returning `True`; `cancel=`
  takes a `weld.Cancel`, whose `request()` stops the call from another thread.
- Calls release the GIL while weld works, and use every core unless `threads=` says otherwise.

The [documentation](https://github.com/wohcam/weld/blob/main/docs/README.md) explains how weld works, the memory it
needs, what it guarantees on hostile input and which versions read which patches.

## Licence

MIT. The library in the wheels contains BLAKE3, liblzma, LZ4, xxHash and zstd, whose licences are in the wheel's
`licenses` folder.
