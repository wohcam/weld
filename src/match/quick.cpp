#include "match/quick.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"
#include "match/matcher.hpp"
#include "match/samples.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <vector>
#endif

namespace weld::detail {
namespace {

// The search looks at new in blocks of these sizes, so its copies do not depend on the number of threads.
constexpr std::size_t kRunBlock = std::size_t{1} << 20;
constexpr std::size_t kPieceBlock = std::size_t{64} << 10;

template<class Index>
SampledRuns find_runs(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::size_t least,
		      Workers &workers)
{
	constexpr unsigned kSpacing = 7;
	const SampleIndex<Index> index(old_data, {{0, old_data.size()}}, kSpacing, KeySize::kLong, workers);
	std::vector<SampledRuns> found((new_data.size() + kRunBlock - 1) / kRunBlock);
	workers.run(found.size(), [&](std::size_t block) {
		const std::size_t begin = block * kRunBlock;
		found[block] = match_runs(old_data, index, new_data, begin,
					  std::min(new_data.size(), begin + kRunBlock), kSpacing, least);
	});
	SampledRuns runs;
	std::vector<Copy> &copies = runs.copies;
	for (const SampledRuns &part : found) {
		runs.complete = runs.complete && part.complete;
		for (const Copy &run : part.copies) {
			if (!copies.empty() && copies.back().new_pos + copies.back().length == run.new_pos &&
			    copies.back().old_pos + copies.back().length == run.old_pos) {
				copies.back().length += run.length;
			} else {
				copies.push_back(run);
			}
		}
	}
	return runs;
}

// The stretches of old of at least a key's bytes that no run reads.
Ranges unread(std::uint64_t old_size, std::span<const Copy> runs)
{
	Ranges read;
	read.reserve(runs.size() + 1);
	for (const Copy &run : runs) {
		read.emplace_back(run.old_pos, run.old_pos + run.length);
	}
	std::ranges::sort(read);
	read.emplace_back(old_size, old_size);
	Ranges out;
	std::uint64_t at = 0;
	for (const auto &[begin, end] : read) {
		if (begin >= at + static_cast<std::uint64_t>(KeySize::kShort)) {
			out.emplace_back(at, begin);
		}
		at = std::max(at, end);
	}
	return out;
}

// The bytes of new between the runs, laid end to end in blocks.
std::vector<std::vector<Piece>> pieces_between(std::uint64_t new_size, std::span<const Copy> runs)
{
	std::vector<std::vector<Piece>> blocks;
	std::size_t used = kPieceBlock;
	Copy before;
	const auto fill_to = [&](std::uint64_t end) {
		std::uint64_t at = before.new_pos + before.length;
		std::uint64_t old_pos = before.old_pos + before.length;
		while (at < end) {
			if (used == kPieceBlock) {
				blocks.emplace_back();
				used = 0;
			}
			const auto length =
				static_cast<std::size_t>(std::min<std::uint64_t>(kPieceBlock - used, end - at));
			blocks.back().push_back({.at = used, .length = length, .new_pos = at, .old_pos = old_pos});
			used += length;
			at += length;
			old_pos += length;
		}
	};
	for (const Copy &run : runs) {
		fill_to(run.new_pos);
		before = run;
	}
	fill_to(new_size);
	return blocks;
}

template<class Index>
std::vector<Copy> search(std::span<const std::byte> old_data, std::span<const std::byte> new_data, Workers &workers,
			 const std::stop_token &stop)
{
	// Shorter runs are as often chance, and break up what the search between them looks at.
	constexpr std::size_t kLeastRun = 512;
	constexpr unsigned kSpacing = 3;
	constexpr unsigned kLargeSpacing = 6;
	constexpr std::uint64_t kMostSamples = 20'000'000;
	constexpr std::uint64_t kMostLargeSamples = std::uint64_t{1} << 26;
	const std::vector<Copy> runs = old_data.size() > kRunBlock
					       ? find_runs<Index>(old_data, new_data, kLeastRun, workers).copies
					       : std::vector<Copy>{};
	const Ranges parts = unread(old_data.size(), runs);
	std::uint64_t left = 0;
	for (const auto &[begin, end] : parts) {
		left += end - begin;
	}
	unsigned spacing = kSpacing;
	while (left >> spacing >= (spacing < kLargeSpacing ? kMostSamples : kMostLargeSamples)) {
		++spacing;
	}
	const std::vector<std::vector<Piece>> blocks = pieces_between(new_data.size(), runs);
	std::vector<std::vector<Copy>> found(blocks.size());
	if (left != 0 && !stop.stop_requested()) {
		const SampleIndex<Index> index(old_data, parts, spacing, KeySize::kShort, workers);
		std::atomic<std::size_t> next{0};
		workers.run(std::min<std::size_t>(workers.count(), blocks.size()), [&](std::size_t) {
			PieceScratch scratch;
			std::vector<std::byte> bytes;
			for (std::size_t b = next++; b < blocks.size() && !stop.stop_requested(); b = next++) {
				bytes.clear();
				for (const Piece &piece : blocks[b]) {
					const auto part =
						new_data.subspan(static_cast<std::size_t>(piece.new_pos), piece.length);
					bytes.insert(bytes.end(), part.begin(), part.end());
				}
				found[b] = match_pieces(old_data, index, bytes, blocks[b], spacing, scratch);
			}
		});
	}
	std::size_t count = runs.size();
	for (const std::vector<Copy> &part : found) {
		count += part.size();
	}
	std::vector<Copy> copies;
	copies.reserve(count);
	auto run = runs.begin();
	for (const std::vector<Copy> &part : found) {
		for (const Copy &copy : part) {
			while (run != runs.end() && run->new_pos < copy.new_pos) {
				copies.push_back(*run++);
			}
			copies.push_back(copy);
		}
	}
	copies.insert(copies.end(), run, runs.end());
	link_collinear(copies, old_data, new_data);
	return copies;
}

} // namespace

SampledRuns quick_runs(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::size_t least,
		       Workers &workers)
{
	return old_data.size() <= std::numeric_limits<std::uint32_t>::max()
		       ? find_runs<std::uint32_t>(old_data, new_data, least, workers)
		       : find_runs<std::uint64_t>(old_data, new_data, least, workers);
}

std::vector<Copy> quick_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       Workers &workers, const std::stop_token &stop)
{
	return old_data.size() <= std::numeric_limits<std::uint32_t>::max()
		       ? search<std::uint32_t>(old_data, new_data, workers, stop)
		       : search<std::uint64_t>(old_data, new_data, workers, stop);
}

} // namespace weld::detail
