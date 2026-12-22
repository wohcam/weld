#include <zstd.h>

#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "core/progress.hpp"
#include "core/types.hpp"
#include "engine/memory_io.hpp"
#include "exe/elements.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "format/encoder.hpp"
#include "format/format.hpp"
#include "match/blocks.hpp"
#include "match/grams.hpp"
#include "match/matcher.hpp"
#include "match/suffix_array.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// The search runs on blocks of this many new bytes, so its copies do not depend on the thread count.
constexpr std::size_t kSearchBlock = std::size_t{256} << 10;

// The fast search tests new for noise in stretches of this many bytes.
constexpr std::size_t kNoiseBlock = std::size_t{16} << 10;

// Below this much old text the suffix array's threads cost more than they save.
constexpr std::size_t kParallelIndex = std::size_t{1} << 20;

// At most one old hash group and one new scan chunk fit in this input. Defer the pool until block matching
// shows enough unmatched bytes to benefit from it. Tiny unmatched views also build their prefix table serially.
constexpr std::size_t kDeferWorkers = std::size_t{1} << 20;
constexpr std::size_t kSerialUnmatched = std::size_t{64} << 10;

// Each search thread holds two byte-pair tables of 768 KiB and the covers of its block.
constexpr std::uint64_t kSearchThreadMemory = std::uint64_t{2} << 20;
// A suffix search on one thread at least: its thread and the prefix ranges of 64-bit suffixes.
constexpr std::uint64_t kSearchMemory = kSearchThreadMemory + (std::uint64_t{65537} * 8);

Error cancelled() noexcept
{
	return make_error(ErrorCode::kCancelled, 0, "cancelled");
}

// vec = {} resolves to operator=(initializer_list) and retains capacity; swap releases the allocation immediately.
template<class T> void release(std::vector<T> &values) noexcept
{
	std::vector<T>{}.swap(values);
}

// As many threads as there are, or as fit the budget besides held bytes, down to one.
unsigned threads_within(std::uint64_t budget, std::uint64_t held, std::uint64_t per_thread, unsigned threads) noexcept
{
	if (budget == 0) {
		return threads;
	}
	const std::uint64_t fit = budget > held ? (budget - held) / per_thread : 0;
	return static_cast<unsigned>(std::clamp<std::uint64_t>(fit, 1, threads));
}

std::vector<Copy> collect(std::span<std::vector<Copy>> found)
{
	if (found.size() == 1) {
		return std::move(found.front());
	}
	std::size_t count = 0;
	for (const auto &part : found) {
		count += part.size();
	}
	std::vector<Copy> copies;
	copies.reserve(count);
	for (const std::vector<Copy> &part : found) {
		copies.insert(copies.end(), part.begin(), part.end());
	}
	return copies;
}

template<class Index>
std::vector<Copy> search_copies(const Packed &packed, std::uint64_t held, Workers &workers, const DiffOptions &options,
				LiteralPricing pricing, bool bounded)
{
	// The initial classification writes every seed. Both scatters clear the intervening slots.
	auto storage = std::make_unique_for_overwrite<Index[]>(packed.old_view.size());
	const std::span<Index> sa(storage.get(), packed.old_view.size());
	{
		if (packed.old_view.size() >= kParallelIndex) {
			// Pending writes, counts, group boundaries, ties, and the aligned lane's bookkeeping.
			constexpr std::uint64_t kSaThreadMemory =
				(((2 * kSuffixBatch) + (6 * std::uint64_t{256})) * sizeof(Index)) +
				(kMaxTies * (8 + (2 * sizeof(Index)))) + 128;
			const unsigned sa_threads = threads_within(options.memory_budget,
								   held + (sa.size() * sizeof(Index)), kSaThreadMemory,
								   workers.count());
			build_suffix_array<Index>(packed.old_view, sa, workers, sa_threads);
		} else {
			build_suffix_array<Index>(packed.old_view, sa);
		}
	}
	std::vector<Index> ranges;
	{
		ranges = prefix_ranges<Index>(packed.old_view, sa, workers);
	}
	const std::size_t blocks = (packed.new_view.size() + kSearchBlock - 1) / kSearchBlock;
	const auto block_at = [&](std::size_t block) {
		const std::size_t begin = block * kSearchBlock;
		return packed.new_view.subspan(begin, std::min(kSearchBlock, packed.new_view.size() - begin));
	};
	const auto noisy = [](std::span<const std::byte> part) {
		for (std::size_t at = 0; at < part.size(); at += kNoiseBlock) {
			if (starts_random(part.subspan(at))) {
				return true;
			}
		}
		return false;
	};
	std::optional<Grams> grams;
	// Knowing old's strings takes about as long as searching a few noisy blocks for them.
	constexpr std::size_t kSpread = 16;
	std::size_t noise = 0;
	for (std::size_t block = 0; block < blocks; block += kSpread) {
		noise += static_cast<std::size_t>(noisy(block_at(block)));
	}
	held += (sa.size() + ranges.size()) * sizeof(Index);
	const std::uint64_t filter = Grams::memory(packed.old_view.size());
	if (noise * kSpread * 8 > blocks &&
	    (!bounded || options.memory_budget == 0 || held + filter <= options.memory_budget)) {
		grams.emplace(packed.old_view.size());
		grams->add(packed.old_view, workers);
		held += filter;
	}
	std::vector<std::vector<Copy>> found(blocks);
	{
		std::atomic<std::size_t> next{0};
		// Each index builds its own scratch tables, so more indices than blocks would build tables no block uses.
		workers.run(std::min<std::size_t>(blocks, threads_within(options.memory_budget, held,
									 kSearchThreadMemory, workers.count())),
			    [&](std::size_t) {
				    MatchScratch scratch(std::min(kSearchBlock, packed.new_view.size()));
				    for (std::size_t block = next++; block < blocks && !options.stop.stop_requested();
					 block = next++) {
					    const auto part = block_at(block);
					    found[block] = match<Index>(packed.old_view, sa, ranges, part, &scratch,
									pricing,
									grams && noisy(part) ? &*grams : nullptr);
					    for (Copy &copy : found[block]) {
						    copy.new_pos += block * kSearchBlock;
					    }
				    }
			    });
	}
	return collect(found);
}

std::vector<Copy> find_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			      Workers &workers, const DiffOptions &options, unsigned restore_workers,
			      std::uint64_t base_held, LiteralPricing pricing, bool bounded = false,
			      Release release = nullptr)
{
	report(options.progress, Phase::kSearch, 0, new_data.size());
	std::vector<Copy> blocks;
	{
		blocks = match_blocks(old_data, new_data, workers, release);
	}
	if (options.stop.stop_requested()) {
		return {};
	}
	Packed packed;
	{
		std::uint64_t most = std::numeric_limits<std::uint64_t>::max();
		if (bounded && options.memory_budget != 0) {
			const std::uint64_t held = base_held + (blocks.capacity() * sizeof(Copy)) + kSearchMemory;
			most = options.memory_budget > held ? options.memory_budget - held : 0;
		}
		packed = pack(old_data, new_data, blocks, workers, most);
	}
	const std::uint64_t held = base_held + (packed.old_bytes ? packed.old_view.size() : 0) +
				   (packed.new_bytes ? packed.new_view.size() : 0);
	std::vector<Copy> copies;
	if (!packed.old_view.empty() && !packed.new_view.empty()) {
		if (restore_workers > 1 &&
		    std::max(packed.old_view.size(), packed.new_view.size()) > kSerialUnmatched) {
			workers.grow(restore_workers);
		}
		copies = std::cmp_less_equal(packed.old_view.size(), std::numeric_limits<std::int32_t>::max())
				 ? search_copies<std::uint32_t>(packed, held, workers, options, pricing, bounded)
				 : search_copies<std::uint64_t>(packed, held, workers, options, pricing, bounded);
	}
	{
		std::vector<Copy> found = unpack(std::move(copies), packed, blocks, old_data, new_data);
		report(options.progress, Phase::kSearch, new_data.size(), new_data.size());
		return found;
	}
}

struct Compare {
	std::span<const std::byte> expected;
	Release release = nullptr;

	bool operator()(std::span<const std::byte> data) noexcept
	{
		if (data.size() > expected.size() || !std::ranges::equal(data, expected.first(data.size()))) {
			return false;
		}
		if (release != nullptr) {
			release(expected.first(data.size()));
		}
		expected = expected.subspan(data.size());
		return true;
	}
};

// old as the chunks of an executable-aware patch read it, and what the patch states about it.
struct Predicted {
	std::unique_ptr<std::byte[]> old_prime;
	std::size_t old_prime_size = 0;
	std::vector<std::byte> map_bytes;
	ExeGroup group;

	std::span<const std::byte> old_prime_span() const noexcept { return {old_prime.get(), old_prime_size}; }
	void release_old_prime() noexcept
	{
		old_prime.reset();
		old_prime_size = 0;
	}
};

std::expected<void, Error> validate_options(const DiffOptions &options) noexcept
{
	if (options.profile != Profile::kFast && options.profile != Profile::kBalanced &&
	    options.profile != Profile::kMax) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, 0, "the profile is one weld does not know"));
	}
	if (options.level < 1 || options.level > ZSTD_maxCLevel()) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, "the compression level is out of range"));
	}
	if (std::cmp_less(options.window_log, kMinWindowLog) || std::cmp_greater(options.window_log, kMaxWindowLog)) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the window log is out of range"));
	}
	if (options.codec == Codec::kDefault || std::to_underlying(options.codec) > std::to_underlying(Codec::kRaw)) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, 0, "the codec is one weld does not know"));
	}
	if (options.threads < 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
	}
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	return {};
}

