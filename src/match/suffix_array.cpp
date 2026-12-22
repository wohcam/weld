#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "match/suffix_array.hpp"

#include "core/parallel.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <atomic>
#include <bit>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <span>
#include <utility>
#include <vector>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace weld::detail {
namespace {

constexpr std::uint32_t kMaxWorkers = 16;
constexpr std::size_t kParallelSize = 65536;
constexpr std::size_t kMinBatch = 16384;
constexpr std::size_t kAlphabet = 256;
constexpr std::size_t kLookAhead = 128;
// The current suffix is S (high bit clear), its predecessor L (low bit set).
constexpr std::size_t kLmsType = 1;

void prefetch_write(const void *address) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address, 1, 3);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	_m_prefetchw(address);
#else
	(void)address;
#endif
}

void prefetch(const void *address) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address, 0, 3);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	_mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
	(void)address;
#endif
}

// A leftmost S (LMS) suffix is an S suffix preceded by an L suffix.
// In the reduction pass a mark ends a group of equal LMS substrings. During reconstruction it means
// the suffix has no predecessor to induce in the current direction. Zero itself never induces a suffix.
template<class Index> struct Entry {
	static constexpr Index kMark = Index{1} << (std::numeric_limits<Index>::digits - 1);
	static Index position(Index value) noexcept { return value & ~kMark; }
	static Index marked(Index value) noexcept { return value >> (std::numeric_limits<Index>::digits - 1); }
	static Index make(Index position, bool mark) noexcept { return position | (static_cast<Index>(mark) * kMark); }
};

struct Interval {
	std::size_t begin;
	std::size_t end;
};

Interval partition(std::size_t size, unsigned part, unsigned total) noexcept
{
	return {size * part / total, size * (part + 1) / total};
}

// Type L means that a suffix is larger than its successor. Equal symbols inherit the type on their right,
// including at a partition boundary. The implicit empty suffix sorts before the last real suffix.
// FullRange means positions has a slot per input symbol. In a later scan it has only
// enough slots for the LMS positions, or none if the caller needs just the type pairs.
template<bool FullRange = false, class Symbol, class Visit, class Index = std::uint32_t>
std::size_t classify(std::span<const Symbol> text, Interval range, Visit visit, std::span<Index> positions = {})
{
	std::size_t end = positions.size();
	std::size_t i = range.end - 1;
	auto symbol = static_cast<std::size_t>(text[i]);
	std::size_t next = range.end;
	while (next < text.size() && text[next] == text[i]) {
		++next;
	}
	auto large = static_cast<std::size_t>(next == text.size() || text[i] > text[next]);
	Index *const destination = positions.data();
	const auto record = [&](std::size_t previous_large) {
		const auto pair = (large * 2) + previous_large;
		visit(i, symbol, pair);
		if (FullRange || end != 0) {
			destination[end - 1] = static_cast<Index>(i);
			end -= static_cast<std::size_t>(pair == kLmsType);
		}
		large = previous_large;
	};
	// The first suffix of the text has no predecessor. Without it the loop compares types without branches.
	const std::size_t first = std::max<std::size_t>(range.begin, 1);
	for (; i >= first; --i) {
		const auto previous = static_cast<std::size_t>(text[i - 1]);
		record(static_cast<std::size_t>(previous + large > symbol));
		symbol = previous;
	}
	if (range.begin == 0) {
		record(0);
	}
	return end;
}

// Counts by (current type, preceding type), in SS, SL, LS, LL order.
template<class Index> struct Histogram {
	Index small = 0;
	Index lms = 0;
	Index turn = 0;
	Index large = 0;

	Index total() const noexcept { return small + lms + turn + large; }
};

template<class Index> struct alignas(64) Lane {
	std::array<Index, 4 * kAlphabet> counts{};
	std::array<Index, 2 * kAlphabet> last{};
	std::size_t lms_count = 0;
	std::size_t lms_begin = 0;
	std::size_t first = 0;
	Index groups = 0;
	std::size_t used = 0;
	std::span<Index> pending;
};

// Only the byte alphabet uses a team. Recursive levels borrow the unoccupied middle of the suffix array.
template<class Index> class Scans {
public:
	explicit Scans(Team *team) : team_(team), lanes_(team == nullptr ? 1 : team->size())
	{
		if (size() > 1) {
			// One overwrite allocation for all lanes. Each slice starts on a cache line.
			constexpr std::size_t kAlignment = 64;
			constexpr std::size_t kSlice = 2 * kSuffixBatch;
			const auto bytes = size() * kSlice * sizeof(Index);
			pending_ = std::make_unique_for_overwrite<Index[]>((size() * kSlice) +
									   (kAlignment / sizeof(Index)));
			void *start = pending_.get();
			auto space = bytes + kAlignment;
			std::align(kAlignment, bytes, start, space);
			for (unsigned id = 0; id < size(); ++id) {
				lanes_[id].pending = {static_cast<Index *>(start) + (id * kSlice), kSlice};
			}
		}
	}

	unsigned size() const noexcept { return static_cast<unsigned>(lanes_.size()); }
	std::size_t batch_size() const noexcept { return kSuffixBatch * size(); }
	Lane<Index> &operator[](unsigned i) noexcept { return lanes_[i]; }
	void barrier() const noexcept { team_->barrier(); }
	template<class Work> void run(const Work &work)
	{
		if (team_ == nullptr) {
			work(0U);
		} else {
			team_->run(work);
		}
	}

private:
	Team *team_;
	std::vector<Lane<Index>> lanes_;
	std::unique_ptr<Index[]> pending_;
};

template<class Index, class Symbol>
std::size_t count_types(std::span<const Symbol> text, Interval range, std::span<Index> counts,
			std::span<Index> positions)
{
	std::ranges::fill(counts, Index{0});
	const auto count = [=]([[maybe_unused]] std::size_t i, std::size_t symbol, std::size_t type) {
		if constexpr (sizeof(Symbol) > 1) {
			if (i >= kLookAhead) {
				prefetch_write(&counts[4 * static_cast<std::size_t>(text[i - kLookAhead])]);
			}
		}
		++counts[(4 * symbol) + type];
	};
	const auto end = classify<true>(text, range, count, positions);
	return end < positions.size() ? positions[end] : text.size();
}

template<class Index> Histogram<Index> histogram(std::span<Index> counts, std::size_t symbol) noexcept
{
	const auto row = counts.subspan(4 * symbol, 4);
	return {row[0], row[1], row[2], row[3]};
}

template<class Index> struct ByteBuckets {
	std::array<Index, kAlphabet> heads{};
	std::array<Index, kAlphabet> tails{};
	std::array<Index, kAlphabet> seeds{};
	std::size_t first = 0;
	std::size_t count = 0;
};

