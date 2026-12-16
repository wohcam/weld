#include "core/error.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "engine/memory_io.hpp"

#include <weld/c.h>
#include <weld/error.hpp>
#include <weld/file.hpp>
#include <weld/patch.hpp>
#include <weld/tree.hpp>
#include <weld/version.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef WELD_C_EXPORTS
#include <atomic>
#include <cstdlib>
#endif
#endif
#if defined(WELD_C_EXPORTS) && defined(_WIN32)
#include <malloc.h>
#endif

struct weld_cancel { // NOLINT(readability-identifier-naming): a C name.
	std::stop_source source;
};

namespace {

namespace fs = std::filesystem;

template<class Enum> constexpr bool same(int c_value, Enum value) noexcept
{
	return c_value == static_cast<int>(value);
}

using weld::Codec;
using weld::ErrorCode;
using weld::ExecutableFormat;
using weld::InstructionSet;
using weld::Phase;
using weld::Profile;

static_assert(same(WELD_ERROR_INVALID_PATCH, ErrorCode::kInvalidPatch) &&
	      same(WELD_ERROR_UNSUPPORTED, ErrorCode::kUnsupported) && same(WELD_ERROR_LIMITS, ErrorCode::kLimits) &&
	      same(WELD_ERROR_OLD_MISMATCH, ErrorCode::kOldMismatch) &&
	      same(WELD_ERROR_NEW_MISMATCH, ErrorCode::kNewMismatch) && same(WELD_ERROR_IO, ErrorCode::kIo) &&
	      same(WELD_ERROR_EXISTS, ErrorCode::kExists) && same(WELD_ERROR_CANCELLED, ErrorCode::kCancelled) &&
	      same(WELD_ERROR_OUT_OF_MEMORY, ErrorCode::kOutOfMemory) &&
	      same(WELD_ERROR_INVALID_ARGUMENT, ErrorCode::kInvalidArgument) &&
	      same(WELD_ERROR_BUSY, ErrorCode::kBusy) && same(WELD_ERROR_INTERNAL, ErrorCode::kInternal));
static_assert(same(WELD_PROFILE_BALANCED, Profile::kBalanced) && same(WELD_PROFILE_FAST, Profile::kFast) &&
	      same(WELD_PROFILE_MAX, Profile::kMax));
static_assert(same(WELD_CODEC_DEFAULT, Codec::kDefault) && same(WELD_CODEC_ZSTD, Codec::kZstd) &&
	      same(WELD_CODEC_LZMA2, Codec::kLzma2) && same(WELD_CODEC_LZ4, Codec::kLz4) &&
	      same(WELD_CODEC_RAW, Codec::kRaw));
static_assert(same(WELD_EXECUTABLE_NONE, ExecutableFormat::kNone) && same(WELD_EXECUTABLE_PE, ExecutableFormat::kPe) &&
	      same(WELD_EXECUTABLE_ELF, ExecutableFormat::kElf) &&
	      same(WELD_EXECUTABLE_MACHO, ExecutableFormat::kMachO) &&
	      same(WELD_EXECUTABLE_WASM, ExecutableFormat::kWasm) && same(WELD_EXECUTABLE_DEX, ExecutableFormat::kDex));
static_assert(same(WELD_INSTRUCTION_SET_NONE, InstructionSet::kNone) &&
	      same(WELD_INSTRUCTION_SET_X64, InstructionSet::kX64) &&
	      same(WELD_INSTRUCTION_SET_ARM64, InstructionSet::kArm64) &&
	      same(WELD_INSTRUCTION_SET_X86, InstructionSet::kX86) &&
	      same(WELD_INSTRUCTION_SET_ARM, InstructionSet::kArm) &&
	      same(WELD_INSTRUCTION_SET_RISCV64, InstructionSet::kRiscV64) &&
	      same(WELD_INSTRUCTION_SET_WASM, InstructionSet::kWasm) &&
	      same(WELD_INSTRUCTION_SET_DALVIK, InstructionSet::kDalvik));
static_assert(same(WELD_PHASE_SEARCH, Phase::kSearch) && same(WELD_PHASE_ENCODE, Phase::kEncode) &&
	      same(WELD_PHASE_CHECK, Phase::kCheck) && same(WELD_PHASE_REBUILD, Phase::kRebuild) &&
	      same(WELD_PHASE_WRITE, Phase::kWrite) && same(WELD_PHASE_SCAN, Phase::kScan) &&
	      same(WELD_PHASE_STAGE, Phase::kStage) && same(WELD_PHASE_COMMIT, Phase::kCommit));

// No option struct has padding, so a field a later version adds lies past every byte this one copies.
static_assert(sizeof(weld_diff_options) ==
	      sizeof(std::size_t) + (8 * sizeof(int)) + (3 * sizeof(void *)) + sizeof(std::uint64_t));
static_assert(sizeof(weld_apply_options) ==
	      sizeof(std::size_t) + (2 * sizeof(int)) + (3 * sizeof(void *)) + sizeof(std::uint64_t));
static_assert(sizeof(weld_file_options) == sizeof(std::size_t) + (4 * sizeof(int)));
static_assert(sizeof(weld_in_place_options) ==
	      sizeof(std::size_t) + sizeof(void *) + (2 * sizeof(int)) + sizeof(std::uint64_t));
static_assert(sizeof(weld_tree_options) == sizeof(std::size_t) + (4 * sizeof(int)));
static_assert(sizeof(weld_allocator) == sizeof(std::size_t) + (3 * sizeof(void *)));

// The most a struct may state as its size.
constexpr std::size_t kMostSize = 4096;

// The least size a caller may state for each struct: where its last field of 1.0.0 ends, which stays when later
// versions add fields.
template<class T> constexpr std::size_t kLeastSize = 0;
template<>
constexpr std::size_t kLeastSize<weld_diff_options> =
	offsetof(weld_diff_options, memory_budget) + sizeof(std::uint64_t);
template<>
constexpr std::size_t kLeastSize<weld_apply_options> =
	offsetof(weld_apply_options, memory_limit) + sizeof(std::uint64_t);
template<> constexpr std::size_t kLeastSize<weld_file_options> = offsetof(weld_file_options, resume) + sizeof(int);
template<>
constexpr std::size_t kLeastSize<weld_in_place_options> =
	offsetof(weld_in_place_options, scratch_limit) + sizeof(std::uint64_t);
template<> constexpr std::size_t kLeastSize<weld_tree_options> = offsetof(weld_tree_options, overwrite) + sizeof(int);
#ifdef WELD_C_EXPORTS
template<> constexpr std::size_t kLeastSize<weld_allocator> = offsetof(weld_allocator, context) + sizeof(void *);
#endif
template<>
constexpr std::size_t kLeastSize<weld_patch_info> =
	offsetof(weld_patch_info, compressed_streams) + sizeof(std::uint64_t);
template<> constexpr std::size_t kLeastSize<weld_tree_info> = offsetof(weld_tree_info, read) + sizeof(std::uint64_t);

// Whether the reserved fields are zero, and the profile and codec fit the C++ enums, which turn away the values they
// do not know as unsupported.
bool known_values(const weld_diff_options &options) noexcept
{
	constexpr int kMost = std::numeric_limits<std::uint8_t>::max();
	return options.reserved == 0 && options.profile >= 0 && options.profile <= kMost && options.codec >= 0 &&
	       options.codec <= kMost;
}

bool known_values(const weld_in_place_options &options) noexcept
{
	return options.reserved == 0;
}

template<class T> bool known_values(const T & /*options*/) noexcept
{
	return true;
}

// Every option's default is 0.
template<class T> void init_options(T *options, std::size_t size) noexcept
{
	if (options == nullptr) {
		return;
	}
	std::memset(static_cast<void *>(options), 0, size);
	if (size >= sizeof(options->size)) {
		options->size = size;
	}
}

int report(weld_error *error, int code, std::uint32_t system_error, std::uint64_t offset,
	   std::string_view detail) noexcept
{
	if (error != nullptr) {
		*error = weld_error{};
		error->code = code;
		error->system_error = system_error;
		error->offset = offset;
		std::size_t length = std::min(detail.size(), sizeof(error->detail) - 1);
		// A cut stops before a UTF-8 character whose bytes do not all fit.
		constexpr unsigned kFollowMask = 0xC0;
		constexpr unsigned kFollow = 0x80;
		while (length < detail.size() && length > 0 &&
		       (static_cast<unsigned char>(detail[length]) & kFollowMask) == kFollow) {
			--length;
		}
		std::ranges::copy(detail.substr(0, length), error->detail);
	}
	return code;
}

int fail(weld_error *error, int code, std::uint64_t offset, std::string_view detail) noexcept
{
	return report(error, code, 0, offset, detail);
}

int fail(weld_error *error, const weld::Error &cause) noexcept
{
	return report(error, static_cast<int>(cause.code), cause.system_error, cause.offset, cause.detail);
}

// Reads the caller's options into out, the defaults for a null pointer. Their size must be from the 1.0.0 size to
// kMostSize, and the bytes past those this library knows, and its reserved fields, must be zero, so that a field it
// cannot honour is not dropped silently.
template<class T> int read_options(const T *in, T &out, weld_error *error) noexcept
{
	out = T{};
	if (in == nullptr) {
		return WELD_OK;
	}
	if (in->size < kLeastSize<T> || in->size > kMostSize) {
		return fail(error, WELD_ERROR_INVALID_ARGUMENT, 0, "an options struct states a size out of range");
	}
	const std::size_t known = std::min(in->size, sizeof(T));
	const std::span<const std::byte> bytes(reinterpret_cast<const std::byte *>(in), in->size);
	std::memcpy(static_cast<void *>(&out), in, known);
	if (std::ranges::any_of(bytes.subspan(known), [](std::byte b) { return b != std::byte{0}; }) ||
	    !known_values(out)) {
		return fail(error, WELD_ERROR_UNSUPPORTED, 0,
			    "an options struct holds a field or value this library does not know");
	}
	return WELD_OK;
}

// A result struct, which may be null, states a size from its 1.0.0 size to kMostSize.
template<class T> int check_result(const T *out, weld_error *error) noexcept
{
	if (out != nullptr && (out->size < kLeastSize<T> || out->size > kMostSize)) {
		return fail(error, WELD_ERROR_INVALID_ARGUMENT, 0, "a result struct states a size out of range");
	}
	return WELD_OK;
}

// Writes what of all fits in out, zeroes the caller's bytes past it, and stores the count written in its size.
template<class T> void put_result(T all, T *out) noexcept
{
	if (out == nullptr) {
		return;
	}
	const std::size_t caller = out->size;
	all.size = std::min(caller, sizeof(T));
	std::memcpy(static_cast<void *>(out), &all, all.size);
	if (caller > all.size) {
		std::memset(reinterpret_cast<std::byte *>(out) + all.size, 0, caller - all.size);
	}
}

int done(weld_error *error) noexcept
{
	return report(error, WELD_OK, 0, 0, {});
}

template<class T> int result(const std::expected<T, weld::Error> &outcome, weld_error *error) noexcept
{
	return outcome ? done(error) : fail(error, outcome.error());
}

std::optional<fs::path> path_of(const char *utf8)
{
	if (utf8 == nullptr) {
		return std::nullopt;
	}
	const std::string_view text(utf8);
	std::u8string chars(text.size(), u8'\0');
	std::ranges::transform(text, chars.begin(), [](char c) { return static_cast<char8_t>(c); });
	return fs::path(chars);
}

// The stop a call's options ask for: the caller's cancel, or a progress callback that returns nonzero. It must
// outlive the call.
class CallStop {
public:
	CallStop(weld_cancel *cancel, weld_progress_fn progress, void *context) : progress_(progress), context_(context)
	{
		if (cancel != nullptr) {
			link_.emplace(cancel->source.get_token(), Request{&source_});
		}
	}