// The options with what 0 leaves to the library chosen: the profile's level and codec, and the window.
DiffOptions resolved(const DiffOptions &options)
{
	constexpr int kFastLevel = 3;
	constexpr int kLevel = 19;
	constexpr int kMaxLevel = 22;
	constexpr int kWindowLog = 23;
	DiffOptions out = options;
	if (out.window_log == 0) {
		out.window_log = kWindowLog;
	}
	if (out.codec == Codec::kDefault) {
		out.codec = options.profile == Profile::kMax ? Codec::kLzma2 : Codec::kZstd;
	}
	if (out.level == 0) {
		switch (options.profile) {
		case Profile::kFast:
			out.level = kFastLevel;
			break;
		case Profile::kMax:
			out.level = kMaxLevel;
			break;
		case Profile::kBalanced:
			out.level = kLevel;
			break;
		}
	}
	return out;
}

// A stretch of new whose bytes look random and that the index finds nowhere in old at a few places is left to the
// literals unsearched: noise costs the search a probe every few bytes and yields nothing.
template<class Index>
bool is_noise(std::span<const std::byte> old_data, const HashIndex<Index> &index,
	      std::span<const std::byte> part) noexcept
{
	constexpr std::size_t kSample = 1024;
	constexpr std::size_t kSpots = 4;
	constexpr std::size_t kProbes = 16;
	constexpr std::size_t kKey = HashIndex<Index>::kKey;
	if (part.size() < kSample || !looks_random(part.first(kSample))) {
		return false;
	}
	for (std::size_t spot = 0; spot < kSpots; ++spot) {
		const std::size_t begin = spot * (part.size() / kSpots);
		for (std::size_t at = begin; at < begin + kProbes && at + kKey <= part.size(); ++at) {
			const Index found = index.find(&part[at]);
			if (found != HashIndex<Index>::kNone && std::memcmp(&old_data[found], &part[at], kKey) == 0) {
				return false;
			}
		}
	}
	return true;
}

template<class Index>
std::vector<Copy> search_hashed(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
				Workers &workers, const DiffOptions &options)
{
	report(options.progress, Phase::kSearch, 0, new_data.size());
	std::optional<HashIndex<Index>> index;
	{
		index.emplace(old_data, workers);
	}
	const std::size_t blocks = (new_data.size() + kSearchBlock - 1) / kSearchBlock;
	std::vector<std::vector<Copy>> found(blocks);
	{
		std::atomic<std::size_t> next{0};
		workers.run(std::min<std::size_t>(blocks, workers.count()), [&](std::size_t) {
			for (std::size_t block = next++; block < blocks && !options.stop.stop_requested();
			     block = next++) {
				const std::size_t end = std::min(new_data.size(), (block + 1) * kSearchBlock);
				const auto noise = [&](std::size_t at) {
					return is_noise(old_data, *index,
							new_data.subspan(at, std::min(kNoiseBlock, end - at)));
				};
				for (std::size_t at = block * kSearchBlock; at < end;) {
					std::size_t stop = at;
					while (stop < end && !noise(stop)) {
						stop = std::min(end, stop + kNoiseBlock);
					}
					if (stop > at) {
						std::vector<Copy> part =
							match<Index>(old_data, *index, new_data.subspan(at, stop - at));
						for (Copy &copy : part) {
							copy.new_pos += at;
						}
						if (found[block].empty()) {
							found[block] = std::move(part);
						} else {
							found[block].insert(found[block].end(), part.begin(),
									    part.end());
						}
					}
					at = std::min(end, stop + kNoiseBlock);
				}
			}
		});
	}
	std::vector<Copy> copies = collect(found);
	link_collinear(copies, old_data, new_data);
	report(options.progress, Phase::kSearch, new_data.size(), new_data.size());
	return copies;
}

std::expected<void, Error> check_patch(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
				       std::span<const std::byte> patch, const DiffOptions &options,
				       const DiffLayout &layout, unsigned requested_workers) noexcept
{
	report(options.progress, Phase::kEncode, new_data.size(), new_data.size());
	std::expected<void, Error> applied;
	{
		SpanSource source{patch};
		Compare compare{.expected = new_data, .release = layout.release};
		ApplyOptions check;
		check.memory_limit = std::numeric_limits<std::uint64_t>::max();
		check.verify_old = false;
		check.stop = options.stop;
		if (options.progress) {
			check.progress = [&options](const Progress &progress) {
				report(options.progress, Phase::kCheck, progress.done, progress.total);
			};
		}
		ApplyThreads threads = apply_threads(patch.size(), thread_count(options.threads));
		threads.finder = std::min(threads.finder, requested_workers);
		threads.hash_new = false;
		SpanOld old_file{old_data};
		applied = layout.check_buffers
				  ? apply_buffered(old_reader(old_file), patch_reader(source), writer(compare), check,
						   threads, *layout.check_buffers)
				  : apply_in_memory(old_data, patch_reader(source), writer(compare), check, threads);
		if (applied && !compare.expected.empty()) {
			applied = std::unexpected(
				make_error(ErrorCode::kNewMismatch, 0, "the patch rebuilds too little"));
		}
	}
	if (!applied) {
		if (applied.error().code == ErrorCode::kCancelled) {
			return std::unexpected(std::move(applied.error()));
		}
		return std::unexpected(
			make_error(ErrorCode::kNewMismatch, 0, "the patch does not rebuild the new file"));
	}
	return {};
}

// An executable of old and the one of new it is coded against, each parsed as a file of its own bytes.
struct Pairing {
	std::uint64_t old_offset = 0;
	std::uint64_t old_length = 0;
	std::uint64_t new_offset = 0;
	std::uint64_t new_length = 0;
	Image old_image;
	Image new_image;
	// The table units of old's headers, which the applier counts before those of its fields.
	std::uint64_t parse_units = 0;
	std::vector<Reference> refs;
};

// Predicts each pairing's old bytes with its map. Listed patches name each pairing's old bytes as an element; the
// others read old as one executable, the only pairing's.
std::expected<Predicted, Error> build_predicted(std::span<const Pairing> pairs,
						std::span<const std::vector<Block>> maps,
						std::span<const std::byte> old_data, bool listed, Workers &workers,
						const ReferenceState *state = nullptr)
{
	std::vector<OverlayField> overlay;
	std::vector<std::byte> map_bytes;
	std::vector<ExeElement> elements;
	{
		for (std::size_t e = 0; e < pairs.size(); ++e) {
			const Pairing &pair = pairs[e];
			const std::span<const std::byte> bytes = old_data.subspan(
				static_cast<std::size_t>(pair.old_offset), static_cast<std::size_t>(pair.old_length));
			ExeFile old_file(bytes);
			TableBudget budget;
			std::vector<OverlayField> part;
			if (state != nullptr && state->complete) {
				if (!predict(pair.old_image, old_file, maps[e], pair.refs, *state, budget, part,
					     workers)) {
					return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
				}
			} else {
				std::vector<std::byte> taken(static_cast<std::size_t>(taken_bytes(bytes.size())));
				if (!predict(pair.old_image, old_file, maps[e], taken, budget,
					     std::numeric_limits<std::uint64_t>::max(), part, &workers)) {
					return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
				}
			}
			const std::size_t map_start = map_bytes.size();
			encode_map(maps[e], map_bytes);
			elements.push_back({.offset = pair.old_offset,
					    .length = pair.old_length,
					    .format = static_cast<std::uint64_t>(pair.old_image.format),
					    .map_size = map_bytes.size() - map_start,
					    .map_blocks = maps[e].size(),
					    .overlay_fields = part.size(),
					    .table_entries = budget.used() + pair.parse_units});
			if (overlay.empty() && pair.old_offset == 0) {
				overlay = std::move(part);
			} else {
				for (OverlayField &field : part) {
					field.place += pair.old_offset << 1U;
				}
				overlay.insert(overlay.end(), part.begin(), part.end());
			}
		}
	}
	std::unique_ptr<std::byte[]> old_prime;
	{
		if (!old_data.empty()) {
			old_prime = std::make_unique_for_overwrite<std::byte[]>(old_data.size());
			if (old_data.size() >= (std::size_t{4} << 20) && workers.count() > 1) {
				const std::size_t pieces = std::min<std::size_t>(
					workers.count(), old_data.size() / (std::size_t{1} << 20));
				workers.run(pieces, [&](std::size_t p) {
					const std::size_t begin = p * old_data.size() / pieces;
					const std::size_t end = (p + 1) * old_data.size() / pieces;
					std::memcpy(old_prime.get() + begin, old_data.data() + begin, end - begin);
					std::size_t hint = 0;
					apply_overlay(overlay, begin, {old_prime.get() + begin, end - begin}, hint);
				});
			} else {
				std::memcpy(old_prime.get(), old_data.data(), old_data.size());
				apply_overlay(overlay, 0, {old_prime.get(), old_data.size()});
			}
		}
	}
	ExeGroup group;
	group.format = elements.front().format;
	for (const ExeElement &element : elements) {
		group.map_blocks += element.map_blocks;
		group.overlay_fields += element.overlay_fields;
		group.table_entries += element.table_entries;
	}
	if (listed) {
		group.listed = std::make_shared<const std::vector<ExeElement>>(std::move(elements));
	}
	return Predicted{.old_prime = std::move(old_prime),
			 .old_prime_size = old_data.size(),
			 .map_bytes = std::move(map_bytes),
			 .group = std::move(group)};
}

// The copies of a pairing's new bytes from its old bytes, counted from the start of each.
std::vector<Copy> pair_copies(std::span<const Copy> copies, const Pairing &pair)
{
	const std::uint64_t new_end = pair.new_offset + pair.new_length;
	const std::uint64_t old_end = pair.old_offset + pair.old_length;
	std::vector<Copy> out;
	const auto first = std::ranges::partition_point(copies, [&](const Copy &c) {
		return c.new_pos + c.length <= pair.new_offset;
	});
	for (auto it = first; it != copies.end() && it->new_pos < new_end; ++it) {
		std::uint64_t lo = std::max(it->new_pos, pair.new_offset);
		std::uint64_t hi = std::min(it->new_pos + it->length, new_end);
		std::uint64_t old_lo = it->old_pos + (lo - it->new_pos);
		if (old_lo < pair.old_offset) {
			const std::uint64_t skip = std::min(pair.old_offset - old_lo, hi - lo);
			lo += skip;
			old_lo += skip;
		}
		if (old_lo >= old_end) {
			continue;
		}
		hi = std::min(hi, lo + (old_end - old_lo));
		if (hi > lo) {
			out.push_back({.new_pos = lo - pair.new_offset,
				       .old_pos = old_lo - pair.old_offset,
				       .length = hi - lo});
		}
	}
	return out;
}

