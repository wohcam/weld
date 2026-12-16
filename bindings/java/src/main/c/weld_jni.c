/* The native half of the weld package: each Java call borrows the arrays' bytes and calls weld's C interface. */
#include <jni.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <weld/c.h>

/* Zero-filled options hold the defaults once their size is set. */
#define CLEAR_OPTIONS(options) (memset(&(options), 0, sizeof(options)), (options).size = sizeof(options))

static JavaVM *machine;
static jclass weld_class;
static jmethodID report_method;

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
	JNIEnv *env;
	jclass found;
	(void)reserved;
	machine = vm;
	if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_8) != JNI_OK) {
		return JNI_ERR;
	}
	found = (*env)->FindClass(env, "weld/Weld");
	if (found == NULL) {
		return JNI_ERR;
	}
	weld_class = (jclass)(*env)->NewGlobalRef(env, found);
	report_method = (*env)->GetStaticMethodID(env, weld_class, "report", "(Lweld/Weld$ProgressListener;IJJ)Z");
	return report_method == NULL ? JNI_ERR : JNI_VERSION_1_8;
}

typedef struct listener {
	jobject object;
	jthrowable raised;
} listener;

static int report(void *context, const weld_progress *progress)
{
	listener *l = (listener *)context;
	JNIEnv *env;
	int attached = 0;
	jboolean stop;
	if ((*machine)->GetEnv(machine, (void **)&env, JNI_VERSION_1_8) == JNI_EDETACHED) {
		if ((*machine)->AttachCurrentThread(machine, (void **)&env, NULL) != JNI_OK) {
			return 1;
		}
		attached = 1;
	}
	stop = (*env)->CallStaticBooleanMethod(env, weld_class, report_method, l->object, (jint)progress->phase,
					       (jlong)progress->done, (jlong)progress->total);
	if ((*env)->ExceptionCheck(env)) {
		jthrowable raised = (*env)->ExceptionOccurred(env);
		(*env)->ExceptionClear(env);
		if (l->raised == NULL) {
			l->raised = (jthrowable)(*env)->NewGlobalRef(env, raised);
		}
		(*env)->DeleteLocalRef(env, raised);
		stop = JNI_TRUE;
	}
	if (attached) {
		(*machine)->DetachCurrentThread(machine);
	}
	return stop ? 1 : 0;
}

/* A call's progress listener, from its start to its end on the calling thread. */
static void begin(JNIEnv *env, jobject progress, listener *l, weld_progress_fn *fn, void **context)
{
	l->object = progress != NULL ? (*env)->NewGlobalRef(env, progress) : NULL;
	l->raised = NULL;
	if (l->object != NULL) {
		*fn = report;
		*context = l;
	}
}

/* Throws what the listener threw, or a WeldException for a failed status. */
static void end(JNIEnv *env, listener *l, int status, const weld_error *error)
{
	if (l != NULL && l->object != NULL) {
		(*env)->DeleteGlobalRef(env, l->object);
	}
	if (l != NULL && l->raised != NULL) {
		(*env)->Throw(env, l->raised);
		(*env)->DeleteGlobalRef(env, l->raised);
		return;
	}
	if (status != WELD_OK) {
		jclass type = (*env)->FindClass(env, "weld/Weld$WeldException");
		jmethodID make = (*env)->GetMethodID(env, type, "<init>", "(IJLjava/lang/String;)V");
		jstring detail = (*env)->NewStringUTF(env, error->detail);
		jobject thrown = (*env)->NewObject(env, type, make, (jint)status, (jlong)error->offset, detail);
		(*env)->Throw(env, (jthrowable)thrown);
	}
}

static void diff_settings(JNIEnv *env, jlongArray settings, weld_diff_options *options)
{
	jlong s[8];
	(*env)->GetLongArrayRegion(env, settings, 0, 8, s);
	CLEAR_OPTIONS(*options);
	options->profile = (int)s[0];
	options->level = (int)s[1];
	options->codec = (int)s[2];
	options->threads = (int)s[3];
	options->memory_budget = (uint64_t)s[4];
	options->no_executable_aware = s[5] == 0;
	options->no_transform_streams = s[6] == 0;
	options->cancel = (weld_cancel *)(intptr_t)s[7];
}

static void apply_settings(JNIEnv *env, jlongArray settings, weld_apply_options *options)
{
	jlong s[4];
	(*env)->GetLongArrayRegion(env, settings, 0, 4, s);
	CLEAR_OPTIONS(*options);
	options->threads = (int)s[0];
	options->memory_limit = (uint64_t)s[1];
	options->no_verify_old = s[2] == 0;
	options->cancel = (weld_cancel *)(intptr_t)s[3];
}

