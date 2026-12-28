/* The C interface to weld. Calls may run on several threads at once, weld_set_allocator aside. They may share what
   they only read, such as input buffers, paths, options and a weld_cancel; outputs, results, errors and callback
   contexts are each call's own. A call that fails returns one of the WELD_ERROR_ codes and, given an error, fills it
   in. Paths are UTF-8, and a null result pointer asks for no result. Callbacks run on weld's threads, the calling
   one among them, never after the call returns, and must return normally, without throwing, unwinding or jumping out.

   Options and results are structs that start with their own size, so that a caller built against an older or a
   newer header keeps working. Zero an options struct, or init it, before setting its fields: every option field
   means its default when it is 0, so a zero-filled struct with its size set holds the defaults, and a null options
   pointer means them too. An options size below the struct's size in 1.0.0 or above 4096 is
   WELD_ERROR_INVALID_ARGUMENT, and a nonzero byte past the fields this library knows, or in a field named reserved,
   is WELD_ERROR_UNSUPPORTED. The option structs and weld_allocator have no padding on any target, and fields a 1.x
   release adds keep them so. Set a result struct's size to its sizeof: a size below the 1.0.0 one or above 4096 is
   WELD_ERROR_INVALID_ARGUMENT; on success the library writes the fields it knows that fit, zeroes the caller's bytes
   past them, and stores their size in size, and on failure it leaves the struct alone.

   A 1.x release may add error codes, phases, profiles, codecs, executable formats and instruction sets, and fields at
   the end of the structs that start with their size, so a caller accepts values it does not know and sets fields by
   name. weld_error and weld_progress, which have no size, stay as they are. By default every 1.x release's diff
   writes only patches 1.0.0 applies: a codec, executable format or instruction set added later is used only when the
   caller asks for it, and such a patch is WELD_ERROR_UNSUPPORTED to a release before it. The text of a weld_error's
   detail is for people and may change. */
#ifndef WELD_C_H
#define WELD_C_H

/* NOLINTBEGIN: C, whose names and declarations the C++ checks do not fit. */

#include <stddef.h>
#include <stdint.h>

#include <weld/version.h>

/* A function added after 1.0.0 follows a comment line that reads "since 1.N", which puts it in the shared library's
   version node WELD_1.N; the others are in WELD_1.0. */
#if defined(WELD_C_EXPORTS) && defined(_WIN32)
#define WELD_C_API __declspec(dllexport)
#elif defined(WELD_C_EXPORTS)
#define WELD_C_API __attribute__((visibility("default")))
#else
#define WELD_C_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum {
	WELD_OK = 0,
	WELD_ERROR_INVALID_PATCH = 1,
	WELD_ERROR_UNSUPPORTED = 2,
	WELD_ERROR_LIMITS = 3,
	WELD_ERROR_OLD_MISMATCH = 4,
	WELD_ERROR_NEW_MISMATCH = 5,
	WELD_ERROR_IO = 6,
	WELD_ERROR_EXISTS = 7,
	WELD_ERROR_CANCELLED = 8,
	WELD_ERROR_OUT_OF_MEMORY = 9,
	WELD_ERROR_INVALID_ARGUMENT = 10,
	WELD_ERROR_BUSY = 11,
	WELD_ERROR_INTERNAL = 12
};

/* As weld::Profile; WELD_PROFILE_MAX is the profile of the smallest patches, not a bound. A profile or codec that the
   library does not know is WELD_ERROR_UNSUPPORTED. */
enum { WELD_PROFILE_BALANCED = 0, WELD_PROFILE_FAST = 1, WELD_PROFILE_MAX = 2 };

/* As weld::Codec: the default is LZMA2 for the max profile and zstd for the others. */
enum { WELD_CODEC_DEFAULT = 0, WELD_CODEC_ZSTD = 1, WELD_CODEC_LZMA2 = 2, WELD_CODEC_LZ4 = 3, WELD_CODEC_RAW = 4 };

