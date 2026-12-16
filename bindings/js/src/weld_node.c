/* weld for Node.js: N-API functions over weld's C interface. The synchronous functions block the calling thread;
   diffAsync and applyAsync run on libuv's pool and settle a promise, reporting progress through a thread-safe
   function and stopping when their Cancel is requested. */
#include <node_api.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <weld/c.h>

#define CHECK_NAPI(call)                                                                                               \
	do {                                                                                                           \
		if ((call) != napi_ok) {                                                                               \
			return NULL;                                                                                   \
		}                                                                                                      \
	} while (0)

/* Zero-filled options hold the defaults once their size is set. */
#define CLEAR_OPTIONS(options) (memset(&(options), 0, sizeof(options)), (options).size = sizeof(options))

static napi_value throw_weld(napi_env env, int status, const weld_error *error)
{
	napi_value message, code, offset, thrown;
	napi_create_string_utf8(env, error->detail, NAPI_AUTO_LENGTH, &message);
	napi_create_error(env, NULL, message, &thrown);
	napi_create_int32(env, status, &code);
	napi_create_double(env, (double)error->offset, &offset);
	napi_set_named_property(env, thrown, "weldCode", code);
	napi_set_named_property(env, thrown, "offset", offset);
	napi_throw(env, thrown);
	return NULL;
}

static napi_value make_error_value(napi_env env, int status, const weld_error *error)
{
	napi_value message, code, offset, value;
	napi_create_string_utf8(env, error->detail, NAPI_AUTO_LENGTH, &message);
	napi_create_error(env, NULL, message, &value);
	napi_create_int32(env, status, &code);
	napi_create_double(env, (double)error->offset, &offset);
	napi_set_named_property(env, value, "weldCode", code);
	napi_set_named_property(env, value, "offset", offset);
	return value;
}

/* A buffer or typed array argument's bytes, without a copy. */
static int bytes_of(napi_env env, napi_value value, const uint8_t **data, size_t *size)
{
	bool is_buffer = false;
	bool is_typed = false;
	void *raw = NULL;
	napi_is_buffer(env, value, &is_buffer);
	if (is_buffer) {
		if (napi_get_buffer_info(env, value, &raw, size) != napi_ok) {
			return 0;
		}
		*data = (const uint8_t *)raw;
		return 1;
	}
	napi_is_typedarray(env, value, &is_typed);
	if (is_typed) {
		napi_typedarray_type type;
		size_t length, offset;
		napi_value array_buffer;
		if (napi_get_typedarray_info(env, value, &type, &length, &raw, &array_buffer, &offset) != napi_ok ||
		    type != napi_uint8_array) {
			napi_throw_type_error(env, NULL, "expected a Buffer or Uint8Array");
			return 0;
		}
		*data = (const uint8_t *)raw;
		*size = length;
		return 1;
	}
	napi_throw_type_error(env, NULL, "expected a Buffer or Uint8Array");
	return 0;
}

static char *string_of(napi_env env, napi_value value)
{
	size_t length = 0;
	char *text;
	napi_valuetype type;
	napi_typeof(env, value, &type);
	if (type == napi_undefined || type == napi_null) {
		return NULL;
	}
	if (napi_get_value_string_utf8(env, value, NULL, 0, &length) != napi_ok) {
		napi_throw_type_error(env, NULL, "expected a path string");
		return NULL;
	}
	text = (char *)malloc(length + 1);
	if (text != NULL) {
		napi_get_value_string_utf8(env, value, text, length + 1, &length);
	}
	return text;
}

static int32_t int_property(napi_env env, napi_value object, const char *name, int32_t fallback)
{
	bool has = false;
	napi_value value;
	int32_t out = fallback;
	napi_valuetype type;
	napi_typeof(env, object, &type);
	if (type != napi_object || napi_has_named_property(env, object, name, &has) != napi_ok || !has) {
		return fallback;
	}
	napi_get_named_property(env, object, name, &value);
	napi_typeof(env, value, &type);
	if (type == napi_boolean) {
		bool flag = false;
		napi_get_value_bool(env, value, &flag);
		return flag ? 1 : 0;
	}
	if (type == napi_number) {
		napi_get_value_int32(env, value, &out);
	}
	return out;
}

