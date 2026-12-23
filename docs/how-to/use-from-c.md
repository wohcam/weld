# Use weld from C

```cmake
target_link_libraries(app PRIVATE weld::c)       # statically
target_link_libraries(app PRIVATE weld::shared)  # the shared library, built with -DWELD_BUILD_SHARED=ON
```

```c
#include <weld/c.h>

#include <stdio.h>
#include <stdlib.h>

int make_patch(const uint8_t *old_data, size_t old_size, const uint8_t *new_data, size_t new_size)
{
    weld_diff_options options;
    weld_diff_options_init(&options, sizeof options);   /* the defaults */
    options.profile = WELD_PROFILE_MAX;

    uint8_t *patch = NULL;
    size_t patch_size = 0;
    weld_error error;
    if (weld_diff_buffer(old_data, old_size, new_data, new_size, &patch, &patch_size, &options, &error) != WELD_OK) {
        fprintf(stderr, "diff failed: %s\n", error.detail);
        return 1;
    }
    /* ... store the patch ... */
    weld_free(patch);
    return 0;
}

int rebuild(const uint8_t *old_data, size_t old_size, const uint8_t *patch, size_t patch_size, uint8_t **out)
{
    weld_error error;
    uint64_t new_size = 0;
    if (weld_apply_size(patch, patch_size, NULL, &new_size, &error) != WELD_OK) {
        fprintf(stderr, "%s: %s\n", weld_error_name(error.code), error.detail);
        return 1;
    }
    *out = malloc((size_t)new_size);
    if (*out == NULL ||
        weld_apply(old_data, old_size, patch, patch_size, *out, (size_t)new_size, NULL, &error) != WELD_OK) {
        free(*out);
        return 1;
    }
    return 0;
}
```

- Every call that can fail returns `WELD_OK` or a `WELD_ERROR_` code, and most fill the `weld_error` you pass.
- Zero option structs and set their size, or call the `_init` function, before setting fields: every field means its
  default when it is 0, so the flags that are on by default are negative (`no_verify_old`, `no_map_old`, ...).
- `weld_apply_size` gives the buffer size `weld_apply` needs once the patch fits the memory apply may use.
- File and folder calls take UTF-8 paths: `weld_apply_file(old, patch, new, NULL, NULL, &error)`.
- To stop a call from another thread, create a `weld_cancel`, name it in the options, and call
  `weld_cancel_request`; destroy it after the calls end.

[C API](../reference/c-api.md) has every function and rule, including `weld_set_allocator`, which sends the shared
library's allocations to your own allocator (`examples/allocator.c`).
