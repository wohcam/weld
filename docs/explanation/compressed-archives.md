# Compressed archives

A small change to a member of a zip, APK, JAR, NuGet package, wheel or `.tar.gz` changes all of that member's
compressed bytes after it, so a general diff sees most of the member as new.

`diff` finds the DEFLATE streams of zip and gzip members, codes the ones that changed inflated, against the old file
with its streams inflated, and gives each a recipe that rebuilds its exact bytes: the level of zlib's deflate that made
it and where the stream departs from it. That is nothing for a stream zlib made (most JAR, APK, wheel and gzip files),
and more for other deflaters, whose streams still come back exact. Executables inside the members get
[executable-aware coding](executables.md) of their own.

`apply` holds the old file's streams inflated rather than the files, and deflates the changed streams again as it
writes the new file, long ones in pieces side by side, which costs some tenths of a second on an APK. `diff` keeps this patch only when it is smaller, and the balanced and
max profiles try it when the changed streams' bytes add up to at least a 64th of the general patch, the most coding
them inflated could save being about their size; `weld diff --no-streams` or `DiffOptions::transform_streams = false`
turns it off, and the fast profile, or a `diff_file` whose files are larger together than its memory budget, codes
compressed streams as they are.

On 17 public updates of F-Droid apps, NuGet packages, Maven JARs and `.tar.gz` sources the patch was 4 to 190 times
smaller than with the members left as they are, and smaller than hdiffz's by as much. These figures were measured with
[weld-benchmark](https://github.com/wohcam/weld-benchmark) during development, on corpora beyond its public pairs;
its published run is on the [Performance](performance.md) page.

Patches that rebuild compressed streams cannot be applied in place.
