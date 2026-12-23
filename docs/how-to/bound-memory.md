# Bound the memory

## Of apply

Every patch states the memory its apply needs. Read it before you commit to a patch, and set a limit:

```sh
weld info update.weld                      # "apply memory", in bytes, is what applying front to back takes
weld apply --memory 64 old.bin update.weld new.bin
```

```cpp
const auto info = weld::inspect_file("update.weld");   // info->memory
const auto applied = weld::apply_file("old.bin", "update.weld", "new.bin", {.memory_limit = 64 << 20});
```

A patch that states more than `memory_limit` is refused with `kLimits` before that memory is allocated. By default the
limit is three quarters of physical memory. Reading the patch front to back needs little: a decoder per codec, one group
of section streams, one chunk's old bytes and small buffers. Rebuilding chunks side by side needs the whole patch and
more, and is used only when it fits; an executable-aware patch also holds an address map and a bit per byte of old while
it finds old's fields. [Memory](../explanation/memory.md) has the details.

To make patches that apply in less memory:

- a smaller window (`--window-log 20`, 1 MiB) shrinks zstd's and LZMA2's decoders;
- `--codec lz4` decodes with almost no memory, for a larger patch;
- `--no-exe` drops the address map and the field search, for a larger patch of an executable.

## Of diff

`diff` holds both files and, for the general search, a suffix array of the old file's differing part. Give it a budget:

```sh
weld diff --memory 512 old.img new.img update.weld
```

```cpp
const auto made = weld::diff_file("old.img", "new.img", "update.weld", {.memory_budget = 512ull << 20});
```

With a budget, `diff` runs fewer threads and compression workers to stay within it; the patch is the same, but for the
max profile's. The budget is a target, not a ceiling: below what one thread and one worker need, `diff` uses more.
`diff_file` also maps the files and drops their pages from memory as it reads them, and when the two files are larger
together than the budget it cuts the search to fit, for a patch that then depends on the budget.