// Pairs each executable inside new with the one inside old of its format that its copies take the most bytes from,
// and each executable of old with at most one of new, the one that takes the most from it.
std::vector<Pairing> pair_elements(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
				   std::span<const Element> olds, std::span<const Element> news,
				   std::span<const Copy> copies)
{
	const auto holding = [](std::span<const Element> elements, std::uint64_t pos) -> std::optional<std::size_t> {
		const auto it = std::ranges::upper_bound(elements, pos, {}, &Element::offset);
		if (it == elements.begin() || pos >= std::prev(it)->offset + std::prev(it)->length) {
			return std::nullopt;
		}
		return static_cast<std::size_t>(std::prev(it) - elements.begin());
	};
	struct Share {
		std::size_t new_index;
		std::size_t old_index;
		std::uint64_t bytes;
	};
	std::vector<Share> shares;
	for (const Copy &c : copies) {
		const std::optional<std::size_t> n = holding(news, c.new_pos);
		const std::optional<std::size_t> o = n ? holding(olds, c.old_pos) : std::nullopt;
		if (!o || news[*n].format != olds[*o].format) {
			continue;
		}
		const std::uint64_t bytes = std::min({c.length, news[*n].offset + news[*n].length - c.new_pos,
						      olds[*o].offset + olds[*o].length - c.old_pos});
		if (!shares.empty() && shares.back().new_index == *n && shares.back().old_index == *o) {
			shares.back().bytes += bytes;
		} else {
			shares.push_back({.new_index = *n, .old_index = *o, .bytes = bytes});
		}
	}
	std::ranges::sort(shares, {}, [](const Share &s) { return std::pair(s.new_index, s.old_index); });
	std::vector<Share> merged;
	for (const Share &s : shares) {
		if (!merged.empty() && merged.back().new_index == s.new_index &&
		    merged.back().old_index == s.old_index) {
			merged.back().bytes += s.bytes;
		} else {
			merged.push_back(s);
		}
	}
	std::vector<std::optional<Share>> best_of_new(news.size());
	for (const Share &s : merged) {
		std::optional<Share> &best = best_of_new[s.new_index];
		if (!best || s.bytes > best->bytes) {
			best = s;
		}
	}
	std::vector<std::optional<Share>> best_of_old(olds.size());
	for (const std::optional<Share> &s : best_of_new) {
		if (!s) {
			continue;
		}
		std::optional<Share> &best = best_of_old[s->old_index];
		if (!best || s->bytes > best->bytes) {
			best = s;
		}
	}
	std::vector<Pairing> pairs;
	for (const std::optional<Share> &s : best_of_old) {
		if (!s) {
			continue;
		}
		const Element &o = olds[s->old_index];
		const Element &n = news[s->new_index];
		ExeFile old_file(
			old_data.subspan(static_cast<std::size_t>(o.offset), static_cast<std::size_t>(o.length)));
		TableBudget budget;
		std::expected<Image, ImageError> old_image = parse_image(old_file, budget);
		std::expected<Image, ImageError> new_image = parse_image(
			new_data.subspan(static_cast<std::size_t>(n.offset), static_cast<std::size_t>(n.length)));
		if (!old_image || !new_image || old_image->format != new_image->format) {
			continue;
		}
		pairs.push_back({.old_offset = o.offset,
				 .old_length = o.length,
				 .new_offset = n.offset,
				 .new_length = n.length,
				 .old_image = std::move(*old_image),
				 .new_image = std::move(*new_image),
				 .parse_units = budget.used(),
				 .refs = {}});
	}
	return pairs;
}

// Stretches of a file laid end to end, for a search that sees nothing else of it.
class Stretches {
public:
	explicit Stretches(std::span<const std::byte> file) : file_(file) {}

	// Stretches come in order and do not overlap.
	void add(std::uint64_t begin, std::uint64_t end)
	{
		starts_.push_back(bytes_.size());
		begins_.push_back(begin);
		const auto part = file_.subspan(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin));
		bytes_.insert(bytes_.end(), part.begin(), part.end());
	}
	std::span<const std::byte> bytes() const noexcept { return bytes_; }
	// Where a byte lies in the file, and how many of the bytes from it on lie in the same stretch.
	std::pair<std::uint64_t, std::uint64_t> place(std::uint64_t at) const noexcept
	{
		const auto i = static_cast<std::size_t>(std::ranges::upper_bound(starts_, at) - starts_.begin()) - 1;
		const std::uint64_t end = i + 1 < starts_.size() ? starts_[i + 1] : bytes_.size();
		return {begins_[i] + (at - starts_[i]), end - at};
	}

private:
	std::span<const std::byte> file_;
	std::vector<std::byte> bytes_;
	std::vector<std::uint64_t> starts_;
	std::vector<std::uint64_t> begins_;
};

// Adds copies between stretches as copies between the files the stretches are of.
void place_copies(std::span<const Copy> copies, const Stretches &olds, const Stretches &news, std::vector<Copy> &out)
{
	for (Copy copy : copies) {
		while (copy.length != 0) {
			const auto [new_pos, new_left] = news.place(copy.new_pos);
			const auto [old_pos, old_left] = olds.place(copy.old_pos);
			const std::uint64_t length = std::min({copy.length, new_left, old_left});
			out.push_back({.new_pos = new_pos, .old_pos = old_pos, .length = length});
			copy.new_pos += length;
			copy.old_pos += length;
			copy.length -= length;
		}
	}
}

std::uint64_t total_length(std::span<const Element> elements) noexcept
{
	return std::accumulate(elements.begin(), elements.end(), std::uint64_t{0},
			       [](std::uint64_t sum, const Element &e) { return sum + e.length; });
}

// The copies between two files, or between the executables inside them when there are any, found as the fast profile
// finds them.
std::vector<Copy> scout_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       std::span<const Element> olds, std::span<const Element> news, Workers &workers,
			       const DiffOptions &options)
{
	DiffOptions quiet = options;
	quiet.progress = {};
	const auto search = [&](std::span<const std::byte> from, std::span<const std::byte> to) {
		return from.size() < std::numeric_limits<std::uint32_t>::max()
			       ? search_hashed<std::uint32_t>(from, to, workers, quiet)
			       : search_hashed<std::uint64_t>(from, to, workers, quiet);
	};
	if (news.empty()) {
		return search(old_data, new_data);
	}
	Stretches in_old(old_data);
	Stretches in_new(new_data);
	for (const Element &e : olds) {
		in_old.add(e.offset, e.offset + e.length);
	}
	for (const Element &e : news) {
		in_new.add(e.offset, e.offset + e.length);
	}
	std::vector<Copy> out;
	place_copies(search(in_old.bytes(), in_new.bytes()), in_old, in_new, out);
	return out;
}

// Sorts ranges and joins those that touch.
void join(std::vector<std::pair<std::uint64_t, std::uint64_t>> &ranges)
{
	std::ranges::sort(ranges);
	std::size_t kept = 0;
	for (const auto range : ranges) {
		if (kept != 0 && range.first <= ranges[kept - 1].second) {
			ranges[kept - 1].second = std::max(ranges[kept - 1].second, range.second);
		} else {
			ranges[kept++] = range;
		}
	}
	ranges.resize(kept);
}

// The copies again with old as predicted, which differs from old only inside the pairs' executables. The search covers
// just those of new and whatever else reads old's, in old's and wherever else the copies already read for them. The
// rest of new keeps its copies.
std::vector<Copy> search_pairs(std::span<const Pairing> pairs, std::span<const std::byte> old_prime,
			       std::span<const std::byte> new_data, std::span<const Copy> copies, Workers &workers,
			       const DiffOptions &options, std::uint64_t held, bool bounded)
{
	const auto around = [](std::uint64_t begin, std::uint64_t end, std::uint64_t size) {
		// Copies end where bytes differ, and a longer one may go on past that.
		constexpr std::uint64_t kAround = 1024;
		return std::pair(begin - std::min(kAround, begin), std::min(size, end + kAround));
	};
	std::vector<std::pair<std::uint64_t, std::uint64_t>> new_ranges;
	std::vector<std::pair<std::uint64_t, std::uint64_t>> old_ranges;
	for (const Pairing &pair : pairs) {
		new_ranges.emplace_back(pair.new_offset, pair.new_offset + pair.new_length);
		old_ranges.emplace_back(pair.old_offset, pair.old_offset + pair.old_length);
	}
	join(old_ranges);
	for (const Copy &copy : copies) {
		const auto range = std::ranges::upper_bound(old_ranges, copy.old_pos, {},
							    &std::pair<std::uint64_t, std::uint64_t>::second);
		if (range != old_ranges.end() && range->first < copy.old_pos + copy.length) {
			new_ranges.push_back(around(copy.new_pos, copy.new_pos + copy.length, new_data.size()));
		}
	}
	join(new_ranges);
	std::vector<Copy> out;
	auto range = new_ranges.begin();
	for (const Copy &copy : copies) {
		const std::uint64_t end = copy.new_pos + copy.length;
		while (range != new_ranges.end() && range->second <= copy.new_pos) {
			++range;
		}
		std::uint64_t at = copy.new_pos;
		const auto old_at = [&](std::uint64_t pos) {
			return copy.old_pos + (pos - copy.new_pos);
		};
		for (auto next = range; at < end; ++next) {
			const std::uint64_t begin = next == new_ranges.end() ? end : std::clamp(next->first, at, end);
			if (begin > at) {
				out.push_back({.new_pos = at, .old_pos = old_at(at), .length = begin - at});
			}
			at = next == new_ranges.end() ? end : std::clamp(next->second, begin, end);
			if (at > begin) {
				old_ranges.push_back(around(old_at(begin), old_at(at), old_prime.size()));
			}
		}
	}
	join(old_ranges);
	Stretches olds(old_prime);
	Stretches news(new_data);
	for (const auto &[begin, end] : old_ranges) {
		olds.add(begin, end);
	}
	for (const auto &[begin, end] : new_ranges) {
		news.add(begin, end);
	}
	place_copies(find_copies(olds.bytes(), news.bytes(), workers, options, 1U, held, LiteralPricing::kIndex,
				 bounded),
		     olds, news, out);
	std::ranges::sort(out, {}, &Copy::new_pos);
	link_collinear(out, old_prime, new_data);
	return out;
}

