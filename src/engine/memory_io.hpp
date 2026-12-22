#pragma once

#include "core/types.hpp" // IWYU pragma: export
#include "exe/exe_predict.hpp"
#include "format/format.hpp"

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {

struct SpanOld {
	std::span<const std::byte> data;

	std::uint64_t size() const noexcept { return data.size(); }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const noexcept
	{
		if (offset > data.size() || buffer.size() > data.size() - offset) {
			return false;
		}
		std::ranges::copy(data.subspan(static_cast<std::size_t>(offset), buffer.size()), buffer.begin());
		return true;
	}
};

struct SpanSource {
	std::span<const std::byte> data;

	std::optional<std::size_t> operator()(std::span<std::byte> buffer) noexcept
	{
		const std::size_t count = std::min(buffer.size(), data.size());
		std::ranges::copy(data.first(count), buffer.begin());
		data = data.subspan(count);
		return count;
	}
};

// The first group of patches of fewer bytes is read on the calling thread: a second thread takes about 0.1 ms to
// start and stop, longer than their bodies take to decompress.
inline constexpr std::uint64_t kPipelinedPatch = std::uint64_t{128} << 10;
// The finder starts at most this many threads on large in-memory inputs (and at most 16 when buffered, keeping what
// starting them allocates within kThreadAllowance), scaling up from one per kFinderBytesPerThread bytes of old.
inline constexpr unsigned kFinderThreads = 32;
inline constexpr std::uint64_t kFinderBytesPerThread = std::uint64_t{64} << 10;
// A writer thread pays for its start from new files of about 1 to 2 MiB on, and only while the patch is at least
// 1 / kWriteBehindRatio of the new file. A sparser patch is mostly long copies, which leave the decoder too little to
// do for the writes to overlap, and its bytes cost more to write from another core than they save.
inline constexpr std::uint64_t kWriteBehindOutput = std::uint64_t{2} << 20;
inline constexpr std::uint64_t kWriteBehindRatio = 100;

// The threads apply_buffered and apply_in_memory use besides the calling one.
struct ApplyThreads {
	// For an executable-aware patch, the first group read on a second thread while old is predicted; the patch reader
	// then runs there.
	bool decompress = false;
	// The new file's writes and hash on a further thread, for new files of write_from to write_up_to bytes; the writer
	// then runs there.
	std::optional<std::uint64_t> write_from = std::nullopt;
	std::uint64_t write_up_to = std::numeric_limits<std::uint64_t>::max();
	// Threads, the calling one among them, that find old's reference fields for an executable-aware patch before the
	// others start.
	unsigned finder = 1;
	// Whether the new file and its chunks are checked against their hashes; the differ's check of its own patch, which
	// compares every byte of new, leaves them out.
	bool hash_new = true;
};

// The threads for a patch of patch_size bytes: none on one hardware thread, where each side would spin while the
// other cannot run, and no more than there are hardware threads.
ApplyThreads apply_threads(std::uint64_t patch_size, unsigned limit = std::numeric_limits<unsigned>::max()) noexcept;

// The sizes of the applier's buffers. back_window is at most old_window and output.
struct BufferSizes {
	// The window that moves forward through old.
	std::size_t old_window = kOldBufferSize;
	// A short second window for copies away from the first; copies at least this long are read straight in.
	std::size_t back_window = std::size_t{64} << 10;
	std::size_t output = kOutputBufferSize;
	// On Linux, byte buffers of this size or more are mapped on their own with transparent huge pages: a fresh
	// 4 KiB page can cost more to fault in than the copies through it.
	std::size_t map_from = std::size_t{2} << 20;
	// A chunk's copies are read as they are applied, in the order they come, when that reads at most this percentage
	// of the old bytes that gathering them in old order first would read; 0 always gathers.
	std::uint64_t stream_percent = 125;
};

// Small enough that inputs of a few KB, in chunks of 1 KB, cross every boundary of the chunks and windows.
inline constexpr BufferSizes kSmallBuffers{.old_window = 4096, .back_window = 256, .output = 1024};
// kSmallBuffers that gather every chunk, and that stream every chunk short of reading ten thousand times as much.
inline constexpr BufferSizes kSmallGathered{.old_window = 4096, .back_window = 256, .output = 1024, .stream_percent = 0};
inline constexpr BufferSizes kSmallStreamed{.old_window = 4096,
					    .back_window = 256,
					    .output = 1024,
					    .stream_percent = 1'000'000};

// apply with the given threads and buffer sizes. The patch reader and the writer must not need the calling thread
// when they run on others.
std::expected<void, Error> apply_buffered(OldReader old_file, PatchReader patch, Writer out,
					  const ApplyOptions &options, const ApplyThreads &threads,
					  const BufferSizes &sizes = {}) noexcept;

// Applies with the whole old file in memory, which copies then read in place instead of through buffers, on threads
// like apply_buffered. When old_data is a mapped file, guard runs every read of it.
std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options, const ApplyThreads &threads,
					   ReadGuard guard = nullptr, const BufferSizes &sizes = {}) noexcept;