template<class Index>
ByteBuckets<Index> classify_bytes(std::span<const std::byte> text, std::span<Index> counts, std::span<Index> order,
				  Scans<Index> &scans)
{
	scans.run([&](unsigned id) {
		auto &lane = scans[id];
		const auto range = partition(text.size(), id, scans.size());
		lane.first = count_types<Index>(text, range, lane.counts,
						order.subspan(range.begin, range.end - range.begin));
	});
	ByteBuckets<Index> buckets;
	buckets.first = text.size();
	std::ranges::fill(counts, Index{0});
	for (unsigned id = 0; id < scans.size(); ++id) {
		auto &lane = scans[id];
		buckets.first = std::min(buckets.first, lane.first);
		lane.lms_begin = buckets.count;
		for (std::size_t i = 0; i < counts.size(); ++i) {
			counts[i] += lane.counts[i];
		}
		for (std::size_t c = 0; c < kAlphabet; ++c) {
			lane.lms_count += lane.counts[(4 * c) + 1];
		}
		buckets.count += lane.lms_count;
	}
	// Pack local lists against the right edge before scattering. Each list moves only to its right.
	for (unsigned id = scans.size(); id-- > 0;) {
		const auto &lane = scans[id];
		const auto range = partition(text.size(), id, scans.size());
		const auto start = range.end - lane.lms_count;
		const auto destination = text.size() - buckets.count + lane.lms_begin;
		if (start != destination && lane.lms_count != 0) {
			std::memmove(&order[destination], &order[start], lane.lms_count * sizeof(Index));
		}
	}
	Index sum = 0;
	for (std::size_t c = 0; c < kAlphabet; ++c) {
		auto row = histogram(counts, c);
		buckets.heads[c] = sum;
		sum += row.total();
		buckets.tails[c] = sum;
		buckets.seeds[c] = row.lms;
	}
	return buckets;
}

// The direction is a template argument so both serial and batched scans have a single, branch-free traversal.
template<bool Forward, class Index> Index take_slot(Index &cursor) noexcept
{
	if constexpr (Forward) {
		return cursor++;
	} else {
		return --cursor;
	}
}

template<class Index> struct Write {
	Index bucket;
	Index suffix;
};

// A partial scan places predecessors into two sub-buckets per symbol, according to which pass will read
// them next. A final scan uses one bucket and stores this information in the suffix itself.
template<bool Forward, bool Partial, class Symbol, class Index>
Write<Index> predecessor(const Symbol *text, Index position) noexcept
{
	const Index before = position - 1;
	const auto symbol = static_cast<Index>(text[before]);
	const auto adjacent = static_cast<Index>(text[Partial ? before - 1 : before - static_cast<Index>(before != 0)]);
	const bool large = Forward ? adjacent >= symbol : adjacent > symbol;
	if constexpr (Partial) {
		return {(2 * symbol) + static_cast<Index>(large), before};
	} else {
		return {symbol, Entry<Index>::make(before, large != Forward)};
	}
}

// Fetches the two symbols before the suffix in an entry, which can lie on two cache lines. An entry that
// induces nothing can give an address outside the text. A prefetch ignores that, and a check here costs time.
template<bool Partial, class Symbol, class Index> void prefetch_before(const Symbol *text, Index entry) noexcept
{
	const auto position = static_cast<std::uintptr_t>(Partial ? Entry<Index>::position(entry) : entry);
	const auto address = reinterpret_cast<std::uintptr_t>(text) + (position * sizeof(Symbol));
	prefetch(reinterpret_cast<const void *>(address - sizeof(Symbol)));
	prefetch(reinterpret_cast<const void *>(address - (2 * sizeof(Symbol))));
}

