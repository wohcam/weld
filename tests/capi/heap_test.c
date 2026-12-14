/* Counts every malloc of the process while the shared library diffs, applies and verifies buffers with an allocator
   of mapped pages set: it must make none. The file, in-place and tree calls also reach the C library's own heap (to
   open folders, for one), so for them it checks that every block the allocator hands out comes back to it. The
   program's own malloc family forwards to glibc's. */
#define _GNU_SOURCE
#include <weld/c.h>

#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

#ifdef __GLIBC__
extern void *__libc_malloc(size_t size);
extern void *__libc_calloc(size_t count, size_t size);
extern void *__libc_realloc(void *block, size_t size);
extern void *__libc_memalign(size_t alignment, size_t size);
extern void __libc_free(void *block);

static atomic_int counting;
static atomic_ulong heap_calls;

static void count(void)
{
	if (atomic_load(&counting) != 0) {
		atomic_fetch_add(&heap_calls, 1);
	}
}

void *malloc(size_t size)
{
	count();
	return __libc_malloc(size);
}

void *calloc(size_t n, size_t size)
{
	count();
	return __libc_calloc(n, size);
}

void *realloc(void *block, size_t size)
{
	count();
	return __libc_realloc(block, size);
}

void *aligned_alloc(size_t alignment, size_t size)
{
	count();
	return __libc_memalign(alignment, size);
}

void *memalign(size_t alignment, size_t size)
{
	count();
	return __libc_memalign(alignment, size);
}

int posix_memalign(void **out, size_t alignment, size_t size)
{
	count();
	*out = __libc_memalign(alignment, size);
	return *out != NULL ? 0 : ENOMEM;
}

void free(void *block)
{
	__libc_free(block);
}

/* Each block its own mapping, its size and the mapping's start kept in front of it. */
static atomic_llong live;

