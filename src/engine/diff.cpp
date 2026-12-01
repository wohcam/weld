#include <zstd.h>

#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "format/encoder.hpp"
#include "format/format.hpp"
#include "match/blocks.hpp"
#include "match/matcher.hpp"
#include "match/suffix_array.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// The search runs on blocks of this many new bytes, so its copies do not depend on the thread count.
constexpr std::size_t kSearchBlock = std::size_t{256} << 10;

// Below this much old text the suffix array's threads cost more than they save.
constexpr std::size_t kParallelIndex = std::size_t{1} << 20;

// At most one old hash group and one new scan chunk fit in this input. Defer the pool until block matching
// shows enough unmatched bytes to benefit from it. Tiny unmatched views also build their prefix table serially.
constexpr std::size_t kDeferWorkers = std::size_t{1} << 20;
constexpr std::size_t kSerialUnmatched = std::size_t{64} << 10;

// Each search thread holds two byte-pair tables of 768 KiB and the covers of its block.
constexpr std::uint64_t kSearchThreadMemory = std::uint64_t{2} << 20;

Error cancelled() noexcept
{
	return make_error(ErrorCode::kCancelled, 0, "cancelled");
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

template<class Index>
std::vector<Copy> search_copies(const Packed &packed, std::uint64_t held, Workers &workers, const DiffOptions &options)
{
	std::vector<Index> sa(packed.old_view.size());
	{
		if (packed.old_view.size() >= kParallelIndex) {
			build_suffix_array<Index>(packed.old_view, sa, workers);
		} else {
			build_suffix_array<Index>(packed.old_view, sa);
		}
	}
	std::vector<Index> ranges;
	{
		ranges = prefix_ranges<Index>(packed.old_view, sa, workers);
	}
	const std::size_t blocks = (packed.new_view.size() + kSearchBlock - 1) / kSearchBlock;
	std::vector<std::vector<Copy>> found(blocks);
	held += (sa.size() + ranges.size()) * sizeof(Index);
	{
		std::atomic<std::size_t> next{0};
		workers.run(threads_within(options.memory_budget, held, kSearchThreadMemory, workers.count()),
			    [&](std::size_t) {
				    for (std::size_t block = next++; block < blocks && !options.stop.stop_requested();
					 block = next++) {
					    const std::size_t begin = block * kSearchBlock;
					    const auto part = packed.new_view.subspan(
						    begin, std::min(kSearchBlock, packed.new_view.size() - begin));
					    found[block] = match<Index>(packed.old_view, sa, ranges, part, nullptr, LiteralPricing::kPlain);
					    for (Copy &copy : found[block]) {
						    copy.new_pos += begin;
					    }
				    }
			    });
	}
	std::vector<Copy> copies;
	for (const std::vector<Copy> &part : found) {
		copies.insert(copies.end(), part.begin(), part.end());
	}
	return copies;
}

std::vector<Copy> find_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			      Workers &workers, const DiffOptions &options, unsigned restore_workers)
{
	std::vector<Copy> blocks;
	{
		blocks = match_blocks(old_data, new_data, workers);
	}
	if (options.stop.stop_requested()) {
		return {};
	}
	Packed packed;
	{
		packed = pack(old_data, new_data, blocks, workers);
	}
	const std::uint64_t held =
		(packed.old_bytes ? packed.old_view.size() : 0) + (packed.new_bytes ? packed.new_view.size() : 0);
	std::vector<Copy> copies;
	if (!packed.old_view.empty() && !packed.new_view.empty()) {
		if (restore_workers > 1 &&
		    std::max(packed.old_view.size(), packed.new_view.size()) > kSerialUnmatched) {
			workers.grow(restore_workers);
		}
		copies = std::cmp_less_equal(packed.old_view.size(), std::numeric_limits<std::int32_t>::max())
				 ? search_copies<std::uint32_t>(packed, held, workers, options)
				 : search_copies<std::uint64_t>(packed, held, workers, options);
	}
	{
		return unpack(std::move(copies), packed, blocks, old_data, new_data);
	}
}

struct Compare {
	std::span<const std::byte> expected;

	bool operator()(std::span<const std::byte> data) noexcept
	{
		if (data.size() > expected.size() || !std::ranges::equal(data, expected.first(data.size()))) {
			return false;
		}
		expected = expected.subspan(data.size());
		return true;
	}
};

// old as the chunks of an executable-aware patch read it, and what the patch states about it.
struct Predicted {
	std::span<const std::byte> old_prime;
	ExeEncoding encoding;
};