	std::stop_token token() const noexcept { return source_.get_token(); }

	weld::ProgressCallback callback() const
	{
		if (progress_ == nullptr) {
			return {};
		}
		return [this](const weld::Progress &progress) {
			const weld_progress reported{.phase = static_cast<int>(progress.phase),
						     .done = progress.done,
						     .total = progress.total};
			if (progress_(context_, &reported) != 0) {
				source_.request_stop();
			}
		};
	}

private:
	struct Request {
		std::stop_source *source;
		void operator()() const noexcept { source->request_stop(); }
	};

	// The progress callback asks for a stop through a const call.
	mutable std::stop_source source_;
	weld_progress_fn progress_;
	void *context_;
	std::optional<std::stop_callback<Request>> link_;
};

weld::DiffOptions diff_options(const weld_diff_options &in, const CallStop &stop)
{
	weld::DiffOptions out;
	out.profile = static_cast<weld::Profile>(in.profile);
	out.level = in.level;
	out.window_log = in.window_log;
	out.codec = static_cast<weld::Codec>(in.codec);
	out.threads = in.threads;
	out.memory_budget = in.memory_budget;
	out.executable_aware = in.no_executable_aware == 0;
	out.transform_streams = in.no_transform_streams == 0;
	out.stop = stop.token();
	out.progress = stop.callback();
	return out;
}

weld::ApplyOptions apply_options(const weld_apply_options &in, const CallStop &stop)
{
	weld::ApplyOptions out;
	out.memory_limit = in.memory_limit;
	out.verify_old = in.no_verify_old == 0;
	out.threads = in.threads;
	out.stop = stop.token();
	out.progress = stop.callback();
	return out;
}

weld::FileOptions file_options(const weld_file_options &in)
{
	return {.overwrite = in.overwrite != 0,
		.flush = in.flush != 0,
		.map_old = in.no_map_old == 0,
		.resume = in.resume != 0};
}

weld::TreeOptions tree_options(const weld_tree_options &in)
{
	return {.backup = in.backup != 0,
		.flush = in.flush != 0,
		.times = in.times != 0,
		.overwrite = in.overwrite != 0};
}

weld_patch_info c_info(const weld::PatchInfo &info) noexcept
{
	weld_patch_info all{};
	all.version = info.version;
	all.hash_size = info.hash_size;
	all.old_size = info.old_size;
	all.new_size = info.new_size;
	std::memcpy(all.old_hash, info.old_hash.data(), sizeof(all.old_hash));
	std::memcpy(all.new_hash, info.new_hash.data(), sizeof(all.new_hash));
	all.chunks = info.chunks;
	all.memory = info.memory;
	all.executable_aware = info.executable_aware ? 1 : 0;
	all.executable_format = static_cast<int>(info.executable_format);
	all.instruction_set = static_cast<int>(info.instruction_set);
	all.executable_elements = info.executable_elements;
	all.map_blocks = info.map_blocks;
	all.changed_fields = info.changed_fields;
	all.executable_rules = info.executable_rules;
	all.compressed_streams = info.compressed_streams;
	return all;
}

weld_tree_info c_tree_info(const weld::TreeInfo &info) noexcept
{
	weld_tree_info all{};
	all.files = info.files;
	all.folders = info.folders;
	all.links = info.links;
	all.kept = info.kept;
	all.copied = info.copied;
	all.rebuilt = info.rebuilt;
	all.removed = info.removed;
	all.read = info.read;
	return all;
}

std::span<const std::byte> bytes_of(const std::uint8_t *data, std::size_t size) noexcept
{
	return data == nullptr ? std::span<const std::byte>() : std::as_bytes(std::span(data, size));
}

int null_argument(weld_error *error, std::string_view what) noexcept
{
	return fail(error, WELD_ERROR_INVALID_ARGUMENT, 0, what);
}

int out_of_memory(weld_error *error) noexcept
{
	return fail(error, WELD_ERROR_OUT_OF_MEMORY, 0, "out of memory");
}

} // namespace