static double number_property(napi_env env, napi_value object, const char *name, double fallback)
{
	bool has = false;
	napi_value value;
	double out = fallback;
	napi_valuetype type;
	napi_typeof(env, object, &type);
	if (type != napi_object || napi_has_named_property(env, object, name, &has) != napi_ok || !has) {
		return fallback;
	}
	napi_get_named_property(env, object, name, &value);
	napi_get_value_double(env, value, &out);
	return out;
}

/* A byte count from a JavaScript number: 0 for NaN or a negative number, and the most a uint64_t holds for one past
   it, which a plain cast would leave undefined. */
static uint64_t size_property(napi_env env, napi_value object, const char *name)
{
	const double value = number_property(env, object, name, 0);
	if (!(value > 0)) {
		return 0;
	}
	return value >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)value;
}

/* A Cancel object wraps a weld_cancel, which a finalizer destroys. */
static void cancel_finalize(napi_env env, void *data, void *hint)
{
	(void)env;
	(void)hint;
	weld_cancel_destroy((weld_cancel *)data);
}

static weld_cancel *cancel_property(napi_env env, napi_value object)
{
	bool has = false;
	napi_value value;
	void *handle = NULL;
	napi_valuetype type;
	napi_typeof(env, object, &type);
	if (type != napi_object || napi_has_named_property(env, object, "cancel", &has) != napi_ok || !has) {
		return NULL;
	}
	napi_get_named_property(env, object, "cancel", &value);
	napi_typeof(env, value, &type);
	if (type != napi_object || napi_unwrap(env, value, &handle) != napi_ok) {
		return NULL;
	}
	return (weld_cancel *)handle;
}

static void read_diff_options(napi_env env, napi_value object, weld_diff_options *options)
{
	CLEAR_OPTIONS(*options);
	options->profile = int_property(env, object, "profile", 0);
	options->level = int_property(env, object, "level", 0);
	options->codec = int_property(env, object, "codec", 0);
	options->threads = int_property(env, object, "threads", 0);
	options->memory_budget = size_property(env, object, "memoryBudget");
	options->no_executable_aware = int_property(env, object, "executableAware", 1) == 0;
	options->no_transform_streams = int_property(env, object, "transformStreams", 1) == 0;
	options->cancel = cancel_property(env, object);
}

static void read_apply_options(napi_env env, napi_value object, weld_apply_options *options)
{
	CLEAR_OPTIONS(*options);
	options->threads = int_property(env, object, "threads", 0);
	options->memory_limit = size_property(env, object, "memoryLimit");
	options->no_verify_old = int_property(env, object, "verifyOld", 1) == 0;
	options->cancel = cancel_property(env, object);
}

static napi_value info_value(napi_env env, const weld_patch_info *info)
{
	napi_value out, value;
	void *bytes;
	napi_create_object(env, &out);
#define PUT_NUMBER(name, field)                                                                                        \
	napi_create_double(env, (double)info->field, &value);                                                         \
	napi_set_named_property(env, out, name, value)
	PUT_NUMBER("version", version);
	PUT_NUMBER("oldSize", old_size);
	PUT_NUMBER("newSize", new_size);
	PUT_NUMBER("hashSize", hash_size);
	PUT_NUMBER("chunks", chunks);
	PUT_NUMBER("memory", memory);
	PUT_NUMBER("executableFormat", executable_format);
	PUT_NUMBER("instructionSet", instruction_set);
	PUT_NUMBER("executableElements", executable_elements);
	PUT_NUMBER("mapBlocks", map_blocks);
	PUT_NUMBER("changedFields", changed_fields);
	PUT_NUMBER("executableRules", executable_rules);
	PUT_NUMBER("compressedStreams", compressed_streams);
#undef PUT_NUMBER
	napi_get_boolean(env, info->executable_aware != 0, &value);
	napi_set_named_property(env, out, "executableAware", value);
	napi_create_buffer_copy(env, 32, info->old_hash, &bytes, &value);
	napi_set_named_property(env, out, "oldHash", value);
	napi_create_buffer_copy(env, 32, info->new_hash, &bytes, &value);
	napi_set_named_property(env, out, "newHash", value);
	return out;
}