std::expected<std::vector<std::byte>, Error> executable_patch(std::span<const std::byte> old_data,
							      std::span<const std::byte> new_data,
							      std::span<const Block> map, const DiffOptions &options,
							      const DiffLayout &layout)
{
	if (std::expected<void, Error> valid = validate_options(options); !valid) {
		return std::unexpected(std::move(valid.error()));
	}
	ExeFile old_file(old_data);
	TableBudget parse_budget;
	std::expected<Image, ImageError> image = std::unexpected(ImageError::kUnknownFormat);
	{
		image = parse_image(old_file, parse_budget);
	}
	if (!image) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the old file is not an executable"));
	}
	const unsigned requested_workers = thread_count(options.threads);
	const std::uint64_t chunk_size = layout.chunk_size != 0 ? layout.chunk_size : chunk_size_for(new_data.size());
	Workers workers(requested_workers);
	const std::array<Pairing, 1> pairs{Pairing{.old_offset = 0,
						   .old_length = old_data.size(),
						   .new_offset = 0,
						   .new_length = new_data.size(),
						   .old_image = std::move(*image),
						   .new_image = {},
						   .parse_units = parse_budget.used(),
						   .refs = {}}};
	const std::array<std::vector<Block>, 1> maps{std::vector<Block>(map.begin(), map.end())};
	std::expected<Predicted, Error> predicted = build_predicted(pairs, maps, old_data, false, workers);
	if (!predicted) {
		return std::unexpected(std::move(predicted.error()));
	}
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	const std::uint64_t inputs_held = layout.inputs_held.value_or(old_data.size() + new_data.size());
	std::vector<Copy> copies = find_copies(predicted->old_prime_span(), new_data, workers, options, 1U,
					       inputs_held + predicted->old_prime_size, LiteralPricing::kPlain);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	report(options.progress, Phase::kEncode, 0, new_data.size());
	PreparedPatch prepared = prepare_patch(predicted->old_prime_span(), new_data, copies, chunk_size, &workers);
	predicted->release_old_prime();
	release(copies);
	PatchHashes hashes;
	{
		hashes.old_hash = hash_of(old_data, &workers);
		hashes.new_hash = hash_of(new_data, &workers);
		hashes.chunks = hash_chunks(new_data, chunk_size, &workers);
	}
	const ExeEncoding exe{.group = predicted->group, .map = predicted->map_bytes, .old_hash = hashes.old_hash};
	std::expected<std::vector<std::byte>, Error> patch = finish_patch(std::move(prepared), old_data.size(),
									  new_data.size(), hashes,
									  {.level = options.level,
									   .window_log = options.window_log,
									   .codec = options.codec,
									   .threads = workers.count(),
									   .memory_budget = options.memory_budget,
									   .held = inputs_held,
									   .chunk_size = chunk_size,
									   .group_content = layout.group_content},
									  &exe, &workers);
	if (!patch) {
		return patch;
	}
	if (std::expected<void, Error> checked =
		    check_patch(old_data, new_data, *patch, options, layout, requested_workers);
	    !checked) {
		return std::unexpected(std::move(checked.error()));
	}
	return patch;
}

// The fast profile's patch: copies found through a hash index of old, coded the general way.
std::expected<std::vector<std::byte>, Error> fast_patch(std::span<const std::byte> old_data,
							std::span<const std::byte> new_data, const DiffOptions &options,
							const DiffLayout &layout)
{
	if (std::expected<void, Error> valid = validate_options(options); !valid) {
		return std::unexpected(std::move(valid.error()));
	}
	const std::uint64_t chunk_size = layout.chunk_size != 0 ? layout.chunk_size : chunk_size_for(new_data.size());
	const unsigned requested_workers = thread_count(options.threads);
	Workers workers(old_data.size() <= kDeferWorkers && new_data.size() <= kDeferWorkers ? 1U : requested_workers);
	std::vector<Copy> copies = old_data.size() < std::numeric_limits<std::uint32_t>::max()
					   ? search_hashed<std::uint32_t>(old_data, new_data, workers, options)
					   : search_hashed<std::uint64_t>(old_data, new_data, workers, options);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	report(options.progress, Phase::kEncode, 0, new_data.size());
	HashJobs hash_jobs(old_data, new_data, chunk_size);
	PreparedPatch prepared = prepare_patch(old_data, new_data, copies, chunk_size, &workers, nullptr, &hash_jobs);
	release(copies);
	const PatchHashes hashes = hash_jobs.finish();
	std::expected<std::vector<std::byte>, Error> patch =
		finish_patch(std::move(prepared), old_data.size(), new_data.size(), hashes,
			     {.level = options.level,
			      .window_log = options.window_log,
			      .codec = options.codec,
			      .threads = workers.count(),
			      .memory_budget = options.memory_budget,
			      .held = layout.inputs_held.value_or(old_data.size() + new_data.size()),
			      .chunk_size = chunk_size,
			      .group_content = layout.group_content,
			      .raw_noise = true},
			     nullptr, &workers);
	if (!patch) {
		return patch;
	}
	if (std::expected<void, Error> checked =
		    check_patch(old_data, new_data, *patch, options, layout, requested_workers);
	    !checked) {
		return std::unexpected(std::move(checked.error()));
	}
	return patch;
}

