/* NOLINTBEGIN: C, whose names and declarations the C++ checks do not fit. */
/* Sends all of the shared library's heap memory to the program's own allocator, here one that counts what is out,
   then diffs and applies two buffers through the C interface. */
#include <weld/c.h>

#ifdef _MSC_VER
#include <intrin.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct counter {
	int64_t blocks;
	int64_t bytes;
} counter;

/* weld may allocate and free on several threads at once, so the counts change atomically. */
static void count_add(int64_t *total, int64_t change)
{
#ifdef _MSC_VER
	_InterlockedExchangeAdd64((volatile long long *)total, change);
#else
	__atomic_fetch_add(total, change, __ATOMIC_RELAXED);
#endif
}

/* Each block keeps its size and the address malloc gave in front of it. */
static void *allocate(void *context, size_t size, size_t alignment)
{
	counter *count = (counter *)context;
	const size_t header = 2 * sizeof(void *);
	unsigned char *start = (unsigned char *)malloc(size + header + alignment);
	unsigned char *block;
	if (start == NULL) {
		return NULL;
	}
	block = start + header + (alignment - (size_t)((uintptr_t)(start + header) % alignment)) % alignment;
	memcpy(block - sizeof(void *), &start, sizeof start);
	memcpy(block - header, &size, sizeof size);
	count_add(&count->blocks, 1);
	count_add(&count->bytes, (int64_t)size);
	return block;
}

static void deallocate(void *context, void *pointer)
{
	counter *count = (counter *)context;
	unsigned char *start;
	size_t size;
	if (pointer == NULL) {
		return;
	}
	memcpy(&start, (unsigned char *)pointer - sizeof(void *), sizeof start);
	memcpy(&size, (unsigned char *)pointer - 2 * sizeof(void *), sizeof size);
	count_add(&count->blocks, -1);
	count_add(&count->bytes, -(int64_t)size);
	free(start);
}

int main(void)
{
	static uint8_t old_data[1 << 16];
	static uint8_t new_data[1 << 16];
	static uint8_t rebuilt[1 << 16];
	counter count = {0, 0};
	weld_allocator allocator;
	weld_error error;
	uint8_t *patch = NULL;
	size_t patch_size = 0;
	size_t i;
	int status;

	for (i = 0; i < sizeof old_data; ++i) {
		old_data[i] = (uint8_t)((i * 2654435761u) >> 13);
		new_data[i] = (uint8_t)(i % 4096 == 7 ? 0 : old_data[i]);
	}
	memset(&allocator, 0, sizeof allocator);
	allocator.size = sizeof allocator;
	allocator.allocate = allocate;
	allocator.deallocate = deallocate;
	allocator.context = &count;
	status = weld_set_allocator(&allocator);
	if (status == WELD_ERROR_UNSUPPORTED) {
		printf("this build of weld keeps to its C++ runtime's heap\n");
		return 0;
	}
	if (status != WELD_OK) {
		fprintf(stderr, "weld_set_allocator: %s\n", weld_error_name(status));
		return 1;
	}

	status = weld_diff_buffer(old_data, sizeof old_data, new_data, sizeof new_data, &patch, &patch_size, NULL,
				  &error);
	if (status == WELD_OK) {
		printf("patch: %u bytes, %u blocks held\n", (unsigned)patch_size, (unsigned)count.blocks);
		status =
			weld_apply(old_data, sizeof old_data, patch, patch_size, rebuilt, sizeof rebuilt, NULL, &error);
		weld_free(patch);
	}
	if (status != WELD_OK) {
		fprintf(stderr, "%s: %s\n", weld_error_name(status), error.detail);
		return 1;
	}
	if (memcmp(rebuilt, new_data, sizeof new_data) != 0 || count.blocks != 0) {
		fprintf(stderr, "the rebuilt file differs or weld kept memory\n");
		return 1;
	}
	return weld_set_allocator(NULL) == WELD_OK ? 0 : 1;
}
/* NOLINTEND */