/* An array's bytes for the length of a call; null for a null array. */
typedef struct bytes {
	jbyteArray array;
	jbyte *data;
	size_t size;
} bytes;

static bytes borrow(JNIEnv *env, jbyteArray array)
{
	bytes b = {array, NULL, 0};
	if (array != NULL) {
		b.size = (size_t)(*env)->GetArrayLength(env, array);
		b.data = (*env)->GetByteArrayElements(env, array, NULL);
	}
	return b;
}

static void give_back(JNIEnv *env, bytes b, int written)
{
	if (b.data != NULL) {
		(*env)->ReleaseByteArrayElements(env, b.array, b.data, written ? 0 : JNI_ABORT);
	}
}

static jobject patch_info(JNIEnv *env, const weld_patch_info *info)
{
	jclass type = (*env)->FindClass(env, "weld/Weld$PatchInfo");
	jmethodID make = (*env)->GetMethodID(env, type, "<init>", "(IJJ[B[BIJJZIIJJJJJ)V");
	jbyteArray old_hash = (*env)->NewByteArray(env, 32);
	jbyteArray new_hash = (*env)->NewByteArray(env, 32);
	(*env)->SetByteArrayRegion(env, old_hash, 0, 32, (const jbyte *)info->old_hash);
	(*env)->SetByteArrayRegion(env, new_hash, 0, 32, (const jbyte *)info->new_hash);
	return (*env)->NewObject(env, type, make, (jint)info->version, (jlong)info->old_size, (jlong)info->new_size,
				 old_hash, new_hash, (jint)info->hash_size, (jlong)info->chunks, (jlong)info->memory,
				 (jboolean)(info->executable_aware != 0), (jint)info->executable_format,
				 (jint)info->instruction_set, (jlong)info->executable_elements, (jlong)info->map_blocks,
				 (jlong)info->changed_fields, (jlong)info->executable_rules,
				 (jlong)info->compressed_streams);
}

static jobject tree_info(JNIEnv *env, const weld_tree_info *info, const weld_patch_info *inner)
{
	jclass type = (*env)->FindClass(env, "weld/Weld$TreeInfo");
	jmethodID make = (*env)->GetMethodID(env, type, "<init>", "(JJJJJJJJLweld/Weld$PatchInfo;)V");
	jobject patch = patch_info(env, inner);
	return (*env)->NewObject(env, type, make, (jlong)info->files, (jlong)info->folders, (jlong)info->links,
				 (jlong)info->kept, (jlong)info->copied, (jlong)info->rebuilt, (jlong)info->removed,
				 (jlong)info->read, patch);
}

JNIEXPORT jstring JNICALL Java_weld_Weld_version(JNIEnv *env, jclass type)
{
	(void)type;
	return (*env)->NewStringUTF(env, weld_version());
}

JNIEXPORT jlong JNICALL Java_weld_Weld_cancelCreate(JNIEnv *env, jclass type)
{
	(void)env;
	(void)type;
	return (jlong)(intptr_t)weld_cancel_create();
}

JNIEXPORT void JNICALL Java_weld_Weld_cancelRequest(JNIEnv *env, jclass type, jlong handle)
{
	(void)env;
	(void)type;
	weld_cancel_request((weld_cancel *)(intptr_t)handle);
}

JNIEXPORT void JNICALL Java_weld_Weld_cancelDestroy(JNIEnv *env, jclass type, jlong handle)
{
	(void)env;
	(void)type;
	weld_cancel_destroy((weld_cancel *)(intptr_t)handle);
}

JNIEXPORT jbyteArray JNICALL Java_weld_Weld_diffBuffer(JNIEnv *env, jclass type, jbyteArray old_array,
						       jbyteArray new_array, jlongArray settings, jobject progress)
{
	weld_diff_options options;
	weld_error error;
	listener l;
	bytes old_bytes = borrow(env, old_array);
	bytes new_bytes = borrow(env, new_array);
	uint8_t *patch = NULL;
	size_t size = 0;
	int status;
	jbyteArray out = NULL;
	(void)type;
	diff_settings(env, settings, &options);
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_diff_buffer((const uint8_t *)old_bytes.data, old_bytes.size, (const uint8_t *)new_bytes.data,
				  new_bytes.size, &patch, &size, &options, &error);
	give_back(env, new_bytes, 0);
	give_back(env, old_bytes, 0);
	end(env, &l, status, &error);
	if (status == WELD_OK && !(*env)->ExceptionCheck(env)) {
		out = (*env)->NewByteArray(env, (jsize)size);
		(*env)->SetByteArrayRegion(env, out, 0, (jsize)size, (const jbyte *)patch);
	}
	weld_free(patch);
	return out;
}