static napi_value tree_info_value(napi_env env, const weld_tree_info *info, const weld_patch_info *inner)
{
	napi_value out, value;
	napi_create_object(env, &out);
#define PUT_NUMBER(name, field)                                                                                        \
	napi_create_double(env, (double)info->field, &value);                                                         \
	napi_set_named_property(env, out, name, value)
	PUT_NUMBER("files", files);
	PUT_NUMBER("folders", folders);
	PUT_NUMBER("links", links);
	PUT_NUMBER("kept", kept);
	PUT_NUMBER("copied", copied);
	PUT_NUMBER("rebuilt", rebuilt);
	PUT_NUMBER("removed", removed);
	PUT_NUMBER("read", read);
#undef PUT_NUMBER
	napi_set_named_property(env, out, "patch", info_value(env, inner));
	return out;
}

static napi_value js_version(napi_env env, napi_callback_info call)
{
	napi_value out;
	(void)call;
	CHECK_NAPI(napi_create_string_utf8(env, weld_version(), NAPI_AUTO_LENGTH, &out));
	return out;
}

static napi_value js_cancel_create(napi_env env, napi_callback_info call)
{
	napi_value self;
	weld_cancel *cancel;
	CHECK_NAPI(napi_get_cb_info(env, call, NULL, NULL, &self, NULL));
	cancel = weld_cancel_create();
	if (cancel == NULL) {
		napi_throw_error(env, NULL, "out of memory");
		return NULL;
	}
	CHECK_NAPI(napi_wrap(env, self, cancel, cancel_finalize, NULL, NULL));
	return self;
}

static napi_value js_cancel_request(napi_env env, napi_callback_info call)
{
	napi_value self;
	void *handle = NULL;
	CHECK_NAPI(napi_get_cb_info(env, call, NULL, NULL, &self, NULL));
	CHECK_NAPI(napi_unwrap(env, self, &handle));
	weld_cancel_request((weld_cancel *)handle);
	return NULL;
}

static napi_value js_diff(napi_env env, napi_callback_info call)
{
	size_t argc = 3;
	napi_value argv[3], out;
	const uint8_t *old_data = NULL, *new_data = NULL;
	size_t old_size = 0, new_size = 0, patch_size = 0;
	uint8_t *patch = NULL;
	weld_diff_options options;
	weld_error error;
	int status;
	void *copy;
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	if (!bytes_of(env, argv[0], &old_data, &old_size) || !bytes_of(env, argv[1], &new_data, &new_size)) {
		return NULL;
	}
	read_diff_options(env, argc > 2 ? argv[2] : argv[0], &options);
	status = weld_diff_buffer(old_data, old_size, new_data, new_size, &patch, &patch_size, &options, &error);
	if (status != WELD_OK) {
		return throw_weld(env, status, &error);
	}
	status = napi_create_buffer_copy(env, patch_size, patch, &copy, &out) == napi_ok ? WELD_OK
											 : WELD_ERROR_OUT_OF_MEMORY;
	weld_free(patch);
	return status == WELD_OK ? out : NULL;
}

static napi_value js_inspect(napi_env env, napi_callback_info call)
{
	size_t argc = 1;
	napi_value argv[1];
	const uint8_t *patch = NULL;
	size_t size = 0;
	weld_patch_info info;
	weld_error error;
	int status;
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	if (argc < 1 || !bytes_of(env, argv[0], &patch, &size)) {
		return NULL;
	}
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_inspect(patch, size, &info, &error);
	return status == WELD_OK ? info_value(env, &info) : throw_weld(env, status, &error);
}