template<bool Forward, bool Partial, class Index> struct Distribution {
	std::span<Index> output;
	std::span<Index> cursors;
	std::span<Index> last;
	Index group = 0;

	using Slot = Entry<Index>;
	static constexpr std::ptrdiff_t kStep = Forward ? 1 : -1;

	void operator()(Write<Index> write, Index boundary) noexcept
	{
		const Index key = write.bucket;
		if constexpr (Partial) {
			group += boundary;
			write.suffix = Slot::make(write.suffix, std::exchange(last[key], group) != group);
		}
		output[take_slot<Forward>(cursors[key])] = write.suffix;
	}

	// Places the predecessor of every entry of block. Like gather and deliver it works on local copies of the
	// pointers and counts, because MSVC reloads a member after every store.
	template<class Symbol> void place(std::span<const Symbol> text, std::span<Index> block) noexcept
	{
		const Symbol *const symbols = text.data();
		Index *const to = output.data();
		Index *const cursor = cursors.data();
		Index *const seen = last.data();
		Index current = group;
		const auto step = [&](Index &entry) {
			const Index value = entry;
			if constexpr (Partial) {
				current += Slot::marked(value);
				const auto write = predecessor<Forward, true>(symbols, Slot::position(value));
				to[take_slot<Forward>(cursor[write.bucket])] =
					Slot::make(write.suffix, seen[write.bucket] != current);
				seen[write.bucket] = current;
			} else {
				entry = Forward ? value ^ Slot::kMark : Slot::position(value);
				if (value - 1 < Slot::kMark - 1) {
					const auto write = predecessor<Forward, false>(symbols, value);
					to[take_slot<Forward>(cursor[write.bucket])] = write.suffix;
				}
			}
		};
		// Byte buckets fit in L1. The bucket of an integer symbol has to be fetched too, once the text is here.
		constexpr std::size_t kDistance = sizeof(Symbol) == 1 ? kLookAhead : 2 * kLookAhead;
		Index *entry = Forward ? block.data() : block.data() + block.size() - 1;
		std::size_t left = block.size();
		for (; left > kDistance; --left) {
			prefetch_before<Partial>(symbols, entry[kStep * static_cast<std::ptrdiff_t>(kDistance)]);
			if constexpr (sizeof(Symbol) > 1) {
				const Index near = entry[kStep * static_cast<std::ptrdiff_t>(kLookAhead)];
				const Index before = (Partial ? Slot::position(near) : near) - 1;
				const auto symbol = symbols[before < Slot::kMark - 1 ? before : 0];
				if constexpr (Partial) {
					prefetch_write(&cursor[2 * symbol]);
					prefetch_write(&seen[2 * symbol]);
				} else {
					prefetch_write(&cursor[symbol]);
				}
			}
			step(*entry);
			entry += kStep;
		}
		for (; left != 0; --left) {
			step(*entry);
			entry += kStep;
		}
		group = current;
	}

	// Counts the predecessors of part by bucket. A partial scan keeps just their buckets, since deliver can read
	// the entries again. A final scan changes the entries, so it keeps the suffixes too.
	static void gather(std::span<const std::byte> text, std::span<Index> part, Lane<Index> &lane) noexcept
	{
		const std::byte *const symbols = text.data();
		Index *const counts = lane.counts.data();
		Index *const seen = lane.last.data();
		Index *const pending = lane.pending.data();
		std::size_t used = 0;
		Index current = 0;
		const auto step = [&](Index &entry) {
			const Index value = entry;
			if constexpr (Partial) {
				current += Slot::marked(value);
				const Index bucket = predecessor<Forward, true>(symbols, Slot::position(value)).bucket;
				pending[used++] = bucket;
				++counts[bucket];
				seen[bucket] = current;
			} else {
				entry = Forward ? value ^ Slot::kMark : Slot::position(value);
				if (value - 1 < Slot::kMark - 1) {
					const auto write = predecessor<Forward, false>(symbols, value);
					pending[used] = write.bucket;
					pending[used + 1] = write.suffix;
					used += 2;
					++counts[write.bucket];
				}
			}
		};
		Index *entry = Forward ? part.data() : part.data() + part.size() - 1;
		std::size_t left = part.size();
		for (; left > kLookAhead; --left) {
			prefetch_before<Partial>(symbols, entry[kStep * static_cast<std::ptrdiff_t>(kLookAhead)]);
			step(*entry);
			entry += kStep;
		}
		for (; left != 0; --left) {
			step(*entry);
			entry += kStep;
		}
		lane.groups = current;
		lane.used = used;
	}

	// Places what gather found in part.
	void deliver(std::span<const Index> part, const Lane<Index> &lane) noexcept
	{
		const Index *const pending = lane.pending.data();
		const std::size_t used = lane.used;
		Index *const to = output.data();
		Index *const cursor = cursors.data();
		if constexpr (Partial) {
			Index *const seen = last.data();
			const Index *entry = Forward ? part.data() : part.data() + part.size() - 1;
			Index current = group;
			for (std::size_t i = 0; i < used; ++i) {
				const Index bucket = pending[i];
				current += Slot::marked(*entry);
				to[take_slot<Forward>(cursor[bucket])] =
					Slot::make(Slot::position(*entry) - 1, seen[bucket] != current);
				seen[bucket] = current;
				entry += kStep;
			}
		} else {
			for (std::size_t i = 0; i < used; i += 2) {
				to[take_slot<Forward>(cursor[pending[i]])] = pending[i + 1];
			}
		}
	}

	// Moves past the predecessors a lane gathered. Its last groups count from the group it started in, so that an
	// equal substring spanning two lanes gets just one boundary marker.
	void skip(const Lane<Index> &lane) noexcept
	{
		for (std::size_t key = 0; key < last.size(); ++key) {
			last[key] = lane.counts[key] != 0 ? group + lane.last[key] : last[key];
		}
		group += lane.groups;
		for (std::size_t key = 0; key < cursors.size(); ++key) {
			cursors[key] = Forward ? cursors[key] + lane.counts[key] : cursors[key] - lane.counts[key];
		}
	}

	void batch(std::span<const std::byte> text, std::span<Index> block, Scans<Index> &scans)
	{
		scans.run([&](unsigned id) {
			auto &lane = scans[id];
			const auto range = partition(block.size(), Forward ? id : scans.size() - 1 - id, scans.size());
			const auto part = block.subspan(range.begin, range.end - range.begin);
			std::fill_n(lane.counts.begin(), cursors.size(), Index{0});
			std::array<Index, 2 * kAlphabet> own_cursors{};
			std::array<Index, 2 * kAlphabet> own_last{};
			std::ranges::copy(cursors, own_cursors.begin());
			std::ranges::copy(last, own_last.begin());
			Distribution own{output, std::span(own_cursors).first(cursors.size()),
					 std::span(own_last).first(last.size()), group};
			gather(text, part, lane);
			scans.barrier();
			for (unsigned before = 0; before < id; ++before) {
				own.skip(scans[before]);
			}
			own.deliver(part, lane);
		});
		for (unsigned id = 0; id < scans.size(); ++id) {
			skip(scans[id]);
		}
	}

	// A zero is a slot yet to be filled. End the batch there so no lane can induce into
	// another lane's input.
	static std::size_t ready(std::span<Index> block, std::size_t limit)
	{
		if constexpr (Forward) {
			const auto *first = block.data();
			return static_cast<std::size_t>(std::find(first, first + limit, Index{0}) - first);
		} else {
			const auto first = std::make_reverse_iterator(block.data() + block.size());
			const auto end = first + static_cast<std::ptrdiff_t>(limit);
			return static_cast<std::size_t>(std::find(first, end, Index{0}) - first);
		}
	}

	template<class Symbol> void scan(std::span<const Symbol> text, std::span<Index> block, Scans<Index> *scans)
	{
		if constexpr (sizeof(Symbol) == 1) {
			while (scans != nullptr && scans->size() > 1 && block.size() >= kMinBatch) {
				const auto limit = std::min(block.size(), scans->batch_size());
				const auto length = ready(block, limit);
				// Short runs are often chains of dependent writes. Consume nearby slots
				// in the same serial pass instead of searching again after each write.
				constexpr std::size_t kMinSerial = 1024;
				const auto count = std::max(length, kMinSerial);
				auto part = Forward ? block.first(count) : block.last(count);
				if (length >= kMinBatch) {
					batch(text, part, *scans);
				} else {
					place(text, part);
				}
				block = Forward ? block.subspan(count) : block.first(block.size() - count);
			}
		}
		place(text, block);
	}
};

// Each scan orders its own half by leading symbol, L suffixes before S. With six words
// per symbol both cursor pairs fit alongside the group table. With five, save the two
// counts in one word until the forward scan releases the group table. With four, or if
// either count is too large to pack, reconstruct the counts from the text.
enum class CursorStorage : std::uint8_t { kDirect, kPacked, kRecount };

template<class Index> struct SubstringBuckets {
	std::span<Index> forward;
	std::span<Index> backward;
	std::span<Index> groups;
	static constexpr auto kHalf = std::numeric_limits<Index>::digits / 2;
	static constexpr Index kMask = (Index{1} << kHalf) - 1;

	CursorStorage storage = CursorStorage::kDirect;
	Index left = 0;
	Index right = 0;
	Index seeds = 0;
};

template<class Index, class Symbol>
SubstringBuckets<Index> substring_buckets(std::span<const Symbol> text, std::span<Index> space, std::size_t alphabet,
					  std::size_t first)
{
	SubstringBuckets<Index> buckets{space.first(2 * alphabet), space.last(2 * alphabet),
					space.subspan(2 * alphabet, 2 * alphabet)};
	if (space.size() < 6 * alphabet) {
		buckets.storage = space.size() == 5 * alphabet ? CursorStorage::kPacked : CursorStorage::kRecount;
	}
	// The prefix through the first LMS has no earlier LMS whose comparison could depend on it.
	classify(text, {0, first + 1}, [&](std::size_t, std::size_t c, std::size_t type) { --space[(4 * c) + type]; });
	Index left = 0;
	for (std::size_t c = 0; c < alphabet; ++c) {
		const auto row = histogram(space, c);
		left += row.lms + row.large;
	}
	Index head = 0;
	Index tail = left + 1;
	Index seeds = 0;
	for (std::size_t c = 0; c < alphabet; ++c) {
		const auto row = histogram(space, c);
		buckets.forward[2 * c] = tail;
		buckets.forward[(2 * c) + 1] = head;
		head += row.large + row.lms;
		const auto right_count = row.small + row.turn;
		const auto seed_count = row.lms + static_cast<Index>(c == static_cast<std::size_t>(text[first]));
		tail += right_count;
		seeds += seed_count;
		if (buckets.storage == CursorStorage::kPacked) {
			if (std::max(right_count, seed_count) > SubstringBuckets<Index>::kMask) {
				buckets.storage = CursorStorage::kRecount;
			} else {
				buckets.backward[alphabet + c] = (right_count << SubstringBuckets<Index>::kHalf) |
								 seed_count;
			}
		} else if (buckets.storage == CursorStorage::kDirect) {
			buckets.backward[2 * c] = tail;
			buckets.backward[(2 * c) + 1] = seeds;
		}
	}
	buckets.left = left;
	buckets.right = tail;
	buckets.seeds = seeds;
	return buckets;
}