JNIEXPORT jobject JNICALL Java_weld_Weld_inspectBuffer(JNIEnv *env, jclass type, jbyteArray patch_array)
{
	weld_patch_info info;
	weld_error error;
	bytes patch = borrow(env, patch_array);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_inspect((const uint8_t *)patch.data, patch.size, &info, &error);
	give_back(env, patch, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? patch_info(env, &info) : NULL;
}

JNIEXPORT jobject JNICALL Java_weld_Weld_verifyBuffer(JNIEnv *env, jclass type, jbyteArray patch_array)
{
	weld_patch_info info;
	weld_error error;
	bytes patch = borrow(env, patch_array);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_verify((const uint8_t *)patch.data, patch.size, NULL, &info, &error);
	give_back(env, patch, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? patch_info(env, &info) : NULL;
}

JNIEXPORT jlong JNICALL Java_weld_Weld_applySize(JNIEnv *env, jclass type, jbyteArray patch_array, jlongArray settings)
{
	weld_apply_options options;
	weld_error error;
	bytes patch = borrow(env, patch_array);
	uint64_t size = 0;
	int status;
	(void)type;
	apply_settings(env, settings, &options);
	status = weld_apply_size((const uint8_t *)patch.data, patch.size, &options, &size, &error);
	give_back(env, patch, 0);
	end(env, NULL, status, &error);
	return (jlong)size;
}

JNIEXPORT void JNICALL Java_weld_Weld_applyBuffer(JNIEnv *env, jclass type, jbyteArray old_array,
						  jbyteArray patch_array, jbyteArray out_array, jlongArray settings,
						  jobject progress)
{
	weld_apply_options options;
	weld_error error;
	listener l;
	bytes old_bytes = borrow(env, old_array);
	bytes patch = borrow(env, patch_array);
	bytes out = borrow(env, out_array);
	int status;
	(void)type;
	apply_settings(env, settings, &options);
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_apply((const uint8_t *)old_bytes.data, old_bytes.size, (const uint8_t *)patch.data, patch.size,
			    (uint8_t *)out.data, out.size, &options, &error);
	give_back(env, out, status == WELD_OK);
	give_back(env, patch, 0);
	give_back(env, old_bytes, 0);
	end(env, &l, status, &error);
}

static const char *path_of(bytes b)
{
	return (const char *)b.data;
}

JNIEXPORT void JNICALL Java_weld_Weld_diffFile(JNIEnv *env, jclass type, jbyteArray old_path, jbyteArray new_path,
					       jbyteArray patch_path, jboolean overwrite, jlongArray settings,
					       jobject progress)
{
	weld_diff_options options;
	weld_file_options files;
	weld_error error;
	listener l;
	bytes a = borrow(env, old_path), b = borrow(env, new_path), c = borrow(env, patch_path);
	int status;
	(void)type;
	diff_settings(env, settings, &options);
	CLEAR_OPTIONS(files);
	files.overwrite = overwrite ? 1 : 0;
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_diff_file(path_of(a), path_of(b), path_of(c), &options, &files, &error);
	give_back(env, c, 0);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, &l, status, &error);
}

JNIEXPORT void JNICALL Java_weld_Weld_applyFile(JNIEnv *env, jclass type, jbyteArray old_path, jbyteArray patch_path,
						jbyteArray new_path, jboolean overwrite, jlongArray settings,
						jobject progress)
{
	weld_apply_options options;
	weld_file_options files;
	weld_error error;
	listener l;
	bytes a = borrow(env, old_path), b = borrow(env, patch_path), c = borrow(env, new_path);
	int status;
	(void)type;
	apply_settings(env, settings, &options);
	CLEAR_OPTIONS(files);
	files.overwrite = overwrite ? 1 : 0;
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_apply_file(path_of(a), path_of(b), path_of(c), &options, &files, &error);
	give_back(env, c, 0);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, &l, status, &error);
}

