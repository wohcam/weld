# Cancel a call and show its progress

Every diff and apply call takes a `std::stop_token` and a progress callback in its options.

```cpp
std::stop_source stop;   // stop.request_stop() from any thread, a Cancel button say

const weld::ApplyOptions options{
    .stop = stop.get_token(),
    .progress = [&](const weld::Progress &p) { show(p.phase, p.done, p.total); },
};
const auto applied = weld::apply_file("old.bin", "update.weld", "new.bin", options);
if (!applied && applied.error().code == weld::ErrorCode::kCancelled) {
    // stopped: nothing was left at new.bin
}
```

## Progress

`weld::Progress{phase, done, total}`: `done` rises within a phase. The bytes of a patch of an archive are counted
with its streams inflated.

| Call | Phases | Counts |
|---|---|---|
| `diff`, `diff_file` | `kSearch` and `kEncode` for each patch it tries, then `kCheck` | bytes of the new file |
| `apply`, `verify` with the old file, `apply_file` | `kRebuild`, at least every MiB or chunk | bytes of the new file |
| `apply_in_place` | `kRebuild`, then `kWrite` | bytes of the new file |
| `diff_tree` | `kScan`, then those of `diff` | entries of the trees, then bytes |
| `apply_tree` | `kRebuild`, `kStage`, `kCommit` | bytes of the files it rebuilds, then entries |

The callback runs on weld's threads, the calling one among them, never twice at once for one call and never after it
returns. An exception it throws is ignored, so keep it short and hand the numbers to your UI thread.

## Stopping

A stop is checked between chunks, streams, files and phases, so a call stops soon after it is asked to and fails with
`kCancelled`; one that finishes first succeeds. `apply_tree` does not stop once it has begun moving entries into place,
so that a folder is never left half moved. Outputs are left as a failed call leaves them: a file output is deleted, a
stream output is to be discarded, and an in-place or folder update goes on when called again.

In C, a progress callback that returns nonzero stops the call, and so does `weld_cancel_request` on a `weld_cancel`
that the options name, from any thread. The bindings offer the same in their languages' terms.
