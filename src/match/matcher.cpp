#include "match/matcher.hpp"
#include "match/grams.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"
#include "match/pricing.hpp"
#include "match/samples.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace weld::detail {

struct MatchScratch::State {
	explicit State(std::size_t size) : literals(size), differences(size) {}
	pricing::History literals;
	pricing::History differences;
	pricing::LiteralIndex index;
};

MatchScratch::MatchScratch(std::size_t max_block) : state_(std::make_unique<State>(max_block)) {}
MatchScratch::~MatchScratch() = default;

namespace {
using pricing::Bytes;

constexpr std::size_t kMinMatch = 5;
constexpr std::size_t kMaxGap = 511;
constexpr std::size_t kPrefixes = 65536;

void prefetch_read(const void *address) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address, 0, 3);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	_mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
	(void)address;
#endif
}

std::uint64_t load_word(const std::byte *data) noexcept
{
	std::uint64_t word = 0;
	std::memcpy(&word, data, sizeof word);
	return word;
}

std::uint64_t load_key(const std::byte *data) noexcept
{
	const std::uint64_t word = load_word(data);
	return std::endian::native == std::endian::big ? word : std::byteswap(word);
}

std::size_t prefix_of(Bytes data, std::size_t pos) noexcept
{
	const auto first = static_cast<std::size_t>(data[pos]);
	const auto second = pos + 1 < data.size() ? static_cast<std::size_t>(data[pos + 1]) : 0;
	return (first << 8U) | second;
}

std::int64_t integer_cost(std::uint64_t value) noexcept
{
	return std::clamp((std::bit_width(value) + 6) / 7, 1, 9);
}

std::size_t end_of(const Copy &copy) noexcept
{
	return copy.new_pos + copy.length;
}

bool aligned(const Copy &a, const Copy &b) noexcept
{
	return a.old_pos - a.new_pos == b.old_pos - b.new_pos;
}

bool linkable(const Copy &a, const Copy &b) noexcept
{
	return aligned(a, b) && b.new_pos <= end_of(a) + kMaxGap;
}

// What bytes and entries take in a patch, which depends on how far new's literals compress.
struct Prices {
	// A cover that grows over a byte that old holds too saves the first of these, and over one that differs it costs the
	// second, or the third after another such byte.
	std::int64_t equal;
	std::int64_t differs;
	std::int64_t differs_again;
	// Distances from this on, from the start of one copy in old to the next, take more than their bytes: they hardly
	// compress.
	std::uint64_t far;
	// The bits of literals that make a byte.
	std::size_t literal_bits;
	// The bytes that a cover has to save.
	std::int64_t least_saving;
	// Added to what a copy's differences cost when it could move to where a match lies instead.
	std::int64_t stay;
	// The positions from one search that finds nothing to the next.
	std::size_t step;
};
constexpr Prices kText{.equal = 1,
		       .differs = 6,
		       .differs_again = 6,
		       .far = 1024,
		       .literal_bits = 13,
		       .least_saving = 4,
		       .stay = 1,
		       .step = 2};
constexpr Prices kDense{.equal = 4,
			.differs = 4,
			.differs_again = 3,
			.far = 16384,
			.literal_bits = 10,
			.least_saving = 3,
			.stay = 0,
			.step = 1};

struct Inputs {
	Bytes old_data;
	Bytes new_data;
	const Prices *prices = &kText;
	// What an entry for copy after last takes.
	std::int64_t control(const Copy &copy, const Copy &last) const noexcept
	{
		constexpr std::int64_t kFarCost = 3;
		const auto distance = std::max(copy.old_pos, last.old_pos) - std::min(copy.old_pos, last.old_pos);
		return (distance >= prices->far ? kFarCost : 0) + integer_cost(distance * 2) +
		       integer_cost(copy.length) + integer_cost(copy.new_pos - last.new_pos);
	}
	std::int64_t worth(const Copy &copy, const Copy &last) const noexcept
	{
		return static_cast<std::int64_t>(copy.length) - control(copy, last);
	}
	Bytes target(const Copy &copy) const noexcept { return new_data.subspan(copy.new_pos, copy.length); }
	Bytes source(const Copy &copy) const noexcept { return old_data.subspan(copy.old_pos, copy.length); }
	std::int64_t difference(const Copy &copy) const noexcept
	{
		return static_cast<std::int64_t>(pricing::difference_cost(target(copy), source(copy)));
	}
	std::size_t equal(std::size_t pos, std::size_t at, std::size_t known = 0) const noexcept
	{
		// A one-byte suffix belongs to the range whose second byte is zero.
		known = std::min(known, old_data.size() - at);
		return known + common_prefix(new_data.subspan(pos + known), old_data.subspan(at + known));
	}
	void backtrack(Copy &copy, std::size_t floor) const noexcept
	{
		while (copy.new_pos > floor && copy.old_pos > 0 &&
		       new_data[copy.new_pos - 1] == old_data[copy.old_pos - 1]) {
			--copy.new_pos;
			--copy.old_pos;
			++copy.length;
		}
	}
};

