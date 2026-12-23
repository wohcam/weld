#pragma once

#include "config.hpp" // IWYU pragma: export
#include "error.hpp"
#include "io.hpp"

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <stop_token>
#include <vector>
#endif
#endif

namespace weld {

// A file's BLAKE3 hash as the patch format defines it. A compact patch states only its first 16 bytes, and the rest
// are zero in what inspect reports.
WELD_EXPORT using Hash = std::array<std::byte, 32>;

// How a patch holds its frames: compressed by zstd, LZMA2 or LZ4, or as they are. kDefault is LZMA2 for the max
// profile and zstd for the others.
WELD_EXPORT enum class Codec : std::uint8_t { kDefault = 0, kZstd = 1, kLzma2 = 2, kLz4 = 3, kRaw = 4 };

// How diff searches for what new shares with old. kFast looks at a sample of the positions of both files instead
// of building a suffix array and codes every file the general way, trading patch size for diff time. kMax goes on coding
// executables against old as predicted until the patches no longer shrink, trading diff time for patch size; with
// LZMA2, its default codec, its patches are the smallest. Patches of every profile apply the same way. diff reports a
// profile or codec it does not know as kUnsupported.
WELD_EXPORT enum class Profile : std::uint8_t { kBalanced = 0, kFast = 1, kMax = 2 };

// What an executable-aware patch reads old as, and the instruction set of the code it reads.
WELD_EXPORT enum class ExecutableFormat : std::uint8_t {
	kNone = 0,
	kPe = 1,
	kElf = 2,
	kMachO = 3,
	kWasm = 4,
	kDex = 5
};
// kArm is ARM code read as Thumb-2.
WELD_EXPORT enum class InstructionSet : std::uint8_t {
	kNone = 0,
	kX64 = 1,
	kArm64 = 2,
	kX86 = 3,
	kArm = 4,
	kRiscV64 = 5,
	kWasm = 6,
	kDalvik = 7,
};

// What a call is doing when it reports progress. diff runs kSearch and kEncode for each patch it tries, then kCheck;
// apply, verify and apply_file run kRebuild, which apply_in_place follows with kWrite; diff_tree runs kScan before
// its diff, and apply_tree kRebuild, kStage and kCommit.
WELD_EXPORT enum class Phase : std::uint8_t {
	kSearch = 0,
	kEncode = 1,
	kCheck = 2,
	kRebuild = 3,
	kWrite = 4,
	kScan = 5,
	kStage = 6,
	kCommit = 7,
};

// done of total counts bytes of the new file, with its streams inflated where the patch rebuilds them, or of the new
// files a tree patch rebuilds, except for kScan, kStage and kCommit, which count entries of the trees. done rises within
// a phase.
WELD_EXPORT struct Progress {
	Phase phase = Phase::kSearch;
	std::uint64_t done = 0;
	std::uint64_t total = 0;
};

// Called from weld's threads, the calling one among them, never twice at once for one call nor after it returns. An
// exception it throws is ignored.
WELD_EXPORT using ProgressCallback = std::function<void(const Progress &)>;

WELD_EXPORT struct PatchInfo {
	std::uint32_t version = 0;
	std::uint64_t old_size = 0;
	std::uint64_t new_size = 0;
	Hash old_hash{};
	Hash new_hash{};
	// Bytes of each hash the patch states: 32, or 16 for a compact patch.
	std::uint32_t hash_size = 0;
	// Chunks the new file is cut into, each of which a patch codes on its own.
	std::uint64_t chunks = 0;
	// Heap bytes that applying this patch front to back allocates.
	std::uint64_t memory = 0;
	bool executable_aware = false;
	// For an executable-aware patch: old's format, the blocks of the address map, and how many of old's reference
	// fields apply rewrites before the copies read them.
	ExecutableFormat executable_format = ExecutableFormat::kNone;
	InstructionSet instruction_set = InstructionSet::kNone;
	// The executables the patch reads in old: 1 when old is one, or those it lists inside old, each with its own map;
	// the format and instruction set are then the first one's, and the blocks and fields the sums.
	std::uint64_t executable_elements = 0;
	std::uint64_t map_blocks = 0;
	std::uint64_t changed_fields = 0;
	// Wire prediction rules, or zero for a general patch.
	std::uint64_t executable_rules = 0;
	// Compressed streams of new that apply rebuilds from their inflated bytes, or 0. The chunks and executables are
	// then those of the patch between old and new with their streams inflated.
	std::uint64_t compressed_streams = 0;
};

WELD_EXPORT struct ApplyOptions {
	// Heap bytes apply may allocate, or 0 for a safe share of physical memory.
	std::uint64_t memory_limit = 0;
	bool verify_old = true;
	// Threads apply may run, the calling one among them, or 0 for every core. With more than one, apply on spans, and
	// apply_file on Linux and Windows with map_old, rebuild the chunks of a patch that has several side by side, as
	// memory_limit allows; the new file is the same either way.
	int threads = 0;
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::stop_token stop{};
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	ProgressCallback progress{};
};

WELD_EXPORT struct DiffOptions {
	Profile profile = Profile::kBalanced;
	// 1 to 22 for every codec, or 0 for the profile's: 19 for kBalanced, 22 for kMax, and for kFast 3, with small parts of
	// a zstd patch at up to 12. LZMA2 maps it onto xz's presets 0 to 9, extreme from 19, and LZ4 runs fast below 3 and
	// high-compression to 12 from it.
	int level = 0;
	// zstd's window and LZMA2's dictionary, as a power of two from 10 to 31, or 0 for 23.
	int window_log = 0;
	// A frame that the codec does not shrink is stored as it is, as every frame is for kRaw.
	Codec codec = Codec::kDefault;
	// 0 uses every core. The patch does not depend on the thread count.
	int threads = 0;
	// Bytes diff aims to stay within, spans of old and new included, or 0 for no budget. It runs fewer threads and zstd
	// workers to fit, down to one each, so a budget below what one thread needs is exceeded. The patch does not
	// depend on the budget, except for kMax and from diff_file when old and new are larger together than it.
	std::uint64_t memory_budget = 0;
	// For executables of one format that weld reads, the balanced profile also codes new against old with its
	// reference fields moved as new's moved, and keeps the smaller patch; for other files, it does so for the
	// executables it finds inside old and new, such as those of an archive that stores them uncompressed, unless
	// their address fields are too few to save a 64th of the general patch. Patches of files that hold no such
	// executables are the same either way.
	bool executable_aware = true;
	// For new files that hold the DEFLATE streams of zip or gzip members, the balanced and max profiles code the streams
	// that changed inflated, each with a recipe that rebuilds its bytes, where a quick diff of the streams alone says
	// that this makes the patch smaller.
	bool transform_streams = true;
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::stop_token stop{};
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	ProgressCallback progress{};
};

namespace detail {

[[nodiscard]] std::expected<PatchInfo, Error> inspect(PatchReader patch) noexcept;
[[nodiscard]] std::expected<PatchInfo, Error> verify(PatchReader patch, const ApplyOptions &options) noexcept;
[[nodiscard]] std::expected<void, Error> apply(OldReader old_file, PatchReader patch, Writer out,
					       const ApplyOptions &options) noexcept;
[[nodiscard]] std::expected<void, Error> diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
					      Writer out, const DiffOptions &options) noexcept;

} // namespace detail

