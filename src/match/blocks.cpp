#include "match/blocks.hpp"
#include "match/grams.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "match/matcher.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint64_t kMultiplier = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kMixer = 0xC2B2AE3D27D4EB4FULL;
// New is scanned in chunks of a fixed size, so the copies do not depend on the thread count.
constexpr std::size_t kScanChunk = std::size_t{1} << 20;
constexpr std::size_t kHashGroup = 1024;
constexpr std::uint32_t kNone = ~std::uint32_t{0};
constexpr std::uint8_t kCollinearMinCount = 16;
constexpr std::uint64_t kMinOldFragment = 16;
constexpr std::size_t kPackPiece = std::size_t{256} << 10;
// 4 MiB: executables align their segments to 2 MiB at most.
constexpr std::uint64_t kLongRun = 4096;

std::uint64_t byte_at(std::span<const std::byte> data, std::size_t at) noexcept
{
	return static_cast<std::uint64_t>(data[at]);
}

constexpr std::uint64_t power(std::size_t exponent) noexcept
{
	std::uint64_t result = 1;
	for (std::size_t i = 0; i < exponent; ++i) {
		result *= kMultiplier;
	}
	return result;
}

// The polynomial hash of a block, evaluated as kLanes independent chains so the multiplies overlap; the lanes join
// into the same value a single chain would give, which the rolling update in scan_chunk continues.
std::uint64_t hash_block(std::span<const std::byte> data, std::size_t at) noexcept
{
	constexpr std::size_t kLanes = 8;
	constexpr std::size_t kLane = kBlockSize / kLanes;
	constexpr std::uint64_t kLanePower = power(kLane);
	std::uint64_t lanes[kLanes] = {};
	for (std::size_t i = 0; i < kLane; ++i) {
		for (std::size_t lane = 0; lane < kLanes; ++lane) {
			lanes[lane] = (lanes[lane] * kMultiplier) + byte_at(data, at + (lane * kLane) + i);
		}
	}
	std::uint64_t hash = 0;
	for (const std::uint64_t lane : lanes) {
		hash = (hash * kLanePower) + lane;
	}
	return hash;
}

// The aligned blocks of old by hash; the first block wins when two share a hash.
class BlockTable {
public:
	struct Entry {
		std::uint32_t block = kNone;
		bool repeated = false;
	};

	BlockTable(std::span<const std::byte> old_data, Workers &workers, Release release)
	{
		const std::size_t count = old_data.size() / kBlockSize;
		std::vector<std::uint64_t> hashes(count);
		workers.run((count + kHashGroup - 1) / kHashGroup, [&](std::size_t group) {
			const std::size_t end = std::min(count, (group + 1) * kHashGroup);
			for (std::size_t block = group * kHashGroup; block < end; ++block) {
				hashes[block] = hash_block(old_data, block * kBlockSize);
			}
			if (release != nullptr) {
				release(old_data.subspan(group * kHashGroup * kBlockSize,
							 (end - (group * kHashGroup)) * kBlockSize));
			}
		});
		unsigned bits = 1;
		while ((std::size_t{1} << bits) < 2 * count) {
			++bits;
		}
		shift_ = 64 - bits;
		mask_ = (std::size_t{1} << bits) - 1;
		keys_.assign(mask_ + 1, 0);
		values_.assign(mask_ + 1, kNone);
		counts_.assign(mask_ + 1, 0);
		const unsigned present_bits = std::clamp(bits + 5, 16U, 23U);
		present_shift_ = 64 - present_bits;
		present_.assign((std::size_t{1} << present_bits) / 64, 0);
		for (std::size_t block = 0; block < count; ++block) {
			const std::size_t bit = present_index(hashes[block]);
			present_[bit / 64] |= std::uint64_t{1} << (bit % 64);
			std::size_t slot = index(hashes[block]);
			while (values_[slot] != kNone && keys_[slot] != hashes[block]) {
				slot = (slot + 1) & mask_;
			}
			if (values_[slot] == kNone) {
				keys_[slot] = hashes[block];
				values_[slot] = static_cast<std::uint32_t>(block);
				counts_[slot] = 1;
			} else if (counts_[slot] < kCollinearMinCount) {
				++counts_[slot];
			}
		}
	}