template<class Index> struct SuffixLookup {
	std::span<const Index> order;
	std::span<const Index> ranges;
	std::span<const std::uint64_t> keys;

	void anticipate(Bytes old_data, std::size_t low, std::size_t high, std::size_t known) const noexcept
	{
		if (low >= high) {
			return;
		}
		const auto mid = low + ((high - low) / 2);
		prefetch_read(&old_data[std::min<std::size_t>(order[mid] + known, old_data.size() - 1)]);
		prefetch_read(&order[low + ((mid - low) / 2)]);
		if (mid + 1 < high) {
			prefetch_read(&order[mid + 1 + ((high - mid - 1) / 2)]);
		}
	}

	// A match and the rank of its suffix, and on which sides of it others can share as many bytes.
	struct Found {
		Copy match;
		std::size_t rank = 0;
		bool before = false;
		bool after = false;
	};

	// The longest match, and of several the nearest to where old is expected to go on.
	Copy operator()(Inputs data, std::size_t pos, const Copy &last) const noexcept
	{
		// Choosing between longer ones saves next to nothing.
		constexpr std::size_t kLongest = 4096;
		Found found = longest(data, pos);
		if (found.match.length >= kMinMatch && found.match.length < kLongest) {
			found.match.old_pos = nearest(data, found, last.old_pos + (pos - last.new_pos));
		}
		return found.match;
	}

	// Of the suffixes that start with the bytes of a match, the nearest to expected.
	std::uint64_t nearest(Inputs data, const Found &found, std::uint64_t expected) const noexcept
	{
		constexpr std::size_t kMost = 4096;
		const Copy &match = found.match;
		const std::size_t rank = found.rank;
		const auto shares = [&](std::size_t at) {
			const std::size_t old_pos = order[at];
			return old_pos + match.length <= data.old_data.size() &&
			       std::memcmp(&data.old_data[old_pos], &data.new_data[match.new_pos], match.length) == 0;
		};
		// Such suffixes lie side by side. Counts those on one side of rank.
		const auto count = [&](std::size_t limit, const auto &rank_of) {
			std::size_t shared = 0;
			for (std::size_t step = 1; shared < limit; step *= 2) {
				const std::size_t next = std::min(limit, shared + step);
				if (!shares(rank_of(next))) {
					limit = next - 1;
					break;
				}
				shared = next;
			}
			while (shared < limit) {
				const std::size_t middle = limit - ((limit - shared) / 2);
				if (shares(rank_of(middle))) {
					shared = middle;
				} else {
					limit = middle - 1;
				}
			}
			return shared;
		};
		const std::size_t before =
			found.before ? count(std::min(kMost, rank), [&](std::size_t i) { return rank - i; }) : 0;
		const std::size_t after = found.after ? count(std::min(kMost, order.size() - 1 - rank),
							      [&](std::size_t i) { return rank + i; })
						      : 0;
		return *std::ranges::min_element(
			order.subspan(rank - before, before + 1 + after), {}, [&](std::uint64_t old_pos) {
				return std::max(old_pos, expected) - std::min(old_pos, expected);
			});
	}

	// Narrows the ranks that can start as new does at pos to those between two keys, and counts the bytes that new shares
	// with the suffixes just outside them.
	void narrow(Inputs data, std::size_t pos, std::size_t &low, std::size_t &high, std::size_t &left,
		    std::size_t &right) const noexcept
	{
		if (keys.empty() || pos + sizeof(std::uint64_t) > data.new_data.size()) {
			return;
		}
		const std::uint64_t wanted = load_key(&data.new_data[pos]);
		const std::size_t first = (low + kKeySpacing - 1) / kKeySpacing;
		const auto within = keys.subspan(first, ((high + kKeySpacing - 1) / kKeySpacing) - first);
		const auto shared = [&](std::size_t rank) {
			const auto same =
				static_cast<std::size_t>(std::countl_zero(keys[rank / kKeySpacing] ^ wanted)) / 8;
			return std::min<std::size_t>(same, data.old_data.size() - order[rank]);
		};
		const auto from = std::ranges::lower_bound(within, wanted);
		const auto to = from == within.end() || *from != wanted
					? from
					: std::ranges::upper_bound(from, within.end(), wanted);
		if (to != within.end()) {
			high = (first + static_cast<std::size_t>(to - within.begin())) * kKeySpacing;
			right = shared(high);
		}
		if (from != within.begin()) {
			low = ((first + static_cast<std::size_t>(from - within.begin()) - 1) * kKeySpacing) + 1;
			left = shared(low - 1);
		}
	}

	Found longest(Inputs data, std::size_t pos) const noexcept
	{
		const auto key = prefix_of(data.new_data, pos);
		std::size_t low = ranges[key];
		std::size_t high = ranges[key + 1];
		const auto first = low;
		const auto end = high;
		std::size_t left = 2;
		std::size_t right = 2;
		narrow(data, pos, low, high, left, right);
		while (low < high) {
			const auto mid = low + ((high - low) / 2);
			const auto known = std::min(left, right);
			anticipate(data.old_data, low, mid, known);
			anticipate(data.old_data, mid + 1, high, known);
			const std::size_t at = order[mid];
			const auto length = data.equal(pos, at, known);
			if (length >= 65536) {
				if (mid > first) {
					const auto prior = data.equal(pos, order[mid - 1], 2);
					if (prior > length) {
						return {.match = {pos, order[mid - 1], prior}};
					}
				}
				return {.match = {pos, at, length}};
			}
			const bool less = pos + length < data.new_data.size() &&
					  (at + length == data.old_data.size() ||
					   data.old_data[at + length] < data.new_data[pos + length]);
			if (less) {
				left = length;
				low = mid + 1;
			} else {
				right = length;
				high = mid;
			}
		}
		// The two bounds already measured the candidate suffixes. Prefer the
		// lower bound to its predecessor when both matches have the same length.
		if (low < end && (low == first || right >= left)) {
			return {.match = {pos, order[low], right}, .rank = low, .before = left == right, .after = true};
		}
		if (low > first) {
			return {.match = {pos, order[low - 1], left}, .rank = low - 1, .before = true};
		}
		return {};
	}
};