/* As weld::ExecutableFormat and weld::InstructionSet, in weld_patch_info. */
enum {
	WELD_EXECUTABLE_NONE = 0,
	WELD_EXECUTABLE_PE = 1,
	WELD_EXECUTABLE_ELF = 2,
	WELD_EXECUTABLE_MACHO = 3,
	WELD_EXECUTABLE_WASM = 4,
	WELD_EXECUTABLE_DEX = 5
};

enum {
	WELD_INSTRUCTION_SET_NONE = 0,
	WELD_INSTRUCTION_SET_X64 = 1,
	WELD_INSTRUCTION_SET_ARM64 = 2,
	WELD_INSTRUCTION_SET_X86 = 3,
	WELD_INSTRUCTION_SET_ARM = 4,
	WELD_INSTRUCTION_SET_RISCV64 = 5,
	WELD_INSTRUCTION_SET_WASM = 6,
	WELD_INSTRUCTION_SET_DALVIK = 7
};

/* What a call is doing when it reports progress, as weld::Phase. */
enum {
	WELD_PHASE_SEARCH = 0,
	WELD_PHASE_ENCODE = 1,
	WELD_PHASE_CHECK = 2,
	WELD_PHASE_REBUILD = 3,
	WELD_PHASE_WRITE = 4,
	WELD_PHASE_SCAN = 5,
	WELD_PHASE_STAGE = 6,
	WELD_PHASE_COMMIT = 7
};

/* Filled in whole by every call given one, on failure and on success; it has no size, so that it may be passed
   uninitialized. */
typedef struct weld_error {
	int code;
	/* The code of the system call that failed, GetLastError's on Windows and errno elsewhere, or 0 when none did. */
	uint32_t system_error;
	/* Bytes of the patch read when the error was found; 0 when the patch is not involved. */
	uint64_t offset;
	/* 0; a 1.x release may give them meanings, with 0 for none. */
	uint64_t reserved[4];
	/* What went wrong, for people, in UTF-8: cut to fit at a character's start and always ended by a zero byte. */
	char detail[512];
} weld_error;

typedef struct weld_progress {
	int phase;
	uint64_t done;
	uint64_t total;
} weld_progress;

/* Never called twice at once for one call. Returns 0 to go on, or anything else to ask the call to stop, which it
   then does as soon as it can, failing with WELD_ERROR_CANCELLED unless it finishes first. A call that returns WELD_OK
   has done all its work. */
typedef int (*weld_progress_fn)(void *context, const weld_progress *progress);

/* Receives the patch in order, on the calling thread, once the patch is checked. Returns 0, or anything else when
   writing failed, which fails the call with WELD_ERROR_IO. */
typedef int (*weld_write_fn)(void *context, const uint8_t *data, size_t size);

/* Asks the calls whose options name it to stop, from any thread, as a progress callback's nonzero return does. */
typedef struct weld_cancel weld_cancel;

/* Where the shared library takes its heap memory: allocate returns size bytes aligned to alignment, a power of two, or
   null when out of memory, and deallocate takes back what allocate returned without being told its size or alignment,
   which an allocator that needs them records itself. Both may run on several threads at once and must return
   normally, without throwing, unwinding or jumping out; they and context stay valid until another allocator is set or
   the library is unloaded. Its size follows the options' rules. */
typedef struct weld_allocator {
	size_t size;
	void *(*allocate)(void *context, size_t size, size_t alignment);
	void (*deallocate)(void *context, void *pointer);
	void *context;
} weld_allocator;

/* The fields of weld::DiffOptions; no_executable_aware and no_transform_streams turn its flags off. */
typedef struct weld_diff_options {
	size_t size;
	int profile;
	/* 1 to 22, or 0 for the profile's. */
	int level;
	/* 10 to 31, or 0 for 23. */
	int window_log;
	int codec;
	/* 0 uses every core. */
	int threads;
	int no_executable_aware;
	int no_transform_streams;
	int reserved;
	weld_progress_fn progress;
	void *progress_context;
	weld_cancel *cancel;
	/* Bytes diff aims to stay within, old and new included when passed as buffers, or 0. */
	uint64_t memory_budget;
} weld_diff_options;