	Entry find(std::uint64_t hash) const noexcept
	{
		const std::size_t bit = present_index(hash);
		if (((present_[bit / 64] >> (bit % 64)) & 1U) == 0) {
			return {};
		}
		for (std::size_t slot = index(hash);; slot = (slot + 1) & mask_) {
			if (values_[slot] == kNone) {
				return {};
			}
			if (keys_[slot] == hash) {
				return {values_[slot], counts_[slot] >= kCollinearMinCount};
			}
		}
	}

private:
	std::size_t index(std::uint64_t hash) const noexcept
	{
		return static_cast<std::size_t>((hash * kMixer) >> shift_);
	}

	std::size_t present_index(std::uint64_t hash) const noexcept
	{
		return static_cast<std::size_t>((hash * kMixer) >> present_shift_);
	}

	std::vector<std::uint64_t> keys_;
	std::vector<std::uint32_t> values_;
	std::vector<std::uint8_t> counts_;
	// Most positions of new match no block of old, and a bit per hash answers them without probing the table.
	std::vector<std::uint64_t> present_;
	unsigned shift_ = 0;
	unsigned present_shift_ = 0;
	std::size_t mask_ = 0;
};

void scan_chunk(std::span<const std::byte> old_data, std::span<const std::byte> new_data, const BlockTable &table,
		std::size_t begin, std::size_t end, std::vector<Copy> &out)
{
	constexpr std::uint64_t kPower = power(kBlockSize - 1);
	if (end - begin < kBlockSize) {
		return;
	}
	std::size_t pos = begin;
	std::size_t last_end = begin;
	std::size_t last_old_end = begin;
	std::uint64_t hash = hash_block(new_data, pos);
	for (;;) {
		const BlockTable::Entry hit = table.find(hash);
		if (hit.block != kNone) {
			std::size_t old_pos = 0;
			bool matched = false;
			bool used_collinear = false;
			const std::size_t advance = pos - last_end;
			// On heavily repeated non-zero blocks (hash != 0), prefer the collinear continuation so
			// periodic data stays on one stream without stripping rare duplicate blocks from packed old.
			if (hit.repeated && hash != 0 && last_old_end <= old_data.size() &&
			    advance <= old_data.size() - last_old_end &&
			    old_data.size() - (last_old_end + advance) >= kBlockSize &&
			    std::memcmp(&old_data[last_old_end + advance], &new_data[pos], kBlockSize) == 0) {
				old_pos = last_old_end + advance;
				matched = true;
				used_collinear = true;
			} else {
				old_pos = static_cast<std::size_t>(hit.block) * kBlockSize;
				matched = std::memcmp(&old_data[old_pos], &new_data[pos], kBlockSize) == 0;
			}
			if (matched) {
				std::size_t start_new = pos;
				std::size_t start_old = old_pos;
				while (start_new > last_end && start_old > 0 &&
				       old_data[start_old - 1] == new_data[start_new - 1]) {
					--start_new;
					--start_old;
				}
				const std::size_t end_old = old_pos + kBlockSize;
				const std::size_t end_new =
					pos + kBlockSize +
					common_prefix(old_data.subspan(end_old),
						      new_data.subspan(pos + kBlockSize, end - pos - kBlockSize));
				out.push_back({start_new, start_old, end_new - start_new});
				last_end = end_new;
				last_old_end = start_old + (end_new - start_new);
				// Continue a repeated collinear stream across isolated 1-byte edits only when the
				// stream resumes for at least a full block, so shifted tables stay untouched.
				if (used_collinear) {
					constexpr std::size_t kMaxEdits = 4;
					constexpr std::size_t kMinPiece = 16;
					std::array<Copy, kMaxEdits> pending{};
					for (;;) {
						std::size_t cur_new = last_end;
						std::size_t cur_old = last_old_end;
						std::size_t count = 0;
						std::size_t total = 0;
						while (count < kMaxEdits && cur_new + 1 < end &&
						       cur_old + 1 < old_data.size() &&
						       old_data[cur_old] != new_data[cur_new]) {
							++cur_new;
							++cur_old;
							const std::size_t run =
								common_prefix(old_data.subspan(cur_old),
									      new_data.subspan(cur_new, end - cur_new));
							if (run < kMinPiece) {
								count = 0;
								break;
							}
							pending[count++] = {cur_new, cur_old, run};
							cur_new += run;
							cur_old += run;
							total += run;
							if (total >= kBlockSize) {
								break;
							}
						}
						if (count == 0 || total < kBlockSize) {
							break;
						}
						for (std::size_t i = 0; i < count; ++i) {
							out.push_back(pending[i]);
						}
						last_end = cur_new;
						last_old_end = cur_old;
					}
				}
				pos = last_end;
				if (pos + kBlockSize > end) {
					return;
				}
				hash = hash_block(new_data, pos);
				continue;
			}
		}
		if (pos + kBlockSize >= end) {
			return;
		}
		hash = ((hash - (byte_at(new_data, pos) * kPower)) * kMultiplier) + byte_at(new_data, pos + kBlockSize);
		++pos;
	}
}