template<class Index, class Symbol>
void scatter_seeds(std::span<const Symbol> text, std::span<Index> order, const SubstringBuckets<Index> &buckets,
		   Scans<Index> *scans)
{
	auto ends = buckets.groups;
	const auto alphabet = ends.size() / 2;
	// Collected positions lie beyond the initial forward buckets.
	const auto collected = order.last(buckets.seeds);
	std::ranges::fill(order.first(order.size() - buckets.seeds), Index{0});
	// All LMS suffixes with a given first symbol start out in one group.
	for (std::size_t c = 0; c < alphabet; ++c) {
		ends[c] = c + 1 == alphabet ? buckets.left : buckets.forward[(2 * c) + 3];
	}
	// Raw pointers in locals: MSVC reloads a captured span's pointer after every store through another.
	const auto scatter = [&](std::size_t begin, std::size_t end, std::span<Index> local_ends) {
		const Symbol *const symbols = text.data();
		const Index *const from = collected.data();
		Index *const out = order.data();
		Index *const cursor = local_ends.data();
		for (std::size_t i = end; i > std::max<std::size_t>(1, begin);) {
			--i;
			if constexpr (sizeof(Symbol) > 1) {
				if (i >= kLookAhead) {
					prefetch_write(&cursor[symbols[from[i - kLookAhead]]]);
				}
			}
			const auto pos = from[i];
			const auto c = static_cast<std::size_t>(symbols[pos]);
			const Index slot = cursor[c] - 1;
			cursor[c] = slot;
			out[slot] = pos;
		}
	};
	if (scans != nullptr && scans->size() > 1) {
		for (unsigned id = scans->size(); id-- > 0;) {
			auto &lane = (*scans)[id];
			for (std::size_t c = 0; c < alphabet; ++c) {
				const Index count = lane.counts[(4 * c) + 1];
				lane.counts[c] = ends[c];
				ends[c] -= count;
			}
		}
		scans->run([&](unsigned id) {
			auto &lane = (*scans)[id];
			scatter(lane.lms_begin, lane.lms_begin + lane.lms_count, lane.counts);
		});
	} else {
		scatter(0, collected.size(), ends);
	}
	std::ranges::fill(collected, Index{0});
	// Distinguish unique seeds too when the reduced alphabet is large enough to benefit
	// from pruning unique names in the next reduction.
	if (scans == nullptr && alphabet > text.size() / 8192) {
		for (std::size_t c = 0; c < alphabet; ++c) {
			if (ends[c] < (c + 1 == alphabet ? buckets.left : buckets.forward[(2 * c) + 3])) {
				order[ends[c]] |= Entry<Index>::kMark;
			}
		}
	}
}

template<class Index>
void reverse_boundaries(std::span<Index> order, const SubstringBuckets<Index> &buckets, Scans<Index> *scans)
{
	using Slot = Entry<Index>;
	const auto alphabet = buckets.groups.size() / 2;
	// Change group starts to group ends before reversing direction.
	const auto reverse_groups = [&](unsigned id) {
		for (std::size_t c = id; c < alphabet; c += scans == nullptr ? 1U : scans->size()) {
			const Index begin = c == 0 ? buckets.left + 1 : buckets.backward[(2 * c) - 2];
			Index mark = Slot::kMark;
			Index *const values = order.data();
			for (Index i = buckets.forward[2 * c]; i > begin;) {
				Index &value = values[--i];
				const Index old = std::exchange(value, Slot::position(value) | mark);
				mark = old & Slot::kMark;
			}
		}
	};
	if (scans != nullptr) {
		scans->run(reverse_groups);
	} else {
		reverse_groups(0);
	}
}

template<class Index, class Symbol>
void restore_cursors(std::span<const Symbol> text, std::size_t first, const SubstringBuckets<Index> &buckets)
{
	auto backward = buckets.backward;
	const auto alphabet = backward.size() / 2;
	if (buckets.storage == CursorStorage::kRecount) {
		std::ranges::fill(backward, Index{0});
		classify(text, {first, text.size()},
			 [=]([[maybe_unused]] std::size_t i, std::size_t c, std::size_t type) {
				 if constexpr (sizeof(Symbol) > 1) {
					 if (i >= kLookAhead) {
						 prefetch_write(
							 &backward[2 * static_cast<std::size_t>(text[i - kLookAhead])]);
					 }
				 }
				 backward[2 * c] += static_cast<Index>((type & 1U) == 0);
				 backward[(2 * c) + 1] += static_cast<Index>(type == kLmsType);
			 });
	}
	Index offset = buckets.left + 1;
	Index ends = 0;
	for (std::size_t c = 0; c < alphabet; ++c) {
		if (buckets.storage == CursorStorage::kPacked) {
			// The counts occupy the upper half. Read each word before expanding it in place.
			const auto counts = backward[alphabet + c];
			offset += counts >> SubstringBuckets<Index>::kHalf;
			ends += counts & SubstringBuckets<Index>::kMask;
		} else {
			offset += backward[2 * c];
			ends += backward[(2 * c) + 1];
		}
		backward[2 * c] = offset;
		backward[(2 * c) + 1] = ends;
	}
}

// A suffix with an L predecessor belongs to the forward scan. All others belong to the backward scan.
// The backward scan deposits LMS positions directly in the space the forward scan has vacated.
template<class Index, class Symbol>
void order_substrings(std::span<const Symbol> text, std::span<Index> order, std::span<Index> space,
		      std::size_t alphabet, std::size_t first, Scans<Index> *scans)
{
	const auto buckets = substring_buckets(text, space, alphabet, first);
	scatter_seeds(text, order, buckets, scans);
	auto last = buckets.groups;
	auto backward = buckets.backward;
	std::ranges::fill(last, Index{0});
	Distribution<true, true, Index> ascending{order, buckets.forward, last};
	ascending(predecessor<true, true>(text.data(), static_cast<Index>(text.size())), 1);
	ascending.scan(text, order.first(buckets.left), scans);

	if (buckets.storage != CursorStorage::kDirect) {
		restore_cursors(text, first, buckets);
		last = buckets.forward;
	}
	reverse_boundaries(order, buckets, scans);
	std::ranges::fill(last, Index{0});
	Distribution<false, true, Index> descending{order, backward, last};
	descending.scan(text, order.subspan(buckets.left + 1, buckets.right - buckets.left - 1), scans);
}

template<class Index, class Symbol>
void induce_large(std::span<const Symbol> text, std::span<Index> order, std::span<Index> heads, Scans<Index> *scans)
{
	Distribution<true, false, Index> ascending{order, heads, {}};
	ascending(predecessor<true, false>(text.data(), static_cast<Index>(text.size())), 0);
	ascending.scan(text, order, scans);
}

template<class Index, class Symbol>
void induce_small(std::span<const Symbol> text, std::span<Index> order, std::span<Index> tails, Scans<Index> *scans)
{
	Distribution<false, false, Index> descending{order, tails, {}};
	descending.scan(text, order, scans);
}