// Keeps the smallest of the general patch and, for executables, the executable-aware candidates, the earlier on a
// tie. Each candidate's map comes from votes over the copies of the patch before it. A general patch under a
// thousandth of new leaves too little to gain for the candidates' diffs to pay off; when the first executable
// candidate's raw body beats a non-trivial general raw body, by more than five percent when the files are executables
// themselves, compressing the general body is skipped.
std::expected<std::vector<std::byte>, Error> best_patch(std::span<const std::byte> old_data,
							std::span<const std::byte> new_data, const DiffOptions &options,
							const DiffLayout &layout)
{
	// The max profile goes on until a map repeats the one before it.
	const int candidates = options.profile == Profile::kMax ? 8 : 2;
	constexpr std::uint64_t kSkipBelow = 1000;
	constexpr std::uint64_t kFastCompressRawRatio = 150;
	constexpr std::uint64_t kSkipC0MinRaw = std::uint64_t{32} << 10;
	if (std::expected<void, Error> valid = validate_options(options); !valid) {
		return std::unexpected(std::move(valid.error()));
	}
	const std::uint64_t inputs_held = layout.inputs_held.value_or(old_data.size() + new_data.size());
	const std::uint64_t chunk_size = layout.chunk_size != 0 ? layout.chunk_size : chunk_size_for(new_data.size());
	const bool defer_workers = old_data.size() <= kDeferWorkers && new_data.size() <= kDeferWorkers;
	const unsigned requested_workers = thread_count(options.threads);
	Workers workers(defer_workers ? 1U : requested_workers);
	ExeFile old_exe_file(old_data);
	TableBudget old_parse_budget;
	std::expected<Image, ImageError> old_image = std::unexpected(ImageError::kUnknownFormat);
	std::expected<Image, ImageError> new_image = std::unexpected(ImageError::kUnknownFormat);
	{
		if (!layout.joined) {
			old_image = parse_image(old_exe_file, old_parse_budget);
			new_image = parse_image(new_data);
		}
	}
	// Between two executables of one format the literal index costs a large share of the search and saves nothing on
	// average. The inputs alone decide, so the general patch is the same whether or not executable-aware candidates
	// follow it.
	const bool same_format = old_image && new_image && old_image->format == new_image->format;
	const LiteralPricing pricing = same_format ? LiteralPricing::kPlain : LiteralPricing::kIndex;
	std::vector<Copy> copies;
	PreparedPatch c0_prep;
	std::uint64_t c0_raw = 0;
	const auto prepare_general = [&] {
		copies = find_copies(old_data, new_data, workers, options, defer_workers ? requested_workers : 1U,
				     inputs_held, pricing, layout.bounded, layout.release);
		if (options.stop.stop_requested()) {
			return;
		}
		report(options.progress, Phase::kEncode, 0, new_data.size());
		c0_prep = prepare_patch(old_data, new_data, copies, chunk_size, &workers, layout.release);
		c0_raw = prepared_size(c0_prep);
	};

	// Where executables make up most of a large file, the copies a quick search finds between them predict them well
	// enough for the first candidate, and there is no general patch to compare it with, whose search would take longer
	// than the candidate's own.
	constexpr std::size_t kScoutFrom = std::size_t{16} << 20;
	std::vector<Element> olds;
	std::vector<Element> news;
	auto find_executables = [&, found = false] mutable {
		if (!std::exchange(found, true)) {
			olds = find_elements(old_data, &workers);
			news = olds.empty() ? std::vector<Element>{} : find_elements(new_data, &workers);
		}
	};
	std::vector<Pairing> pairs;
	bool scouted = false;
	if (options.executable_aware && !layout.bounded && std::min(old_data.size(), new_data.size()) >= kScoutFrom) {
		if (same_format) {
			copies = scout_copies(old_data, new_data, {}, {}, workers, options);
			scouted = prepared_size(prepare_patch(old_data, new_data, copies, chunk_size, &workers)) >=
				  new_data.size() / kFastCompressRawRatio;
		} else {
			find_executables();
			if (!news.empty() && total_length(news) >= new_data.size() / 2) {
				copies = scout_copies(old_data, new_data, olds, news, workers, options);
				pairs = pair_elements(old_data, new_data, olds, news, copies);
				scouted = !pairs.empty();
			}
		}
	}
	if (!scouted) {
		prepare_general();
	}
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}

	PatchHashes hashes;
	{
		hashes.old_hash = hash_of(old_data, &workers, layout.release);
		hashes.new_hash = hash_of(new_data, &workers, layout.release);
		hashes.chunks = hash_chunks(new_data, chunk_size, &workers, layout.release);
	}

	const auto compress_c0 = [&](std::uint64_t extra_held) -> std::expected<std::vector<std::byte>, Error> {
		std::expected<std::vector<std::byte>, Error> res = finish_patch(std::move(c0_prep), old_data.size(),
										new_data.size(), hashes,
										{.level = options.level,
										 .window_log = options.window_log,
										 .codec = options.codec,
										 .threads = workers.count(),
										 .memory_budget = options.memory_budget,
										 .held = inputs_held + extra_held,
										 .chunk_size = chunk_size,
										 .group_content = layout.group_content},
										nullptr, &workers);
		return res;
	};

	const auto finalize = [&](std::vector<std::byte> winner) -> std::expected<std::vector<std::byte>, Error> {
		if (!layout.check) {
			return winner;
		}
		if (std::expected<void, Error> checked =
			    check_patch(old_data, new_data, winner, options, layout, requested_workers);
		    !checked) {
			return std::unexpected(std::move(checked.error()));
		}
		return winner;
	};

	const bool old_prime_fits = !layout.bounded || options.memory_budget == 0 ||
				    inputs_held + old_data.size() <= options.memory_budget;
	if (!options.executable_aware || !old_prime_fits) {
		release(copies);
		std::expected<std::vector<std::byte>, Error> c0 = compress_c0(0);
		return c0 ? finalize(std::move(*c0)) : c0;
	}

	std::optional<std::vector<std::byte>> best;
	if (!scouted && c0_raw < new_data.size() / kFastCompressRawRatio) {
		std::expected<std::vector<std::byte>, Error> c0 = compress_c0(copies.capacity() * sizeof(Copy));
		if (!c0) {
			return c0;
		}
		if (c0->size() * kSkipBelow < new_data.size()) {
			release(copies);
			return finalize(std::move(*c0));
		}
		best = std::move(*c0);
	}

	// Between files that are not executables of one format, the executables inside them are paired and each pair
	// predicted with its own map.
	if (!same_format && !scouted) {
		find_executables();
		pairs = pair_elements(old_data, new_data, olds, news, copies);
	}
	const bool listed = !same_format;
	if (!same_format && pairs.empty()) {
		release(copies);
		if (best) {
			return finalize(std::move(*best));
		}
		std::expected<std::vector<std::byte>, Error> c0 = compress_c0(0);
		return c0 ? finalize(std::move(*c0)) : c0;
	}

	if (requested_workers > 1 && old_data.size() >= kFinderBytesPerThread) {
		workers.grow(requested_workers);
	}
	if (same_format) {
		pairs.push_back({.old_offset = 0,
				 .old_length = old_data.size(),
				 .new_offset = 0,
				 .new_length = new_data.size(),
				 .old_image = std::move(*old_image),
				 .new_image = std::move(*new_image),
				 .parse_units = old_parse_budget.used(),
				 .refs = {}});
	}
	ReferenceState state;
	auto *reuse = same_format && options.memory_budget == 0 ? &state : nullptr;
	std::uint64_t refs_held = 0;
	{
		for (Pairing &pair : pairs) {
			pair.refs = find_references(pair.old_image,
						    old_data.subspan(static_cast<std::size_t>(pair.old_offset),
								     static_cast<std::size_t>(pair.old_length)),
						    &workers, reuse);
			refs_held += pair.refs.capacity() * sizeof(Reference);
		}
	}
	const auto release_refs = [&] {
		for (Pairing &pair : pairs) {
			release(pair.refs);
		}
		release(state.taken);
		refs_held = 0;
	};
	if (listed && !scouted) {
		// An executable-aware patch differs from the general one only where old's reference fields change, so it
		// saves at most about their bytes. Under a 256th of the general patch's sections, a 64th even if those
		// compress fourfold, executables inside the files are left to the general patch.
		constexpr std::uint64_t kLeastFieldShare = 256;
		std::uint64_t field_bytes = 0;
		for (const Pairing &pair : pairs) {
			for (const Reference &ref : pair.refs) {
				field_bytes += ref.width;
			}
		}
		if (field_bytes * kLeastFieldShare < c0_raw) {
			release(copies);
			release_refs();
			if (best) {
				return finalize(std::move(*best));
			}
			std::expected<std::vector<std::byte>, Error> c0 = compress_c0(0);
			return c0 ? finalize(std::move(*c0)) : c0;
		}
	}

	struct PendingCandidate {
		PreparedPatch prepared;
		std::vector<std::byte> map_bytes;
		ExeGroup group;
		unsigned slot = 0;
	};
	std::vector<PendingCandidate> pending;
	std::vector<std::vector<Block>> prev_maps;
	// Candidate -1 is no patch, only the copies of another quick search, which vote for a better first map.
	for (int candidate = scouted ? -1 : 0; candidate < candidates; ++candidate) {
		if (options.stop.stop_requested()) {
			return std::unexpected(cancelled());
		}
		std::vector<std::vector<Block>> maps(pairs.size());
		{
			if (!listed) {
				maps[0] = vote_map(pairs[0].new_image, new_data, pairs[0].refs,
						   entry_copies(copies, chunk_size), &workers);
			} else {
				const std::vector<Copy> entries = entry_copies(copies, chunk_size);
				for (std::size_t e = 0; e < pairs.size(); ++e) {
					maps[e] = vote_map(
						pairs[e].new_image,
						new_data.subspan(static_cast<std::size_t>(pairs[e].new_offset),
								 static_cast<std::size_t>(pairs[e].new_length)),
						pairs[e].refs, pair_copies(entries, pairs[e]), &workers);
				}
			}
		}
		if (!listed) {
			release(copies);
		}
		if (candidate + 1 == candidates && reuse == nullptr) {
			release_refs();
		}
		if (candidate > 0 && maps == prev_maps) {
			break;
		}
		prev_maps = maps;
		// A listed executable whose map is empty would be predicted as it is.
		std::vector<Pairing> kept_pairs;
		std::vector<std::vector<Block>> kept_maps;
		std::span<const Pairing> used_pairs = pairs;
		std::span<const std::vector<Block>> used_maps = maps;
		if (listed) {
			for (std::size_t e = 0; e < pairs.size(); ++e) {
				if (!maps[e].empty()) {
					kept_pairs.push_back({.old_offset = pairs[e].old_offset,
							      .old_length = pairs[e].old_length,
							      .new_offset = pairs[e].new_offset,
							      .new_length = pairs[e].new_length,
							      .old_image = pairs[e].old_image,
							      .new_image = {},
							      .parse_units = pairs[e].parse_units,
							      .refs = {}});
					kept_maps.push_back(maps[e]);
				}
			}
			if (kept_pairs.empty()) {
				break;
			}
			used_pairs = kept_pairs;
			used_maps = kept_maps;
		}
		std::expected<Predicted, Error> predicted =
			build_predicted(used_pairs, used_maps, old_data, listed, workers, reuse);
		if (candidate + 1 == candidates && reuse != nullptr) {
			release_refs();
		}
		if (!predicted) {
			return std::unexpected(std::move(predicted.error()));
		}
		// A first candidate whose maps change no field reads old as it is: it would find the general patch's
		// copies again and only add its maps, so it cannot win.
		if (candidate <= 0 && predicted->group.overlay_fields == 0) {
			break;
		}
		if (candidate < 0) {
			copies = scout_copies(predicted->old_prime_span(), new_data, olds, news, workers, options);
			continue;
		}
		if (options.stop.stop_requested()) {
			return std::unexpected(cancelled());
		}
		std::uint64_t pending_held = 0;
		for (const PendingCandidate &p : pending) {
			pending_held += prepared_capacity(p.prepared) + p.map_bytes.capacity();
		}
		const std::uint64_t retained =
			(best ? best->capacity() : 0) + refs_held + prepared_capacity(c0_prep) + pending_held;
		copies = listed && (!scouted || candidate != 0)
				 ? search_pairs(used_pairs, predicted->old_prime_span(), new_data, copies, workers,
						options, inputs_held + predicted->old_prime_size + retained,
						layout.bounded)
				 : find_copies(predicted->old_prime_span(), new_data, workers, options,
					       defer_workers ? requested_workers : 1U,
					       inputs_held + predicted->old_prime_size + retained, pricing,
					       layout.bounded);
		if (options.stop.stop_requested()) {
			return std::unexpected(cancelled());
		}
		report(options.progress, Phase::kEncode, 0, new_data.size());
		PreparedPatch cand_prep =
			prepare_patch(predicted->old_prime_span(), new_data, copies, chunk_size, &workers);
		predicted->release_old_prime();
		if (candidate + 1 == candidates) {
			release(copies);
		}
		const std::uint64_t cand_raw = prepared_size(cand_prep) + predicted->map_bytes.size();

		if (candidate == 0 && !best && !scouted) {
			const std::uint64_t margin = listed ? 0 : c0_raw / 20;
			if (c0_raw >= kSkipC0MinRaw && cand_raw < c0_raw - margin) {
				release(c0_prep);
			} else {
				const std::uint64_t extra =
					refs_held + (copies.capacity() * sizeof(Copy)) + prepared_capacity(cand_prep);
				std::expected<std::vector<std::byte>, Error> c0 = compress_c0(extra);
				if (!c0) {
					return c0;
				}
				if (c0->size() * kSkipBelow < new_data.size()) {
					return finalize(std::move(*c0));
				}
				best = std::move(*c0);
			}
		}

		const bool defer_compress =
			candidate + 1 == candidates ||
			(workers.count() > 1 && (options.memory_budget == 0 || prepared_capacity(cand_prep) <= c0_raw));
		if (defer_compress) {
			pending.push_back({.prepared = std::move(cand_prep),
					   .map_bytes = std::move(predicted->map_bytes),
					   .group = predicted->group,
					   .slot = static_cast<unsigned>(candidate + 1)});
			continue;
		}
		std::uint64_t images_held = 0;
		for (const Pairing &pair : pairs) {
			images_held += (pair.old_image.relocated.capacity() + pair.new_image.relocated.capacity()) *
				       sizeof(std::uint64_t);
		}
		const std::uint64_t encode_held = inputs_held + images_held + (best ? best->capacity() : 0) +
						  refs_held + (copies.capacity() * sizeof(Copy));
		const ExeEncoding exe{.group = predicted->group,
				      .map = predicted->map_bytes,
				      .old_hash = hashes.old_hash};
		std::expected<std::vector<std::byte>, Error> patch =
			finish_patch(std::move(cand_prep), old_data.size(), new_data.size(), hashes,
				     {.level = options.level,
				      .window_log = options.window_log,
				      .codec = options.codec,
				      .threads = workers.count(),
				      .memory_budget = options.memory_budget,
				      .held = encode_held,
				      .chunk_size = chunk_size,
				      .group_content = layout.group_content},
				     &exe, &workers);
		if (!patch) {
			return patch;
		}
		if (!best || patch->size() < best->size()) {
			best = std::move(*patch);
		}
	}
	release(copies);
	release_refs();
	pairs.clear();
	old_image = std::unexpected(ImageError::kUnknownFormat);
	new_image = std::unexpected(ImageError::kUnknownFormat);
	if (!best && pending.empty()) {
		if (scouted) {
			prepare_general();
			if (options.stop.stop_requested()) {
				return std::unexpected(cancelled());
			}
		}
		std::expected<std::vector<std::byte>, Error> c0 = compress_c0(0);
		return c0 ? finalize(std::move(*c0)) : c0;
	}
	// The smaller of two large bodies also compresses smaller, but for the slight differences that the max profile is after.
	constexpr std::uint64_t kCompressBoth = std::uint64_t{1} << 20;
	if (pending.size() == 2 && options.profile != Profile::kMax) {
		const auto raw = [&](std::size_t i) {
			return prepared_size(pending[i].prepared) + pending[i].map_bytes.size();
		};
		if (std::min(raw(0), raw(1)) > kCompressBoth) {
			pending.erase(pending.begin() + (raw(1) < raw(0) ? 0 : 1));
		}
	}
	if (!pending.empty()) {
		if (options.stop.stop_requested()) {
			return std::unexpected(cancelled());
		}
		std::size_t paired = 0;
		unsigned w0 = 1;
		unsigned w1 = 1;
		if (pending.size() > 2 && options.codec == Codec::kLzma2 && options.memory_budget == 0 &&
		    workers.count() > 1) {
			// Each LZMA2 frame needs its own dictionary. Release at least half the bodies first,
			// then run pairs of single-threaded encoders, keeping only the winner of each round.
			paired = (pending.size() / 4) * 2;
		} else if (pending.size() == 2 && workers.count() > 1) {
			const std::uint64_t base_held = inputs_held + (best ? best->capacity() : 0);
			const EncodeOptions probe{.level = options.level,
						  .window_log = options.window_log,
						  .codec = options.codec,
						  .threads = workers.count(),
						  .chunk_size = chunk_size,
						  .group_content = layout.group_content};
			const auto body0 = static_cast<std::size_t>(prepared_size(pending[0].prepared));
			const auto body1 = static_cast<std::size_t>(prepared_size(pending[1].prepared));
			const unsigned j0 = zstd_workers(body0, probe, 0);
			const unsigned j1 = zstd_workers(body1, probe, 0);
			// Each body's jobs run on its own workers. Splitting the threads between the bodies leaves one whose
			// job count is not a multiple of its share with a last round of few jobs. When a quarter more workers
			// than threads would run every job of both bodies at once, that costs less than the idle last round.
			const unsigned total_t = workers.count();
			w0 = j0;
			w1 = j1;
			if (w0 + w1 > total_t + (total_t / 4)) {
				w0 = std::clamp<unsigned>(
					static_cast<unsigned>((std::uint64_t{total_t} * j0) / (j0 + j1)), 1U,
					std::min(j0, total_t - 1U));
				w1 = std::min(j1, total_t - w0);
			}
			const std::uint64_t both_held =
				base_held + prepared_capacity(pending[0].prepared) + pending[0].map_bytes.capacity() +
				prepared_capacity(pending[1].prepared) + pending[1].map_bytes.capacity() +
				ZSTD_compressBound(body0) + ZSTD_compressBound(body1);
			paired = 2;
			if (options.memory_budget != 0) {
				while (both_held + zstd_memory(body0, probe, w0) + zstd_memory(body1, probe, w1) >
				       options.memory_budget) {
					if (w0 == 1 && w1 == 1) {
						paired = 0;
						break;
					}
					if (w0 >= w1 && w0 > 1) {
						--w0;
					} else {
						--w1;
					}
				}
			}
			// Below a single zstd job, extra workers can code independent sections
			// without changing the number of jobs in any frame.
			if (options.memory_budget == 0 && std::max(body0, body1) <= (1U << 20)) {
				w0 = total_t / 2;
				w1 = total_t - w0;
			}
		}
		const auto singles = pending.size() - paired;
		for (std::size_t i = 0; i < singles; ++i) {
			std::uint64_t rest_held = 0;
			for (std::size_t j = i + 1; j < pending.size(); ++j) {
				rest_held += prepared_capacity(pending[j].prepared) + pending[j].map_bytes.capacity();
			}
			const ExeEncoding exe{.group = pending[i].group,
					      .map = pending[i].map_bytes,
					      .old_hash = hashes.old_hash};
			std::expected<std::vector<std::byte>, Error> patch =
				finish_patch(std::move(pending[i].prepared), old_data.size(), new_data.size(), hashes,
					     {.level = options.level,
					      .window_log = options.window_log,
					      .codec = options.codec,
					      .threads = workers.count(),
					      .memory_budget = options.memory_budget,
					      .held = inputs_held + (best ? best->capacity() : 0) + rest_held,
					      .chunk_size = chunk_size,
					      .group_content = layout.group_content},
					     &exe, &workers);
			if (!patch) {
				return patch;
			}
			if (!best || patch->size() < best->size()) {
				best = std::move(*patch);
			}
		}
		for (auto first = singles; first < pending.size(); first += 2) {
			auto pair = std::span(pending).subspan(first, 2);
			const std::array<unsigned, 2> slot_workers = {w0, w1};
			std::array<std::expected<std::vector<std::byte>, Error>, 2> results = {
				std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "")),
				std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, ""))};
			workers.run(2, [&](std::size_t i) {
				const ExeEncoding exe{.group = pair[i].group,
						      .map = pair[i].map_bytes,
						      .old_hash = hashes.old_hash};
				results[i] = finish_patch(std::move(pair[i].prepared), old_data.size(), new_data.size(),
							  hashes,
							  {.level = options.level,
							   .window_log = options.window_log,
							   .codec = options.codec,
							   .threads = slot_workers[i],
							   .memory_budget = 0,
							   .held = 0,
							   .chunk_size = chunk_size,
							   .group_content = layout.group_content},
							  &exe);
			});
			for (std::size_t i = 0; i < 2; ++i) {
				if (!results[i]) {
					return results[i];
				}
				if (!best || results[i]->size() < best->size()) {
					best = std::move(*results[i]);
				}
			}
		}
	}
	// NOLINTNEXTLINE(bugprone-unchecked-optional-access): the general patch or the first candidate set it.
	return finalize(std::move(*best));
}