// Noise holds no string of old, and asking costs one cache miss instead of the twenty of a search.
template<class Index> struct FilteredLookup {
	SuffixLookup<Index> lookup;
	const Grams &old_grams;

	Copy operator()(Inputs data, std::size_t pos, const Copy &last) const noexcept
	{
		// Near the last copy even a shorter match can pay.
		constexpr std::size_t kNear = 128;
		constexpr std::size_t kAhead = 64;
		if (pos + Grams::kRead <= data.new_data.size() && pos - last.new_pos >= kNear) {
			if (pos + kAhead + Grams::kRead <= data.new_data.size()) {
				old_grams.prefetch(&data.new_data[pos + kAhead]);
			}
			if (!old_grams.holds(&data.new_data[pos])) {
				return {};
			}
		}
		return lookup(data, pos, last);
	}
};

bool continue_copy(Inputs data, Copy &last, const Copy &hit) noexcept
{
	if (hit.new_pos > end_of(last) + kMaxGap) {
		return false;
	}
	const auto offset = hit.new_pos - last.new_pos;
	const auto at = last.old_pos + offset;
	if (at + hit.length > data.old_data.size()) {
		return false;
	}
	if (aligned(last, hit)) {
		last.length = offset + hit.length;
		return true;
	}
	if (data.difference({hit.new_pos, at, hit.length}) + data.prices->stay > data.control(hit, last)) {
		return false;
	}
	auto length = offset + ((2 * hit.length) / 3);
	length += data.equal(last.new_pos + length, last.old_pos + length);
	while (length != 0 && data.new_data[last.new_pos + length - 1] != data.old_data[last.old_pos + length - 1]) {
		--length;
	}
	last.length = length;
	return true;
}

void realign(Inputs data, Copy &last, const Copy &next) noexcept
{
	const auto offset = next.new_pos - last.new_pos;
	if (last.length == 0 || aligned(last, next) || next.old_pos < offset) {
		return;
	}
	const Copy moved{last.new_pos, next.old_pos - offset, last.length};
	if (moved.old_pos + moved.length > data.old_data.size()) {
		return;
	}
	const std::int64_t most = data.difference(last);
	// Comparing the bytes tells sooner than counting where they differ.
	if (most == 0 ? std::ranges::equal(data.source(moved), data.target(moved)) : data.difference(moved) <= most) {
		last = moved;
	}
}

// Adds a cover of no length at a seam, from where the search goes on and which extend() can lengthen on both sides.
void add_seam(std::vector<Copy> &covers, const Seam &seam, std::size_t old_size)
{
	Copy cover{seam.new_pos, seam.old_pos, 0};
	if (!covers.empty()) {
		const auto past = std::max<std::uint64_t>(end_of(covers.back()), seam.new_pos) - seam.new_pos;
		cover.new_pos += past;
		cover.old_pos += past;
		if (cover.old_pos > old_size) {
			return;
		}
		if (end_of(covers.back()) == cover.new_pos && aligned(covers.back(), cover)) {
			return;
		}
	}
	covers.push_back(cover);
}