#ifdef WELD_C_EXPORTS
namespace {

// The allocator weld_set_allocator names, and how many blocks operator new has out, which must be none for it to
// change.
constinit weld_allocator chosen{};                  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::atomic<bool> custom{false};          // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::atomic<std::uint64_t> blocks_out{0}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

// What plain operator new must align to, which the C heap gives too.
constexpr std::size_t kPlain = __STDCPP_DEFAULT_NEW_ALIGNMENT__;

// The allocator sees every allocation only where the library carries its own C++ runtime, whose allocations then go
// through this operator new: the static runtime on Windows, and the libstdc++ linked in on Linux.
#if (defined(_WIN32) && !defined(_DLL)) || (defined(__linux__) && !defined(__ANDROID__))
constexpr bool kRuntimeLinkedIn = true;
#else
constexpr bool kRuntimeLinkedIn = false;
#endif

void *take(std::size_t size, std::size_t alignment) noexcept
{
	size = std::max<std::size_t>(size, 1);
	void *block = nullptr;
	if (custom.load(std::memory_order_acquire)) {
		block = chosen.allocate(chosen.context, size, alignment);
	} else if (alignment <= kPlain) {
		block = std::malloc(size); // NOLINT(cppcoreguidelines-no-malloc): operator new itself.
	} else {
#ifdef _WIN32
		block = _aligned_malloc(size, alignment);
#else
		block = std::aligned_alloc(alignment, ((size + alignment - 1) / alignment) * alignment);
#endif
	}
	if (block != nullptr) {
		blocks_out.fetch_add(1, std::memory_order_relaxed);
	}
	return block;
}

void give_back(void *block, [[maybe_unused]] std::size_t alignment) noexcept
{
	if (block == nullptr) {
		return;
	}
	blocks_out.fetch_sub(1, std::memory_order_relaxed);
	if (custom.load(std::memory_order_acquire)) {
		chosen.deallocate(chosen.context, block);
#ifdef _WIN32
	} else if (alignment > kPlain) {
		_aligned_free(block);
#endif
	} else {
		std::free(block); // NOLINT(cppcoreguidelines-no-malloc): operator delete itself.
	}
}

void *take_or_throw(std::size_t size, std::size_t alignment)
{
	void *block = take(size, alignment);
	if (block == nullptr) {
		throw std::bad_alloc();
	}
	return block;
}

} // namespace

