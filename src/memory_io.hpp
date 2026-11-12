#pragma once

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

// apply with zstd decompression on a second thread that works ahead of the copies. The patch reader runs on that
// thread, so it must not need the calling thread.
std::expected<void, Error> apply_pipelined(OldReader old_file, PatchReader patch, Writer out,
					   const ApplyOptions &options) noexcept;

// Runs read(context) and returns false instead of ending the process when read touches a page of a mapped file
// that cannot be read.
using ReadGuard = bool (*)(void (*read)(void *context), void *context) noexcept;

// Applies with the whole old file in memory, which copies then read in place instead of through buffers, pipelined
// like apply_pipelined when asked. When old_data is a mapped file, guard runs every read of it.
std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options, bool pipelined, ReadGuard guard = nullptr) noexcept;

} // namespace weld::detail