template<class Lookup> std::vector<Copy> discover(Inputs data, const Lookup &lookup, std::span<const Seam> seams)
{
	// A better match seldom starts a byte after one this long.
	constexpr std::size_t kLong = 64;
	std::vector<Copy> covers;
	if (data.old_data.empty() || data.new_data.size() <= kMinMatch) {
		return covers;
	}
	std::size_t misses = 0;
	std::size_t step = data.prices->step;
	auto seam = seams.begin();
	for (std::size_t pos = 0; pos + kMinMatch <= data.new_data.size();) {
		for (; seam != seams.end() && seam->new_pos <= pos; ++seam) {
			add_seam(covers, *seam, data.old_data.size());
			misses = 0;
			step = data.prices->step;
		}
		const Copy last = covers.empty() ? Copy{} : covers.back();
		auto hit = lookup(data, pos, last);
		if (hit.length < kMinMatch || data.worth(hit, last) < 2) {
			pos += step;
			if (++misses >= 16) {
				step = std::min<std::size_t>(step + 1, 4);
			}
			continue;
		}
		if (hit.length < kLong) {
			const Copy next = lookup(data, pos + 1, last);
			if (data.worth(next, last) > data.worth(hit, last) + 1) {
				hit = next;
			}
		}
		data.backtrack(hit, std::max<std::size_t>(end_of(last),
							  hit.new_pos - std::min<std::size_t>(hit.new_pos, step - 1)));
		misses = 0;
		step = data.prices->step;
		if (covers.empty() || !continue_copy(data, covers.back(), hit)) {
			if (!covers.empty()) {
				realign(data, covers.back(), hit);
			}
			covers.push_back(hit);
		}
		pos = std::max(pos + 1, end_of(covers.back()));
	}
	return covers;
}

// The length that saves most.
template<bool Backward> std::size_t extension(Bytes from, Bytes to, const Prices &prices) noexcept
{
	// Bytes past a loss this large seldom make up for it.
	constexpr std::int64_t kGiveUp = 200;
	std::size_t best = 0;
	std::int64_t most = 0;
	std::int64_t saved = 0;
	bool differed = false;
	const auto limit = std::min(from.size(), to.size());
	for (std::size_t length = 1; length <= limit && saved >= most - kGiveUp; ++length) {
		const bool differs = from[Backward ? from.size() - length : length - 1] !=
				     to[Backward ? to.size() - length : length - 1];
		if (differs) {
			saved -= differed ? prices.differs_again : prices.differs;
		} else {
			saved += prices.equal;
			if (saved >= most) {
				most = saved;
				best = length;
			}
		}
		differed = differs;
	}
	return best;
}

void extend(Inputs data, std::span<Copy> covers) noexcept
{
	std::size_t start = 0;
	for (std::size_t i = 0; i < covers.size(); ++i) {
		auto &copy = covers[i];
		const auto limit = i + 1 < covers.size() ? covers[i + 1].new_pos : data.new_data.size();
		const auto before = extension<true>(data.old_data.first(copy.old_pos),
						    data.new_data.subspan(start, copy.new_pos - start), *data.prices);
		const auto after = extension<false>(data.old_data.subspan(copy.old_pos + copy.length),
						    data.new_data.subspan(end_of(copy), limit - end_of(copy)),
						    *data.prices);
		copy.new_pos -= before;
		copy.old_pos -= before;
		copy.length += before + after;
		start = end_of(copy);
	}
}

void merge_neighbors(std::vector<Copy> &covers, std::span<Copy> prior = {})
{
	std::size_t kept = 0;
	for (std::size_t i = 0; i < covers.size(); ++i) {
		if (covers[i].length == 0) {
			continue;
		}
		const auto start = i;
		Copy merged = covers[i];
		while (i + 1 < covers.size() && linkable(merged, covers[i + 1])) {
			merged.length = end_of(covers[++i]) - merged.new_pos;
		}
		if (!prior.empty()) {
			prior[kept] = i == start && prior[start].length < merged.length ? prior[start] : Copy{};
		}
		covers[kept++] = merged;
	}
	covers.resize(kept);
}

enum class Choice : std::uint8_t { kDrop, kCurrent, kPrior };

