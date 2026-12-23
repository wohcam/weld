# Ship an update to a program

You build each release of a program, and want your users to download a patch from the version they have instead of
the whole new version.

## On your build machine

Make one patch per version you still update from:

```sh
weld diff --max app-1.4.exe app-1.5.exe app-1.4-to-1.5.weld
```

A patch is made once and applied many times, so the max profile, which spends diff time for the smallest patch, is
usually right here. For executables and the archives an app ships in (zip, APK, JAR, NuGet, wheels, `.tar.gz`) weld
uses its executable-aware and archive-aware codings by itself where they make the patch smaller; `weld info` shows what
it chose.

Check each patch before you publish it, against the old file it will be applied to:

```sh
weld verify --old app-1.4.exe app-1.4-to-1.5.weld
```

Publish the patch with a signature, or over a channel you trust: weld checks that a patch rebuilds what the patch says
it rebuilds, not that the patch came from you (see [Safety](../explanation/safety.md)).

## In your updater

```cpp
#include <weld/weld.hpp>

// After the patch's signature is checked.
const auto info = weld::inspect_file("app-1.4-to-1.5.weld");
if (!info || info->new_size > free_disk_space()) {
    return;  // not this patch, or no room for it
}
const auto applied = weld::apply_file("app.exe", "app-1.4-to-1.5.weld", "app.exe.new",
                                      {.memory_limit = 256 << 20});
if (!applied) {
    report(applied.error());  // kOldMismatch: the installed file is not 1.4
    return;
}
// Swap app.exe.new into place the way your platform allows, for example at the next start.
```

`apply_file` writes `app.exe.new` under a temporary name and renames it only when the new file's hash matches, so a
failed or interrupted apply never leaves a half-written `app.exe.new`. The installed file is read as it is, never
changed.

- To avoid a second copy on disk, rebuild the file over itself: see [Update a file in place](update-in-place.md).
- To update a whole install folder at once, with rollback: see [Update a folder](update-a-folder.md).
- To apply while the patch downloads: see [Apply a patch as it downloads](apply-while-downloading.md).
- To keep apply within a memory budget on small devices: see [Bound the memory](bound-memory.md).
