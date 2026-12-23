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

The journal takes only what step 2 saves, which `scratch_limit` bounds. The apply rebuilds the new file twice, once to
check it and once to write it, so it takes longer than an apply into a second file, and longer still with `flush`.

Patches that rebuild zip and gzip streams (see [Compressed archives](../explanation/compressed-archives.md)) cannot
be applied in place; `apply_in_place` refuses them with `kUnsupported`. Make such a patch with
`weld diff --no-streams` if it must be applied in place.
