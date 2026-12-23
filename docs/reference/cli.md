# The `weld` command

```text
weld diff <old> <new> <patch>          write a patch that turns old into new
weld apply <old> <patch> <new>         rebuild new from old and the patch
weld apply --in-place <file> <patch>   rebuild new over old in its place, journaled
weld info <patch>                      show what a patch holds
weld verify <patch>                    check a patch as far as it can be without old
weld tree-diff <old> <new> <patch>     write a patch that turns the folder old into the folder new
weld tree-apply <folder> <patch>       update the folder, journaled
weld tree-verify <patch>               check a tree patch as far as it can be without the old folder
weld rollback <folder>                 undo the folder's unfinished update, or a finished one kept with --backup
```

The exit status is 0 on success, 1 on failure with one line on standard error, and 2 on bad usage. An output file
that exists is refused unless `--force` is given. `weld info` reads tree patches too. Every option may be given
anywhere on the line; one that does not concern the command is ignored, but for `--in-place`, which only `apply` takes.

## Options

| Option | Commands | Effect |
|---|---|---|
| `--force` | diff, apply, tree-diff | Replace an existing output file |
| `--in-place` | apply | Rebuild the new file over the old one, with a journal beside it |
| `--fast` | diff, tree-diff | Look for copies at a sample of both files' positions instead of through a suffix array, and code executables and compressed streams the general way: a larger patch in a fraction of the time |
| `--max` | diff, tree-diff | Code executables against the old file as predicted until two patches in a row are no smaller, eight at most, with LZMA2: the smallest patch, in up to a few times the time |
| `--codec NAME` | diff, tree-diff | `zstd` (the default), `lzma2` (smaller, slower; the default with `--max`), `lz4` (larger, faster to apply) or `raw` |
| `--level N` | diff, tree-diff | Compression level, 1 to 22 (default 19; with `--fast` 3, and up to 12 for small parts of a patch; 22 with `--max`) |
| `--window-log N` | diff, tree-diff | The window or dictionary, as a power of two from 10 to 31 (default 23) |
| `--threads N` | every diff, apply and verify command | Threads, 0 for every core (the default). The patch and the new file are the same for any count |
| `--memory MIB` | every diff, apply and verify command | For diff a target it aims for but may exceed; for apply a limit: a patch that states more is refused before that memory is allocated. 0 is the default (no budget for diff, three quarters of physical memory for apply) |
| `--no-exe` | diff, tree-diff | Code executables the general way only |
| `--no-streams` | diff, tree-diff | Leave the compressed members of zip and gzip files as they are |
| `--no-map-old` | apply | Read the old file without a memory mapping (only Linux and Windows map it) |
| `--resume` | apply | Keep an unfinished new file as `<new>.weld-partial`, and on Linux and Windows keep the chunks of it that match the next time |
| `--scratch-limit MIB` | apply --in-place | Refuse a patch whose journal would take more disk than this, before anything is written (0, the default, for no limit) |
| `--flush` | every command that writes | Flush what is written to disk before reporting success, and at each step in place or of a folder update |
| `--old PATH` | verify, tree-verify | Also rebuild the new file from this old file, or check this old folder, keeping nothing |
| `--backup` | tree-apply | Keep what the update replaces until `rollback` undoes it or its folder is deleted |
| `--times` | tree-diff | Record the modification times of the files the update adds or changes; tree-apply then sets them |
| `--version` | | Print the version |
| `--help`, `-h` | | Print the usage |
| `--` | | End the options: the arguments after it are names, even if they start with `-` |

## `weld info`

Prints the wire version, the old and new sizes and BLAKE3 hashes (16 bytes of each for a patch under 4 KiB), the number
of chunks, the memory applying it front to back takes and whether the patch is executable-aware. An executable-aware
patch also shows its prediction rules, old's format and instruction set (and how many executables it reads inside old),
the blocks of its address map and how many of old's fields apply rewrites; a patch of an archive shows how many
compressed streams apply rebuilds. A tree patch shows how many new files are kept, copied and rebuilt, the new folders
and links, the entries it removes, the old files it reads, and then its inner patch. The text is for people and may
change in any release. `weld verify` and `weld tree-verify` print the same once the patch is checked.
