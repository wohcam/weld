#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "match/matcher.hpp"
#include "core/parallel.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#endif

namespace weld::detail {

inline constexpr std::size_t kBlockSize = 1024;

// Finds runs of at least kBlockSize bytes that old and new share, by hashing every aligned block of old and rolling
// a window over new. The copies are in new order, do not overlap in new, and are the same for any thread count.
// release, when given, gets each stretch of old and new read once it is done. The copies in known, in new order, stay as
// they are, and only the bytes of new between them are searched.
std::vector<Copy> match_blocks(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       Workers &workers, Release release = nullptr, std::span<const Copy> known = {});

// A run of packed bytes and where it came from.
struct Segment {
	std::uint64_t packed = 0;
	std::uint64_t real = 0;
	std::uint64_t length = 0;
};

// Both inputs with the bytes the block copies cover taken out, and old's runs of 4 MiB or more of equal aligned
// blocks but for the first and last block of each, and old's noise that new shares nothing with, so the suffix array
// and the search only see what is left. Empty segments mean the view is the input itself.
struct Packed {
	std::unique_ptr<std::byte[]> old_bytes;
	std::unique_ptr<std::byte[]> new_bytes;
	std::span<const std::byte> old_view;
	std::span<const std::byte> new_view;
	std::vector<Segment> old_segments;
	std::vector<Segment> new_segments;
	// Where in the views each block copy starts and ends.
	std::vector<Seam> seams;
};

// How much of the ends of block copies stays in old's view, for matches that reach past where a copy starts or ends:
// the same number of bytes at each end, up to most, that add up to an eighth of the rest of the view or to room,
// whichever is more.
struct CopyEnds {
	std::uint64_t most = 0;
	std::uint64_t room = 0;
};

// When the packed views plus a suffix array of packed old would take more than most bytes, both views are empty. Old
// keeps its noise when the filter that finds it would take more.
Packed pack(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::span<const Copy> blocks,
	    Workers &workers, std::uint64_t most = std::numeric_limits<std::uint64_t>::max(), CopyEnds ends = {});

// Maps copies found in the packed views back to the inputs, splitting a copy that spans two segments, merges the
// block copies in and links collinear neighbours. The result is in new order and does not overlap in new.
std::vector<Copy> unpack(std::vector<Copy> copies, const Packed &packed, std::span<const Copy> blocks,
			 std::span<const std::byte> old_data, std::span<const std::byte> new_data);

} // namespace weld::detail