class Selection {
public:
	Selection(Inputs data, MatchScratch::State &state, LiteralPricing mode, std::span<const Seam> seams)
		: data_(data), state_(state), mode_(mode), seams_(seams)
	{
		state_.literals.configure(data.new_data.size(), data.prices->literal_bits);
		state_.differences.configure(data.new_data.size(), data.prices->literal_bits);
	}
	void select(std::vector<Copy> &covers, std::span<Copy> prior = {})
	{
		if (covers.empty()) {
			return;
		}
		merge_neighbors(covers, prior);
		result_.reserve(covers.size());
		auto &index = state_.index;
		if (mode_ == LiteralPricing::kIndex) {
			index.allow_all(data_.new_data);
			index.build();
		}
		pass(covers, prior, true);
		if (mode_ == LiteralPricing::kIndex && !result_.empty()) {
			for (const auto &copy : result_) {
				index.exclude(copy.new_pos, copy.length);
			}
			index.prune();
			pass(covers, prior, false);
		}
		covers.swap(result_);
	}

private:
	// What an entry for copy is coded after: the last cover, or a seam since.
	Copy before(const Copy &copy) const noexcept
	{
		const auto after = std::ranges::upper_bound(seams_, copy.new_pos, {}, &Seam::new_pos);
		if (after == seams_.begin() || std::prev(after)->new_pos < end_of(last_)) {
			return last_;
		}
		return {std::prev(after)->new_pos, std::prev(after)->old_pos, 0};
	}
	std::int64_t saving(const Copy &copy, bool first, std::int64_t threshold = 0) const noexcept
	{
		const Bytes bytes = data_.target(copy);
		const auto cost = data_.control(copy, before(copy)) +
				  static_cast<std::int64_t>(state_.differences.cost(bytes, data_.source(copy)));
		const auto stop = threshold == 0 ? pricing::LiteralIndex::kUnlimited
						 : static_cast<std::size_t>(threshold + cost);
		if (mode_ == LiteralPricing::kPlain) {
			// The price of a literal prefix never falls as it grows. For a cutoff decision a
			// short prefix often proves the saving, especially for long, exact matches.
			constexpr std::size_t kProbe = 64;
			if (stop <= kProbe && bytes.size() > kProbe &&
			    state_.literals.cost(bytes.first(kProbe)) >= stop) {
				return threshold;
			}
			return static_cast<std::int64_t>(state_.literals.cost(bytes)) - cost;
		}
		return static_cast<std::int64_t>(
			       state_.index.cost(copy.new_pos, copy.length, state_.literals, first, stop)) -
		       cost;
	}

	Choice choose(const Copy &copy, const Copy &prior, bool first) const noexcept
	{
		if (!result_.empty() && linkable(last_, copy)) {
			return Choice::kCurrent;
		}
		const std::int64_t least = data_.prices->least_saving;
		const auto score = saving(copy, first, prior.length == 0 ? least : 0);
		if (prior.length != 0) {
			// Undo a second extension if it lost four bytes, or if only the shorter cover clears the cutoff.
			const auto target = score >= least ? score + 4 : least;
			if (saving(prior, first, target) >= target) {
				return Choice::kPrior;
			}
		}
		return score >= least ? Choice::kCurrent : Choice::kDrop;
	}

	void record(Copy copy)
	{
		const auto end = end_of(last_);
		if (!result_.empty() && linkable(last_, copy)) {
			result_.back().length = end_of(copy) - last_.new_pos;
			copy = {end, last_.old_pos + last_.length, end_of(copy) - end};
		} else {
			result_.push_back(copy);
			state_.literals.add(data_.new_data.subspan(end, copy.new_pos - end));
		}
		state_.differences.add(data_.target(copy), data_.source(copy));
		last_ = result_.back();
	}

	void pass(std::span<const Copy> covers, std::span<const Copy> prior, bool first)
	{
		last_ = {};
		result_.clear();
		state_.literals.clear();
		state_.differences.clear();
		for (std::size_t i = 0; i < covers.size(); ++i) {
			const Copy fallback = prior.empty() ? Copy{} : prior[i];
			const auto choice = choose(covers[i], fallback, first);
			if (choice == Choice::kDrop) {
				continue;
			}
			record(choice == Choice::kPrior ? fallback : covers[i]);
			if (!first) {
				state_.index.exclude(last_.new_pos, last_.length);
			}
		}
	}

	Inputs data_;
	MatchScratch::State &state_;
	LiteralPricing mode_;
	std::span<const Seam> seams_;
	std::vector<Copy> result_;
	Copy last_;
};

} // namespace

std::vector<std::pair<std::size_t, std::size_t>> literal_prefix_prices(Bytes history, Bytes bytes)
{
	pricing::History model(history.size());
	model.add(history);
	pricing::PrefixPrice price(model);
	std::vector<std::pair<std::size_t, std::size_t>> result;
	result.reserve(bytes.size() + 1);
	result.emplace_back(0, 0);
	for (std::size_t i = 0; i < bytes.size(); ++i) {
		price.push(bytes[i]);
		result.emplace_back(model.cost(bytes.first(i + 1)), price.value());
	}
	return result;
}

void link_collinear(std::vector<Copy> &copies, Bytes old_data, Bytes new_data)
{
	const Inputs data{old_data, new_data};
	std::size_t kept = 0;
	for (const auto &copy : copies) {
		if (kept != 0) {
			auto &last = copies[kept - 1];
			const auto gap = copy.new_pos - end_of(last);
			// The gap's bytes would take about an eighth of their size as literals.
			if (gap <= kMaxGap && aligned(last, copy) &&
			    data.difference({end_of(last), last.old_pos + last.length, gap}) <=
				    data.control(copy, last) + static_cast<std::int64_t>(gap / 8)) {
				last.length += gap + copy.length;
				continue;
			}
		}
		copies[kept++] = copy;
	}
	copies.resize(kept);
}

