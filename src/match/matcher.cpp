#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "match/matcher.hpp"
#include "match/grams.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"
#include "match/pricing.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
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
constexpr std::int64_t kMinSaving = 6;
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

std::int64_t control(const Copy &copy, const Copy &last) noexcept
{
	const auto distance = std::max(copy.old_pos, last.old_pos) - std::min(copy.old_pos, last.old_pos);
	return integer_cost(distance * 2) + integer_cost(copy.length) + integer_cost(copy.new_pos - last.new_pos);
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

struct Inputs {
	Bytes old_data;
	Bytes new_data;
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
	std::int64_t equal_bytes(const Copy &copy) const noexcept
	{
		const auto left = source(copy);
		const auto right = target(copy);
		std::int64_t count = 0;
		std::size_t i = 0;
#if defined(__x86_64__) || defined(_M_X64)
		// Each equal byte contributes one to the two sums of absolute differences.
		auto sums = _mm_setzero_si128();
		const auto ones = _mm_set1_epi8(1);
		for (; i + 16 <= left.size(); i += 16) {
			const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&left[i]));
			const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&right[i]));
			const auto equal = _mm_and_si128(_mm_cmpeq_epi8(a, b), ones);
			sums = _mm_add_epi64(sums, _mm_sad_epu8(equal, _mm_setzero_si128()));
		}
		count = _mm_cvtsi128_si64(_mm_add_epi64(sums, _mm_srli_si128(sums, 8)));
#endif
		constexpr std::uint64_t kLow = 0x7F7F7F7F7F7F7F7FULL;
		for (; i + 8 <= left.size(); i += 8) {
			const auto diff = load_word(&left[i]) ^ load_word(&right[i]);
			count += 8 - std::popcount((diff | ((diff & kLow) + kLow)) & ~kLow);
		}
		for (; i < left.size(); ++i) {
			count += static_cast<std::int64_t>(left[i] == right[i]);
		}
		return count;
	}
};