// Reads and checks the patch header only. Concurrent calls with distinct inputs and callables are safe; the
// callable is borrowed for the call and invoked on the calling thread.
WELD_EXPORT [[nodiscard]] std::expected<PatchInfo, Error> inspect(std::span<const std::byte> patch) noexcept;

// NOLINTBEGIN(cppcoreguidelines-missing-std-forward): these keep only the callables' addresses, for the call.
WELD_EXPORT template<PatchSource Patch> [[nodiscard]] std::expected<PatchInfo, Error> inspect(Patch &&patch) noexcept
{
	return detail::inspect(detail::patch_reader(patch));
}

// Checks what of the patch does not need the old file: the header, the index, the frames, the map of an
// executable-aware patch, and each chunk's sections against the chunk and the old size the header states. It reads
// the patch once, front to back, within options.memory_limit, and returns what inspect does. The new file's bytes
// and hashes need old: apply checks them. The callable rules follow inspect.
WELD_EXPORT template<PatchSource Patch>
[[nodiscard]] std::expected<PatchInfo, Error> verify(Patch &&patch, const ApplyOptions &options = {}) noexcept
{
	return detail::verify(detail::patch_reader(patch), options);
}

// Writes the new file to out in order. On success out received exactly the new size; on error, what it received is
// to be discarded. The callables are borrowed for the call and invoked on the calling thread, one at a time.
// Concurrent calls with distinct inputs, outputs and callables are safe; callers must not mutate input buffers
// during the call. Cancellation through options.stop is best-effort and may race normal completion.
WELD_EXPORT template<OldSource Old, PatchSource Patch, Sink Out>
[[nodiscard]] std::expected<void, Error> apply(Old &&old_file, Patch &&patch, Out &&out,
					       const ApplyOptions &options = {}) noexcept
{
	return detail::apply(detail::old_reader(old_file), detail::patch_reader(patch), detail::writer(out), options);
}

WELD_EXPORT [[nodiscard]] std::expected<std::vector<std::byte>, Error>
apply(std::span<const std::byte> old_data, std::span<const std::byte> patch, const ApplyOptions &options = {}) noexcept;

WELD_EXPORT [[nodiscard]] std::expected<PatchInfo, Error> verify(std::span<const std::byte> patch,
								 const ApplyOptions &options = {}) noexcept;

// Writes a patch from old_data to new_data to out, after checking that it applies; out is called on the calling
// thread, in order. Concurrent calls with distinct outputs and callables are safe; callers must not mutate input
// buffers during the call. Cancellation through options.stop is best-effort and may race normal completion.
WELD_EXPORT template<Sink Out>
[[nodiscard]] std::expected<void, Error> diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
					      Out &&out, const DiffOptions &options = {}) noexcept
{
	return detail::diff(old_data, new_data, detail::writer(out), options);
}
// NOLINTEND(cppcoreguidelines-missing-std-forward)

WELD_EXPORT [[nodiscard]] std::expected<std::vector<std::byte>, Error> diff(std::span<const std::byte> old_data,
									    std::span<const std::byte> new_data,
									    const DiffOptions &options = {}) noexcept;

} // namespace weld
