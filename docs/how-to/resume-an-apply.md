# Resume an interrupted apply

An apply into a new file that fails or is cancelled normally leaves nothing behind, and one that crashes leaves only a
temporary file, `new.bin.weld-<process>-<number>.tmp`, which you can delete. With `resume`, it keeps what it wrote, and
the next apply of the same patch keeps the parts that are already right.

```sh
weld apply --resume old.bin update.weld new.bin
```

```cpp
const auto applied = weld::apply_file("old.bin", "update.weld", "new.bin", {}, {.resume = true});
```

`apply_file` then writes the new file as `new.bin.weld-partial` and keeps that file when it fails. When the file is
there already, it keeps those of its chunks that match the patch's chunk hashes instead of rebuilding them; on success
it renames the file to `new.bin`.

Only a patch of several chunks that states their hashes (one of more than 2 MiB of new file and 4 KiB of patch that
rebuilds no compressed streams), rebuilt side by side within the memory limit on Linux or Windows (with `map_old` on and
more than one thread, the defaults), reuses chunks; elsewhere the apply starts over, still writing to the
`.weld-partial` file. A kept chunk is checked against the patch as if it were rebuilt, and the new file's hash at the
end, so a damaged partial file costs time, never a wrong result.

An in-place apply and a folder update go on after a stop without any option: see
[Update a file in place](update-in-place.md) and [Update a folder](update-a-folder.md).