template<bool IsNew> std::vector<Copy> map_segments(const std::vector<Copy> &copies, std::span<const Segment> segments)
{
	std::vector<Copy> out;
	out.reserve(copies.size());
	std::size_t s = 0;
	for (Copy copy : copies) {
		if (copy.length == 0) {
			continue;
		}
		const std::uint64_t begin = IsNew ? copy.new_pos : copy.old_pos;
		while (begin >= segments[s].packed + segments[s].length) {
			++s;
		}
		// Starts are sorted, but old ranges can overlap. Crossing a segment in this copy must not move the
		// next copy's starting cursor past the segment that contains its first byte.
		std::size_t current = s;
		while (copy.length > 0) {
			const std::uint64_t pos = IsNew ? copy.new_pos : copy.old_pos;
			while (pos >= segments[current].packed + segments[current].length) {
				++current;
			}
			const Segment &segment = segments[current];
			const std::uint64_t take = std::min(segment.packed + segment.length - pos, copy.length);
			Copy piece = copy;
			piece.length = take;
			(IsNew ? piece.new_pos : piece.old_pos) = segment.real + (pos - segment.packed);
			out.push_back(piece);
			copy.new_pos += take;
			copy.old_pos += take;
			copy.length -= take;
		}
	}
	return out;
}

// The parts of data outside the sorted, merged ranges, keeping fragments of at least minimum bytes.
std::vector<Segment> gaps(std::uint64_t size, const Ranges &ranges, std::uint64_t minimum)
{
	std::vector<Segment> segments;
	std::uint64_t at = 0;
	std::uint64_t packed = 0;
	const auto gap = [&](std::uint64_t end) {
		if (end - at >= minimum) {
			segments.push_back({packed, at, end - at});
			packed += end - at;
		}
	};
	for (const auto &[begin, end] : ranges) {
		gap(begin);
		at = end;
	}
	gap(size);
	return segments;
}

std::uint64_t packed_size(std::span<const Segment> segments) noexcept
{
	return segments.empty() ? 0 : segments.back().packed + segments.back().length;
}

// Copies the bytes of the segments that fall into one piece of the packed buffer.
void copy_piece(std::span<const std::byte> data, std::span<const Segment> segments, std::byte *packed,
		std::size_t piece)
{
	const std::uint64_t begin = piece * kPackPiece;
	const std::uint64_t end = std::min(begin + kPackPiece, packed_size(segments));
	auto segment = std::ranges::upper_bound(segments, begin, {}, &Segment::packed) - 1;
	for (; segment != segments.end() && segment->packed < end; ++segment) {
		const std::uint64_t from = std::max(begin, segment->packed);
		const std::uint64_t to = std::min(end, segment->packed + segment->length);
		std::memcpy(packed + from, &data[static_cast<std::size_t>(segment->real + (from - segment->packed))],
			    static_cast<std::size_t>(to - from));
	}
}