template<class Index> std::vector<Index> prefix_ranges(Bytes old_data, std::span<const Index> sa, Workers &workers)
{
	std::vector<Index> ranges(kPrefixes + 1, static_cast<Index>(sa.size()));
	const auto prefix = [&](Index suffix) {
		return prefix_of(old_data, suffix);
	};
	if (workers.count() == 1 && sa.size() <= kPrefixes) {
		std::size_t next = 0;
		for (std::size_t rank = 0; rank < sa.size(); ++rank) {
			const auto key = prefix(sa[rank]);
			while (next <= key) {
				ranges[next++] = static_cast<Index>(rank);
			}
		}
	} else {
		workers.run(256, [&](std::size_t group) {
			// Bound the group by its first byte. Each second byte narrows the remaining range.
			const auto limit = (group + 1) * 256;
			const auto end = std::ranges::lower_bound(sa, limit, {}, prefix);
			auto begin = sa.begin();
			for (std::size_t key = group * 256; key < limit; ++key) {
				if (begin != end && prefix(*begin) < key) {
					begin = std::ranges::lower_bound(begin, end, key, {}, prefix);
				}
				ranges[key] = static_cast<Index>(begin - sa.begin());
			}
		});
	}
	return ranges;
}

template<class Index>
std::vector<std::uint64_t> suffix_keys(Bytes old_data, std::span<const Index> sa, Workers &workers)
{
	constexpr std::size_t kPart = 4096;
	std::vector<std::uint64_t> keys((sa.size() + kKeySpacing - 1) / kKeySpacing);
	workers.run((keys.size() + kPart - 1) / kPart, [&](std::size_t part) {
		const std::size_t end = std::min(keys.size(), (part + 1) * kPart);
		for (std::size_t i = part * kPart; i < end; ++i) {
			const Bytes suffix = old_data.subspan(sa[i * kKeySpacing]);
			std::array<std::byte, sizeof(std::uint64_t)> start{};
			std::ranges::copy(suffix.first(std::min(suffix.size(), start.size())), start.begin());
			keys[i] = load_key(start.data());
		}
	});
	return keys;
}

template<class Index>
std::vector<Copy> match(Bytes old_data, std::span<const Index> sa, std::span<const Index> ranges, Bytes new_data,
			MatchScratch *scratch, const SearchHints &hints)
{
	const Inputs data{old_data, new_data, hints.text ? &kText : &kDense};
	const SuffixLookup<Index> lookup{sa, ranges, hints.keys};
	auto covers = hints.old_grams == nullptr
			      ? discover(data, lookup, hints.seams)
			      : discover(data, FilteredLookup<Index>{lookup, *hints.old_grams}, hints.seams);
	if (covers.empty()) {
		return covers;
	}
	std::unique_ptr<MatchScratch> local;
	if (scratch == nullptr) {
		local = std::make_unique<MatchScratch>(new_data.size());
		scratch = local.get();
	}
	Selection selection(data, scratch->state(), hints.pricing, hints.seams);
	extend(data, covers);
	std::erase_if(covers, [](const Copy &copy) { return copy.length == 0; });
	selection.select(covers);
	auto prior = covers;
	extend(data, covers);
	selection.select(covers, prior);
	return covers;
}

