# Compressed archives

A small change to a member of a zip, APK, JAR, NuGet package, wheel or `.tar.gz` changes all of that member's
compressed bytes after it, so a general diff sees most of the member as new.

`diff` finds the DEFLATE streams of zip and gzip members, codes the ones that changed inflated, against the old file
with the streams they copy from inflated, and gives each a recipe that rebuilds its exact bytes: the level of zlib's
deflate that made it and where the stream departs from it. That is nothing for a stream zlib made (most JAR, APK,
wheel and gzip files), and more for other deflaters, whose streams still come back exact. Executables inside the
members get [executable-aware coding](executables.md) of their own.

`apply` holds the old file's streams inflated rather than the files, and deflates the changed streams again as it writes
the new file, long ones in pieces side by side, which takes time. The balanced and max profiles first compare the
changed streams on their own the fast way, as they are and inflated. They inflate none when that would not save at least
a 64th of what the streams take as they are and about a 512th of the patch, and leave a stream as it is when it would
take about 2.5 times as many bytes inflated; `weld diff --no-streams` or `DiffOptions::transform_streams = false` turns
it off, and the fast profile, or a `diff_file` whose files are larger together than its memory budget, codes compressed
streams as they are.

The [Performance](performance.md) page has the sizes and times on public archives.

Patches that rebuild compressed streams cannot be applied in place.
