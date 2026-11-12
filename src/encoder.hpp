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

// New bytes of a copy and the old bytes they are coded against, of the same length.
struct DifferencePair {
	std::span<const std::byte> new_bytes;
	std::span<const std::byte> old_bytes;
};

// Codes the differences (new minus old) of the pairs, taken in order as one sequence, as (zero run, other run)
// length pairs and the other bytes. A lone zero between other bytes stays among them, where it compresses better
// than as a run. No pair is empty.
void split_zero_runs(std::span<const DifferencePair> pairs, std::vector<std::byte> &runs,
		     std::vector<std::byte> &others);

// Writes a whole patch from the copies the matcher found. The options must be in range.
std::expected<std::vector<std::byte>, Error> encode(std::span<const std::byte> old_data,
						    std::span<const std::byte> new_data, std::span<const Copy> copies,
						    const EncodeOptions &options);

} // namespace weld::detail