// The shared library's own operator new and delete, which its export list keeps to itself, so that every allocation
// weld's code makes there goes to the allocator weld_set_allocator names. Each standard library names the parameters
// its own way.
// NOLINTBEGIN(readability-inconsistent-declaration-parameter-name)
void *operator new(std::size_t size)
{
	return take_or_throw(size, kPlain);
}
void *operator new[](std::size_t size)
{
	return take_or_throw(size, kPlain);
}
void *operator new(std::size_t size, const std::nothrow_t & /*tag*/) noexcept
{
	return take(size, kPlain);
}
void *operator new[](std::size_t size, const std::nothrow_t & /*tag*/) noexcept
{
	return take(size, kPlain);
}
void *operator new(std::size_t size, std::align_val_t alignment)
{
	return take_or_throw(size, static_cast<std::size_t>(alignment));
}
void *operator new[](std::size_t size, std::align_val_t alignment)
{
	return take_or_throw(size, static_cast<std::size_t>(alignment));
}
void *operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t & /*tag*/) noexcept
{
	return take(size, static_cast<std::size_t>(alignment));
}
void *operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t & /*tag*/) noexcept
{
	return take(size, static_cast<std::size_t>(alignment));
}
void operator delete(void *block) noexcept
{
	give_back(block, kPlain);
}
void operator delete[](void *block) noexcept
{
	give_back(block, kPlain);
}
void operator delete(void *block, std::size_t /*size*/) noexcept
{
	give_back(block, kPlain);
}
void operator delete[](void *block, std::size_t /*size*/) noexcept
{
	give_back(block, kPlain);
}
void operator delete(void *block, const std::nothrow_t & /*tag*/) noexcept
{
	give_back(block, kPlain);
}
void operator delete[](void *block, const std::nothrow_t & /*tag*/) noexcept
{
	give_back(block, kPlain);
}
void operator delete(void *block, std::align_val_t alignment) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
void operator delete[](void *block, std::align_val_t alignment) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
void operator delete(void *block, std::size_t /*size*/, std::align_val_t alignment) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
void operator delete[](void *block, std::size_t /*size*/, std::align_val_t alignment) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
void operator delete(void *block, std::align_val_t alignment, const std::nothrow_t & /*tag*/) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
void operator delete[](void *block, std::align_val_t alignment, const std::nothrow_t & /*tag*/) noexcept
{
	give_back(block, static_cast<std::size_t>(alignment));
}
// NOLINTEND(readability-inconsistent-declaration-parameter-name)
#endif