// Runs job(i, workers) for each size: side by side with no workers of its own, the largest first, but one after another
// with all of them for a size that would keep one thread busy after the others are done.
template<class Job> void run_by_size(std::span<const std::uint64_t> sizes, Workers &workers, const Job &job)
{
	const std::uint64_t share = std::accumulate(sizes.begin(), sizes.end(), std::uint64_t{0}) / workers.count();
	std::vector<std::size_t> alone;
	std::vector<std::size_t> together;
	for (std::size_t i = 0; i < sizes.size(); ++i) {
		(sizes[i] > share ? alone : together).push_back(i);
	}
	std::ranges::stable_sort(together, std::ranges::greater{}, [&](std::size_t i) { return sizes[i]; });
	workers.run(together.size(), [&](std::size_t i) { job(together[i], nullptr); });
	for (const std::size_t i : alone) {
		job(i, &workers);
	}
}

// Bytes that are not cleared before they are written.
struct Buffer {
	std::unique_ptr<std::byte[]> data;
	std::size_t size = 0;

	Buffer() = default;
	explicit Buffer(std::size_t count) : data(std::make_unique_for_overwrite<std::byte[]>(count)), size(count) {}
	std::span<std::byte> span() const noexcept { return {data.get(), size}; }
};

// Pieces of a file one after another, and where each ends.
struct Pieces {
	Buffer bytes;
	std::vector<std::size_t> ends;

	std::size_t begin(std::size_t i) const noexcept { return i == 0 ? 0 : ends[i - 1]; }
	std::span<const std::byte> piece(std::size_t i) const noexcept
	{
		return bytes.span().subspan(begin(i), ends[i] - begin(i));
	}
	// The piece that holds a byte.
	std::size_t at(std::uint64_t offset) const noexcept
	{
		return static_cast<std::size_t>(std::ranges::upper_bound(ends, offset) - ends.begin());
	}
};