/* The fields of weld::ApplyOptions; no_verify_old skips the check of the old file's hash. */
typedef struct weld_apply_options {
	size_t size;
	int no_verify_old;
	/* 0 uses every core. */
	int threads;
	weld_progress_fn progress;
	void *progress_context;
	weld_cancel *cancel;
	/* Heap bytes apply may allocate, or 0 for a safe share of physical memory. */
	uint64_t memory_limit;
} weld_apply_options;

/* The fields of weld::FileOptions; no_map_old reads the old file without mapping it. */
typedef struct weld_file_options {
	size_t size;
	int overwrite;
	int flush;
	int no_map_old;
	int resume;
} weld_file_options;

typedef struct weld_in_place_options {
	size_t size;
	/* The journal's path, or null for the file's name with ".weld-journal" added. */
	const char *journal;
	int flush;
	int reserved;
	/* Bytes the journal may take on disk, or 0 for no limit. */
	uint64_t scratch_limit;
} weld_in_place_options;

typedef struct weld_tree_options {
	size_t size;
	int backup;
	int flush;
	int times;
	int overwrite;
} weld_tree_options;

/* What weld::PatchInfo reports; executable_format and instruction_set hold WELD_EXECUTABLE_ and
   WELD_INSTRUCTION_SET_ values. */
typedef struct weld_patch_info {
	size_t size;
	uint32_t version;
	uint32_t hash_size;
	uint64_t old_size;
	uint64_t new_size;
	uint8_t old_hash[32];
	uint8_t new_hash[32];
	uint64_t chunks;
	uint64_t memory;
	int executable_aware;
	int executable_format;
	int instruction_set;
	uint64_t executable_elements;
	uint64_t map_blocks;
	uint64_t changed_fields;
	uint64_t executable_rules;
	uint64_t compressed_streams;
} weld_patch_info;

/* What weld::TreeInfo reports but its inner patch, whose weld_patch_info comes on its own. */
typedef struct weld_tree_info {
	size_t size;
	uint64_t files;
	uint64_t folders;
	uint64_t links;
	uint64_t kept;
	uint64_t copied;
	uint64_t rebuilt;
	uint64_t removed;
	uint64_t read;
} weld_tree_info;

WELD_C_API const char *weld_version(void);

/* The library's WELD_VERSION_NUMBER, which may differ from the header's, and WELD_FORMAT_VERSION, which is 1 for
   every 1.x release. weld_version and weld_error_name return strings that are not to be freed. */
WELD_C_API int weld_version_number(void);
WELD_C_API int weld_format_version(void);

/* A short description of a WELD_ERROR_ code, of WELD_OK, or "unknown error" for a code the library does not know. */
WELD_C_API const char *weld_error_name(int code);

/* Sends every allocation the shared library makes from now on, the buffers it returns included, to allocator, or
   back to the C heap for null; an allocator with one of its functions null is WELD_ERROR_INVALID_ARGUMENT. The C
   library's own functions that weld calls, such as those that read a folder, keep to the C heap, and so does LZ4
   where it is a Windows DLL. Call it only while no other weld call runs and nothing weld allocated is held, a
   weld_cancel not yet destroyed among it: it returns WELD_ERROR_BUSY when it finds memory weld allocated still held.
   Only a shared library that carries its own C++ runtime, built for Windows with the static runtime or for Linux, can
   send that runtime's allocations too; elsewhere, and in a program that links weld statically, it returns
   WELD_ERROR_UNSUPPORTED. */
WELD_C_API int weld_set_allocator(const weld_allocator *allocator);

/* Zero the size bytes at options and store size in its first field; pass sizeof the struct. */
WELD_C_API void weld_diff_options_init(weld_diff_options *options, size_t size);
WELD_C_API void weld_apply_options_init(weld_apply_options *options, size_t size);
WELD_C_API void weld_file_options_init(weld_file_options *options, size_t size);
WELD_C_API void weld_in_place_options_init(weld_in_place_options *options, size_t size);
WELD_C_API void weld_tree_options_init(weld_tree_options *options, size_t size);