// Reduced texts can have almost as many symbols as suffixes. Keep both bounds when possible, or
// recompute one from the text. Only an alphabet larger than all available scratch needs heap storage.
template<class Index> class IntegerBuckets {
public:
	IntegerBuckets(std::span<Index> spare, std::size_t alphabet) : alphabet_(alphabet)
	{
		if (spare.size() < alphabet) {
			owned_ = std::make_unique_for_overwrite<Index[]>(alphabet);
			spare = {owned_.get(), alphabet};
		}
		storage_ = spare;
	}
	std::span<Index> wide() const noexcept
	{
		if (alphabet_ > storage_.size() / 4) {
			return {};
		}
		if (alphabet_ <= storage_.size() / 6) {
			return storage_.first(6 * alphabet_);
		}
		return storage_.first(alphabet_ <= storage_.size() / 5 ? 5 * alphabet_ : 4 * alphabet_);
	}
	void count(std::span<const Index> text)
	{
		auto ends = tails();
		std::ranges::fill(ends, Index{0});
		for (std::size_t i = 0; i < text.size(); ++i) {
			if (i + kLookAhead < text.size()) {
				prefetch_write(&ends[text[i + kLookAhead]]);
			}
			++ends[text[i]];
		}
		Index sum = 0;
		for (Index &end : ends) {
			sum += end;
			end = sum;
		}
	}
	std::span<Index> tails() const noexcept { return storage_.first(alphabet_); }
	void finish(std::span<const Index> text, std::span<Index> order, std::size_t count_seeds)
	{
		count(text);
		auto ends = tails();
		if (storage_.size() / 3 >= alphabet_) {
			auto saved = storage_.subspan(2 * alphabet_, alphabet_);
			std::ranges::copy(ends, saved.begin());
			ends = saved;
		}
		std::ranges::fill(order.subspan(count_seeds), Index{0});
		while (count_seeds != 0) {
			--count_seeds;
			if (count_seeds >= kLookAhead) {
				prefetch_write(&ends[text[order[count_seeds - kLookAhead]]]);
			}
			const Index i = std::exchange(order[count_seeds], Index{0});
			order[--ends[text[i]]] = i;
		}
		induce(text, order, ends.data() == tails().data());
	}
	void induce(std::span<const Index> text, std::span<Index> order, bool recount = true)
	{
		if (recount) {
			count(text);
		}
		auto ends = tails();
		auto heads = storage_.size() >= 2 * alphabet_ ? storage_.subspan(alphabet_, alphabet_) : ends;
		std::memmove(heads.data() + 1, ends.data(), (alphabet_ - 1) * sizeof(Index));
		heads.front() = 0;
		induce_large<Index>(text, order, heads, nullptr);
		if (heads.data() == ends.data()) {
			count(text);
		}
		induce_small<Index>(text, order, ends, nullptr);
	}

private:
	std::size_t alphabet_;
	std::span<Index> storage_;
	std::unique_ptr<Index[]> owned_;
};

// In the narrow layout induce all suffixes and compare adjacent LMS substrings explicitly. Their lengths
// fit beside the sorted LMS positions because adjacent positions are never both LMS.
template<class Index>
std::size_t order_narrow(std::span<const Index> text, std::span<Index> order, IntegerBuckets<Index> &buckets)
{
	using Slot = Entry<Index>;
	std::ranges::fill(order, Index{0});
	buckets.count(text);
	auto ends = buckets.tails();
	std::size_t count = 0;
	classify(text, {0, text.size()}, [&](std::size_t i, std::size_t c, std::size_t type) {
		if (type == kLmsType) {
			order[--ends[c]] = static_cast<Index>(i);
			++count;
		}
	});
	buckets.induce(text, order);
	if (count <= 1) {
		return count;
	}
	std::size_t at = 0;
	for (const Index i : order) {
		if (i != 0 && text[i - 1] > text[i]) {
			std::size_t next = i + 1;
			while (next < text.size() && text[next] == text[i]) {
				++next;
			}
			if (next < text.size() && text[next] > text[i]) {
				order[at++] = i;
			}
		}
	}
	const auto lengths = order.subspan(count, text.size() / 2);
	std::size_t next = text.size();
	classify(text, {0, text.size()}, [&](std::size_t i, std::size_t, std::size_t type) {
		if (type == kLmsType) {
			lengths[i / 2] = next == text.size() ? 0 : static_cast<Index>(next - i + 1);
			next = i;
		}
	});
	for (std::size_t j = 1; j < count; ++j) {
		const Index a = order[j - 1];
		const Index b = order[j];
		const Index length = lengths[a / 2];
		const bool same = length == lengths[b / 2] &&
				  std::equal(text.data() + a, text.data() + a + length, text.data() + b);
		order[j - 1] = Slot::make(a, !same);
	}
	order[count - 1] |= Slot::kMark;
	return count;
}

template<class Index>
void sort_reduced(std::span<const Index> text, std::span<Index> workspace, std::size_t alphabet,
		  std::span<Index> local);

template<class Index, class Symbol>
void recover_positions(std::span<const Symbol> text, Interval part, std::span<Index> positions)
{
	classify(text, part, [](std::size_t, std::size_t, std::size_t) {}, positions);
}

template<class Index> Index name_groups(std::span<Index> sorted, std::span<Index> names, Scans<Index> *scans)
{
	using Slot = Entry<Index>;
	std::ranges::fill(names, Index{0});
	const auto assign = [&](std::span<Index> part, Index name) {
		Index *const to = names.data();
		Index *const entries = part.data();
		for (std::size_t i = 0; i < part.size(); ++i) {
			if (i + kLookAhead < part.size()) {
				prefetch_write(&to[Slot::position(entries[i + kLookAhead]) / 2]);
			}
			const Index boundary = Slot::marked(entries[i]);
			const Index pos = Slot::position(entries[i]);
			entries[i] = pos;
			to[pos / 2] = name | Slot::kMark;
			name += boundary;
		}
		return name;
	};
	if (scans == nullptr || scans->size() == 1 || sorted.size() < kParallelSize) {
		return assign(sorted, 0);
	}
	Index result = 0;
	scans->run([&](unsigned id) {
		auto range = partition(sorted.size(), id, scans->size());
		auto part = sorted.subspan(range.begin, range.end - range.begin);
		Index total = 0;
		for (Index entry : part) {
			total += Slot::marked(entry);
		}
		(*scans)[id].groups = total;
		scans->barrier();
		Index name = 0;
		for (unsigned i = 0; i < id; ++i) {
			name += (*scans)[i].groups;
		}
		name = assign(part, name);
		if (id + 1 == scans->size()) {
			result = name;
		}
	});
	return result;
}