template<class Index> struct SuffixLookup {
	std::span<const Index> order;
	std::span<const Index> ranges;

	void anticipate(Bytes old_data, std::size_t low, std::size_t high, std::size_t known) const noexcept
	{
		if (low >= high) {
			return;
		}
		const auto mid = low + ((high - low) / 2);
		prefetch_read(&old_data[std::min(order[mid] + known, old_data.size() - 1)]);
		prefetch_read(&order[low + ((mid - low) / 2)]);
		if (mid + 1 < high) {
			prefetch_read(&order[mid + 1 + ((high - mid - 1) / 2)]);
		}
	}

	Copy operator()(Inputs data, std::size_t pos, const Copy & /*last*/) const noexcept
	{
		const auto key = prefix_of(data.new_data, pos);
		std::size_t low = ranges[key];
		std::size_t high = ranges[key + 1];
		const auto first = low;
		const auto end = high;
		std::size_t left = 2;
		std::size_t right = 2;
		while (low < high) {
			const auto mid = low + ((high - low) / 2);
			const auto known = std::min(left, right);
			anticipate(data.old_data, low, mid, known);
			anticipate(data.old_data, mid + 1, high, known);
			const std::size_t at = order[mid];
			const auto length = data.equal(pos, at, known);
			if (length >= 65536) {
				Copy best{pos, at, length};
				if (mid > first) {
					const auto prior = data.equal(pos, order[mid - 1], 2);
					if (prior > length) {
						best = {pos, order[mid - 1], prior};
					}
				}
				return best;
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
			return {pos, order[low], right};
		}
		if (low > first) {
			return {pos, order[low - 1], left};
		}
		return {};
	}
};

template<class Index> struct HashLookup {
	const HashIndex<Index> &table;
	Copy operator()(Inputs data, std::size_t pos, const Copy &last) const noexcept
	{
		constexpr auto kKey = HashIndex<Index>::kKey;
		constexpr std::size_t kResume = 16;
		if (pos + kKey > data.new_data.size()) {
			return {};
		}
		// Probe the continuation of the last copy first. This often bridges a relocated address.
		if (last.length != 0) {
#if defined(__x86_64__) || defined(_M_X64)
			const auto base = last.old_pos + (pos - last.new_pos);
			if (base + 23 <= data.old_data.size() && pos + 23 <= data.new_data.size()) {
				// Sixteen overlapping 8-byte probes cover 23 bytes. Bit i survives
				// exactly when all eight bytes starting at i match.
				const auto mask = [&](std::size_t offset) {
					const auto a = _mm_loadu_si128(
						reinterpret_cast<const __m128i *>(&data.new_data[pos + offset]));
					const auto b = _mm_loadu_si128(
						reinterpret_cast<const __m128i *>(&data.old_data[base + offset]));
					return static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)));
				};
				auto bits = mask(0) | (mask(7) << 7U);
				bits &= bits >> 1U;
				bits &= bits >> 2U;
				bits &= bits >> 4U;
				if (bits != 0) {
					const auto skip = static_cast<unsigned>(std::countr_zero(bits));
					return {pos + skip, base + skip, data.equal(pos + skip, base + skip, kKey)};
				}
			} else
#endif
			{
				const auto stop = std::min(pos + kResume, data.new_data.size() - kKey + 1);
				for (std::size_t next = pos; next < stop; ++next) {
					const auto at = last.old_pos + (next - last.new_pos);
					if (at + kKey > data.old_data.size()) {
						break;
					}
					if (load_word(&data.new_data[next]) == load_word(&data.old_data[at])) {
						return {next, at, data.equal(next, at, kKey)};
					}
				}
			}
		}
		if (pos + kResume + kKey <= data.new_data.size()) {
			table.prefetch(&data.new_data[pos + kResume]);
		}
		const Index at = table.find(&data.new_data[pos]);
		if (at == HashIndex<Index>::kNone) {
			return {};
		}
		if (load_word(&data.new_data[pos]) != load_word(&data.old_data[at])) {
			return {};
		}
		Copy hit{pos, at, data.equal(pos, at, kKey)};
		data.backtrack(hit, end_of(last));
		return hit;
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
	if (last.length == 0 || hit.new_pos > end_of(last) + kMaxGap) {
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
	if (data.difference({hit.new_pos, at, hit.length}) > control(hit, last)) {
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
	if (moved.old_pos + moved.length <= data.old_data.size() && data.difference(moved) <= data.difference(last)) {
		last = moved;
	}
}

template<class Lookup> std::vector<Copy> discover(Inputs data, const Lookup &lookup)
{
	std::vector<Copy> covers;
	if (data.old_data.empty() || data.new_data.size() <= kMinMatch) {
		return covers;
	}
	std::size_t misses = 0;
	std::size_t step = 1;
	for (std::size_t pos = 0; pos + kMinMatch <= data.new_data.size();) {
		const Copy last = covers.empty() ? Copy{} : covers.back();
		auto hit = lookup(data, pos, last);
		if (hit.length < kMinMatch || static_cast<std::int64_t>(hit.length) - control(hit, last) < 2) {
			pos += step;
			if (++misses >= 16) {
				step = std::min<std::size_t>(step + 1, 4);
			}
			continue;
		}
		data.backtrack(hit, std::max(end_of(last), hit.new_pos - std::min(hit.new_pos, step - 1)));
		misses = 0;
		step = 1;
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

// Choose the longest prefix attaining the best smoothed fraction of equal bytes.
template<bool Backward> std::size_t extension(Bytes from, Bytes to) noexcept
{
	std::size_t best = 0;
	std::size_t score = 0;
	std::size_t equal = 0;
	const auto limit = std::min(from.size(), to.size());
	for (std::size_t length = 1; length <= limit; ++length) {
		if (from[Backward ? from.size() - length : length - 1] ==
		    to[Backward ? to.size() - length : length - 1]) {
			const auto ratio = (++equal * 1024) / (length + 4);
			if (ratio >= score) {
				score = ratio;
				best = length;
			}
		}
	}
	return score >= 470 && best > 2 ? best : 0;
}

void extend(Inputs data, std::span<Copy> covers) noexcept
{
	std::size_t start = 0;
	for (std::size_t i = 0; i < covers.size(); ++i) {
		auto &copy = covers[i];
		const auto limit = i + 1 < covers.size() ? covers[i + 1].new_pos : data.new_data.size();
		const auto before = extension<true>(data.old_data.first(copy.old_pos),
						    data.new_data.subspan(start, copy.new_pos - start));
		const auto after = extension<false>(data.old_data.subspan(copy.old_pos + copy.length),
						    data.new_data.subspan(end_of(copy), limit - end_of(copy)));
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

void select_fast(Inputs data, std::vector<Copy> &covers)
{
	merge_neighbors(covers);
	std::size_t kept = 0;
	Copy last;
	for (const auto &copy : covers) {
		if (kept != 0 && linkable(last, copy)) {
			last.length = end_of(copy) - last.new_pos;
			covers[kept - 1] = last;
		} else if ((2 * data.equal_bytes(copy)) - static_cast<std::int64_t>(copy.length) -
				   control(copy, last) >=
			   kMinSaving) {
			last = copy;
			covers[kept++] = last;
		}
	}
	covers.resize(kept);
}

enum class Choice : std::uint8_t { kDrop, kCurrent, kPrior };
struct Candidate {
	bool indexed = false;
	bool prior_indexed = false;
	Choice first = Choice::kDrop;
};

class Selection {
public:
	Selection(Inputs data, MatchScratch::State &state, LiteralPricing mode)
		: data_(data), state_(state), mode_(mode)
	{
		state_.literals.configure(data.new_data.size());
		state_.differences.configure(data.new_data.size());
	}
	void select(std::vector<Copy> &covers, std::span<Copy> prior = {})
	{
		if (covers.empty()) {
			return;
		}
		merge_neighbors(covers, prior);
		candidates_.assign(covers.size(), {});
		if (mode_ == LiteralPricing::kPlain) {
			result_.reserve(covers.size());
			pass(covers, prior, true);
			covers.swap(result_);
			return;
		}
		auto &index = state_.index;
		index.allow_all(data_.new_data);
		bool second_pass = false;
		bool needs_index = false;
		for (std::size_t i = 0; i < covers.size(); ++i) {
			auto &candidate = candidates_[i];
			candidate.indexed = noisy(covers[i]);
			candidate.prior_indexed = !prior.empty() && noisy(prior[i]);
			if (candidate.indexed) {
				second_pass = true;
			} else {
				index.exclude(covers[i].new_pos, covers[i].length);
			}
			needs_index = needs_index || candidate.indexed || candidate.prior_indexed;
		}
		if (needs_index) {
			index.build();
		}
		result_.reserve(covers.size());
		if (pass(covers, prior, true) && second_pass) {
			index.allow_all(data_.new_data);
			for (const auto &copy : result_) {
				index.exclude(copy.new_pos, copy.length);
			}
			index.prune();
			pass(covers, prior, false);
		}
		covers.swap(result_);
	}

private:
	bool noisy(const Copy &copy) const noexcept
	{
		return mode_ == LiteralPricing::kIndex && copy.length != 0 &&
		       data_.equal_bytes(copy) * 100 < static_cast<std::int64_t>(copy.length) * 95;
	}
	std::int64_t saving(const Copy &copy, bool indexed, bool first, std::int64_t threshold = 0) const noexcept
	{
		const Bytes bytes = data_.target(copy);
		const auto cost = control(copy, last_) +
				  static_cast<std::int64_t>(state_.differences.cost(bytes, data_.source(copy)));
		const auto stop = threshold == 0 ? pricing::LiteralIndex::kUnlimited
						 : static_cast<std::size_t>(threshold + cost);
		if (!indexed) {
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

	Choice choose(const Copy &copy, const Copy &prior, const Candidate &candidate, bool first,
		      bool unchanged) const noexcept
	{
		if (!result_.empty() && linkable(last_, copy)) {
			return Choice::kCurrent;
		}
		if (unchanged && !candidate.indexed && !candidate.prior_indexed) {
			return candidate.first;
		}
		const auto score = saving(copy, candidate.indexed, first, prior.length == 0 ? kMinSaving : 0);
		if (prior.length != 0) {
			// Undo a second extension if it lost four bytes, or if only the shorter cover clears the cutoff.
			const auto target = score >= kMinSaving ? score + 4 : kMinSaving;
			if (saving(prior, candidate.prior_indexed, first, target) >= target) {
				return Choice::kPrior;
			}
		}
		return score >= kMinSaving ? Choice::kCurrent : Choice::kDrop;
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

	bool pass(std::span<const Copy> covers, std::span<const Copy> prior, bool first)
	{
		last_ = {};
		result_.clear();
		state_.literals.clear();
		state_.differences.clear();
		// Until the decisions diverge, both histories are identical and plain prices can be reused.
		bool unchanged = !first;
		bool kept_noisy = false;
		for (std::size_t i = 0; i < covers.size(); ++i) {
			auto &candidate = candidates_[i];
			const Copy fallback = prior.empty() ? Copy{} : prior[i];
			const auto choice = choose(covers[i], fallback, candidate, first, unchanged);
			if (first) {
				candidate.first = choice;
			} else if (choice != candidate.first) {
				unchanged = false;
			}
			if (choice == Choice::kDrop) {
				continue;
			}
			kept_noisy = kept_noisy || candidate.indexed;
			record(choice == Choice::kPrior ? fallback : covers[i]);
			if (!first) {
				state_.index.exclude(last_.new_pos, last_.length);
			}
		}
		return kept_noisy;
	}

	Inputs data_;
	MatchScratch::State &state_;
	LiteralPricing mode_;
	std::vector<Candidate> candidates_;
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
			if (gap <= kMaxGap && aligned(last, copy) &&
			    data.difference({end_of(last), last.old_pos + last.length, gap}) <= control(copy, last)) {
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

template<class Index> void HashIndex<Index>::Free::operator()(Index *slots) const noexcept
{
#ifdef WELD_SHARED_ALLOCATOR
	std::default_delete<Index[]>{}(slots);
#else
	std::free(slots); // NOLINT(cppcoreguidelines-no-malloc): the table comes from calloc.
#endif
}

template<class Index> HashIndex<Index>::HashIndex(Bytes old_data, Workers &workers)
{
	const auto keys = old_data.size() < kKey ? 0 : 1 + ((old_data.size() - kKey) / kHashStride);
	constexpr auto kMaxBits = static_cast<unsigned>(28 - std::bit_width(sizeof(Index) - 1));
	const auto bits = std::clamp(static_cast<unsigned>(std::bit_width(keys)), 4U, kMaxBits);
	shift_ = 64 - bits;
	const auto count = std::size_t{1} << bits;
#ifdef WELD_SHARED_ALLOCATOR
	slots_.reset(std::make_unique<Index[]>(count).release());
#else
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): pages fresh from the system are zero, so calloc leaves them untouched.
	slots_.reset(static_cast<Index *>(std::calloc(count, sizeof(Index))));
	if (!slots_) {
		throw std::bad_alloc();
	}
#endif
	const std::span<Index> table(slots_.get(), count);
	constexpr std::size_t kPiece = 1U << 15;
	workers.run((keys + kPiece - 1) / kPiece, [&](std::size_t piece) {
		// Later positions win. Visiting their pieces first reduces the number of
		// competing writes on popular keys.
		piece = ((keys - 1) / kPiece) - piece;
		std::array<std::size_t, 32> batch{};
		const auto end = std::min(keys, (piece + 1) * kPiece);
		for (auto first = piece * kPiece; first < end; first += batch.size()) {
			const auto size = std::min(batch.size(), end - first);
			for (std::size_t i = 0; i < size; ++i) {
				batch[i] = slot(&old_data[(first + i) * kHashStride]);
				prefetch_read(&table[batch[i]]);
			}
			for (std::size_t i = 0; i < size; ++i) {
				// Atomic maximum makes the last position win independently of scheduling.
				const auto value = static_cast<Index>(1 + ((first + i) * kHashStride));
				std::atomic_ref<Index> entry(table[batch[i]]);
				auto seen = entry.load(std::memory_order_relaxed);
				while (seen < value &&
				       !entry.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
				}
			}
		}
	});
}

template<class Index> void HashIndex<Index>::prefetch(const std::byte *key) const noexcept
{
	prefetch_read(&slots_[slot(key)]);
}
template<class Index> std::size_t HashIndex<Index>::slot(const std::byte *key) const noexcept
{
	auto word = load_word(key);
	if constexpr (std::endian::native == std::endian::big) {
		word = std::byteswap(word);
	}
	return (word * 0x9E3779B97F4A7C15ULL) >> shift_;
}

template<class Index>
std::vector<Copy> match(Bytes old_data, std::span<const Index> sa, std::span<const Index> ranges, Bytes new_data,
			MatchScratch *scratch, LiteralPricing pricing, const Grams *old_grams)
{
	const Inputs data{old_data, new_data};
	const SuffixLookup<Index> lookup{sa, ranges};
	auto covers = old_grams == nullptr ? discover(data, lookup)
					   : discover(data, FilteredLookup<Index>{lookup, *old_grams});
	if (covers.empty()) {
		return covers;
	}
	std::unique_ptr<MatchScratch> local;
	if (scratch == nullptr) {
		local = std::make_unique<MatchScratch>(new_data.size());
		scratch = local.get();
	}
	Selection selection(data, scratch->state(), pricing);
	extend(data, covers);
	selection.select(covers);
	auto prior = covers;
	extend(data, covers);
	selection.select(covers, prior);
	return covers;
}

template<class Index>
std::vector<Copy> match(Bytes old_data, const HashIndex<Index> &index, Bytes new_data, MatchScratch * /*scratch*/)
{
	const Inputs data{old_data, new_data};
	auto covers = discover(data, HashLookup<Index>{index});
	extend(data, covers);
	select_fast(data, covers);
	return covers;
}

template class HashIndex<std::uint32_t>;
template class HashIndex<std::uint64_t>;
template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, const HashIndex<std::uint32_t> &,
						std::span<const std::byte>, MatchScratch *);
template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, const HashIndex<std::uint64_t> &,
						std::span<const std::byte>, MatchScratch *);

template std::vector<std::uint32_t> prefix_ranges<std::uint32_t>(std::span<const std::byte>,
								 std::span<const std::uint32_t>, Workers &);
template std::vector<std::uint64_t> prefix_ranges<std::uint64_t>(std::span<const std::byte>,
								 std::span<const std::uint64_t>, Workers &);
template std::vector<Copy> match<std::uint32_t>(std::span<const std::byte>, std::span<const std::uint32_t>,
						std::span<const std::uint32_t>, std::span<const std::byte>,
						MatchScratch *, LiteralPricing, const Grams *);
template std::vector<Copy> match<std::uint64_t>(std::span<const std::byte>, std::span<const std::uint64_t>,
						std::span<const std::uint64_t>, std::span<const std::byte>,
						MatchScratch *, LiteralPricing, const Grams *);

} // namespace weld::detail
