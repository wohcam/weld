# Errors

A call that fails returns a `weld::Error` (in C, a `WELD_ERROR_` code and a `weld_error`). It holds:

- `code`, one of the codes below;
- `offset`, the bytes of the patch read when the error was found, 0 when the patch is not involved;
- `system_error`, the code of the system call that failed (`GetLastError` on Windows, `errno` elsewhere), or 0;
- `detail`, a sentence for people. Its text may change in any release; do not parse it.

`weld::error_name(code)` (`weld_error_name` in C) names a code.

| Code | C | Means |
|---|---|---|
| `kInvalidPatch` | `WELD_ERROR_INVALID_PATCH` | The patch breaks a rule of `FORMAT.md`: it is damaged, cut short or made up |
| `kUnsupported` | `WELD_ERROR_UNSUPPORTED` | The patch is of a version, or uses a codec, executable format or rule, this release does not know; or the call asks for something this build or system does not offer |
| `kLimits` | `WELD_ERROR_LIMITS` | The patch needs more memory than the limit allows, or an in-place journal more disk than `scratch_limit` |
| `kOldMismatch` | `WELD_ERROR_OLD_MISMATCH` | The old file, or folder, is not the one the patch was made from |
| `kNewMismatch` | `WELD_ERROR_NEW_MISMATCH` | What the patch rebuilt does not match the hashes it states |
| `kIo` | `WELD_ERROR_IO` | A read or write failed, of a file or of a callable; a callable that throws counts as one |
| `kExists` | `WELD_ERROR_EXISTS` | The output exists and overwriting was not asked for; or the folder or file holds another update that is unfinished, being rolled back or, for a folder, kept with its backup |
| `kCancelled` | `WELD_ERROR_CANCELLED` | A stop was requested before the call finished |
| `kOutOfMemory` | `WELD_ERROR_OUT_OF_MEMORY` | An allocation failed |
| `kInvalidArgument` | `WELD_ERROR_INVALID_ARGUMENT` | An argument is out of range, such as a level of 23 or an output that is one of the inputs |
| `kBusy` | `WELD_ERROR_BUSY` | `weld_set_allocator` was called while calls ran or memory weld allocated was held |
| `kInternal` | `WELD_ERROR_INTERNAL` | An exception inside weld that is neither out of memory nor an I/O error |

An exception inside weld is out of memory for `std::bad_alloc` and `std::length_error`, an I/O error for
`std::system_error`, and `kInternal` for anything else. A 1.x release may add codes: handle a code you do not know as
a failure.

When a patch has several faults, which one is reported is not fixed beyond what `FORMAT.md` says.