void merge(Ranges &ranges)
{
	std::ranges::sort(ranges);
	std::size_t kept = 0;
	for (std::size_t i = 1; i < ranges.size(); ++i) {
		if (ranges[i].first <= ranges[kept].second) {
			ranges[kept].second = std::max(ranges[kept].second, ranges[i].second);
		} else {
			ranges[++kept] = ranges[i];
		}
	}
	ranges.resize(std::min(ranges.size(), kept + 1));
}

// The random-looking kilobytes of old's segments that share no string of ten bytes with new, nor lie within 256 bytes
// of one that they share, as ranges in order. Compressed files are full of them, and sorting and
// searching them takes most of a diff's time. None when they are too few to matter.
Ranges unused_noise(std::span<const std::byte> old_data, std::span<const Segment> old_segments,
		    std::span<const std::byte> new_view, Workers &workers)
{
	constexpr std::uint64_t kBlock = 1024;
	constexpr std::uint64_t kMargin = 256;
	constexpr std::uint64_t kSpacing = 64 * kBlock;
	constexpr std::uint64_t kLeast = std::uint64_t{1} << 20U;
	constexpr std::uint64_t kShare = 8;
	const std::uint64_t size = packed_size(old_segments);
	if (size < kLeast) {
		return {};
	}
	std::uint64_t samples = 0;
	std::uint64_t random = 0;
	for (const Segment &segment : old_segments) {
		for (std::uint64_t at = 0; at + kBlock <= segment.length; at += kSpacing) {
			++samples;
			random += static_cast<std::uint64_t>(
				starts_random(old_data.subspan(static_cast<std::size_t>(segment.real + at))));
		}
	}
	if (random * kShare < samples || random == 0) {
		return {};
	}
	Grams grams(new_view.size());
	grams.add(new_view, workers);
	const auto shares = [&](std::uint64_t begin, std::uint64_t end) {
		// A string of ten bytes holds five of the filter's in a row. Fewer are often chance.
		constexpr unsigned kRow = 10 - Grams::kLength + 1;
		constexpr std::uint64_t kBatch = 32;
		end = std::min<std::uint64_t>(end, old_data.size() - Grams::kRead);
		unsigned row = 0;
		for (; begin < end; begin += kBatch) {
			const std::byte *const at = &old_data[static_cast<std::size_t>(begin)];
			const auto count = static_cast<std::size_t>(std::min(kBatch, end - begin));
			for (std::size_t i = 0; i < count; ++i) {
				grams.prefetch(at + i);
			}
			for (std::size_t i = 0; i < count; ++i) {
				row = grams.holds(at + i) ? row + 1 : 0;
				if (row == kRow) {
					return true;
				}
			}
		}
		return false;
	};
	std::vector<Ranges> found(static_cast<std::size_t>((size + kPackPiece - 1) / kPackPiece));
	workers.run(found.size(), [&](std::size_t piece) {
		const std::uint64_t begin = piece * kPackPiece;
		const std::uint64_t end = std::min(begin + kPackPiece, size);
		auto segment = std::ranges::upper_bound(old_segments, begin, {}, &Segment::packed) - 1;
		for (; segment != old_segments.end() && segment->packed < end; ++segment) {
			const std::uint64_t first = segment->real;
			const std::uint64_t last = segment->real + segment->length;
			std::uint64_t at = first + (std::max(begin, segment->packed) - segment->packed);
			const std::uint64_t stop =
				first + (std::min(end, segment->packed + segment->length) - segment->packed);
			for (; at + kBlock <= stop; at += kBlock) {
				if (!starts_random(old_data.subspan(static_cast<std::size_t>(at))) ||
				    shares(at - std::min(kMargin, at - first), std::min(at + kBlock + kMargin, last))) {
					continue;
				}
				if (!found[piece].empty() && found[piece].back().second == at) {
					found[piece].back().second += kBlock;
				} else {
					found[piece].emplace_back(at, at + kBlock);
				}
			}
		}
	});
	Ranges ranges;
	for (const Ranges &part : found) {
		ranges.insert(ranges.end(), part.begin(), part.end());
	}
	return ranges;
}