JNIEXPORT void JNICALL Java_weld_Weld_applyInPlace(JNIEnv *env, jclass type, jbyteArray path, jbyteArray patch_path,
						   jlongArray settings, jobject progress)
{
	weld_apply_options options;
	weld_error error;
	listener l;
	bytes a = borrow(env, path), b = borrow(env, patch_path);
	int status;
	(void)type;
	apply_settings(env, settings, &options);
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_apply_in_place(path_of(a), path_of(b), &options, NULL, &error);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, &l, status, &error);
}

JNIEXPORT void JNICALL Java_weld_Weld_diffTree(JNIEnv *env, jclass type, jbyteArray old_tree, jbyteArray new_tree,
					       jbyteArray patch_path, jboolean overwrite, jlongArray settings,
					       jobject progress)
{
	weld_diff_options options;
	weld_tree_options trees;
	weld_error error;
	listener l;
	bytes a = borrow(env, old_tree), b = borrow(env, new_tree), c = borrow(env, patch_path);
	int status;
	(void)type;
	diff_settings(env, settings, &options);
	CLEAR_OPTIONS(trees);
	trees.overwrite = overwrite ? 1 : 0;
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_diff_tree(path_of(a), path_of(b), path_of(c), &options, &trees, &error);
	give_back(env, c, 0);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, &l, status, &error);
}

JNIEXPORT void JNICALL Java_weld_Weld_applyTree(JNIEnv *env, jclass type, jbyteArray tree, jbyteArray patch_path,
						jboolean backup, jlongArray settings, jobject progress)
{
	weld_apply_options options;
	weld_tree_options trees;
	weld_error error;
	listener l;
	bytes a = borrow(env, tree), b = borrow(env, patch_path);
	int status;
	(void)type;
	apply_settings(env, settings, &options);
	CLEAR_OPTIONS(trees);
	trees.backup = backup ? 1 : 0;
	begin(env, progress, &l, &options.progress, &options.progress_context);
	status = weld_apply_tree(path_of(a), path_of(b), &options, &trees, &error);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, &l, status, &error);
}

JNIEXPORT jobject JNICALL Java_weld_Weld_inspectFile(JNIEnv *env, jclass type, jbyteArray patch_path)
{
	weld_patch_info info;
	weld_error error;
	bytes a = borrow(env, patch_path);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_inspect_file(path_of(a), &info, &error);
	give_back(env, a, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? patch_info(env, &info) : NULL;
}

JNIEXPORT jobject JNICALL Java_weld_Weld_verifyFile(JNIEnv *env, jclass type, jbyteArray patch_path,
						    jbyteArray old_path)
{
	weld_patch_info info;
	weld_error error;
	bytes a = borrow(env, patch_path), b = borrow(env, old_path);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	status = weld_verify_file(path_of(a), path_of(b), NULL, &info, &error);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? patch_info(env, &info) : NULL;
}

JNIEXPORT void JNICALL Java_weld_Weld_rollbackTree(JNIEnv *env, jclass type, jbyteArray tree)
{
	weld_error error;
	bytes a = borrow(env, tree);
	int status;
	(void)type;
	status = weld_rollback_tree(path_of(a), NULL, &error);
	give_back(env, a, 0);
	end(env, NULL, status, &error);
}

JNIEXPORT jobject JNICALL Java_weld_Weld_inspectTree(JNIEnv *env, jclass type, jbyteArray patch_path)
{
	weld_tree_info info;
	weld_patch_info inner;
	weld_error error;
	bytes a = borrow(env, patch_path);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	memset(&inner, 0, sizeof inner);
	inner.size = sizeof inner;
	status = weld_inspect_tree(path_of(a), &info, &inner, &error);
	give_back(env, a, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? tree_info(env, &info, &inner) : NULL;
}

JNIEXPORT jobject JNICALL Java_weld_Weld_verifyTree(JNIEnv *env, jclass type, jbyteArray patch_path,
						    jbyteArray old_tree)
{
	weld_tree_info info;
	weld_patch_info inner;
	weld_error error;
	bytes a = borrow(env, patch_path), b = borrow(env, old_tree);
	int status;
	(void)type;
	memset(&info, 0, sizeof info);
	info.size = sizeof info;
	memset(&inner, 0, sizeof inner);
	inner.size = sizeof inner;
	status = weld_verify_tree(path_of(a), path_of(b), NULL, &info, &inner, &error);
	give_back(env, b, 0);
	give_back(env, a, 0);
	end(env, NULL, status, &error);
	return status == WELD_OK ? tree_info(env, &info, &inner) : NULL;
}