static napi_value js_verify(napi_env env, napi_callback_info call)
{
	size_t argc = 1;
	napi_value argv[1];
	const uint8_t *patch = NULL;
	size_t size = 0;
	weld_patch_info info;
	weld_error error;
	int status;
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	if (argc < 1 || !bytes_of(env, argv[0], &patch, &size)) {
		return NULL;
	}
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_verify(patch, size, NULL, &info, &error);
	return status == WELD_OK ? info_value(env, &info) : throw_weld(env, status, &error);
}

static napi_value js_apply(napi_env env, napi_callback_info call)
{
	size_t argc = 3;
	napi_value argv[3], out;
	const uint8_t *old_data = NULL, *patch = NULL;
	size_t old_size = 0, patch_size = 0;
	uint64_t new_size = 0;
	weld_apply_options options;
	weld_error error;
	void *room;
	int status;
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	if (!bytes_of(env, argv[0], &old_data, &old_size) || !bytes_of(env, argv[1], &patch, &patch_size)) {
		return NULL;
	}
	read_apply_options(env, argc > 2 ? argv[2] : argv[0], &options);
	status = weld_apply_size(patch, patch_size, &options, &new_size, &error);
	if (status != WELD_OK) {
		return throw_weld(env, status, &error);
	}
	CHECK_NAPI(napi_create_buffer(env, (size_t)new_size, &room, &out));
	status = weld_apply(old_data, old_size, patch, patch_size, (uint8_t *)room, (size_t)new_size, &options, &error);
	return status == WELD_OK ? out : throw_weld(env, status, &error);
}

/* An asynchronous call: its inputs, output and options stay referenced until it settles. */
typedef struct job {
	int apply;
	napi_ref refs[5];
	const uint8_t *old_data, *other;
	size_t old_size, other_size;
	uint8_t *out;
	size_t out_size;
	uint8_t *patch;
	size_t patch_size;
	weld_diff_options diff_options;
	weld_apply_options apply_options;
	napi_threadsafe_function progress;
	napi_deferred deferred;
	napi_async_work work;
	int status;
	weld_error error;
} job;

static int queue_progress(void *context, const weld_progress *progress)
{
	job *j = (job *)context;
	weld_progress *copy = (weld_progress *)malloc(sizeof *copy);
	if (copy != NULL) {
		*copy = *progress;
		if (napi_call_threadsafe_function(j->progress, copy, napi_tsfn_nonblocking) != napi_ok) {
			free(copy);
		}
	}
	return 0;
}

static void call_progress(napi_env env, napi_value callback, void *context, void *data)
{
	weld_progress *progress = (weld_progress *)data;
	(void)context;
	if (env != NULL && callback != NULL) {
		napi_value object, value, undefined, result;
		napi_create_object(env, &object);
		napi_create_int32(env, progress->phase, &value);
		napi_set_named_property(env, object, "phase", value);
		napi_create_double(env, (double)progress->done, &value);
		napi_set_named_property(env, object, "done", value);
		napi_create_double(env, (double)progress->total, &value);
		napi_set_named_property(env, object, "total", value);
		napi_get_undefined(env, &undefined);
		napi_call_function(env, undefined, callback, 1, &object, &result);
	}
	free(progress);
}

static void execute(napi_env env, void *data)
{
	job *j = (job *)data;
	(void)env;
	if (j->apply) {
		j->status = weld_apply(j->old_data, j->old_size, j->other, j->other_size, j->out, j->out_size,
				       &j->apply_options, &j->error);
	} else {
		j->status = weld_diff_buffer(j->old_data, j->old_size, j->other, j->other_size, &j->patch,
					     &j->patch_size, &j->diff_options, &j->error);
	}
}