namespace {

// Finds the copy at a sample: where old is expected to go on, or else of the nearest places that hold the key, the one
// that saves most.
template<class Index> struct SampleLookup {
	const SampleIndex<Index> &index;
	std::size_t key;

	Copy operator()(Inputs data, const Sample &sample, const Copy &last) const noexcept
	{
		constexpr std::size_t kTries = 8;
		const std::size_t pos = sample.at;
		Copy best;
		std::int64_t most = std::numeric_limits<std::int64_t>::min();
		const auto test = [&](std::uint64_t at) {
			if (at + key > data.old_data.size() ||
			    std::memcmp(&data.new_data[pos], &data.old_data[static_cast<std::size_t>(at)], key) != 0) {
				return;
			}
			const Copy hit{pos, at, data.equal(pos, static_cast<std::size_t>(at), key)};
			const std::int64_t saved = data.worth(hit, last);
			if (saved > most) {
				most = saved;
				best = hit;
			}
		};
		const std::uint64_t expected = last.old_pos + (pos - last.new_pos);
		test(expected);
		if (best.length != 0) {
			return best;
		}
		const std::span<const Index> places = index.places(sample.hash);
		auto after = std::ranges::lower_bound(places, expected, {}, [](Index at) { return std::uint64_t{at}; });
		auto before = after;
		for (std::size_t tried = 0; tried < std::min(kTries, places.size()); ++tried) {
			if (before == places.begin() ||
			    (after != places.end() && *after - expected <= expected - *std::prev(before))) {
				test(*after++);
			} else {
				test(*--before);
			}
		}
		return best;
	}

	// Asks for what the samples soon after sample i will read.
	void prefetch(Bytes old_data, std::span<const Sample> samples, std::size_t i) const noexcept
	{
		constexpr std::size_t kSlots = 16;
		constexpr std::size_t kPlaces = 8;
		constexpr std::size_t kOld = 4;
		if (i + kSlots < samples.size()) {
			prefetch_read(index.slot(samples[i + kSlots].hash));
		}
		if (i + kPlaces < samples.size()) {
			prefetch_read(index.places(samples[i + kPlaces].hash).data());
		}
		if (i + kOld < samples.size()) {
			if (const auto places = index.places(samples[i + kOld].hash); !places.empty()) {
				prefetch_read(&old_data[static_cast<std::size_t>(places.front())]);
			}
		}
	}
};

template<class Index>
std::vector<Copy> discover(Inputs data, std::span<const Sample> samples, std::span<const Piece> pieces,
			   const SampleLookup<Index> &lookup)
{
	std::vector<Copy> covers;
	std::size_t covered = 0;
	auto piece = pieces.begin();
	// The last cover, or where the piece starts while it has none.
	Copy last{piece->at, piece->old_pos, 0};
	for (std::size_t i = 0; i < samples.size(); ++i) {
		const std::size_t pos = samples[i].at;
		if (pos < covered) {
			continue;
		}
		lookup.prefetch(data.old_data, samples, i);
		while (pos >= piece->at + piece->length) {
			++piece;
			last = {piece->at, piece->old_pos, 0};
		}
		Copy hit = lookup(data, samples[i], last);
		if (data.worth(hit, last) < 2) {
			continue;
		}
		data.backtrack(hit, std::max(covered, piece->at));
		if (last.length == 0 || !continue_copy(data, covers.back(), hit)) {
			if (last.length != 0) {
				realign(data, covers.back(), hit);
			}
			covers.push_back(hit);
		}
		last = covers.back();
		covered = end_of(last);
	}
	return covers;
}

// Sixteen times the logarithm of value to base 2, on a straight line between powers of two.
std::uint32_t log16(std::uint32_t value) noexcept
{
	const auto whole = static_cast<unsigned>(std::max(std::bit_width(value), 1) - 1);
	return (16 * whole) + (static_cast<std::uint32_t>((std::uint64_t{value} << 4U) >> whole) & 15U);
}

// What the bytes before each position would take as literals, in sixteenths of a bit, going by how often each value
// occurs. A byte like the one before it is free.
void price_literals(Bytes bytes, std::vector<std::uint32_t> &prices)
{
	std::array<std::uint32_t, 256> counts{};
	std::uint32_t total = 0;
	const auto each = [&](const auto &visit) {
		std::size_t before = counts.size();
		for (std::size_t i = 0; i < bytes.size(); ++i) {
			const auto value = std::to_integer<std::size_t>(bytes[i]);
			visit(i, value, value != before);
			before = value;
		}
	};
	each([&](std::size_t /*i*/, std::size_t value, bool counted) {
		counts[value] += static_cast<std::uint32_t>(counted);
		total += static_cast<std::uint32_t>(counted);
	});
	std::array<std::uint32_t, 256> costs{};
	for (std::size_t value = 0; value < counts.size(); ++value) {
		costs[value] = counts[value] == 0 ? 0 : log16(total) - log16(counts[value]);
	}
	prices.resize(bytes.size() + 1);
	std::uint32_t price = 0;
	prices[0] = 0;
	each([&](std::size_t i, std::size_t value, bool counted) {
		price += counted ? costs[value] : 0;
		prices[i + 1] = price;
	});
}

// Drops the covers that cost more than their bytes would as literals.
void select_priced(Inputs data, std::vector<Copy> &covers, std::span<const std::uint32_t> prices)
{
	constexpr std::int64_t kByte = std::int64_t{16} * 8;
	constexpr std::int64_t kLeast = 6;
	merge_neighbors(covers);
	std::size_t kept = 0;
	Copy last;
	for (const Copy &copy : covers) {
		if (kept != 0 && linkable(last, copy)) {
			last.length = end_of(copy) - last.new_pos;
			covers[kept - 1] = last;
			continue;
		}
		const std::int64_t literal = (std::int64_t{prices[end_of(copy)]} - prices[copy.new_pos]) / kByte;
		const std::int64_t room = literal - data.control(copy, last) - kLeast;
		if (room >= 0 && data.difference(copy) <= room) {
			last = copy;
			covers[kept++] = last;
		}
	}
	covers.resize(kept);
}

} // namespace

