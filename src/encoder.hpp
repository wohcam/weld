#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>

#include "matcher.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>
#endif

namespace weld::detail {

struct EncodeOptions {
	int level = 19;
	int window_log = 23;
	unsigned threads = 1;
	std::uint64_t chunk_size = std::uint64_t{8} << 20;
};

// Writes a whole patch from the copies the matcher found. The options must be in range.
std::expected<std::vector<std::byte>, Error> encode(std::span<const std::byte> old_data,
						    std::span<const std::byte> new_data, std::span<const Copy> copies,
						    const EncodeOptions &options);

} // namespace weld::detail
