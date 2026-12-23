# Safety

weld is written to apply patches that may be damaged or made up, from a download or a pipe, within limits set up front.

## What weld guarantees

- **Every rule is checked.** A patch that breaks any rule of `FORMAT.md`, a field out of range, a section longer than
  its chunk, a copy outside the old file, is refused with `kInvalidPatch` before or while it applies. `weld::verify`
  checks everything that does not need the old file without applying anything.
- **Memory is bounded before it is used.** The header states the memory its apply needs; a patch that states more than
  `ApplyOptions::memory_limit` is refused with `kLimits` before that memory is allocated. A tree patch's manifest is
  charged against the same limit as it is read.
- **Output is bounded.** The output never receives more than the new size the header states, and on error what it
  received is to be discarded.
- **Results are checked.** Each chunk's hash and the new file's BLAKE3 hash are always checked, and the old file's
  hash as it is read unless `verify_old` is off, so a patch for another old file fails with `kOldMismatch` and a wrong
  result with `kNewMismatch`.
- **Files are replaced whole.** `apply_file` and `diff_file` write under a temporary name and rename on success.
  `apply_in_place` and `apply_tree` journal their progress, so that calling them again after a crash goes on, and with
  `flush` a power loss cannot lose what the journal records.
- **Folder updates stay inside the folder.** `apply_tree` never follows a link or a Windows junction inside the
  folder, refuses paths that would leave it or that are empty, absolute, hold `..` or control characters, and on
  Windows refuses device names and the characters Windows forbids. `diff_tree` refuses links whose target leaves the
  tree.
- **A truncated old file is an error, not a crash.** On Linux a memory-mapped old file that shrinks during apply raises
  `SIGBUS`, which weld turns into an error for its own mappings.

## What weld does not do

weld checks that a patch rebuilds what the patch itself says it rebuilds. It does not know whether you should trust the
patch: someone who can hand you a patch can hand you any new file. Check where a patch comes from before applying it,
for example with a signature over the patch or over the new file's hash, which `inspect` reports before anything is
applied.

## How it is tested

CI runs, on every push:

- the unit tests under AddressSanitizer (MSVC and Clang), UndefinedBehaviorSanitizer and ThreadSanitizer (Clang),
  and with the standard library's precondition checks on in debug builds;
- 15 libFuzzer targets, among them apply, inspect, diff and apply round trips, the readers of PE, ELF, Mach-O,
  WebAssembly, DEX and .NET IL, the ARM64 decoder, the deflate transform and the tree manifest, from seed corpora in
  `tests/fuzz/corpus`;
- clang-tidy with warnings as errors, and builds on Windows, Linux (glibc and musl, x64, arm64, RISC-V), macOS,
  FreeBSD, Android and WebAssembly.

To report a vulnerability, see [`SECURITY.md`](../../SECURITY.md).