static void complete(napi_env env, napi_status result, void *data)
{
	job *j = (job *)data;
	napi_value value;
	size_t i;
	(void)result;
	if (j->status == WELD_OK && j->apply) {
		napi_get_reference_value(env, j->refs[2], &value);
		napi_resolve_deferred(env, j->deferred, value);
	} else if (j->status == WELD_OK) {
		void *copy;
		if (napi_create_buffer_copy(env, j->patch_size, j->patch, &copy, &value) == napi_ok) {
			napi_resolve_deferred(env, j->deferred, value);
		} else {
			napi_value pending;
			napi_get_and_clear_last_exception(env, &pending);
			napi_reject_deferred(env, j->deferred, pending);
		}
	} else {
		napi_reject_deferred(env, j->deferred, make_error_value(env, j->status, &j->error));
	}
	weld_free(j->patch);
	for (i = 0; i < 5; ++i) {
		if (j->refs[i] != NULL) {
			napi_delete_reference(env, j->refs[i]);
		}
	}
	if (j->progress != NULL) {
		napi_release_threadsafe_function(j->progress, napi_tsfn_release);
	}
	if (j->work != NULL) {
		napi_delete_async_work(env, j->work);
	}
	free(j);
}

static napi_value start_job(napi_env env, napi_callback_info call, int apply)
{
	size_t argc = 3;
	napi_value argv[3], promise, name, callback;
	napi_valuetype type = napi_undefined;
	job *j;
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	if (argc < 2) {
		napi_throw_type_error(env, NULL, "expected two buffers");
		return NULL;
	}
	j = (job *)calloc(1, sizeof *j);
	if (j == NULL) {
		napi_throw_error(env, NULL, "out of memory");
		return NULL;
	}
	j->apply = apply;
	if (!bytes_of(env, argv[0], &j->old_data, &j->old_size) || !bytes_of(env, argv[1], &j->other, &j->other_size)) {
		free(j);
		return NULL;
	}
	napi_create_reference(env, argv[0], 1, &j->refs[0]);
	napi_create_reference(env, argv[1], 1, &j->refs[1]);
	if (argc > 2) {
		bool has = false;
		napi_create_reference(env, argv[2], 1, &j->refs[3]);
		napi_typeof(env, argv[2], &type);
		/* The Cancel object the options name now, held so that its weld_cancel outlives the call even if they
		   later name another. */
		if (type == napi_object && napi_has_named_property(env, argv[2], "cancel", &has) == napi_ok && has) {
			napi_value cancel;
			napi_valuetype cancel_type;
			napi_get_named_property(env, argv[2], "cancel", &cancel);
			napi_typeof(env, cancel, &cancel_type);
			if (cancel_type == napi_object) {
				napi_create_reference(env, cancel, 1, &j->refs[4]);
			}
		}
		has = false;
		if (type == napi_object && napi_has_named_property(env, argv[2], "progress", &has) == napi_ok && has) {
			napi_get_named_property(env, argv[2], "progress", &callback);
			napi_typeof(env, callback, &type);
			if (type == napi_function) {
				napi_create_string_utf8(env, "weld progress", NAPI_AUTO_LENGTH, &name);
				napi_create_threadsafe_function(env, callback, NULL, name, 0, 1, NULL, NULL, NULL,
								call_progress, &j->progress);
			}
		}
	}
	if (apply) {
		uint64_t new_size = 0;
		weld_error error;
		napi_value out, pending;
		void *room;
		int status;
		read_apply_options(env, argc > 2 ? argv[2] : argv[0], &j->apply_options);
		status = weld_apply_size(j->other, j->other_size, &j->apply_options, &new_size, &error);
		if (status == WELD_OK && napi_create_buffer(env, (size_t)new_size, &room, &out) != napi_ok) {
			napi_get_and_clear_last_exception(env, &pending);
			status = WELD_ERROR_OUT_OF_MEMORY;
			error.code = status;
			error.offset = 0;
			strcpy(error.detail, "out of memory");
		}
		if (status != WELD_OK) {
			j->status = status;
			j->error = error;
		} else {
			j->out = (uint8_t *)room;
			j->out_size = (size_t)new_size;
			napi_create_reference(env, out, 1, &j->refs[2]);
		}
		if (j->progress != NULL) {
			j->apply_options.progress = queue_progress;
			j->apply_options.progress_context = j;
		}
	} else {
		read_diff_options(env, argc > 2 ? argv[2] : argv[0], &j->diff_options);
		if (j->progress != NULL) {
			j->diff_options.progress = queue_progress;
			j->diff_options.progress_context = j;
		}
	}
	CHECK_NAPI(napi_create_promise(env, &j->deferred, &promise));
	napi_create_string_utf8(env, apply ? "weld apply" : "weld diff", NAPI_AUTO_LENGTH, &name);
	if (j->status == WELD_OK &&
	    (napi_create_async_work(env, NULL, name, execute, complete, j, &j->work) != napi_ok ||
	     napi_queue_async_work(env, j->work) != napi_ok)) {
		j->status = WELD_ERROR_OUT_OF_MEMORY;
		strcpy(j->error.detail, "could not queue the call");
	}
	if (j->status != WELD_OK) {
		complete(env, napi_ok, j);
	}
	return promise;
}