/* Null when out of memory. A cancel stays requested once it is; destroy it after the calls that name it end. */
WELD_C_API weld_cancel *weld_cancel_create(void);
WELD_C_API void weld_cancel_request(weld_cancel *cancel);
WELD_C_API void weld_cancel_destroy(weld_cancel *cancel);

/* Releases a buffer weld returned. */
WELD_C_API void weld_free(void *buffer);

WELD_C_API int weld_inspect(const uint8_t *patch, size_t patch_size, weld_patch_info *info, weld_error *error);

/* Checks what of the patch does not need the old file. */
WELD_C_API int weld_verify(const uint8_t *patch, size_t patch_size, const weld_apply_options *options,
			   weld_patch_info *info, weld_error *error);

/* Rebuilds the new file into out, which must hold exactly the new size that weld_inspect reports; after a failure,
   what out holds is to be discarded. */
WELD_C_API int weld_apply(const uint8_t *old_data, size_t old_size, const uint8_t *patch, size_t patch_size,
			  uint8_t *out, size_t out_size, const weld_apply_options *options, weld_error *error);

/* The new size weld_apply's out must hold, for a caller that allocates it as weld::apply on spans would: LIMITS when
   it is more than options->memory_limit allows, or a safe share of physical memory when that is 0. */
WELD_C_API int weld_apply_size(const uint8_t *patch, size_t patch_size, const weld_apply_options *options,
			       uint64_t *new_size, weld_error *error);

/* Writes a patch from old to new through write, after checking that it applies. */
WELD_C_API int weld_diff(const uint8_t *old_data, size_t old_size, const uint8_t *new_data, size_t new_size,
			 weld_write_fn write, void *write_context, const weld_diff_options *options, weld_error *error);

/* weld_diff into a buffer that weld_free releases. */
WELD_C_API int weld_diff_buffer(const uint8_t *old_data, size_t old_size, const uint8_t *new_data, size_t new_size,
				uint8_t **patch, size_t *patch_size, const weld_diff_options *options,
				weld_error *error);

WELD_C_API int weld_inspect_file(const char *patch, weld_patch_info *info, weld_error *error);

/* With an old file, also rebuilds the new file as apply does without keeping it; old_file may be null. */
WELD_C_API int weld_verify_file(const char *patch, const char *old_file, const weld_apply_options *options,
				weld_patch_info *info, weld_error *error);

WELD_C_API int weld_apply_file(const char *old_file, const char *patch, const char *new_file,
			       const weld_apply_options *options, const weld_file_options *file_options,
			       weld_error *error);

WELD_C_API int weld_apply_in_place(const char *file, const char *patch, const weld_apply_options *options,
				   const weld_in_place_options *in_place, weld_error *error);

WELD_C_API int weld_diff_file(const char *old_file, const char *new_file, const char *patch,
			      const weld_diff_options *options, const weld_file_options *file_options,
			      weld_error *error);

WELD_C_API int weld_diff_tree(const char *old_tree, const char *new_tree, const char *patch,
			      const weld_diff_options *options, const weld_tree_options *tree_options,
			      weld_error *error);

WELD_C_API int weld_apply_tree(const char *tree, const char *patch, const weld_apply_options *options,
			       const weld_tree_options *tree_options, weld_error *error);

WELD_C_API int weld_rollback_tree(const char *tree, const weld_tree_options *tree_options, weld_error *error);

/* patch_info receives what the inner patch reports; info and patch_info may be null. */
WELD_C_API int weld_inspect_tree(const char *patch, weld_tree_info *info, weld_patch_info *patch_info,
				 weld_error *error);

/* With an old tree, also rebuilds what weld_apply_tree would without writing it; old_tree may be null. */
WELD_C_API int weld_verify_tree(const char *patch, const char *old_tree, const weld_apply_options *options,
				weld_tree_info *info, weld_patch_info *patch_info, weld_error *error);

#ifdef __cplusplus
}
#endif

/* NOLINTEND */

#endif
