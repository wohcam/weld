#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/parallel.hpp"
#include "core/types.hpp" // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {

class Grams;

// Reusable per-worker scratch buffers for match(), avoiding repeated large heap allocations per block.
class MatchScratch {
public:
	explicit MatchScratch(std::size_t max_block);
	MatchScratch(const MatchScratch &) = delete;
	MatchScratch &operator=(const MatchScratch &) = delete;
	~MatchScratch();

	struct State;
	State &state() noexcept { return *state_; }

private:
	std::unique_ptr<State> state_;
};

// For tests: what cover selection charges each prefix of bytes as literals once it has seen history, priced in one
// call (first) and by its pricer that takes a byte at a time (second). Selection needs the two to be equal and never
// to fall as the prefix grows.
std::vector<std::pair<std::size_t, std::size_t>> literal_prefix_prices(std::span<const std::byte> history,
								       std::span<const std::byte> bytes);

// Joins neighbouring copies in new order that continue each other in old across a short gap, when the gap's
// differences cost less than a control entry.
void link_collinear(std::vector<Copy> &copies, std::span<const std::byte> old_data,
		    std::span<const std::byte> new_data);

// 65537 entries: the suffixes of old_data that start with the two bytes (cc >> 8, cc & 255) are sa[ranges[cc],
// ranges[cc + 1]).
template<class Index>
std::vector<Index> prefix_ranges(std::span<const std::byte> old_data, std::span<const Index> sa, Workers &workers);

// How cover selection prices the bytes a cover would leave as literals. kIndex prices a noisy cover's (under 95% of its
// bytes equal) against an LZ77 index of the block's other bytes; kPlain prices every cover's as plain literals.
enum class LiteralPricing : std::uint8_t { kIndex, kPlain };

// Old positions by the hash of the 8 bytes there, one position every kHashStride bytes, for a search that needs no
// suffix array. Where positions share a slot the last one is kept, so the index is the same for any thread count.
// Index must hold old's size plus one.
template<class Index> class HashIndex {
public:
	static constexpr std::size_t kKey = 8;
	// Coprime with every step the search takes between misses, so a run of misses meets every residue.
	static constexpr std::size_t kHashStride = 7;
	static constexpr Index kNone = ~Index{0};

	HashIndex(std::span<const std::byte> old_data, Workers &workers);

	// An old position whose 8 bytes hashed as the 8 bytes at key do, or kNone. The bytes may differ.
	Index find(const std::byte *key) const noexcept { return slots_[slot(key)] - 1; }
	void prefetch(const std::byte *key) const noexcept;

private:
	std::size_t slot(const std::byte *key) const noexcept;

	struct Free {
		void operator()(Index *slots) const noexcept;
	};
	std::unique_ptr<Index[], Free> slots_;
	unsigned shift_ = 0;
};

// Returns copies in new_pos order that do not overlap, have a non-zero length and lie inside both files. New bytes
// that no copy covers are literals. sa is the suffix array of old_data and ranges its prefix ranges. old_grams, when
// given, are old_data's: the search then passes over strings that old does not hold, away from the last copy.
template<class Index>
std::vector<Copy> match(std::span<const std::byte> old_data, std::span<const Index> sa, std::span<const Index> ranges,
			std::span<const std::byte> new_data, MatchScratch *scratch = nullptr,
			LiteralPricing pricing = LiteralPricing::kIndex, const Grams *old_grams = nullptr);

// As match, with copies found through a hash index of old_data and literals priced plainly.
template<class Index>
std::vector<Copy> match(std::span<const std::byte> old_data, const HashIndex<Index> &index,
			std::span<const std::byte> new_data, MatchScratch *scratch = nullptr);

extern template class HashIndex<std::uint32_t>;
extern template class HashIndex<std::uint64_t>;
extern template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, const HashIndex<std::uint32_t> &,
						       std::span<const std::byte>, MatchScratch *);
extern template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, const HashIndex<std::uint64_t> &,
						       std::span<const std::byte>, MatchScratch *);
extern template std::vector<std::uint32_t> prefix_ranges<std::uint32_t>(std::span<const std::byte>,
									std::span<const std::uint32_t>, Workers &);
extern template std::vector<std::uint64_t> prefix_ranges<std::uint64_t>(std::span<const std::byte>,
									std::span<const std::uint64_t>, Workers &);
extern template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, std::span<const std::uint32_t>,
						       std::span<const std::uint32_t>, std::span<const std::byte>,
						       MatchScratch *, LiteralPricing, const Grams *);
extern template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, std::span<const std::uint64_t>,
						       std::span<const std::uint64_t>, std::span<const std::byte>,
						       MatchScratch *, LiteralPricing, const Grams *);

} // namespace weld::detail