static napi_value js_diff_async(napi_env env, napi_callback_info call)
{
	return start_job(env, call, 0);
}

static napi_value js_apply_async(napi_env env, napi_callback_info call)
{
	return start_job(env, call, 1);
}

/* The functions on files and trees: paths, then options. */
static napi_value path_call(napi_env env, napi_callback_info call, int which)
{
	size_t argc = 5;
	napi_value argv[5], options_value, undefined;
	char *paths[3] = {NULL, NULL, NULL};
	size_t count = 0, i;
	weld_diff_options diff_options;
	weld_apply_options apply_options;
	weld_file_options file_options;
	weld_tree_options tree_options;
	weld_patch_info info;
	weld_tree_info tree_info;
	weld_error error;
	int status = WELD_ERROR_INVALID_ARGUMENT;
	napi_value out = NULL;
	static const size_t path_counts[] = {3, 3, 2, 1, 2, 3, 2, 1, 1, 2};
	CHECK_NAPI(napi_get_cb_info(env, call, &argc, argv, NULL, NULL));
	napi_get_undefined(env, &undefined);
	count = path_counts[which];
	for (i = 0; i < count; ++i) {
		paths[i] = i < argc ? string_of(env, argv[i]) : NULL;
	}
	options_value = argc > count ? argv[count] : undefined;
	read_diff_options(env, options_value, &diff_options);
	read_apply_options(env, options_value, &apply_options);
	CLEAR_OPTIONS(file_options);
	file_options.overwrite = int_property(env, options_value, "overwrite", 0);
	CLEAR_OPTIONS(tree_options);
	tree_options.overwrite = file_options.overwrite;
	tree_options.backup = int_property(env, options_value, "backup", 0);
	tree_options.times = int_property(env, options_value, "times", 0);
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	memset(&tree_info, 0, sizeof tree_info);
	tree_info.size = sizeof tree_info;
	switch (which) {
	case 0:
		status = weld_diff_file(paths[0], paths[1], paths[2], &diff_options, &file_options, &error);
		break;
	case 1:
		status = weld_apply_file(paths[0], paths[1], paths[2], &apply_options, &file_options, &error);
		break;
	case 2:
		status = weld_apply_in_place(paths[0], paths[1], &apply_options, NULL, &error);
		break;
	case 3:
		status = weld_inspect_file(paths[0], &info, &error);
		break;
	case 4:
		status = weld_verify_file(paths[0], paths[1], &apply_options, &info, &error);
		break;
	case 5:
		status = weld_diff_tree(paths[0], paths[1], paths[2], &diff_options, &tree_options, &error);
		break;
	case 6:
		status = weld_apply_tree(paths[0], paths[1], &apply_options, &tree_options, &error);
		break;
	case 7:
		status = weld_rollback_tree(paths[0], &tree_options, &error);
		break;
	case 8:
		status = weld_inspect_tree(paths[0], &tree_info, &info, &error);
		break;
	default:
		status = weld_verify_tree(paths[0], paths[1], &apply_options, &tree_info, &info, &error);
		break;
	}
	for (i = 0; i < count; ++i) {
		free(paths[i]);
	}
	if (status != WELD_OK) {
		return throw_weld(env, status, &error);
	}
	if (which == 3 || which == 4) {
		out = info_value(env, &info);
	} else if (which == 8 || which == 9) {
		out = tree_info_value(env, &tree_info, &info);
	}
	return out;
}

