#pragma once

#include "format.hpp"

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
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

// Patches of fewer bytes are applied on the calling thread alone: a second thread takes about 0.1 ms to start and
// stop, longer than their bodies take to decompress.
inline constexpr std::uint64_t kPipelinedPatch = std::uint64_t{128} << 10;

// Whether to decompress a patch of patch_size bytes on a second thread. Not on one hardware thread, where each side
// would spin while the other cannot run.
bool pipelines(std::uint64_t patch_size) noexcept;

// The sizes of the applier's buffers. back_window is at most old_window and output.
struct BufferSizes {
	// The window that moves forward through old.
	std::size_t old_window = kOldBufferSize;
	// A short second window for copies away from the first; copies at least this long are read straight in.
	std::size_t back_window = std::size_t{64} << 10;
	std::size_t output = kOutputBufferSize;
	// How much the decompressing thread delivers at a time.
	std::size_t slice = std::size_t{64} << 10;
};

// Small enough that inputs of a few KB, in chunks of 1 KB, cross every boundary of the chunks, windows and slices.
inline constexpr BufferSizes kSmallBuffers{.old_window = 4096, .back_window = 256, .output = 1024, .slice = 512};

// apply with the given buffer sizes. Pipelined, zstd decompression runs on a second thread that works ahead of the
// copies, and the patch reader runs on that thread, so it must not need the calling thread.
std::expected<void, Error> apply_buffered(OldReader old_file, PatchReader patch, Writer out,
					  const ApplyOptions &options, bool pipelined,
					  const BufferSizes &sizes = {}) noexcept;

// Runs read(context) and returns false instead of ending the process when read touches a page of mapped, a mapped
// file, that cannot be read.
using ReadGuard = bool (*)(std::span<const std::byte> mapped, void (*read)(void *context), void *context) noexcept;

// Applies with the whole old file in memory, which copies then read in place instead of through buffers, pipelined
// like apply_buffered when asked. When old_data is a mapped file, guard runs every read of it.
std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options, bool pipelined, ReadGuard guard = nullptr,
					   const BufferSizes &sizes = {}) noexcept;

// How diff lays out and checks a patch.
struct DiffLayout {
	std::uint64_t chunk_size = kChunkSize;
	// When set, the check reads old through buffers of these sizes instead of in place.
	std::optional<BufferSizes> check_buffers;
};

std::expected<std::vector<std::byte>, Error> diff(std::span<const std::byte> old_data,
						  std::span<const std::byte> new_data, const DiffOptions &options,
						  const DiffLayout &layout) noexcept;

} // namespace weld::detail