// The bytes that source(i) names for each i below count, laid end to end.
template<class Source> Pieces laid_out(std::size_t count, Workers &workers, const Source &source)
{
	Pieces out;
	std::size_t size = 0;
	for (std::size_t i = 0; i < count; ++i) {
		size += source(i).size();
		out.ends.push_back(size);
	}
	out.bytes = Buffer(size);
	workers.run(count, [&](std::size_t i) {
		std::ranges::copy(source(i), out.bytes.span().subspan(out.begin(i)).begin());
	});
	return out;
}

// file with each of the streams, in order, replaced by the piece of plains that which names.
Buffer with_plains(std::span<const std::byte> file, std::span<const OldStream> streams, const Pieces &plains,
		   std::span<const std::size_t> which, Workers &workers)
{
	std::vector<std::uint64_t> to(streams.size() + 1);
	std::uint64_t from = 0;
	std::uint64_t size = 0;
	for (std::size_t i = 0; i < streams.size(); ++i) {
		size += streams[i].offset - from;
		from = streams[i].offset + streams[i].compressed;
		to[i] = size;
		size += streams[i].plain;
	}
	to.back() = size + file.size() - from;
	Buffer out(static_cast<std::size_t>(to.back()));
	// Job i copies stream i and the bytes of file before it.
	workers.run(streams.size() + 1, [&](std::size_t i) {
		const bool last = i == streams.size();
		const std::uint64_t begin = i == 0 ? 0 : streams[i - 1].offset + streams[i - 1].compressed;
		const std::uint64_t end = last ? file.size() : streams[i].offset;
		std::ranges::copy(file.subspan(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin)),
				  out.span().subspan(static_cast<std::size_t>(to[i] - (end - begin))).begin());
		if (!last) {
			std::ranges::copy(plains.piece(which[i]),
					  out.span().subspan(static_cast<std::size_t>(to[i])).begin());
		}
	});
	return out;
}

// About how large the patch will be, from the bytes of new between the runs that old holds too: random ones stay as
// large as they are, and others usually take under an eighth of that.
std::uint64_t likely_size(std::span<const std::byte> new_data, std::span<const Copy> runs, Workers &workers)
{
	constexpr std::uint64_t kSample = 1024;
	std::atomic<std::uint64_t> total{0};
	workers.run(runs.size() + 1, [&](std::size_t i) {
		std::uint64_t at = i == 0 ? 0 : runs[i - 1].new_pos + runs[i - 1].length;
		const std::uint64_t end = i == runs.size() ? new_data.size() : runs[i].new_pos;
		std::uint64_t size = 0;
		while (at < end) {
			const std::uint64_t length = std::min<std::uint64_t>(kNoiseBlock, end - at);
			const auto sample = new_data.subspan(static_cast<std::size_t>(at),
							     static_cast<std::size_t>(std::min(kSample, length)));
			size += looks_random(sample) ? length : length / 8;
			at += length;
		}
		total.fetch_add(size, std::memory_order_relaxed);
	});
	return total.load();
}

// The copies that make new_data's pieces from old_data, found and coded as the fast profile does, and what each piece
// then takes in a patch.
struct PieceCosts {
	std::vector<Copy> copies;
	std::vector<std::uint64_t> sizes;
};

PieceCosts piece_costs(std::span<const std::byte> old_data, const Pieces &news, Workers &workers,
		       const DiffOptions &options)
{
	DiffOptions quiet = options;
	quiet.progress = {};
	PieceCosts out;
	if (!old_data.empty()) {
		out.copies = std::max(old_data.size(), news.bytes.size) < std::numeric_limits<std::uint32_t>::max()
				     ? search_hashed<std::uint32_t>(old_data, news.bytes.span(), workers, quiet)
				     : search_hashed<std::uint64_t>(old_data, news.bytes.span(), workers, quiet);
	}
	std::vector<std::uint64_t> lengths(news.ends.size());
	for (std::size_t i = 0; i < lengths.size(); ++i) {
		lengths[i] = news.piece(i).size();
	}
	out.sizes = lengths;
	run_by_size(lengths, workers, [&](std::size_t i, Workers *team) {
		const std::uint64_t begin = news.begin(i);
		const std::uint64_t end = news.ends[i];
		std::vector<Copy> copies;
		for (auto it = std::ranges::upper_bound(out.copies, begin, {},
							[](const Copy &copy) { return copy.new_pos + copy.length; });
		     it != out.copies.end() && it->new_pos < end; ++it) {
			const std::uint64_t from = std::max(it->new_pos, begin);
			copies.push_back({.new_pos = from - begin,
					  .old_pos = it->old_pos + (from - it->new_pos),
					  .length = std::min(it->new_pos + it->length, end) - from});
		}
		const std::uint64_t chunk_size = chunk_size_for(lengths[i]);
		PreparedPatch prepared = prepare_patch(old_data, news.piece(i), copies, chunk_size, team);
		PatchHashes hashes;
		hashes.chunks.resize(prepared.chunks.size());
		const std::expected<std::vector<std::byte>, Error> patch =
			finish_patch(std::move(prepared), old_data.size(), lengths[i], hashes,
				     {.level = 3,
				      .window_log = options.window_log,
				      .codec = Codec::kZstd,
				      .threads = team != nullptr ? team->count() : 1U,
				      .chunk_size = chunk_size,
				      .raw_noise = true},
				     nullptr, team);
		if (patch) {
			out.sizes[i] = patch->size();
		}
	});
	return out;
}

// The streams that new holds and old does not, and those of old that new does not.
struct ChangedStreams {
	std::vector<FoundStream> news;
	std::vector<FoundStream> olds;
};

ChangedStreams changed_streams(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       const std::vector<std::uint64_t> &new_starts, const std::vector<Copy> &runs,
			       Workers &workers, const std::stop_token &stop)
{
	constexpr std::uint64_t kMaxPlain = std::uint64_t{1} << 30;
	const auto covered = [&](std::uint64_t Copy::*side) {
		std::vector<Stretch> out;
		out.reserve(runs.size());
		for (const Copy &run : runs) {
			out.push_back({.begin = run.*side, .end = run.*side + run.length});
		}
		return out;
	};
	ChangedStreams out;
	const std::vector<std::uint64_t> old_starts = stream_starts(old_data, &workers);
	StreamSearch in_new(new_data, new_starts, covered(&Copy::new_pos), kMaxPlain, true);
	StreamSearch in_old(old_data, old_starts, covered(&Copy::old_pos), kMaxPlain, true);
	std::vector<std::pair<StreamSearch *, std::size_t>> jobs;
	for (StreamSearch *search : {&in_new, &in_old}) {
		for (std::size_t i = 0; i < search->jobs(); ++i) {
			jobs.emplace_back(search, i);
		}
	}
	std::ranges::stable_sort(jobs, std::ranges::greater{},
				 [](const auto &job) { return job.first->size(job.second); });
	workers.run(jobs.size(), [&](std::size_t i) { jobs[i].first->run(jobs[i].second, stop); });
	std::vector<FoundStream> found = in_new.finish();
	using Prefix = std::array<std::byte, 16>;
	const auto prefix_at = [](std::span<const std::byte> file, std::uint64_t offset) {
		const auto bytes = file.subspan(static_cast<std::size_t>(offset));
		Prefix prefix{};
		std::ranges::copy(bytes.first(std::min(bytes.size(), prefix.size())), prefix.begin());
		return prefix;
	};
	std::multimap<Prefix, std::uint64_t> prefixes;
	for (const std::uint64_t start : old_starts) {
		prefixes.emplace(prefix_at(old_data, start), start);
	}
	std::set<std::uint64_t> kept;
	for (FoundStream &s : found) {
		const auto bytes =
			new_data.subspan(static_cast<std::size_t>(s.offset), static_cast<std::size_t>(s.size));
		const auto [first, last] = prefixes.equal_range(prefix_at(new_data, s.offset));
		const auto same = std::find_if(first, last, [&](const auto &entry) {
			const auto from = old_data.subspan(static_cast<std::size_t>(entry.second));
			return from.size() >= bytes.size() && std::ranges::equal(from.first(bytes.size()), bytes);
		});
		if (same == last) {
			out.news.push_back(std::move(s));
		} else {
			kept.insert(same->second);
		}
	}
	if (!out.news.empty()) {
		out.olds = in_old.finish();
		std::erase_if(out.olds, [&](const FoundStream &s) { return kept.contains(s.offset); });
	}
	return out;
}