#define PATH_FUNCTION(name, which)                                                                                     \
	static napi_value name(napi_env env, napi_callback_info call)                                                  \
	{                                                                                                              \
		return path_call(env, call, which);                                                                    \
	}
PATH_FUNCTION(js_diff_file, 0)
PATH_FUNCTION(js_apply_file, 1)
PATH_FUNCTION(js_apply_in_place, 2)
PATH_FUNCTION(js_inspect_file, 3)
PATH_FUNCTION(js_verify_file, 4)
PATH_FUNCTION(js_diff_tree, 5)
PATH_FUNCTION(js_apply_tree, 6)
PATH_FUNCTION(js_rollback_tree, 7)
PATH_FUNCTION(js_inspect_tree, 8)
PATH_FUNCTION(js_verify_tree, 9)

static napi_value init(napi_env env, napi_value exports)
{
	napi_value cancel_class;
	napi_property_descriptor cancel_methods[] = {
		{"request", NULL, js_cancel_request, NULL, NULL, NULL, napi_default, NULL},
	};
	napi_property_descriptor functions[] = {
		{"version", NULL, js_version, NULL, NULL, NULL, napi_default, NULL},
		{"diff", NULL, js_diff, NULL, NULL, NULL, napi_default, NULL},
		{"diffAsync", NULL, js_diff_async, NULL, NULL, NULL, napi_default, NULL},
		{"inspect", NULL, js_inspect, NULL, NULL, NULL, napi_default, NULL},
		{"verify", NULL, js_verify, NULL, NULL, NULL, napi_default, NULL},
		{"apply", NULL, js_apply, NULL, NULL, NULL, napi_default, NULL},
		{"applyAsync", NULL, js_apply_async, NULL, NULL, NULL, napi_default, NULL},
		{"diffFile", NULL, js_diff_file, NULL, NULL, NULL, napi_default, NULL},
		{"applyFile", NULL, js_apply_file, NULL, NULL, NULL, napi_default, NULL},
		{"applyInPlace", NULL, js_apply_in_place, NULL, NULL, NULL, napi_default, NULL},
		{"inspectFile", NULL, js_inspect_file, NULL, NULL, NULL, napi_default, NULL},
		{"verifyFile", NULL, js_verify_file, NULL, NULL, NULL, napi_default, NULL},
		{"diffTree", NULL, js_diff_tree, NULL, NULL, NULL, napi_default, NULL},
		{"applyTree", NULL, js_apply_tree, NULL, NULL, NULL, napi_default, NULL},
		{"rollbackTree", NULL, js_rollback_tree, NULL, NULL, NULL, napi_default, NULL},
		{"inspectTree", NULL, js_inspect_tree, NULL, NULL, NULL, napi_default, NULL},
		{"verifyTree", NULL, js_verify_tree, NULL, NULL, NULL, napi_default, NULL},
	};
	CHECK_NAPI(napi_define_class(env, "Cancel", NAPI_AUTO_LENGTH, js_cancel_create, NULL, 1, cancel_methods,
				     &cancel_class));
	CHECK_NAPI(napi_set_named_property(env, exports, "Cancel", cancel_class));
	CHECK_NAPI(napi_define_properties(env, exports, sizeof functions / sizeof functions[0], functions));
	return exports;
}

NAPI_MODULE(weld, init)
