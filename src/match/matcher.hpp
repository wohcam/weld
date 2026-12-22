#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/parallel.hpp"
#include "core/types.hpp" // IWYU pragma: export
#include "match/samples.hpp"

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
// differences cost no more than an entry and its bytes as literals.
void link_collinear(std::vector<Copy> &copies, std::span<const std::byte> old_data,
		    std::span<const std::byte> new_data);

// 65537 entries: the suffixes of old_data that start with the two bytes (cc >> 8, cc & 255) are sa[ranges[cc],
// ranges[cc + 1]).
template<class Index>
std::vector<Index> prefix_ranges(std::span<const std::byte> old_data, std::span<const Index> sa, Workers &workers);

// The first eight bytes of every kKeySpacing-th suffix in sa as big-endian numbers, with zeros past the end of
// old_data. A search that has them reads less of old_data.
inline constexpr std::size_t kKeySpacing = 32;
template<class Index>
std::vector<std::uint64_t> suffix_keys(std::span<const std::byte> old_data, std::span<const Index> sa,
				       Workers &workers);

// How cover selection prices the bytes a cover would leave as literals: against an LZ77 index of the block's other
// bytes, or as plain literals.
enum class LiteralPricing : std::uint8_t { kIndex, kPlain };

// A place between two bytes of both texts that match() searches where a run that they share was taken out.
struct Seam {
	std::uint64_t new_pos = 0;
	std::uint64_t old_pos = 0;
	bool operator==(const Seam &) const = default;
};

struct SearchHints {
	LiteralPricing pricing = LiteralPricing::kIndex;
	// Whether new compresses as far as text does, so that its literals cost little.
	bool text = false;
	// old_data's. The search passes over strings that they do not hold, away from the last copy.
	const Grams *old_grams = nullptr;
	// In new order.
	std::span<const Seam> seams;
	// The suffix array's.
	std::span<const std::uint64_t> keys;
};

// Returns copies in new_pos order that do not overlap, have a non-zero length and lie inside both files. New bytes
// that no copy covers are literals. sa is the suffix array of old_data and ranges its prefix ranges.
template<class Index>
std::vector<Copy> match(std::span<const std::byte> old_data, std::span<const Index> sa, std::span<const Index> ranges,
			std::span<const std::byte> new_data, MatchScratch *scratch = nullptr,
			const SearchHints &hints = {});

// Long runs that two texts share, in new order, and whether every 4 KiB of new hold a sample or bytes of a run. Without
// either, bytes such as a short pattern that repeats can belong to a run that was not found.
struct SampledRuns {
	std::vector<Copy> copies;
	bool complete = true;
};

// The runs of at least so many bytes that new_data[begin, end) shares with old_data. index holds the samples of all of
// old_data with long keys.
template<class Index>
SampledRuns match_runs(std::span<const std::byte> old_data, const SampleIndex<Index> &index,
		       std::span<const std::byte> new_data, std::size_t begin, std::size_t end, unsigned spacing,
		       std::size_t least);

// Bytes of new among others that a search looks at together: where they are, where they are in new, and where old is
// expected to go on as they do.
struct Piece {
	std::size_t at = 0;
	std::size_t length = 0;
	std::uint64_t new_pos = 0;
	std::uint64_t old_pos = 0;
};

// Buffers match_pieces uses again.
struct PieceScratch {
	std::vector<Sample> samples;
	std::vector<std::uint32_t> prices;
};

// As match, for pieces of new laid end to end in bytes, which they fill. index holds samples of old_data with short keys.
template<class Index>
std::vector<Copy> match_pieces(std::span<const std::byte> old_data, const SampleIndex<Index> &index,
			       std::span<const std::byte> bytes, std::span<const Piece> pieces, unsigned spacing,
			       PieceScratch &scratch);

extern template SampledRuns match_runs<std::uint32_t>(std::span<const std::byte>, const SampleIndex<std::uint32_t> &,
						      std::span<const std::byte>, std::size_t, std::size_t, unsigned,
						      std::size_t);
extern template SampledRuns match_runs<std::uint64_t>(std::span<const std::byte>, const SampleIndex<std::uint64_t> &,
						      std::span<const std::byte>, std::size_t, std::size_t, unsigned,
						      std::size_t);
extern template std::vector<Copy> match_pieces<std::uint32_t>(std::span<const std::byte>,
							      const SampleIndex<std::uint32_t> &,
							      std::span<const std::byte>, std::span<const Piece>,
							      unsigned, PieceScratch &);
extern template std::vector<Copy> match_pieces<std::uint64_t>(std::span<const std::byte>,
							      const SampleIndex<std::uint64_t> &,
							      std::span<const std::byte>, std::span<const Piece>,
							      unsigned, PieceScratch &);
extern template std::vector<std::uint32_t> prefix_ranges<std::uint32_t>(std::span<const std::byte>,
									std::span<const std::uint32_t>, Workers &);
extern template std::vector<std::uint64_t> prefix_ranges<std::uint64_t>(std::span<const std::byte>,
									std::span<const std::uint64_t>, Workers &);
extern template std::vector<std::uint64_t> suffix_keys<std::uint32_t>(std::span<const std::byte>,
								      std::span<const std::uint32_t>, Workers &);
extern template std::vector<std::uint64_t> suffix_keys<std::uint64_t>(std::span<const std::byte>,
								      std::span<const std::uint64_t>, Workers &);
extern template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, std::span<const std::uint32_t>,
						       std::span<const std::uint32_t>, std::span<const std::byte>,
						       MatchScratch *, const SearchHints &);
extern template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, std::span<const std::uint64_t>,
						       std::span<const std::uint64_t>, std::span<const std::byte>,
						       MatchScratch *, const SearchHints &);

} // namespace weld::detail
