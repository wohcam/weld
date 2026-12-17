# Apply a patch as it downloads

Every patch of one file can be applied front to back, reading the patch once and writing the new file in order, so you
can start before the download ends and never hold the whole patch.

```cpp
#include <weld/weld.hpp>

OldFile old_file("app-1.4.exe");    // size() and read(offset, span), below
std::ofstream new_file("app-1.5.exe", std::ios::binary);

auto read_patch = [&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
    return download.read_some(buffer);  // the bytes received, 0 at the end, std::nullopt on failure
};
auto write_new = [&](std::span<const std::byte> data) {
    new_file.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    return new_file.good();
};

const auto applied = weld::apply(old_file, read_patch, write_new, {.memory_limit = 64 << 20});
```

- The **old file** is any object with `size()` returning an unsigned integer and `read(offset, span)` returning exactly
  `bool`: fill the whole span from the offset, or return false.
- The **patch** is a callable that fills a span and returns exactly `std::optional<std::size_t>`: the bytes read, 0 at
  the end, or no value when reading failed. It may return fewer bytes than asked for.
- The **output** is a callable that takes a span and returns exactly `bool`.

The exact return types are checked at compile time, so that a status code such as -1 cannot read as success. The
callables are called on the calling thread, one at a time; one that throws counts as a failed read or write.

The new file's hash is checked as it is written, so on an error discard what was written. Before anything is
allocated, `apply` reads the header and refuses with `kLimits` a patch that needs more than `memory_limit` (see
[Memory](../explanation/memory.md)); after that, memory does not grow with the patch.

`examples/stream_apply.cpp` is a complete program that applies a patch from a file or from standard input (`-`),
reporting progress; the `weld` tool reads patches from files only.
