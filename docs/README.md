# weld documentation

## Tutorial

- [Ship your first update](tutorial.md): build weld, make a patch, check it, apply it, from the command line, from
  C++ and for a folder.

## How-to guides

- [Add weld to your build](how-to/add-to-your-build.md): as an installed package, with FetchContent or
  `add_subdirectory`.
- [Ship an update to a program](how-to/update-a-program.md)
- [Update a file in place](how-to/update-in-place.md), without room for a second copy
- [Update a folder](how-to/update-a-folder.md), with resume and rollback
- [Apply a patch as it downloads](how-to/apply-while-downloading.md)
- [Bound the memory](how-to/bound-memory.md) of apply and of diff
- [Cancel a call and show its progress](how-to/cancel-and-show-progress.md)
- [Resume an interrupted apply](how-to/resume-an-apply.md)
- [Use weld from C](how-to/use-from-c.md)
- [Use weld from Python, Rust, C#, Go, Java, Node.js or Swift](how-to/use-from-other-languages.md)

## Explanations

- [How weld works](explanation/how-weld-works.md)
- [Executables](explanation/executables.md): why programs get smaller patches
- [Compressed archives](explanation/compressed-archives.md): zip, APK, JAR and gzip members rebuilt bit for bit
- [Memory](explanation/memory.md): what apply and diff hold
- [Safety](explanation/safety.md): what weld guarantees on hostile input, and what it does not
- [Compatibility](explanation/compatibility.md): what 1.x keeps, and patches from before 1.0
- [Performance](explanation/performance.md): how weld compares with other tools, and how it was measured

## Reference

- [The `weld` command](reference/cli.md)
- [C++ API](reference/cpp-api.md)
- [C API](reference/c-api.md)
- [Errors](reference/errors.md)
- [Language bindings](reference/bindings.md)
- [The patch format](../FORMAT.md), to the byte
- [Building weld](../BUILDING.md): presets, options, the dev container and other platforms
- [Changelog](../CHANGELOG.md)
