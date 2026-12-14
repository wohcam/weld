/* NOLINTBEGIN: C, whose names and declarations the C++ checks do not fit. */
#include <weld/c.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int ok, const char *what, int line)
{
	if (!ok) {
		fprintf(stderr, "c99_test.c:%d: %s\n", line, what);
		++failures;
	}
}

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)

typedef struct buffer {
	uint8_t *data;
	size_t size;
} buffer;

static int append(void *context, const uint8_t *data, size_t size)
{
	buffer *out = (buffer *)context;
	uint8_t *grown = (uint8_t *)realloc(out->data, out->size + size + 1);
	if (grown == NULL) {
		return 1;
	}
	memcpy(grown + out->size, data, size);
	out->data = grown;
	out->size += size;
	return 0;
}

static int stop_at_once(void *context, const weld_progress *progress)
{
	int *calls = (int *)context;
	(void)progress;
	++*calls;
	return 1;
}

/* An allocator over malloc that counts what it has out; one thread uses it at a time, as the calls run on one. */
typedef struct counted {
	long long live;
	unsigned long long calls;
	size_t least_alignment;
} counted;

static void *counted_allocate(void *context, size_t size, size_t alignment)
{
	counted *c = (counted *)context;
	size_t header = alignment < 2 * sizeof(void *) ? 2 * sizeof(void *) : alignment;
	unsigned char *raw = (unsigned char *)malloc(size + header + alignment);
	unsigned char *block;
	if (raw == NULL) {
		return NULL;
	}
	block = raw + header + (alignment - (size_t)((uintptr_t)(raw + header) % alignment)) % alignment;
	memcpy(block - sizeof(void *), &raw, sizeof raw);
	memcpy(block - 2 * sizeof(void *), &size, sizeof size);
	c->live += (long long)size;
	++c->calls;
	if (c->least_alignment == 0 || alignment < c->least_alignment) {
		c->least_alignment = alignment;
	}
	return block;
}

static void counted_deallocate(void *context, void *pointer)
{
	counted *c = (counted *)context;
	unsigned char *raw;
	size_t size;
	memcpy(&raw, (unsigned char *)pointer - sizeof(void *), sizeof raw);
	memcpy(&size, (unsigned char *)pointer - 2 * sizeof(void *), sizeof size);
	c->live -= (long long)size;
	free(raw);
}