// The aligned blocks of old inside runs of at least kLongRun equal blocks, all but the first and last of each run, as
// ranges in order. A search finds anything they hold at the ends of their run, but a shorter run, such as the padding
// between an executable's segments, often lies inside a copy that would break where it is left out.
Ranges repeated_blocks(std::span<const std::byte> old_data, Workers &workers)
{
	const std::size_t count = old_data.size() / kBlockSize;
	if (count < 3) {
		return {};
	}
	const auto same = [&](std::size_t a) {
		return std::memcmp(&old_data[a * kBlockSize], &old_data[(a + 1) * kBlockSize], kBlockSize) == 0;
	};
	const std::size_t groups = (count + kHashGroup - 1) / kHashGroup;
	std::vector<Ranges> found(groups);
	workers.run(groups, [&](std::size_t group) {
		const std::size_t first = std::max<std::size_t>(1, group * kHashGroup);
		const std::size_t last = std::min(count - 1, (group + 1) * kHashGroup);
		bool after_equal = first < last && same(first - 1);
		for (std::size_t block = first; block < last; ++block) {
			const bool before_equal = after_equal;
			after_equal = same(block);
			if (before_equal && after_equal) {
				const std::uint64_t begin = std::uint64_t{block} * kBlockSize;
				if (!found[group].empty() && found[group].back().second == begin) {
					found[group].back().second += kBlockSize;
				} else {
					found[group].emplace_back(begin, begin + kBlockSize);
				}
			}
		}
	});
	Ranges ranges;
	for (const auto &part : found) {
		for (const auto &range : part) {
			if (!ranges.empty() && ranges.back().second == range.first) {
				ranges.back().second = range.second;
			} else {
				ranges.push_back(range);
			}
		}
	}
	std::erase_if(ranges, [](const std::pair<std::uint64_t, std::uint64_t> &range) {
		return range.second - range.first < (kLongRun - 2) * kBlockSize;
	});
	return ranges;
}

// The runs of a block or more of old's packed view that repeat bytes well before them, as ranges in order. A search finds
// what they hold in the bytes they repeat, and text that repeats takes the longest to sort. None when they are under a
// quarter of the view, where the copies they break up cost more than the time they save is worth.
Ranges repeated_runs(std::span<const std::byte> view, Workers &workers)
{
	constexpr std::size_t kLeast = std::size_t{16} << 20;
	constexpr std::size_t kShare = 4;
	// Leaving out runs that repeat what lies just before them would break copies of periodic data into periods.
	constexpr std::size_t kApart = std::size_t{1} << 20;
	if (view.size() < kLeast) {
		return {};
	}
	const BlockTable table(view, workers, nullptr);
	std::vector<Ranges> found((view.size() + kScanChunk - 1) / kScanChunk);
	workers.run(found.size(), [&](std::size_t chunk) {
		constexpr std::uint64_t kPower = power(kBlockSize - 1);
		std::size_t pos = chunk * kScanChunk;
		const std::size_t end = std::min(view.size(), pos + kScanChunk);
		if (end - pos < kBlockSize) {
			return;
		}
		std::size_t last_end = pos;
		std::uint64_t hash = hash_block(view, pos);
		for (;;) {
			const BlockTable::Entry hit = table.find(hash);
			const std::size_t from = hit.block * kBlockSize;
			if (hit.block != kNone && from + kApart <= pos &&
			    std::memcmp(&view[from], &view[pos], kBlockSize) == 0) {
				const std::size_t length =
					kBlockSize +
					common_prefix(view.subspan(from + kBlockSize, kApart - kBlockSize),
						      view.subspan(pos + kBlockSize, end - pos - kBlockSize));
				std::size_t before = 0;
				while (before < pos - last_end && before < from &&
				       view[from - before - 1] == view[pos - before - 1]) {
					++before;
				}
				found[chunk].emplace_back(pos - before, pos + length);
				last_end = pos + length;
				pos = last_end;
				if (pos + kBlockSize > end) {
					return;
				}
				hash = hash_block(view, pos);
				continue;
			}
			if (pos + kBlockSize >= end) {
				return;
			}
			hash = ((hash - (byte_at(view, pos) * kPower)) * kMultiplier) + byte_at(view, pos + kBlockSize);
			++pos;
		}
	});
	Ranges ranges;
	std::uint64_t total = 0;
	for (const Ranges &part : found) {
		for (const auto &[begin, end] : part) {
			ranges.emplace_back(begin, end);
			total += end - begin;
		}
	}
	return total < view.size() / kShare ? Ranges{} : ranges;
}

} // namespace