static void *map_allocate(void *context, size_t size, size_t alignment)
{
	size_t header = alignment < 2 * sizeof(void *) ? 2 * sizeof(void *) : alignment;
	size_t whole = size + header + alignment;
	unsigned char *raw;
	unsigned char *block;
	(void)context;
	raw = (unsigned char *)mmap(NULL, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (raw == MAP_FAILED) {
		return NULL;
	}
	block = raw + header + (alignment - (size_t)((uintptr_t)(raw + header) % alignment)) % alignment;
	memcpy(block - sizeof(void *), &raw, sizeof raw);
	memcpy(block - 2 * sizeof(void *), &whole, sizeof whole);
	atomic_fetch_add(&live, 1);
	return block;
}

static void map_deallocate(void *context, void *pointer)
{
	unsigned char *raw;
	size_t whole;
	(void)context;
	memcpy(&raw, (unsigned char *)pointer - sizeof(void *), sizeof raw);
	memcpy(&whole, (unsigned char *)pointer - 2 * sizeof(void *), sizeof whole);
	munmap(raw, whole);
	atomic_fetch_sub(&live, 1);
}

static int write_file(const char *path, const uint8_t *data, size_t size)
{
	FILE *file = fopen(path, "wb");
	int ok = file != NULL && fwrite(data, 1, size, file) == size;
	if (file != NULL && fclose(file) != 0) {
		ok = 0;
	}
	return ok;
}

static int holds(const char *path, const uint8_t *data, size_t size)
{
	FILE *file = fopen(path, "rb");
	int ok = file != NULL;
	size_t at = 0;
	uint8_t chunk[4096];
	while (ok) {
		const size_t got = fread(chunk, 1, sizeof chunk, file);
		if (got == 0) {
			break;
		}
		ok = at + got <= size && memcmp(chunk, data + at, got) == 0;
		at += got;
	}
	if (file != NULL) {
		fclose(file);
	}
	return ok && at == size;
}

static void start_count(void)
{
	atomic_store(&heap_calls, 0);
	atomic_store(&counting, 1);
}

/* Ends the count that start_count began before the call, and says whether the call failed or left a block of the
   allocator out. */
static int end_count(const char *what, int status, const weld_error *error)
{
	atomic_store(&counting, 0);
	printf("%s: %lu calls of the malloc family\n", what, atomic_load(&heap_calls));
	if (status != WELD_OK) {
		fprintf(stderr, "%s failed: %s\n", what, error->detail);
		return 1;
	}
	if (atomic_load(&live) != 0) {
		fprintf(stderr, "%s left %lld blocks out\n", what, (long long)atomic_load(&live));
		return 1;
	}
	return 0;
}

int main(void)
{
	enum { kSize = 1 << 20 };
	char folder[] = "/tmp/weld-heap-XXXXXX";
	char path[9][64];
	char command[64];
	uint8_t *old_data = (uint8_t *)malloc(kSize);
	uint8_t *new_data = (uint8_t *)malloc(kSize);
	uint8_t *rebuilt = (uint8_t *)malloc(kSize);
	weld_allocator allocator = {sizeof(weld_allocator), map_allocate, map_deallocate, NULL};
	weld_error error;
	uint32_t state = 7;
	size_t i;
	int threads;
	int failed = 0;
	if (old_data == NULL || new_data == NULL || rebuilt == NULL) {
		return 2;
	}
	for (i = 0; i < kSize; ++i) {
		state = state * 1103515245u + 12345u;
		old_data[i] = (uint8_t)((state >> 16) % 64);
	}
	memcpy(new_data, old_data, kSize);
	for (i = 777; i < kSize; i += 30011) {
		new_data[i] = (uint8_t)(new_data[i] + 1);
	}
	if (weld_set_allocator(&allocator) != WELD_OK) {
		fprintf(stderr, "weld_set_allocator failed\n");
		return 1;
	}
	for (threads = 1; threads <= 4; threads += 3) {
		weld_diff_options diff_options;
		weld_apply_options apply_options;
		weld_patch_info info;
		uint8_t *patch = NULL;
		size_t patch_size = 0;
		unsigned long calls;
		weld_diff_options_init(&diff_options, sizeof diff_options);
		diff_options.threads = threads;
		weld_apply_options_init(&apply_options, sizeof apply_options);
		apply_options.threads = threads;
		memset(&info, 0, sizeof info);
		info.size = sizeof info;
		atomic_store(&heap_calls, 0);
		atomic_store(&counting, 1);
		if (weld_diff_buffer(old_data, kSize, new_data, kSize, &patch, &patch_size, &diff_options, &error) !=
			    WELD_OK ||
		    weld_verify(patch, patch_size, &apply_options, &info, &error) != WELD_OK ||
		    weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize, &apply_options, &error) != WELD_OK) {
			atomic_store(&counting, 0);
			fprintf(stderr, "a call failed: %s\n", error.detail);
			return 1;
		}
		weld_free(patch);
		atomic_store(&counting, 0);
		calls = atomic_load(&heap_calls);
		printf("threads %d: %lu calls of the malloc family during diff, verify and apply\n", threads, calls);
		if (memcmp(rebuilt, new_data, kSize) != 0) {
			fprintf(stderr, "the new file differs\n");
			failed = 1;
		}
		/* Starting a thread lets glibc allocate its thread-local storage; weld itself allocates nothing there. */
		if (threads == 1 && calls != 0) {
			failed = 1;
		}
	}
	if (mkdtemp(folder) == NULL) {
		return 2;
	}
	{
		static const char *const names[9] = {"old",      "new",      "patch", "rebuilt",  "file",
						     "old-tree", "new-tree", "work",  "tree.weld"};
		for (i = 0; i < 9; ++i) {
			snprintf(path[i], sizeof path[i], "%s/%s", folder, names[i]);
		}
	}
	if (!write_file(path[0], old_data, kSize) || !write_file(path[1], new_data, kSize) ||
	    !write_file(path[4], old_data, kSize) || mkdir(path[5], 0700) != 0 || mkdir(path[6], 0700) != 0 ||
	    mkdir(path[7], 0700) != 0) {
		return 2;
	}
	{
		char a[96];
		char b[96];
		char c[96];
		snprintf(a, sizeof a, "%s/a.bin", path[5]);
		snprintf(b, sizeof b, "%s/a.bin", path[6]);
		snprintf(c, sizeof c, "%s/a.bin", path[7]);
		if (!write_file(a, old_data, kSize) || !write_file(b, new_data, kSize) ||
		    !write_file(c, old_data, kSize)) {
			return 2;
		}
		snprintf(b, sizeof b, "%s/b.bin", path[6]);
		if (!write_file(b, old_data, kSize)) {
			return 2;
		}
		start_count();
		failed |= end_count("diff_file", weld_diff_file(path[0], path[1], path[2], NULL, NULL, &error), &error);
		start_count();
		failed |= end_count("verify_file", weld_verify_file(path[2], path[0], NULL, NULL, &error), &error);
		start_count();
		failed |=
			end_count("apply_file", weld_apply_file(path[0], path[2], path[3], NULL, NULL, &error), &error);
		start_count();
		failed |=
			end_count("apply_in_place", weld_apply_in_place(path[4], path[2], NULL, NULL, &error), &error);
		start_count();
		failed |= end_count("diff_tree", weld_diff_tree(path[5], path[6], path[8], NULL, NULL, &error), &error);
		start_count();
		failed |= end_count("inspect_tree", weld_inspect_tree(path[8], NULL, NULL, &error), &error);
		start_count();
		failed |=
			end_count("verify_tree", weld_verify_tree(path[8], path[7], NULL, NULL, NULL, &error), &error);
		start_count();
		failed |= end_count("apply_tree", weld_apply_tree(path[7], path[8], NULL, NULL, &error), &error);
		snprintf(b, sizeof b, "%s/b.bin", path[7]);
		if (!holds(path[3], new_data, kSize) || !holds(path[4], new_data, kSize) ||
		    !holds(c, new_data, kSize) || !holds(b, old_data, kSize)) {
			fprintf(stderr, "a rebuilt file differs\n");
			failed = 1;
		}
	}
	snprintf(command, sizeof command, "rm -rf '%s'", folder);
	if (system(command) != 0) {
		failed = 1;
	}
	if (atomic_load(&live) != 0 || weld_set_allocator(NULL) != WELD_OK) {
		fprintf(stderr, "%lld blocks are still out\n", (long long)atomic_load(&live));
		failed = 1;
	}
	free(rebuilt);
	free(new_data);
	free(old_data);
	return failed;
}
#else
int main(void)
{
	return 77;
}
#endif