// A unique name fixes its rank. Keep it as a terminator when it follows a repeated name,
// otherwise no comparison needs to read it. The child sorts only the remaining positions.
// Returns false, with sorted unchanged, when the remaining names and their positions do not fit after
// the sparse names.
template<class Index, class Symbol>
bool reduce_distinct(std::span<const Symbol> text, std::span<Index> workspace, std::size_t count,
		     std::span<Index> local)
{
	using Slot = Entry<Index>;
	auto sorted = workspace.first(count);
	auto names = workspace.subspan(count, text.size() / 2);
	std::ranges::fill(names, Index{0});
	Index alphabet = 0;
	bool start = true;
	for (std::size_t i = 0; i < count; ++i) {
		if (i + kLookAhead < count) {
			prefetch_write(&names[Slot::position(sorted[i + kLookAhead]) / 2]);
		}
		const bool end = Slot::marked(sorted[i]) != 0;
		names[Slot::position(sorted[i]) / 2] = Slot::make(alphabet + 1, start && end);
		alphabet += static_cast<Index>(end);
		start = end;
	}
	if (alphabet == count) {
		for (auto &pos : sorted) {
			pos = Slot::position(pos);
		}
		return true;
	}

	Index mask = ~Index{0};
	std::size_t kept = 0;
	for (auto &value : names) {
		const auto original = value;
		value &= mask;
		mask = original != 0 ? original | ~Slot::kMark : mask;
		kept += static_cast<std::size_t>(value != 0 && Slot::marked(value) == 0);
	}
	if (2 * kept > workspace.size() - count - names.size()) {
		return false;
	}

	Index removed = 0;
	for (std::size_t i = 0; i < count; ++i) {
		if (i + kLookAhead < count) {
			prefetch_write(&names[Slot::position(sorted[i + kLookAhead]) / 2]);
		}
		const auto pos = Slot::position(sorted[i]);
		auto &name = names[pos / 2];
		const auto drop = Slot::marked(name);
		name = drop != 0 ? 0 : name - removed;
		sorted[i] = drop != 0 ? pos : 0;
		removed += drop;
	}
	const auto remaining = count - removed;
	auto dense = workspace.last(remaining);
	auto positions = workspace.subspan(workspace.size() - (2 * remaining), remaining);
	std::size_t written = 0;
	for (std::size_t i = 0; i < names.size() && written < remaining; ++i) {
		// Only one member of a pair can be LMS. An odd LMS is preceded by a strict descent.
		const auto pos = 2 * i;
		positions[written] = static_cast<Index>(pos + static_cast<std::size_t>(text[pos] > text[pos + 1]));
		dense[written] = names[i] - 1;
		written += static_cast<std::size_t>(names[i] != 0);
	}
	auto child = workspace.subspan(count, workspace.size() - count - (2 * remaining));
	sort_reduced<Index>(dense, child, alphabet - removed, local);
	std::size_t rank = 0;
	for (auto &pos : sorted) {
		if (pos == 0) {
			pos = positions[child[rank++]];
		}
	}
	return true;
}

// [ sorted LMS | sparse names | free ] becomes [ child order | child scratch | dense names ].
// Once the child returns, the dense names can be overwritten with the original LMS positions.
template<class Index, class Symbol>
void reduce(std::span<const Symbol> text, std::span<Index> workspace, std::size_t count, std::span<Index> local,
	    Scans<Index> *scans)
{
	auto sorted = workspace.first(count);
	auto sparse = workspace.subspan(count, text.size() / 2);
	const Index alphabet = name_groups(sorted, sparse, scans);
	if (alphabet == count) {
		return;
	}
	auto dense = workspace.last(count);
	std::size_t end = workspace.size();
	for (std::size_t i = sparse.size(); i-- > 0;) {
		const Index name = sparse[i];
		workspace[end - 1] = Entry<Index>::position(name);
		end -= Entry<Index>::marked(name);
	}
	sort_reduced<Index>(dense, workspace.first(workspace.size() - count), alphabet, local);
	if (scans == nullptr) {
		recover_positions(text, {0, text.size()}, dense);
		for (std::size_t i = 0; i < sorted.size(); ++i) {
			if (i + kLookAhead < sorted.size()) {
				prefetch(&dense[sorted[i + kLookAhead]]);
			}
			Index &rank = sorted[i];
			rank = dense[rank];
		}
	} else {
		scans->run([&](unsigned id) {
			const auto &lane = (*scans)[id];
			recover_positions(text, partition(text.size(), id, scans->size()),
					  dense.subspan(lane.lms_begin, lane.lms_count));
		});
		scans->run([&](unsigned id) {
			const auto part = partition(count, id, scans->size());
			const Index *const positions = dense.data();
			Index *const ranks = sorted.data();
			for (std::size_t i = part.begin; i < part.end; ++i) {
				if (i + kLookAhead < part.end) {
					prefetch(&positions[ranks[i + kLookAhead]]);
				}
				ranks[i] = positions[ranks[i]];
			}
		});
	}
}

template<class Index>
void sort_reduced(std::span<const Index> text, std::span<Index> workspace, std::size_t alphabet, std::span<Index> local)
{
	auto order = workspace.first(text.size());
	auto spare = workspace.subspan(text.size());
	IntegerBuckets<Index> buckets(spare.size() > local.size() ? spare : local, alphabet);
	std::size_t count = 0;
	if (auto wide = buckets.wide(); !wide.empty()) {
		const std::size_t first = count_types(text, {0, text.size()}, wide.first(4 * alphabet), order);
		for (std::size_t c = 0; c < alphabet; ++c) {
			count += wide[(4 * c) + 1];
		}
		if (count > 1) {
			order_substrings<Index>(text, order, wide, alphabet, first, nullptr);
		} else if (count == 1) {
			order[0] = static_cast<Index>(first);
		}
	} else {
		count = order_narrow(text, order, buckets);
		if (count <= 1) {
			return;
		}
	}
	if (count > 1 && (alphabet <= text.size() / 8192 || !reduce_distinct(text, workspace, count, local))) {
		reduce<Index>(text, workspace, count, local, nullptr);
	}
	buckets.finish(text, order, count);
}

// Names every sorted LMS substring by one more than the index of its group's first member, in the slot of half its
// position. A mark says that the group has no other member.
template<class Index> void name_ranks(std::span<const Index> sorted, std::span<Index> names, Scans<Index> &scans)
{
	using Slot = Entry<Index>;
	scans.run([&](unsigned id) {
		const auto range = partition(sorted.size(), id, scans.size());
		const Index *const entries = sorted.data();
		Index *const to = names.data();
		std::size_t start = range.begin;
		while (start != 0 && Slot::marked(entries[start - 1]) == 0) {
			--start;
		}
		auto name = static_cast<Index>(start + 1);
		bool first = start == range.begin;
		for (std::size_t i = range.begin; i < range.end; ++i) {
			if (i + kLookAhead < range.end) {
				prefetch_write(&to[Slot::position(entries[i + kLookAhead]) / 2]);
			}
			const bool last = Slot::marked(entries[i]) != 0;
			to[Slot::position(entries[i]) / 2] = Slot::make(name, first && last);
			name = last ? static_cast<Index>(i + 2) : name;
			first = last;
		}
	});
}

template<class Index> struct Tie {
	std::uint64_t key = 0;
	Index position = 0;
	Index next = 0;
};

#if defined(__x86_64__) || defined(_M_X64)
// A bit for each of eight slots, set where it holds a name.
unsigned filled_slots(const std::uint32_t *slots) noexcept
{
	const auto empty = [](const std::uint32_t *from) {
		const __m128i values = _mm_loadu_si128(reinterpret_cast<const __m128i *>(from));
		return static_cast<unsigned>(
			_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(values, _mm_setzero_si128()))));
	};
	return (empty(slots) | (empty(slots + 4) << 4U)) ^ 0xffU;
}
#endif

// The first slot from at on that holds a name, or the number of slots. Long runs of one byte leave long gaps.
template<class Index> std::size_t next_name(std::span<const Index> names, std::size_t at) noexcept
{
#if defined(__x86_64__) || defined(_M_X64)
	if constexpr (sizeof(Index) == 4) {
		for (; at + 8 <= names.size(); at += 8) {
			if (const unsigned filled = filled_slots(&names[at]); filled != 0) {
				return at + static_cast<std::size_t>(std::countr_zero(filled));
			}
		}
	}
#endif
	while (at < names.size() && names[at] == 0) {
		++at;
	}
	return at;
}