// Where apply_parallel writes the new file: make returns room for its size, or an error, and is called once. With
// reuse, the room can hold chunks of the new file already, which are kept when they match their hashes.
struct OutputTarget {
	void *context = nullptr;
	std::expected<std::span<std::byte>, Error> (*make)(void *context, std::uint64_t size) noexcept = nullptr;
	bool reuse = false;
};

// Applies a patch held whole in memory to old_data in memory, rebuilding the new file's chunks side by side on up to
// threads threads straight into the room out makes. When old_data is a mapped file, guard runs every read of it.
// Returns false, having made no room, for a patch of one chunk, one that is not valid as far as its header and index
// go, one that needs more memory than options allow or a new file larger than max_new: the applier that reads the
// patch front to back then serves it better, or reports the problem. On error what out holds is to be discarded.
std::expected<bool, Error> apply_parallel(std::span<const std::byte> old_data, ReadGuard guard,
					  std::span<const std::byte> patch, OutputTarget out,
					  const ApplyOptions &options, unsigned threads,
					  std::uint64_t max_new = std::numeric_limits<std::uint64_t>::max()) noexcept;

// A patch held whole in memory with every frame decoded: its header, its index, each chunk's sections (in the patch
// for frames of codec 0, else in content), and for an executable-aware patch the fields where old' differs from old,
// in location order.
struct DecodedPatch {
	Header header;
	std::vector<ChunkEntry> chunks;
	std::vector<std::array<std::span<const std::byte>, kSections>> sections;
	// Where each chunk's group starts in the patch, for errors.
	std::vector<std::uint64_t> chunk_offsets;
	std::vector<OverlayField> overlay;
	std::unique_ptr<std::byte[]> content;
	// Heap bytes the decoded patch takes, about.
	std::uint64_t memory = 0;
};

// Decodes a patch held whole in memory on up to threads threads and, with read_old, works old' out of old_data and
// with options.verify_old checks its hash; nothing is rebuilt. The sections of frames of codec 0 point into patch.
// When old_data is a mapped file, guard runs every read of it. A transformed patch is not valid here.
std::expected<DecodedPatch, Error> decode_patch(std::span<const std::byte> old_data, ReadGuard guard,
						std::span<const std::byte> patch, const ApplyOptions &options,
						unsigned threads, bool read_old = true) noexcept;

// How diff lays out and checks a patch.
struct DiffLayout {
	// 0 sizes the chunks for the new file as chunk_size_for() does.
	std::uint64_t chunk_size = 0;
	// When set, the check reads old through buffers of these sizes instead of in place.
	std::optional<BufferSizes> check_buffers;
	std::uint64_t group_content = kGroupContent;
	// Bytes of old and new the memory budget counts, or none for their sizes, as when they are mapped and their pages
	// dropped as diff goes.
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::optional<std::uint64_t> inputs_held{};
	// The budget bounds the search too: a suffix search that would not fit leaves what it would search to the
	// literals, and the executable-aware candidates, which copy old, are left out when old does not fit.
	bool bounded = false;
	// When given, gets stretches of old and new that a pass over them is done with.
	Release release = nullptr;
	// old and new are each files joined one after another: executables are looked for inside them, never read from
	// their starts as one.
	bool joined = false;
	// Whether to apply the patch and compare the result, for a caller that does not check a patch around this one.
	bool check = true;
};

std::expected<std::vector<std::byte>, Error> diff(std::span<const std::byte> old_data,
						  std::span<const std::byte> new_data, const DiffOptions &options,
						  const DiffLayout &layout) noexcept;

// An executable-aware patch from old_data, an executable, to new_data, with the given address map. The chunks are
// coded against old as the map predicts it.
std::expected<std::vector<std::byte>, Error> diff_executable(std::span<const std::byte> old_data,
							     std::span<const std::byte> new_data,
							     std::span<const Block> map, const DiffOptions &options,
							     const DiffLayout &layout = {}) noexcept;

} // namespace weld::detail
