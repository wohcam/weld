# C API

```cmake
target_link_libraries(app PRIVATE weld::c)       # the C interface, statically
target_link_libraries(app PRIVATE weld::shared)  # weld-1.dll, libweld.so.1 or libweld.1.dylib
```

`#include <weld/c.h>` is a C99 interface to the C++ API's calls, except those that read through callables.
`weld::shared`, built with `-DWELD_BUILD_SHARED=ON`, exports the `weld_` functions and nothing else; it is the interface
whose binary form stays stable across 1.x, and the one the language bindings load.

## Conventions

- Each call that can fail returns `WELD_OK` (0) or a `WELD_ERROR_` code (see [Errors](errors.md)) and, given a
  `weld_error *`, fills it in whole, on success too. The caller owns it; it has no size, so it may be passed
  uninitialized.
- Paths are UTF-8. A null result pointer asks for no result, and a null options pointer means the defaults.
- Options and results are structs that start with their own size, so that a program built against an older or a newer
  header keeps working. Every option field means its default when it is 0, so the flags that are on by default are
  negative in C (`no_executable_aware`, `no_transform_streams`, `no_verify_old`, `no_map_old`). Zero a struct and set
  its size, or call `weld_diff_options_init(&options, sizeof options)`, `weld_apply_options_init`,
  `weld_file_options_init`, `weld_in_place_options_init` or `weld_tree_options_init`, before setting fields.
- An options size below the struct's in 1.0.0, or above 4096, is `WELD_ERROR_INVALID_ARGUMENT`; a nonzero byte past
  the fields the library knows, or in a field named `reserved`, is `WELD_ERROR_UNSUPPORTED`. Set a result struct's
  size to its `sizeof`: on success the library writes the fields it knows that fit, zeroes the caller's bytes past
  them and stores their size; on failure it leaves the struct alone.
- Calls may run on several threads at once, `weld_set_allocator` aside. They may share what they only read, such as
  input buffers, paths, options and a `weld_cancel`; outputs, results, errors and callback contexts are each call's
  own.
- Callbacks run on weld's threads, the calling one among them, never after the call returns, and must return normally,
  without throwing, unwinding or jumping out.

## Functions

| Function | C++ |
|---|---|
| `weld_diff(old, old_size, new, new_size, write, context, options, error)` | `diff` with a sink: `write` receives the patch in order, once it is checked, and returns nonzero to fail the call with `WELD_ERROR_IO` |
| `weld_diff_buffer(old, old_size, new, new_size, &patch, &patch_size, options, error)` | `diff` into a buffer that `weld_free` releases |
| `weld_apply(old, old_size, patch, patch_size, out, out_size, options, error)` | `apply` into `out`, which must hold exactly the new size |
| `weld_apply_size(patch, patch_size, options, &new_size, error)` | The new size `weld_apply` needs, once it is within the memory apply may use: `WELD_ERROR_LIMITS` otherwise |
| `weld_inspect`, `weld_verify` | `inspect`, `verify` |
| `weld_diff_file`, `weld_apply_file`, `weld_apply_in_place`, `weld_inspect_file`, `weld_verify_file` | The file functions |
| `weld_diff_tree`, `weld_apply_tree`, `weld_rollback_tree`, `weld_inspect_tree`, `weld_verify_tree` | The folder functions; the tree's inner patch is reported in a `weld_patch_info` of its own |
| `weld_cancel_create`, `weld_cancel_request`, `weld_cancel_destroy` | A `std::stop_source`: options name it, and a request from any thread stops the calls that name it. Destroy it after they end |
| `weld_free` | Releases a buffer weld returned |
| `weld_version`, `weld_version_number`, `weld_format_version`, `weld_error_name` | The library's version as text and as major * 10000 + minor * 100 + patch, which may differ from the header's; the format version, 1 for every 1.x release; a code's name |
| `weld_set_allocator` | See below |

A progress callback (`weld_progress_fn`) that returns nonzero stops a call, which then fails with
`WELD_ERROR_CANCELLED` unless it finishes first.

## Allocator

`weld_set_allocator` sends every allocation the shared library makes from then on, the buffers it returns included,
to the caller's `allocate` and `deallocate`, or back to the C heap for null. Call it only while no other weld call runs
and nothing weld allocated is held, a `weld_cancel` included: it returns `WELD_ERROR_BUSY` when it finds memory weld
allocated still held. Only a shared library that carries its own C++ runtime, built on Windows with the static
runtime or on Linux, can send that runtime's allocations too; elsewhere, and in a program that links weld statically,
where weld uses the program's `operator new`, it returns `WELD_ERROR_UNSUPPORTED`. The C library's own functions that
weld calls, such as those that read a folder, keep to the C heap, and so does LZ4 where it is a Windows DLL, which
does not export the functions that take an allocator. `examples/allocator.c` shows one.

## Versions of the interface

A function added after 1.0.0 is marked in `c.h` by a comment line that reads `since 1.N`, and on Linux the shared
library puts it in the symbol version node `WELD_1.N`; the others are in `WELD_1.0`. A 1.x release may add error codes,
phases, profiles, codecs, executable formats and instruction sets, and fields at the end of the structs that start
with their size; `weld_error` and `weld_progress` stay as they are.