int main(void)
{
	enum { kSize = 300000 };
	uint8_t *old_data = (uint8_t *)malloc(kSize);
	uint8_t *new_data = (uint8_t *)malloc(kSize);
	uint8_t *rebuilt = (uint8_t *)malloc(kSize);
	uint32_t state = 12345;
	size_t i;
	uint8_t *patch = NULL;
	size_t patch_size = 0;
	weld_error error;
	weld_patch_info info;
	weld_diff_options diff_options;
	weld_apply_options apply_options;
	weld_cancel *cancel;
	buffer written = {NULL, 0};
	int calls = 0;

	if (old_data == NULL || new_data == NULL || rebuilt == NULL) {
		return 2;
	}
	for (i = 0; i < kSize; ++i) {
		state = state * 1103515245u + 12345u;
		old_data[i] = (uint8_t)((state >> 16) % 64);
	}
	memcpy(new_data, old_data, kSize);
	for (i = 1000; i < kSize; i += 20011) {
		new_data[i] = (uint8_t)(new_data[i] + 1);
	}

	CHECK(strcmp(weld_version(), WELD_TEST_VERSION) == 0);
	CHECK(weld_version_number() == WELD_VERSION_NUMBER);
	CHECK(weld_format_version() == WELD_FORMAT_VERSION);
	{
		char text[64];
		snprintf(text, sizeof text, "%d.%d.%d", WELD_VERSION_MAJOR, WELD_VERSION_MINOR, WELD_VERSION_PATCH);
		CHECK(strcmp(weld_version(), text) == 0);
	}
	CHECK(strcmp(weld_error_name(WELD_ERROR_CANCELLED), "cancelled") == 0);

	CHECK(weld_diff_buffer(old_data, kSize, new_data, kSize, &patch, &patch_size, NULL, &error) == WELD_OK);
	CHECK(error.code == WELD_OK && patch != NULL && patch_size > 0 && patch_size < kSize / 10);

	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	CHECK(weld_inspect(patch, patch_size, &info, &error) == WELD_OK);
	CHECK(info.old_size == kSize && info.new_size == kSize && info.hash_size > 0);
	CHECK(weld_verify(patch, patch_size, NULL, &info, NULL) == WELD_OK);

	CHECK(weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize, NULL, &error) == WELD_OK);
	CHECK(memcmp(rebuilt, new_data, kSize) == 0);

	old_data[10] = (uint8_t)(old_data[10] ^ 1u);
	CHECK(weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize, NULL, &error) == WELD_ERROR_OLD_MISMATCH);
	CHECK(error.code == WELD_ERROR_OLD_MISMATCH && strlen(error.detail) > 0);
	old_data[10] = (uint8_t)(old_data[10] ^ 1u);
	CHECK(weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize - 1, NULL, &error) ==
	      WELD_ERROR_INVALID_ARGUMENT);
	CHECK(weld_inspect(new_data, 100, &info, &error) == WELD_ERROR_INVALID_PATCH);

	/* A caller built against a newer header passes a larger struct, whose fields this library does not know must be
	   zero; one smaller than the library's is refused. */
	{
		struct {
			weld_diff_options options;
			unsigned char later[16];
		} newer;
		memset(&newer, 0, sizeof newer);
		newer.options.size = sizeof newer;
		newer.options.threads = 1;
		CHECK(weld_diff(old_data, kSize, new_data, kSize, append, &written, &newer.options, &error) == WELD_OK);
		CHECK(written.size == patch_size && memcmp(written.data, patch, patch_size) == 0);
		newer.later[15] = 1;
		CHECK(weld_diff(old_data, kSize, new_data, kSize, append, &written, &newer.options, &error) ==
		      WELD_ERROR_UNSUPPORTED);
		weld_diff_options_init(&diff_options, sizeof diff_options);
		diff_options.size = offsetof(weld_diff_options, memory_budget);
		CHECK(weld_diff(old_data, kSize, new_data, kSize, append, &written, &diff_options, &error) ==
		      WELD_ERROR_INVALID_ARGUMENT);
		CHECK(written.size == patch_size);
	}

	weld_diff_options_init(&diff_options, sizeof diff_options);
	diff_options.progress = stop_at_once;
	diff_options.progress_context = &calls;
	CHECK(weld_diff(old_data, kSize, new_data, kSize, append, &written, &diff_options, &error) ==
	      WELD_ERROR_CANCELLED);
	CHECK(calls >= 1);

	cancel = weld_cancel_create();
	CHECK(cancel != NULL);
	weld_cancel_request(cancel);
	weld_apply_options_init(&apply_options, sizeof apply_options);
	apply_options.cancel = cancel;
	CHECK(weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize, &apply_options, &error) ==
	      WELD_ERROR_CANCELLED);
	weld_cancel_destroy(cancel);

	weld_free(patch);
	patch = NULL;

	{
		counted counts = {0, 0, 0};
		weld_allocator allocator;
		memset(&allocator, 0, sizeof allocator);
		allocator.size = sizeof allocator;
		allocator.allocate = counted_allocate;
		allocator.deallocate = counted_deallocate;
		allocator.context = &counts;
#if defined(WELD_TEST_SHARED) && ((defined(_WIN32) && !defined(_DLL)) || (defined(__linux__) && !defined(__ANDROID__)))
		allocator.size = sizeof allocator - 1;
		CHECK(weld_set_allocator(&allocator) == WELD_ERROR_INVALID_ARGUMENT);
		allocator.size = sizeof allocator;
		allocator.deallocate = NULL;
		CHECK(weld_set_allocator(&allocator) == WELD_ERROR_INVALID_ARGUMENT);
		allocator.deallocate = counted_deallocate;
		CHECK(weld_set_allocator(&allocator) == WELD_OK);
		weld_diff_options_init(&diff_options, sizeof diff_options);
		diff_options.threads = 1;
		CHECK(weld_diff_buffer(old_data, kSize, new_data, kSize, &patch, &patch_size, &diff_options, &error) ==
		      WELD_OK);
		CHECK(weld_set_allocator(NULL) == WELD_ERROR_BUSY);
		weld_apply_options_init(&apply_options, sizeof apply_options);
		apply_options.threads = 1;
		CHECK(weld_apply(old_data, kSize, patch, patch_size, rebuilt, kSize, &apply_options, &error) ==
		      WELD_OK);
		CHECK(memcmp(rebuilt, new_data, kSize) == 0);
		weld_free(patch);
		CHECK(weld_set_allocator(NULL) == WELD_OK);
		CHECK(counts.calls > 10 && counts.live == 0);
		/* Plain operator new asks for at least the alignment the C heap gives. */
		CHECK(counts.least_alignment >= 2 * sizeof(void *));
#else
		CHECK(weld_set_allocator(&allocator) == WELD_ERROR_UNSUPPORTED);
		(void)counts;
#endif
	}

	free(written.data);
	free(rebuilt);
	free(new_data);
	free(old_data);
	if (failures == 0) {
		printf("all C interface checks passed\n");
	}
	return failures == 0 ? 0 : 1;
}
/* NOLINTEND */