std::vector<Copy> match_blocks(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       Workers &workers, Release release, std::span<const Copy> known)
{
	std::vector<Copy> copies;
	if (old_data.size() < kBlockSize || new_data.size() < kBlockSize) {
		return {known.begin(), known.end()};
	}
	const BlockTable table(old_data, workers, release);
	const std::size_t chunks = (new_data.size() + kScanChunk - 1) / kScanChunk;
	std::vector<std::vector<Copy>> found(chunks);
	workers.run(chunks, [&](std::size_t chunk) {
		const std::size_t begin = chunk * kScanChunk;
		const std::size_t end = std::min(new_data.size(), begin + kScanChunk);
		std::size_t at = begin;
		auto next = std::ranges::upper_bound(known, begin, {},
						     [](const Copy &copy) { return copy.new_pos + copy.length; });
		for (; next != known.end() && next->new_pos < end; ++next) {
			if (next->new_pos > at) {
				scan_chunk(old_data, new_data, table, at, next->new_pos, found[chunk]);
			}
			at = std::min<std::size_t>(end, next->new_pos + next->length);
		}
		scan_chunk(old_data, new_data, table, at, end, found[chunk]);
		if (release != nullptr) {
			release(new_data.subspan(begin, end - begin));
			for (const Copy &copy : found[chunk]) {
				release(old_data.subspan(copy.old_pos, copy.length));
			}
		}
	});
	const auto add = [&](const Copy &copy) {
		if (!copies.empty() && copies.back().new_pos + copies.back().length == copy.new_pos &&
		    copies.back().old_pos + copies.back().length == copy.old_pos) {
			copies.back().length += copy.length;
		} else {
			copies.push_back(copy);
		}
	};
	auto next = known.begin();
	for (const std::vector<Copy> &part : found) {
		for (const Copy &copy : part) {
			for (; next != known.end() && next->new_pos < copy.new_pos; ++next) {
				add(*next);
			}
			add(copy);
		}
	}
	std::for_each(next, known.end(), add);
	return copies;
}