template<class Index>
SampledRuns match_runs(Bytes old_data, const SampleIndex<Index> &index, Bytes new_data, std::size_t begin,
		       std::size_t end, unsigned spacing, std::size_t least)
{
	const Inputs data{old_data, new_data.subspan(begin, end - begin)};
	std::vector<Sample> samples;
	take_samples(data.new_data, spacing, KeySize::kLong, samples);
	const SampleLookup<Index> lookup{index, static_cast<std::size_t>(KeySize::kLong)};
	SampledRuns runs;
	Copy last{0, std::min<std::uint64_t>(begin, old_data.size()), 0};
	for (std::size_t i = 0; i < samples.size(); ++i) {
		if (samples[i].at < end_of(last)) {
			continue;
		}
		lookup.prefetch(old_data, samples, i);
		Copy hit = lookup(data, samples[i], last);
		data.backtrack(hit, end_of(last));
		if (hit.length >= least) {
			runs.copies.push_back(hit);
			last = hit;
		}
	}
	constexpr std::size_t kStretch = 4096;
	std::size_t reached = 0;
	const auto reach = [&](std::size_t from, std::size_t to) {
		runs.complete = runs.complete && from <= reached + kStretch;
		reached = std::max(reached, to);
	};
	auto run = runs.copies.begin();
	samples.push_back({.at = static_cast<std::uint32_t>(data.new_data.size())});
	for (const Sample &sample : samples) {
		for (; run != runs.copies.end() && run->new_pos <= sample.at; ++run) {
			reach(run->new_pos, end_of(*run));
			run->new_pos += begin;
		}
		reach(sample.at, sample.at);
	}
	return runs;
}

template<class Index>
std::vector<Copy> match_pieces(Bytes old_data, const SampleIndex<Index> &index, Bytes bytes,
			       std::span<const Piece> pieces, unsigned spacing, PieceScratch &scratch)
{
	const Inputs data{old_data, bytes};
	scratch.samples.clear();
	take_samples(bytes, spacing, KeySize::kShort, scratch.samples);
	std::vector<Copy> covers = discover(data, scratch.samples, pieces,
					    SampleLookup<Index>{index, static_cast<std::size_t>(KeySize::kShort)});
	if (covers.empty()) {
		return covers;
	}
	// Text takes less than this many sixteenths of a bit for a byte, and code seldom does.
	constexpr std::size_t kTextPrice = 68;
	price_literals(bytes, scratch.prices);
	extend({old_data, bytes, scratch.prices.back() < bytes.size() * kTextPrice ? &kText : &kDense}, covers);
	select_priced(data, covers, scratch.prices);
	std::vector<Copy> copies;
	copies.reserve(covers.size());
	auto piece = pieces.begin();
	for (Copy cover : covers) {
		while (cover.length != 0) {
			while (cover.new_pos >= piece->at + piece->length) {
				++piece;
			}
			const std::uint64_t length = std::min(cover.length, piece->at + piece->length - cover.new_pos);
			copies.push_back({piece->new_pos + (cover.new_pos - piece->at), cover.old_pos, length});
			cover.new_pos += length;
			cover.old_pos += length;
			cover.length -= length;
		}
	}
	return copies;
}

template SampledRuns match_runs<std::uint32_t>(std::span<const std::byte>, const SampleIndex<std::uint32_t> &,
					       std::span<const std::byte>, std::size_t, std::size_t, unsigned,
					       std::size_t);
template SampledRuns match_runs<std::uint64_t>(std::span<const std::byte>, const SampleIndex<std::uint64_t> &,
					       std::span<const std::byte>, std::size_t, std::size_t, unsigned,
					       std::size_t);
template std::vector<Copy> match_pieces<std::uint32_t>(std::span<const std::byte>, const SampleIndex<std::uint32_t> &,
						       std::span<const std::byte>, std::span<const Piece>, unsigned,
						       PieceScratch &);
template std::vector<Copy> match_pieces<std::uint64_t>(std::span<const std::byte>, const SampleIndex<std::uint64_t> &,
						       std::span<const std::byte>, std::span<const Piece>, unsigned,
						       PieceScratch &);

template std::vector<std::uint32_t> prefix_ranges<std::uint32_t>(std::span<const std::byte>,
								 std::span<const std::uint32_t>, Workers &);
template std::vector<std::uint64_t> prefix_ranges<std::uint64_t>(std::span<const std::byte>,
								 std::span<const std::uint64_t>, Workers &);
template std::vector<std::uint64_t> suffix_keys<std::uint32_t>(std::span<const std::byte>,
							       std::span<const std::uint32_t>, Workers &);
template std::vector<std::uint64_t> suffix_keys<std::uint64_t>(std::span<const std::byte>,
							       std::span<const std::uint64_t>, Workers &);
template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, std::span<const std::uint32_t>,
						std::span<const std::uint32_t>, std::span<const std::byte>,
						MatchScratch *, const SearchHints &);
template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, std::span<const std::uint64_t>,
						std::span<const std::uint64_t>, std::span<const std::byte>,
						MatchScratch *, const SearchHints &);

} // namespace weld::detail