extern "C" {

WELD_C_API const char *weld_version(void)
{
	return weld::version().data();
}

WELD_C_API int weld_version_number(void)
{
	return weld::kVersionNumber;
}

WELD_C_API int weld_format_version(void)
{
	return weld::kFormatVersion;
}

WELD_C_API const char *weld_error_name(int code)
{
	if (code == WELD_OK) {
		return "success";
	}
	if (code < 0 || std::cmp_greater(code, std::numeric_limits<std::uint8_t>::max())) {
		return "unknown error";
	}
	return weld::error_name(static_cast<weld::ErrorCode>(code)).data();
}

WELD_C_API int weld_set_allocator(const weld_allocator *allocator)
{
#ifdef WELD_C_EXPORTS
	if constexpr (!kRuntimeLinkedIn) {
		return WELD_ERROR_UNSUPPORTED;
	}
	weld_allocator read{};
	if (const int status = read_options(allocator, read, nullptr); status != WELD_OK) {
		return status;
	}
	if (allocator != nullptr && (read.allocate == nullptr || read.deallocate == nullptr)) {
		return WELD_ERROR_INVALID_ARGUMENT;
	}
	if (blocks_out.load(std::memory_order_acquire) != 0) {
		return WELD_ERROR_BUSY;
	}
	chosen = read;
	custom.store(allocator != nullptr, std::memory_order_release);
	return WELD_OK;
#else
	(void)allocator;
	return WELD_ERROR_UNSUPPORTED;
#endif
}

WELD_C_API void weld_diff_options_init(weld_diff_options *options, std::size_t size)
{
	init_options(options, size);
}

WELD_C_API void weld_apply_options_init(weld_apply_options *options, std::size_t size)
{
	init_options(options, size);
}

WELD_C_API void weld_file_options_init(weld_file_options *options, std::size_t size)
{
	init_options(options, size);
}

WELD_C_API void weld_in_place_options_init(weld_in_place_options *options, std::size_t size)
{
	init_options(options, size);
}

WELD_C_API void weld_tree_options_init(weld_tree_options *options, std::size_t size)
{
	init_options(options, size);
}

WELD_C_API weld_cancel *weld_cancel_create(void)
{
	try {
		return new weld_cancel;
	} catch (...) {
		return nullptr;
	}
}

WELD_C_API void weld_cancel_request(weld_cancel *cancel)
{
	if (cancel != nullptr) {
		cancel->source.request_stop();
	}
}

WELD_C_API void weld_cancel_destroy(weld_cancel *cancel)
{
	delete cancel;
}

WELD_C_API void weld_free(void *buffer)
{
	::operator delete(buffer);
}

WELD_C_API int weld_inspect(const std::uint8_t *patch, std::size_t patch_size, weld_patch_info *info, weld_error *error)
{
	if (patch == nullptr && patch_size != 0) {
		return null_argument(error, "the patch is null");
	}
	if (const int status = check_result(info, error); status != WELD_OK) {
		return status;
	}
	try {
		const std::expected<weld::PatchInfo, weld::Error> inspected =
			weld::inspect(bytes_of(patch, patch_size));
		if (inspected) {
			put_result(c_info(*inspected), info);
		}
		return result(inspected, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_verify(const std::uint8_t *patch, std::size_t patch_size, const weld_apply_options *options,
			   weld_patch_info *info, weld_error *error)
{
	if (patch == nullptr && patch_size != 0) {
		return null_argument(error, "the patch is null");
	}
	if (const int status = check_result(info, error); status != WELD_OK) {
		return status;
	}
	try {
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		const std::expected<weld::PatchInfo, weld::Error> verified =
			weld::verify(bytes_of(patch, patch_size), apply_options(given, stop));
		if (verified) {
			put_result(c_info(*verified), info);
		}
		return result(verified, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_apply(const std::uint8_t *old_data, std::size_t old_size, const std::uint8_t *patch,
			  std::size_t patch_size, std::uint8_t *out, std::size_t out_size,
			  const weld_apply_options *options, weld_error *error)
{
	if ((old_data == nullptr && old_size != 0) || (patch == nullptr && patch_size != 0) ||
	    (out == nullptr && out_size != 0)) {
		return null_argument(error, "a buffer is null");
	}
	try {
		const std::span<const std::byte> old_bytes = bytes_of(old_data, old_size);
		const std::span<const std::byte> patch_bytes = bytes_of(patch, patch_size);
		const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(patch_bytes);
		if (!info) {
			return fail(error, info.error());
		}
		if (info->new_size != out_size) {
			return fail(error, WELD_ERROR_INVALID_ARGUMENT, 0,
				    "out holds " + std::to_string(out_size) + " bytes, and the new file " +
					    std::to_string(info->new_size));
		}
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		const weld::ApplyOptions apply = apply_options(given, stop);
		if (apply.threads < 0) {
			return fail(error, WELD_ERROR_INVALID_ARGUMENT, 0, "the thread count is negative");
		}
		std::span<std::byte> room = std::as_writable_bytes(std::span(out, out_size));
		const weld::detail::OutputTarget target{.context = &room,
							.make = [](void *context, std::uint64_t) noexcept
								-> std::expected<std::span<std::byte>, weld::Error> {
								return *static_cast<std::span<std::byte> *>(context);
							},
							.reuse = false};
		const std::expected<bool, weld::Error> parallel = weld::detail::apply_parallel(
			old_bytes, nullptr, patch_bytes, target, apply, weld::detail::thread_count(apply.threads));
		if (!parallel) {
			return fail(error, parallel.error());
		}
		if (*parallel) {
			return done(error);
		}
		struct Old {
			std::span<const std::byte> bytes;
			std::uint64_t size() const noexcept { return bytes.size(); }
			bool read(std::uint64_t offset, std::span<std::byte> buffer) const noexcept
			{
				if (offset > bytes.size() || buffer.size() > bytes.size() - offset) {
					return false;
				}
				std::ranges::copy(bytes.subspan(static_cast<std::size_t>(offset), buffer.size()),
						  buffer.begin());
				return true;
			}
		} old_file{old_bytes};
		std::span<const std::byte> unread = patch_bytes;
		auto source = [&unread](std::span<std::byte> buffer) -> std::optional<std::size_t> {
			const std::size_t count = std::min(buffer.size(), unread.size());
			std::ranges::copy(unread.first(count), buffer.begin());
			unread = unread.subspan(count);
			return count;
		};
		std::size_t written = 0;
		auto sink = [&room, &written](std::span<const std::byte> data) {
			if (data.size() > room.size() - written) {
				return false;
			}
			std::ranges::copy(data, room.begin() + static_cast<std::ptrdiff_t>(written));
			written += data.size();
			return true;
		};
		return result(weld::apply(old_file, source, sink, apply), error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_apply_size(const std::uint8_t *patch, std::size_t patch_size, const weld_apply_options *options,
			       std::uint64_t *new_size, weld_error *error)
{
	if ((patch == nullptr && patch_size != 0) || new_size == nullptr) {
		return null_argument(error, "the patch or the output is null");
	}
	*new_size = 0;
	try {
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(bytes_of(patch, patch_size));
		if (!info) {
			return fail(error, info.error());
		}
		const std::uint64_t limit = given.memory_limit != 0 ? given.memory_limit
								    : weld::detail::default_apply_memory_limit();
		if (info->new_size > limit) {
			return fail(error, WELD_ERROR_LIMITS, 0, "the patch needs more memory than the limit allows");
		}
		*new_size = info->new_size;
		return done(error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_diff(const std::uint8_t *old_data, std::size_t old_size, const std::uint8_t *new_data,
			 std::size_t new_size, weld_write_fn write, void *write_context,
			 const weld_diff_options *options, weld_error *error)
{
	if ((old_data == nullptr && old_size != 0) || (new_data == nullptr && new_size != 0) || write == nullptr) {
		return null_argument(error, "a buffer or the writer is null");
	}
	try {
		weld_diff_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		auto sink = [write, write_context](std::span<const std::byte> data) {
			return write(write_context, reinterpret_cast<const std::uint8_t *>(data.data()), data.size()) ==
			       0;
		};
		return result(weld::diff(bytes_of(old_data, old_size), bytes_of(new_data, new_size), sink,
					 diff_options(given, stop)),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_diff_buffer(const std::uint8_t *old_data, std::size_t old_size, const std::uint8_t *new_data,
				std::size_t new_size, std::uint8_t **patch, std::size_t *patch_size,
				const weld_diff_options *options, weld_error *error)
{
	if ((old_data == nullptr && old_size != 0) || (new_data == nullptr && new_size != 0) || patch == nullptr ||
	    patch_size == nullptr) {
		return null_argument(error, "a buffer or an output is null");
	}
	*patch = nullptr;
	*patch_size = 0;
	try {
		weld_diff_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		const std::expected<std::vector<std::byte>, weld::Error> made = weld::diff(
			bytes_of(old_data, old_size), bytes_of(new_data, new_size), diff_options(given, stop));
		if (!made) {
			return fail(error, made.error());
		}
		auto *copy = static_cast<std::uint8_t *>(::operator new(made->size(), std::nothrow));
		if (copy == nullptr) {
			return out_of_memory(error);
		}
		std::memcpy(copy, made->data(), made->size());
		*patch = copy;
		*patch_size = made->size();
		return done(error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_inspect_file(const char *patch, weld_patch_info *info, weld_error *error)
{
	try {
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!patch_path) {
			return null_argument(error, "the patch path is null");
		}
		if (const int status = check_result(info, error); status != WELD_OK) {
			return status;
		}
		const std::expected<weld::PatchInfo, weld::Error> inspected = weld::inspect_file(*patch_path);
		if (inspected) {
			put_result(c_info(*inspected), info);
		}
		return result(inspected, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_verify_file(const char *patch, const char *old_file, const weld_apply_options *options,
				weld_patch_info *info, weld_error *error)
{
	try {
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!patch_path) {
			return null_argument(error, "the patch path is null");
		}
		if (const int status = check_result(info, error); status != WELD_OK) {
			return status;
		}
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		const std::expected<weld::PatchInfo, weld::Error> verified = weld::verify_file(
			*patch_path, path_of(old_file).value_or(fs::path()), apply_options(given, stop));
		if (verified) {
			put_result(c_info(*verified), info);
		}
		return result(verified, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_apply_file(const char *old_file, const char *patch, const char *new_file,
			       const weld_apply_options *options, const weld_file_options *file_options_in,
			       weld_error *error)
{
	try {
		const std::optional<fs::path> old_path = path_of(old_file);
		const std::optional<fs::path> patch_path = path_of(patch);
		const std::optional<fs::path> new_path = path_of(new_file);
		if (!old_path || !patch_path || !new_path) {
			return null_argument(error, "a path is null");
		}
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		weld_file_options files{};
		if (const int status = read_options(file_options_in, files, error); status != WELD_OK) {
			return status;
		}
		return result(weld::apply_file(*old_path, *patch_path, *new_path, apply_options(given, stop),
					       file_options(files)),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_apply_in_place(const char *file, const char *patch, const weld_apply_options *options,
				   const weld_in_place_options *in_place, weld_error *error)
{
	try {
		const std::optional<fs::path> file_path = path_of(file);
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!file_path || !patch_path) {
			return null_argument(error, "a path is null");
		}
		weld_in_place_options in{};
		if (const int status = read_options(in_place, in, error); status != WELD_OK) {
			return status;
		}
		const weld::InPlaceOptions in_place_options{.scratch_limit = in.scratch_limit,
							    .flush = in.flush != 0,
							    .journal = path_of(in.journal).value_or(fs::path())};
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		return result(weld::apply_in_place(*file_path, *patch_path, apply_options(given, stop),
						   in_place_options),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_diff_file(const char *old_file, const char *new_file, const char *patch,
			      const weld_diff_options *options, const weld_file_options *file_options_in,
			      weld_error *error)
{
	try {
		const std::optional<fs::path> old_path = path_of(old_file);
		const std::optional<fs::path> new_path = path_of(new_file);
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!old_path || !new_path || !patch_path) {
			return null_argument(error, "a path is null");
		}
		weld_diff_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		weld_file_options files{};
		if (const int status = read_options(file_options_in, files, error); status != WELD_OK) {
			return status;
		}
		return result(weld::diff_file(*old_path, *new_path, *patch_path, diff_options(given, stop),
					      file_options(files)),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_diff_tree(const char *old_tree, const char *new_tree, const char *patch,
			      const weld_diff_options *options, const weld_tree_options *tree_options_in,
			      weld_error *error)
{
	try {
		const std::optional<fs::path> old_path = path_of(old_tree);
		const std::optional<fs::path> new_path = path_of(new_tree);
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!old_path || !new_path || !patch_path) {
			return null_argument(error, "a path is null");
		}
		weld_diff_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		weld_tree_options trees{};
		if (const int status = read_options(tree_options_in, trees, error); status != WELD_OK) {
			return status;
		}
		return result(weld::diff_tree(*old_path, *new_path, *patch_path, diff_options(given, stop),
					      tree_options(trees)),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_apply_tree(const char *tree, const char *patch, const weld_apply_options *options,
			       const weld_tree_options *tree_options_in, weld_error *error)
{
	try {
		const std::optional<fs::path> tree_path = path_of(tree);
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!tree_path || !patch_path) {
			return null_argument(error, "a path is null");
		}
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		weld_tree_options trees{};
		if (const int status = read_options(tree_options_in, trees, error); status != WELD_OK) {
			return status;
		}
		return result(weld::apply_tree(*tree_path, *patch_path, apply_options(given, stop),
					       tree_options(trees)),
			      error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_rollback_tree(const char *tree, const weld_tree_options *tree_options_in, weld_error *error)
{
	try {
		const std::optional<fs::path> tree_path = path_of(tree);
		if (!tree_path) {
			return null_argument(error, "the tree path is null");
		}
		weld_tree_options trees{};
		if (const int status = read_options(tree_options_in, trees, error); status != WELD_OK) {
			return status;
		}
		return result(weld::rollback_tree(*tree_path, tree_options(trees)), error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_inspect_tree(const char *patch, weld_tree_info *info, weld_patch_info *patch_info,
				 weld_error *error)
{
	try {
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!patch_path) {
			return null_argument(error, "the patch path is null");
		}
		if (const int status = check_result(info, error); status != WELD_OK) {
			return status;
		}
		if (const int status = check_result(patch_info, error); status != WELD_OK) {
			return status;
		}
		const std::expected<weld::TreeInfo, weld::Error> inspected = weld::inspect_tree(*patch_path);
		if (inspected) {
			put_result(c_tree_info(*inspected), info);
			put_result(c_info(inspected->patch), patch_info);
		}
		return result(inspected, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

WELD_C_API int weld_verify_tree(const char *patch, const char *old_tree, const weld_apply_options *options,
				weld_tree_info *info, weld_patch_info *patch_info, weld_error *error)
{
	try {
		const std::optional<fs::path> patch_path = path_of(patch);
		if (!patch_path) {
			return null_argument(error, "the patch path is null");
		}
		if (const int status = check_result(info, error); status != WELD_OK) {
			return status;
		}
		if (const int status = check_result(patch_info, error); status != WELD_OK) {
			return status;
		}
		weld_apply_options given{};
		if (const int status = read_options(options, given, error); status != WELD_OK) {
			return status;
		}
		const CallStop stop(given.cancel, given.progress, given.progress_context);
		const std::expected<weld::TreeInfo, weld::Error> verified = weld::verify_tree(
			*patch_path, path_of(old_tree).value_or(fs::path()), apply_options(given, stop));
		if (verified) {
			put_result(c_tree_info(*verified), info);
			put_result(c_info(verified->patch), patch_info);
		}
		return result(verified, error);
	} catch (...) {
		return fail(error, weld::detail::caught_error());
	}
}

} // extern "C"
