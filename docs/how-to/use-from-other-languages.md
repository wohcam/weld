# Use weld from Python, Rust, C#, Go, Java, Node.js or Swift

Each binding in `bindings/` wraps the shared library, `weld::shared`. For Python, `pip install weld-patch` brings the
library along on the [systems it has wheels for](../reference/bindings.md#python-wheels). Everywhere else, until the
packages are on their registries, build the library and point the binding at it:

```sh
cmake --preset gcc-release -DWELD_BUILD_SHARED=ON
cmake --build --preset gcc-release
```

Java and Node.js also need their native part, which `-DWELD_TEST_BINDINGS=ON` builds into `build/gcc-release/bindings`.
The library is `build/gcc-release/src/libweld.so.1` (`weld-1.dll` on Windows, `libweld.1.dylib` on macOS).
[Bindings](../reference/bindings.md) says how each language finds it.

## Python

```python
import weld   # pip install weld-patch

patch = weld.diff(old_bytes, new_bytes, profile="max")
new_bytes = weld.apply(old_bytes, patch)
weld.apply_file("old.bin", "update.weld", "new.bin")
```

With a library of your own, `pip install ./bindings/python` from this repository installs the binding alone, and
`WELD_LIBRARY` names the library's file.

## Node.js

```js
const weld = require('weld-patch');

weld.diffAsync(oldData, newData).then((patch) => {
  const rebuilt = weld.apply(oldData, patch);
});
```

## Rust

```rust
let patch = weld::diff(&old, &new, &weld::DiffOptions::default())?;
let rebuilt = weld::apply(&old, &patch, &weld::ApplyOptions::default())?;
```

## C#

```csharp
byte[] patch = Weld.Delta.Diff(oldData, newData);
byte[] rebuilt = Weld.Delta.Apply(oldData, patch);
```

## Go

```go
patch, err := weld.Diff(ctx, old, next, nil)
rebuilt, err := weld.Apply(ctx, old, patch, nil)
```

## Java

```java
byte[] patch = weld.Weld.diff(oldData, newData, null);
byte[] rebuilt = weld.Weld.apply(oldData, patch, null);
```

## Swift

```swift
let patch = try Weld.diff(old, new)
let rebuilt = try Weld.apply(old, patch)
```

Every binding also offers the file, in-place and folder calls, progress and cancellation (in Node.js, of `diffAsync` and
`applyAsync` only); errors become the language's
own (`weld.WeldError`, `Result`, `WeldException`, `error`, and so on), carrying the code, the patch offset and the
detail.