// Between files that hold the DEFLATE streams of zip or gzip members, codes the streams of new that then take fewer
// bytes inflated, each with the recipe that deflates it again, against old with the streams they copy from inflated. No
// patch when there are none, or when they would save next to nothing.
std::optional<std::expected<std::vector<std::byte>, Error>> transformed_patch(std::span<const std::byte> old_data,
									      std::span<const std::byte> new_data,
									      const DiffOptions &options, bool joined)
{
	// Starting the threads costs more than scanning a smaller file for streams on this one.
	constexpr std::uint64_t kScanAlone = std::uint64_t{16} << 20;
	// Diffing and applying take longer with streams to inflate, so they must save these shares of what the streams that
	// changed take as they are and of the patch.
	constexpr std::uint64_t kStreamShare = 64;
	constexpr std::uint64_t kPatchShare = 512;

	std::optional<Workers> pool;
	if (new_data.size() > kScanAlone) {
		pool.emplace(thread_count(options.threads));
	}
	const std::vector<std::uint64_t> starts = stream_starts(new_data, pool ? &*pool : nullptr);
	if (starts.empty()) {
		return std::nullopt;
	}
	if (!pool) {
		pool.emplace(thread_count(options.threads));
	}
	Workers &workers = *pool;
	const std::vector<Copy> runs = match_blocks(old_data, new_data, workers);

	auto [news, olds] = changed_streams(old_data, new_data, starts, runs, workers, options.stop);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	if (news.empty()) {
		return std::nullopt;
	}

	const auto compressed_in = [](std::span<const std::byte> file, const FoundStream &s) {
		return file.subspan(static_cast<std::size_t>(s.offset), static_cast<std::size_t>(s.size));
	};
	const Pieces old_packed =
		laid_out(olds.size(), workers, [&](std::size_t i) { return compressed_in(old_data, olds[i]); });
	const Pieces new_packed =
		laid_out(news.size(), workers, [&](std::size_t i) { return compressed_in(new_data, news[i]); });
	const PieceCosts packed = piece_costs(old_packed.bytes.span(), new_packed, workers, options);
	const Pieces old_plains =
		laid_out(olds.size(), workers, [&](std::size_t i) { return std::span(olds[i].content.plain); });
	for (FoundStream &s : olds) {
		s.content = {};
	}
	const Pieces new_plains =
		laid_out(news.size(), workers, [&](std::size_t i) { return std::span(news[i].content.plain); });
	const PieceCosts plain = piece_costs(old_plains.bytes.span(), new_plains, workers, options);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	std::uint64_t packed_size = 0;
	std::uint64_t saved = 0;
	for (std::size_t i = 0; i < news.size(); ++i) {
		packed_size += packed.sizes[i];
		saved += packed.sizes[i] - std::min(packed.sizes[i], plain.sizes[i]);
	}
	if (saved <= std::max(packed_size / kStreamShare, likely_size(new_data, runs, workers) / kPatchShare)) {
		return std::nullopt;
	}
	// The suffix search finds far more in plaintext than the fast one, and nothing in compressed bytes, so a stream is
	// left as it is only when it looks twice as large inflated, or holds its bytes uncompressed. Its recipe is
	// compressed too.
	const auto pays = [&](std::size_t i, std::uint64_t recipe) {
		return news[i].plain > news[i].size && (plain.sizes[i] + recipe) / 2 < packed.sizes[i];
	};
	std::vector<std::size_t> picked;
	std::vector<std::uint64_t> picked_sizes;
	for (std::size_t i = 0; i < news.size(); ++i) {
		if (pays(i, 0)) {
			picked.push_back(i);
			picked_sizes.push_back(news[i].plain);
		}
	}
	std::vector<std::optional<std::vector<std::byte>>> recipes(picked.size());
	run_by_size(picked_sizes, workers, [&](std::size_t k, Workers *team) {
		if (options.stop.stop_requested()) {
			return;
		}
		// The check of the whole patch rebuilds the stream.
		std::optional<std::vector<std::byte>> recipe = deflate::best_recipe(news[picked[k]].content, team);
		news[picked[k]].content = {};
		if (recipe && pays(picked[k], recipe->size())) {
			recipes[k] = std::move(recipe);
		}
	});
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	TransformPlan plan;
	plan.window_log = static_cast<std::uint64_t>(options.window_log);
	std::vector<std::byte> recipe_bytes;
	std::vector<OldStream> rebuilt;
	std::vector<std::size_t> rebuilt_plains;
	// Compressed bytes that the streams of new that stay as they are copy from each stream of old, less those that the
	// inflated ones do, taken at the size they deflate to.
	std::vector<double> wanted(olds.size(), 0);
	const auto want = [&](const PieceCosts &costs, const Pieces &from, const Pieces &to, std::size_t i,
			      bool inflate) {
		for (auto it = std::ranges::upper_bound(costs.copies, to.begin(i), {},
							[](const Copy &copy) { return copy.new_pos + copy.length; });
		     it != costs.copies.end() && it->new_pos < to.ends[i]; ++it) {
			const std::uint64_t end = it->old_pos + it->length;
			for (std::size_t old = from.at(it->old_pos); old < olds.size() && from.begin(old) < end;
			     ++old) {
				const auto length =
					static_cast<double>(std::min<std::uint64_t>(end, from.ends[old]) -
							    std::max<std::uint64_t>(it->old_pos, from.begin(old)));
				wanted[old] += inflate ? -length * static_cast<double>(olds[old].size) /
								 static_cast<double>(olds[old].plain)
						       : length;
			}
		}
	};
	std::vector<char> inflates(news.size(), 0);
	for (std::size_t k = 0; k < picked.size(); ++k) {
		const std::optional<std::vector<std::byte>> &recipe = recipes[k];
		if (!recipe) {
			continue;
		}
		const std::size_t i = picked[k];
		const FoundStream &f = news[i];
		plan.news.push_back(
			{.offset = f.offset, .compressed = f.size, .plain = f.plain, .recipe = recipe->size()});
		rebuilt.push_back({.offset = f.offset, .compressed = f.size, .plain = f.plain});
		rebuilt_plains.push_back(i);
		recipe_bytes.insert(recipe_bytes.end(), recipe->begin(), recipe->end());
		inflates[i] = 1;
	}
	if (plan.news.empty()) {
		return std::nullopt;
	}
	for (std::size_t i = 0; i < news.size(); ++i) {
		if (inflates[i] != 0) {
			want(plain, old_plains, new_plains, i, true);
		} else {
			want(packed, old_packed, new_packed, i, false);
		}
	}
	std::vector<std::size_t> copied_plains;
	for (std::size_t i = 0; i < olds.size(); ++i) {
		if (wanted[i] < 0) {
			plan.olds.push_back(
				{.offset = olds[i].offset, .compressed = olds[i].size, .plain = olds[i].plain});
			copied_plains.push_back(i);
		}
	}
	const Buffer new_plain = with_plains(new_data, rebuilt, new_plains, rebuilt_plains, workers);
	const Buffer old_plain = with_plains(old_data, plan.olds, old_plains, copied_plains, workers);

	// Recipes can take seconds to compress, and the inner patch leaves threads idle for longer.
	std::uint64_t window_log = 0;
	std::future<std::expected<std::vector<std::byte>, Error>> compressing =
		std::async([&]() -> std::expected<std::vector<std::byte>, Error> {
			if (options.codec == Codec::kRaw) {
				return std::vector<std::byte>{};
			}
			return compress_frame(recipe_bytes,
					      {.level = options.level,
					       .window_log = options.window_log,
					       .codec = options.codec,
					       .threads = std::max(1U, workers.count() / 4),
					       .chunk_size = chunk_size_for(recipe_bytes.size()),
					       .group_content = kGroupContent},
					      0, window_log);
		});

	DiffOptions inner_options = options;
	inner_options.transform_streams = false;
	DiffLayout inner_layout;
	inner_layout.joined = joined;
	inner_layout.check = false;
	std::expected<std::vector<std::byte>, Error> inner =
		best_patch(old_plain.span(), new_plain.span(), inner_options, inner_layout);
	if (!inner) {
		return inner;
	}
	Header header;
	header.flags = kTransformed;
	header.old_size = old_data.size();
	header.new_size = new_data.size();
	header.old_hash = hash_of(old_data, &workers);
	header.new_hash = hash_of(new_data, &workers);
	const std::expected<std::vector<std::byte>, Error> compressed = compressing.get();
	if (!compressed) {
		return compressed;
	}
	std::span<const std::byte> frame = recipe_bytes;
	plan.recipe_frame = {.codec = Codec::kRaw, .size = recipe_bytes.size()};
	if (options.codec != Codec::kRaw && compressed->size() < recipe_bytes.size()) {
		plan.recipe_frame = {.codec = options.codec, .size = compressed->size()};
		header.flags |= codec_flag(options.codec);
		frame = *compressed;
		plan.window_log = std::max<std::uint64_t>(kMinWindowLog, window_log);
	}
	const auto assemble = [&] {
		std::vector<std::byte> patch = encode_header(header);
		encode_plan(plan, patch);
		patch.insert(patch.end(), frame.begin(), frame.end());
		patch.insert(patch.end(), inner->begin(), inner->end());
		return patch;
	};
	header.flags |= kCompactHashes;
	std::vector<std::byte> patch = assemble();
	if (patch.size() >= kCompactPatch) {
		header.flags &= ~kCompactHashes;
		patch = assemble();
	}
	return patch;
}

} // namespace

std::expected<std::vector<std::byte>, Error> diff(std::span<const std::byte> old_data,
						  std::span<const std::byte> new_data, const DiffOptions &options,
						  const DiffLayout &layout) noexcept
{
	try {
		const DiffOptions chosen = resolved(options);
		// A bounded diff searches as the balanced profile does: the fast index would hold several bytes per old byte.
		if (chosen.profile == Profile::kFast && !layout.bounded) {
			return fast_patch(old_data, new_data, chosen, layout);
		}
		if (chosen.transform_streams && !layout.bounded) {
			std::optional<std::expected<std::vector<std::byte>, Error>> transformed =
				transformed_patch(old_data, new_data, chosen, layout.joined);
			if (transformed && *transformed) {
				if (std::expected<void, Error> checked = check_patch(old_data, new_data, **transformed,
										     chosen, layout,
										     thread_count(chosen.threads));
				    !checked) {
					*transformed = std::unexpected(std::move(checked.error()));
				}
			}
			// Any other failure leaves the streams as they are.
			if (transformed && (*transformed || transformed->error().code == ErrorCode::kCancelled)) {
				return std::move(*transformed);
			}
		}
		return best_patch(old_data, new_data, chosen, layout);
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

std::expected<std::vector<std::byte>, Error> diff_executable(std::span<const std::byte> old_data,
							     std::span<const std::byte> new_data,
							     std::span<const Block> map, const DiffOptions &options,
							     const DiffLayout &layout) noexcept
{
	try {
		return executable_patch(old_data, new_data, map, resolved(options), layout);
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

std::expected<void, Error> diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data, Writer out,
				const DiffOptions &options) noexcept
{
	std::expected<std::vector<std::byte>, Error> patch = weld::diff(old_data, new_data, options);
	if (!patch) {
		return std::unexpected(std::move(patch.error()));
	}
	if (!out.write(out.context, *patch)) {
		return std::unexpected(make_error(ErrorCode::kIo, 0, "writing the patch failed"));
	}
	return {};
}

} // namespace weld::detail

namespace weld {

std::expected<std::vector<std::byte>, Error>
diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data, const DiffOptions &options) noexcept
{
	return detail::diff(old_data, new_data, options, {});
}

} // namespace weld