// Reads the names from tie.next on into a key that orders as they do: two names, or one of 64 bits. An absent name
// counts as zero.
template<class Index> void read_names(std::span<const Index> names, Tie<Index> &tie) noexcept
{
	const auto name = [&](std::size_t at) -> std::uint64_t {
		return at < names.size() ? Entry<Index>::position(names[at]) : 0;
	};
	std::size_t at = tie.next;
	if constexpr (sizeof(Index) == 4) {
#if defined(__x86_64__) || defined(_M_X64)
		if (at + 8 <= names.size()) {
			const unsigned filled = filled_slots(&names[at]);
			if (const unsigned rest = filled & (filled - 1); rest != 0) {
				const auto second = at + static_cast<std::size_t>(std::countr_zero(rest));
				tie.key = (name(at + static_cast<std::size_t>(std::countr_zero(filled))) << 32U) |
					  name(second);
				tie.next = static_cast<Index>(second + 1);
				return;
			}
		}
#endif
		const std::size_t first = next_name(names, at);
		at = next_name(names, std::min(first + 1, names.size()));
		tie.key = (name(first) << 32U) | name(at);
	} else {
		at = next_name(names, at);
		tie.key = name(at);
	}
	tie.next = static_cast<Index>(std::min(at + 1, names.size()));
}

// Sorts ties, whose keys are set, by their keys and then by up to rounds more keys of the names that follow. Writes
// their positions to sorted, with a mark at the end of each group that is still tied.
template<class Index>
void sort_ties(std::span<const Index> names, std::span<Tie<Index>> ties, std::span<Index> sorted, int rounds)
{
	std::ranges::sort(ties, {}, &Tie<Index>::key);
	for (std::size_t i = 0; i < ties.size();) {
		std::size_t end = i + 1;
		while (end < ties.size() && ties[end].key == ties[i].key) {
			++end;
		}
		const auto group = ties.subspan(i, end - i);
		// A large group that no key splits is a long repeat, which the recursion orders faster.
		constexpr std::size_t kRepeat = 4096;
		if (group.size() > 1 && rounds != 0 && (group.size() < ties.size() || group.size() < kRepeat)) {
			constexpr std::size_t kAhead = 24;
			for (std::size_t k = 0; k < group.size(); ++k) {
				if (k + kAhead < group.size()) {
					prefetch(&names[group[k + kAhead].next - 1]);
				}
				read_names(names, group[k]);
			}
			sort_ties(names, group, sorted.subspan(i, group.size()), rounds - 1);
		} else {
			std::ranges::transform(group, sorted.begin() + static_cast<std::ptrdiff_t>(i),
					       &Tie<Index>::position);
			sorted[end - 1] |= Entry<Index>::kMark;
		}
		i = end;
	}
}

// Splits each group of equal LMS substrings by the names of the substrings that follow its members in the text, which
// is the order the recursion would give them.
template<class Index> void split_groups(std::span<const Index> names, std::span<Index> sorted, Scans<Index> &scans)
{
	using Slot = Entry<Index>;
	constexpr std::size_t kPiece = 4096;
	constexpr int kRounds = 15;
	// A group belongs to the piece it starts in. Find the starts before any lane adds marks.
	const std::size_t pieces = (sorted.size() + kPiece - 1) / kPiece;
	std::vector<std::size_t> starts(pieces + 1, sorted.size());
	scans.run([&](unsigned id) {
		const auto range = partition(pieces, id, scans.size());
		for (std::size_t piece = range.begin; piece < range.end; ++piece) {
			const std::size_t end = std::min(sorted.size(), (piece + 1) * kPiece);
			std::size_t i = piece * kPiece;
			while (i != 0 && i < end && Slot::marked(sorted[i - 1]) == 0) {
				++i;
			}
			starts[piece] = i < end ? i : sorted.size();
		}
	});
	for (std::size_t piece = pieces; piece-- > 0;) {
		starts[piece] = std::min(starts[piece], starts[piece + 1]);
	}
	std::atomic<std::size_t> next{0};
	scans.run([&](unsigned) {
		std::vector<Tie<Index>> ties;
		// An exception must not leave a lane. The recursion orders the groups that stay whole.
		const auto make_room = [&](std::size_t size) noexcept {
			try {
				ties.resize(std::max(ties.size(), size));
				return true;
			} catch (const std::bad_alloc &) {
				return false;
			}
		};
		for (;;) {
			const auto piece = next.fetch_add(1, std::memory_order_relaxed);
			if (piece >= pieces) {
				return;
			}
			const std::size_t end = starts[piece + 1];
			for (std::size_t i = starts[piece]; i < end;) {
				std::size_t size = 1;
				while (Slot::marked(sorted[i + size - 1]) == 0) {
					++size;
				}
				const auto group = sorted.subspan(i, size);
				const bool split = size > 1 && size <= kMaxTies && make_room(size);
				for (std::size_t k = 0; k < size; ++k) {
					if (const std::size_t ahead = i + k + (kLookAhead / 2); ahead < end) {
						// The first few keys usually fit in two cache lines.
						const Index *const line = &names[Slot::position(sorted[ahead]) / 2];
						prefetch(line);
						prefetch(line + (64 / sizeof(Index)));
					}
					if (split) {
						ties[k].position = Slot::position(group[k]);
						ties[k].next = (ties[k].position / 2) + 1;
						read_names(names, ties[k]);
					}
				}
				if (split) {
					sort_ties<Index>(names, std::span(ties).first(size), group, kRounds);
				}
				i += size;
			}
		}
	});
}

// Whether splitting groups by the names that follow is faster than leaving them all to the recursion, which mostly
// runs on one thread. It is less work the more substrings are unique. The marks say how many are.
template<class Index> bool worth_splitting(std::span<const Index> sorted, unsigned lanes) noexcept
{
	if (lanes < 3 || sorted.size() < kParallelSize) {
		return false;
	}
	std::size_t groups = 0;
	std::size_t sampled = 0;
	for (std::size_t i = 0; i < sorted.size(); i += 997) {
		groups += static_cast<std::size_t>(Entry<Index>::marked(sorted[i]));
		++sampled;
	}
	return lanes >= 6 || 5 * groups > sampled;
}

