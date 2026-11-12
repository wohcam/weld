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

// Applies with the whole old file in memory, which copies then read in place instead of through buffers.
std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options) noexcept;

} // namespace weld::detail
