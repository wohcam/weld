# Update a file in place

When there is no room for a second copy of a large file, rebuild the new file over the old one:

```sh
weld apply --in-place --scratch-limit 64 --flush game.pak update.weld
```

```cpp
const auto applied = weld::apply_in_place("game.pak", "update.weld", {},
                                          {.scratch_limit = 64 << 20, .flush = true});
```

It needs disk for a journal beside the file (`game.pak.weld-journal`, or `InPlaceOptions::journal`) rather than for a
second copy.

## What happens

1. Before it writes anything, `apply_in_place` rebuilds the whole new file from the untouched old one and checks its
   hashes, so a wrong patch or old file leaves the file as it was.
2. It saves in the journal the old bytes that no write order can keep (where chunks read each other's places), those
   a chunk reads from its own place, and the changed fields of an executable-aware patch's old file.
   `scratch_limit` refuses a patch whose journal would be larger, with `kLimits`, before anything is written.
3. It writes the patch's chunks in an order where each chunk reads the old bytes it needs before another overwrites
   them, recording each chunk in the journal once it is written.
4. On success it deletes the journal.

## If it stops

Should the apply stop for any reason, a crash, a full disk or a cancellation among them, call it again with the same
patch: it goes on from the journal. Until then the file is neither old nor new, so do not use it. With `flush`, every
step reaches the disk before the next, which surviving a power loss needs.

## What it costs

On the 15 file pairs of [weld-benchmark](https://github.com/wohcam/weld-benchmark) during development, the journal
took 1.6 to 4.0 MB: 1.9% to 5% of the new file from about 50 MB up (3.4 MB for the 83 MB `node.exe`), and on smaller
files about the 2 MiB of one chunk's own reads. The apply took 1.8 to 4 times as long as an apply into a second file,
and 3.5 to 13 times with `flush`.

Patches that rebuild zip and gzip streams (see [Compressed archives](../explanation/compressed-archives.md)) cannot
be applied in place; `apply_in_place` refuses them with `kUnsupported`. Make such a patch with
`weld diff --no-streams` if it must be applied in place.