// Orders the LMS suffixes by splitting groups and leaving to the recursion those still tied. A unique name fixes its
// rank, so the recursion keeps it only as a terminator after a repeated name. Returns false, with sorted in groups
// that are still right, if the names left over do not fit beside the sparse names.
template<class Index>
bool reduce_groups(std::span<const std::byte> text, std::span<Index> workspace, std::size_t count,
		   std::span<Index> local, Scans<Index> &scans)
{
	using Slot = Entry<Index>;
	const auto sorted = workspace.first(count);
	const auto names = workspace.subspan(count, text.size() / 2);
	const unsigned lanes = scans.size();
	scans.run([&](unsigned id) {
		const auto part = partition(names.size(), id, lanes);
		std::fill(names.begin() + static_cast<std::ptrdiff_t>(part.begin),
			  names.begin() + static_cast<std::ptrdiff_t>(part.end), Index{0});
	});
	name_ranks<Index>(sorted, names, scans);
	split_groups<Index>(names, sorted, scans);
	name_ranks<Index>(sorted, names, scans);

	const auto visit_kept = [&](unsigned id, const auto &visit) {
		const auto part = partition(names.size(), id, lanes);
		std::size_t before = part.begin;
		while (before != 0 && names[before - 1] == 0) {
			--before;
		}
		bool unique = before == 0 || Slot::marked(names[before - 1]) != 0;
		for (std::size_t i = part.begin; i < part.end; ++i) {
			if (const Index name = names[i]; name != 0) {
				const bool follows_unique = std::exchange(unique, Slot::marked(name) != 0);
				if (!unique || !follows_unique) {
					visit(i, static_cast<std::size_t>(Slot::position(name)));
				}
			}
		}
	};
	// A bit per name that is kept, and how many kept names come before each word of them.
	constexpr std::size_t kBits = 64;
	std::vector<std::uint64_t> used((count / kBits) + 1);
	std::vector<Index> below(used.size() + 1);
	std::array<std::size_t, kMaxWorkers + 1> kept{};
	scans.run([&](unsigned id) {
		std::size_t total = 0;
		visit_kept(id, [&](std::size_t, std::size_t name) {
			++total;
			std::atomic_ref<std::uint64_t> word(used[name / kBits]);
			const std::uint64_t bit = std::uint64_t{1} << (name % kBits);
			if ((word.load(std::memory_order_relaxed) & bit) == 0) {
				word.fetch_or(bit, std::memory_order_relaxed);
			}
		});
		kept[id + 1] = total;
	});
	std::partial_sum(kept.begin(), kept.end(), kept.begin());
	const std::size_t remaining = kept[lanes];
	if (2 * remaining > workspace.size() - count - names.size()) {
		return false;
	}
	if (remaining != 0) {
		for (std::size_t word = 0; word < used.size(); ++word) {
			below[word + 1] = below[word] + static_cast<Index>(std::popcount(used[word]));
		}
		const auto dense = workspace.last(remaining);
		const auto positions = workspace.subspan(workspace.size() - (2 * remaining), remaining);
		scans.run([&](unsigned id) {
			std::size_t written = kept[id];
			visit_kept(id, [&](std::size_t i, std::size_t name) {
				// Only one member of a pair can be LMS. An odd LMS is preceded by a strict descent.
				const std::size_t pos = 2 * i;
				positions[written] =
					static_cast<Index>(pos + static_cast<std::size_t>(text[pos] > text[pos + 1]));
				const std::uint64_t lower = (std::uint64_t{1} << (name % kBits)) - 1;
				dense[written] = below[name / kBits] +
						 static_cast<Index>(std::popcount(used[name / kBits] & lower));
				++written;
			});
		});
		const auto child = workspace.subspan(count, workspace.size() - count - (2 * remaining));
		sort_reduced<Index>(dense, child, below.back(), local);
		// The recursion gives the kept suffixes in order. Those of a kept name fill the slots of its group.
		std::array<std::size_t, kMaxWorkers + 1> ranks{};
		scans.run([&](unsigned id) {
			const auto words = partition(used.size(), id, lanes);
			const auto visit_groups = [&](const auto &visit) {
				for (std::size_t word = words.begin; word < words.end; ++word) {
					for (std::uint64_t bits = used[word]; bits != 0; bits &= bits - 1) {
						const auto name = (word * kBits) +
								  static_cast<std::size_t>(std::countr_zero(bits));
						std::size_t size = 1;
						while (Slot::marked(sorted[name + size - 2]) == 0) {
							++size;
						}
						visit(sorted.subspan(name - 1, size));
					}
				}
			};
			std::size_t total = 0;
			visit_groups([&](std::span<Index> group) { total += group.size(); });
			ranks[id + 1] = total;
			scans.barrier();
			auto rank = std::accumulate(ranks.begin(), ranks.begin() + id + 1, std::size_t{0});
			visit_groups([&](std::span<Index> group) {
				for (Index &position : group) {
					if (rank + (kLookAhead / 4) < remaining) {
						prefetch(&positions[child[rank + (kLookAhead / 4)]]);
					}
					position = positions[child[rank++]];
				}
			});
		});
	}
	scans.run([&](unsigned id) {
		const auto part = partition(count, id, lanes);
		for (std::size_t i = part.begin; i < part.end; ++i) {
			sorted[i] = Slot::position(sorted[i]);
		}
	});
	return true;
}

template<class Index> void build(std::span<const std::byte> text, std::span<Index> order, Team *team)
{
	if (text.size() < 2) {
		if (!text.empty()) {
			order.front() = 0;
		}
		return;
	}
	Scans<Index> scans(team);
	std::array<Index, 6 * kAlphabet> space{};
	const auto buckets = classify_bytes<Index>(text, std::span(space).first(4 * kAlphabet), order, scans);
	if (buckets.count > 1) {
		order_substrings<Index>(text, order, space, kAlphabet, buckets.first, &scans);
		std::array<Index, 2000> local{};
		if (!worth_splitting<Index>(order.first(buckets.count), scans.size()) ||
		    !reduce_groups<Index>(text, order, buckets.count, local, scans)) {
			reduce<Index>(text, order, buckets.count, local, &scans);
		}
	} else if (buckets.count == 1) {
		order[0] = static_cast<Index>(buckets.first);
	}

	// Scatter whole runs from right to left. No run moves left of its source.
	std::size_t remaining = buckets.count;
	std::size_t end = order.size();
	for (std::size_t c = kAlphabet; c-- > 0;) {
		const std::size_t length = buckets.seeds[c];
		if (length != 0) {
			std::ranges::fill(order.subspan(buckets.tails[c], end - buckets.tails[c]), Index{0});
			end = buckets.tails[c] - length;
			remaining -= length;
			std::memmove(&order[end], &order[remaining], length * sizeof(Index));
		}
	}
	std::ranges::fill(order.first(end), Index{0});
	auto heads = buckets.heads;
	auto tails = buckets.tails;
	induce_large<Index>(text, order, heads, &scans);
	if (scans.size() > 1) {
		scans.run([&](unsigned id) {
			for (std::size_t c = id; c < kAlphabet; c += scans.size()) {
				std::ranges::fill(order.subspan(heads[c], tails[c] - heads[c]), Index{0});
			}
		});
	}
	induce_small<Index>(text, order, tails, &scans);
}

} // namespace

template<class Index> void build_suffix_array(std::span<const std::byte> text, std::span<Index> sa)
{
	build(text, sa, nullptr);
}

template<class Index>
void build_suffix_array(std::span<const std::byte> text, std::span<Index> sa, Workers &workers, unsigned max_threads)
{
	const unsigned limit = max_threads == 0 ? kMaxWorkers : std::min(max_threads, kMaxWorkers);
	if (text.size() < kParallelSize || limit < 2 || workers.count() < 2) {
		build(text, sa, nullptr);
		return;
	}
	Team::with(workers, limit, [&](Team &team) { build(text, sa, &team); });
}

template void build_suffix_array<std::uint32_t>(std::span<const std::byte>, std::span<std::uint32_t>);
template void build_suffix_array<std::uint64_t>(std::span<const std::byte>, std::span<std::uint64_t>);
template void build_suffix_array<std::uint32_t>(std::span<const std::byte>, std::span<std::uint32_t>, Workers &,
						unsigned);
template void build_suffix_array<std::uint64_t>(std::span<const std::byte>, std::span<std::uint64_t>, Workers &,
						unsigned);

} // namespace weld::detail
