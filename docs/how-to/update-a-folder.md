# Update a folder

A tree patch turns one folder into another: an install folder from one release to the next, say.

```sh
weld tree-diff app-1.4 app-1.5 app-1.4-to-1.5.weld       # on your build machine
weld tree-verify --old /opt/app app-1.4-to-1.5.weld      # does it fit this install?
weld tree-apply --backup /opt/app app-1.4-to-1.5.weld    # update it, keeping what it replaces
weld rollback /opt/app                                   # undo it, if your own checks fail
```

## What a tree patch holds

Files, folders and symbolic links, with their POSIX permissions where diff runs on POSIX, the read-only, hidden and
system attributes where it runs on Windows, the holes of sparse files on Linux and Windows, and with `--times`
(`TreeOptions::times`) modification times. A file that stays at its place is only named; a file equal to another, of
either folder, is a copy of it; the others are rebuilt by one inner patch from the old files the update changes or
removes, joined, so that what moves between files, renamed files with edits, executables and zip members are all
found. Entries the patch does not name stay as they are.

## What the update does

`apply_tree` builds every new or changed file in `<folder>/.weld-update-<id>/` and checks it, then moves the old
entries away and the new ones into place, recording each phase there. Should it stop, calling it again with the same
patch goes on. `rollback_tree` undoes it as long as it has not begun moving entries without a backup; with `backup`
(`--backup`) it keeps what was replaced until `rollback_tree` undoes the update or the update's folder is deleted. With
`flush` each step reaches the disk before the next.

The update never follows a link or a Windows junction inside the folder and refuses paths that would leave it, and
`diff_tree` refuses links whose target leaves the tree.

## In an updater

`examples/update_folder.cpp` is a complete updater: it checks the patch against the folder, applies it with a backup,
runs its own check of the result, and rolls back when that fails.

```cpp
if (const auto checked = weld::verify_tree(patch, folder); !checked) {
    return fail("the patch does not fit this folder", checked.error());
}
if (const auto applied = weld::apply_tree(folder, patch, {}, {.backup = true}); !applied) {
    if (!weld::rollback_tree(folder)) {
        // Applying the same patch again later goes on where it stopped.
    }
    return fail("update failed", applied.error());
}
if (!my_app_starts(folder)) {
    return weld::rollback_tree(folder).has_value() ? 1 : 3;
}
// Delete <folder>/.weld-update-<id> to drop the backup.
```

## What it costs

On six public application releases (the embeddable Python for Windows, Node.js for Windows and for Linux, Go, VS Code
and Electron) the patch was 1.4 to 4.5 times smaller than hdiffz's in its folder mode on five and 2% larger on VS
Code; diff took less time on four of them and the update less time on four. hdiffz's folder mode does not keep
symbolic links. These figures were measured with [weld-benchmark](https://github.com/wohcam/weld-benchmark) during
development, on releases beyond its public pairs.