Packed pack(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::span<const Copy> blocks,
	    Workers &workers, std::uint64_t most, CopyEnds ends)
{
	const auto index_bytes = [](std::uint64_t old_size) {
		return old_size * (old_size <= std::uint64_t{std::numeric_limits<std::int32_t>::max()} ? 4U : 8U);
	};
	Packed packed;
	const Ranges repeated = repeated_blocks(old_data, workers);
	// What old's view leaves out when it keeps so many bytes at either end of each block copy.
	const auto left_out = [&](std::uint64_t end) {
		Ranges ranges = repeated;
		for (const Copy &block : blocks) {
			if (block.length > 2 * end) {
				ranges.emplace_back(block.old_pos + end, block.old_pos + block.length - end);
			}
		}
		merge(ranges);
		return ranges;
	};
	Ranges old_ranges = left_out(0);
	if (ends.most != 0 && !blocks.empty()) {
		const std::uint64_t left = packed_size(gaps(old_data.size(), old_ranges, kMinOldFragment));
		old_ranges = left_out(std::min(ends.most, std::max(left / 8, ends.room) / (2 * blocks.size())));
	}
	Ranges new_ranges;
	for (const Copy &block : blocks) {
		new_ranges.emplace_back(block.new_pos, block.new_pos + block.length);
	}
	packed.old_segments = gaps(old_data.size(), old_ranges, kMinOldFragment);
	packed.new_segments = gaps(new_data.size(), new_ranges, 1);
	const auto new_size = static_cast<std::size_t>(packed_size(packed.new_segments));
	const auto too_large = [&](std::uint64_t old_size) {
		const std::uint64_t copied = (old_ranges.empty() ? 0 : old_size) + (blocks.empty() ? 0 : new_size);
		return copied + index_bytes(old_size) > most;
	};
	if (too_large(packed_size(packed.old_segments))) {
		return {};
	}
	const auto gather = [&](std::span<const std::byte> data, std::span<const Segment> segments,
				std::unique_ptr<std::byte[]> &bytes) {
		const auto size = static_cast<std::size_t>(packed_size(segments));
		bytes = std::make_unique_for_overwrite<std::byte[]>(size);
		workers.run((size + kPackPiece - 1) / kPackPiece,
			    [&](std::size_t piece) { copy_piece(data, segments, bytes.get(), piece); });
		return std::span<const std::byte>{bytes.get(), size};
	};
	packed.new_view = blocks.empty() ? new_data : gather(new_data, packed.new_segments, packed.new_bytes);
	const bool filter_fits = (blocks.empty() ? 0 : new_size) + Grams::memory(new_size) <= most;
	const Ranges unused = filter_fits ? unused_noise(old_data, packed.old_segments, packed.new_view, workers)
					  : Ranges{};
	if (!unused.empty()) {
		old_ranges.insert(old_ranges.end(), unused.begin(), unused.end());
		merge(old_ranges);
		packed.old_segments = gaps(old_data.size(), old_ranges, kMinOldFragment);
	}
	packed.old_view = old_ranges.empty() ? old_data : gather(old_data, packed.old_segments, packed.old_bytes);
	if (const Ranges repeats = repeated_runs(packed.old_view, workers); !repeats.empty()) {
		for (auto [begin, end] : repeats) {
			auto segment = std::ranges::upper_bound(packed.old_segments, begin, {}, &Segment::packed) - 1;
			for (; begin < end; ++segment) {
				const std::uint64_t length = std::min(end, segment->packed + segment->length) - begin;
				const std::uint64_t real = segment->real + (begin - segment->packed);
				old_ranges.emplace_back(real, real + length);
				begin += length;
			}
		}
		merge(old_ranges);
		packed.old_segments = gaps(old_data.size(), old_ranges, kMinOldFragment);
		packed.old_view = gather(old_data, packed.old_segments, packed.old_bytes);
	}
	const auto place = [&](std::uint64_t old_pos) {
		const auto segment = std::ranges::upper_bound(packed.old_segments, old_pos, {},
							      [](const Segment &s) { return s.real + s.length; });
		return segment == packed.old_segments.end()
			       ? packed.old_view.size()
			       : segment->packed + (std::max(old_pos, segment->real) - segment->real);
	};
	std::uint64_t taken = 0;
	packed.seams.reserve(2 * blocks.size());
	for (const Copy &block : blocks) {
		const std::uint64_t new_pos = block.new_pos - taken;
		packed.seams.push_back({.new_pos = new_pos, .old_pos = place(block.old_pos)});
		packed.seams.push_back({.new_pos = new_pos, .old_pos = place(block.old_pos + block.length)});
		taken += block.length;
	}
	if (old_ranges.empty()) {
		packed.old_segments.clear();
	}
	if (blocks.empty()) {
		packed.new_segments.clear();
	}
	return packed;
}

std::vector<Copy> unpack(std::vector<Copy> copies, const Packed &packed, std::span<const Copy> blocks,
			 std::span<const std::byte> old_data, std::span<const std::byte> new_data)
{
	if (!packed.new_segments.empty()) {
		copies = map_segments<true>(copies, packed.new_segments);
	}
	if (!packed.old_segments.empty()) {
		std::ranges::sort(copies, {}, &Copy::old_pos);
		copies = map_segments<false>(copies, packed.old_segments);
	}
	copies.insert(copies.end(), blocks.begin(), blocks.end());
	std::ranges::sort(copies, {}, &Copy::new_pos);
	link_collinear(copies, old_data, new_data);
	return copies;
}

} // namespace weld::detail