// Writes the patch and, when found is set, hands back the copies its chunks were coded from.
std::expected<std::vector<std::byte>, Error> make_patch(std::span<const std::byte> old_data,
							std::span<const std::byte> new_data, const DiffOptions &options,
							const DiffLayout &layout, const Predicted *predicted,
							std::vector<Copy> *found)
{
	const std::span<const std::byte> source_data = predicted != nullptr ? predicted->old_prime : old_data;
	if (options.level < 1 || options.level > ZSTD_maxCLevel()) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, "the compression level is out of range"));
	}
	if (std::cmp_less(options.window_log, kMinWindowLog) || std::cmp_greater(options.window_log, kMaxWindowLog)) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the window log is out of range"));
	}
	if (options.threads < 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
	}
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	const bool defer_workers = old_data.size() <= kDeferWorkers && new_data.size() <= kDeferWorkers;
	const unsigned requested_workers = thread_count(options.threads);
	Workers workers(defer_workers ? 1U : requested_workers);
	std::vector<Copy> copies =
		find_copies(source_data, new_data, workers, options, defer_workers ? requested_workers : 1U);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	std::expected<std::vector<std::byte>, Error> patch =
		encode(source_data, new_data, copies,
		       {.level = options.level,
			.window_log = options.window_log,
			.threads = workers.count(),
			.memory_budget = options.memory_budget,
			.chunk_size = layout.chunk_size},
		       predicted != nullptr ? &predicted->encoding : nullptr);
	if (!patch) {
		return patch;
	}

	std::expected<void, Error> applied;
	{
		SpanSource source{*patch};
		Compare compare{new_data};
		ApplyOptions check;
		check.memory_limit = std::numeric_limits<std::uint64_t>::max();
		check.verify_old = false;
		check.stop = options.stop;
		ApplyThreads threads = apply_threads(patch->size());
		threads.finder = std::min(threads.finder, requested_workers);
		SpanOld old_file{old_data};
		applied = layout.check_buffers
				  ? apply_buffered(old_reader(old_file), patch_reader(source), writer(compare), check,
						   threads, *layout.check_buffers)
				  : apply_in_memory(old_data, patch_reader(source), writer(compare), check, threads);
	}
	if (!applied) {
		if (applied.error().code == ErrorCode::kCancelled) {
			return std::unexpected(std::move(applied.error()));
		}
		return std::unexpected(
			make_error(ErrorCode::kNewMismatch, 0, "the patch does not rebuild the new file"));
	}
	if (found != nullptr) {
		*found = std::move(copies);
	}
	return patch;
}

std::expected<std::vector<std::byte>, Error> executable_patch(std::span<const std::byte> old_data,
							      std::span<const std::byte> new_data,
							      std::span<const Block> map, const DiffOptions &options,
							      const DiffLayout &layout, std::vector<Copy> *found)
{
	ExeFile old_file(old_data);
	TableBudget budget;
	std::expected<Image, ImageError> image = std::unexpected(ImageError::kUnknownFormat);
	{
		image = parse_image(old_file, budget);
	}
	if (!image) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the old file is not an executable"));
	}
	std::vector<std::byte> taken(static_cast<std::size_t>(taken_bytes(old_data.size())));
	std::vector<OverlayField> overlay;
	Workers workers(thread_count(options.threads));
	{
		if (!predict(*image, old_file, map, taken, budget, std::numeric_limits<std::uint64_t>::max(), overlay,
			     &workers)) {
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
		}
	}
	taken = {};
	std::vector<std::byte> old_prime;
	{
		old_prime.assign(old_data.begin(), old_data.end());
		apply_overlay(overlay, 0, old_prime);
	}
	std::vector<std::byte> map_bytes;
	encode_map(map, map_bytes);
	const Predicted predicted{.old_prime = old_prime,
				  .encoding = {.group = {.format = static_cast<std::uint64_t>(image->format),
							 .map_blocks = map.size(),
							 .overlay_fields = overlay.size(),
							 .table_entries = budget.used()},
					       .map = map_bytes,
					       .old_hash = hash_of(old_data)}};
	return make_patch(old_data, new_data, options, layout, &predicted, found);
}

// Keeps the smallest of the general patch and, for executables, the executable-aware candidates, the earlier on a
// tie. Each candidate's map comes from votes over the copies of the patch before it. A general patch under a
// thousandth of new leaves too little to gain for the candidates' diffs to pay off.
std::expected<std::vector<std::byte>, Error> best_patch(std::span<const std::byte> old_data,
							std::span<const std::byte> new_data, const DiffOptions &options,
							const DiffLayout &layout)
{
	constexpr int kCandidates = 2;
	constexpr std::uint64_t kSkipBelow = 1000;
	std::vector<Copy> copies;
	std::expected<std::vector<std::byte>, Error> best =
		make_patch(old_data, new_data, options, layout, nullptr, &copies);
	if (!best || !options.executable_aware || best->size() * kSkipBelow < new_data.size()) {
		return best;
	}
	std::expected<Image, ImageError> old_image = std::unexpected(ImageError::kUnknownFormat);
	std::expected<Image, ImageError> new_image = std::unexpected(ImageError::kUnknownFormat);
	{
		old_image = parse_image(old_data);
		new_image = parse_image(new_data);
	}
	if (!old_image || !new_image || old_image->format != new_image->format) {
		return best;
	}
	Workers workers(thread_count(options.threads));
	std::vector<Reference> old_refs;
	{
		old_refs = find_references(*old_image, old_data, &workers);
	}
	for (int candidate = 0; candidate < kCandidates; ++candidate) {
		std::vector<Block> map;
		{
			map = vote_map(*new_image, new_data, old_refs, entry_copies(copies, layout.chunk_size));
		}
		std::expected<std::vector<std::byte>, Error> patch =
			executable_patch(old_data, new_data, map, options, layout, &copies);
		if (!patch) {
			return patch;
		}
		if (patch->size() < best->size()) {
			best = std::move(patch);
		}
	}
	return best;
}

} // namespace

std::expected<std::vector<std::byte>, Error> diff(std::span<const std::byte> old_data,
						  std::span<const std::byte> new_data, const DiffOptions &options,
						  const DiffLayout &layout) noexcept
{
	try {
		return best_patch(old_data, new_data, options, layout);
	} catch (const std::exception &) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
}

std::expected<std::vector<std::byte>, Error> diff_executable(std::span<const std::byte> old_data,
							     std::span<const std::byte> new_data,
							     std::span<const Block> map, const DiffOptions &options,
							     const DiffLayout &layout) noexcept
{
	try {
		return executable_patch(old_data, new_data, map, options, layout, nullptr);
	} catch (const std::exception &) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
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
