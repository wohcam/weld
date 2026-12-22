#if WELD_CPU_X86_64
#include <immintrin.h>
#endif

#include "match/samples.hpp"

#include "core/cpu.hpp"
#include "core/parallel.hpp"
#include "match/grams.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <ranges>
#include <span>
#include <utility>
#include <vector>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define WELD_TARGET_AVX2 __attribute__((target("avx2")))
#else
#define WELD_TARGET_AVX2
#endif

namespace weld::detail {
namespace {

constexpr std::uint32_t kPick = 0x9E3779B1U;
// Long keys sample a run of one byte once in this many bytes of text.
constexpr std::size_t kFillSpacing = 4096;

template<class Word> Word load(const std::byte *at) noexcept
{
	Word word = 0;
	std::memcpy(&word, at, sizeof(word));
	if constexpr (std::endian::native == std::endian::big) {
		word = std::byteswap(word);
	}
	return word;
}

template<KeySize Key> std::uint32_t hash_key(const std::byte *at) noexcept
{
	constexpr std::array<std::uint64_t, 4> kFactors{0x9E3779B97F4A7C15ULL, 0xC2B2AE3D27D4EB4FULL,
							0x165667B19E3779F9ULL, 0xD6E8FEB86659FD93ULL};
	if constexpr (Key == KeySize::kShort) {
		return static_cast<std::uint32_t>((load<std::uint64_t>(at) * kFactors[0]) >> 32U);
	} else {
		std::uint64_t sum = 0;
		for (std::size_t i = 0; i < kFactors.size(); ++i) {
			sum += load<std::uint64_t>(at + (i * sizeof(std::uint64_t))) * kFactors[i];
		}
		return static_cast<std::uint32_t>(((sum ^ (sum >> 32U)) * kFactors[0]) >> 32U);
	}
}

// Whether the hash of the four bytes at a position picks it.
bool picks(const std::byte *at, unsigned spacing) noexcept
{
	return (load<std::uint32_t>(at) * kPick) >> (32 - spacing) == (1U << spacing) - 1;
}

bool starts_fill(const std::byte *at) noexcept
{
	return std::memcmp(at, at + 1, sizeof(std::uint32_t) - 1) == 0;
}

#if WELD_CPU_X86_64
constexpr std::size_t kLanes = 32;
// The bytes read from the first of kLanes positions on.
constexpr std::size_t kLanesRead = kLanes + 8;

// Which of the kLanes positions from at on their hashes pick.
WELD_TARGET_AVX2 std::uint32_t picks_of_lanes(const std::byte *at, unsigned spacing) noexcept
{
	const __m256i words = _mm256_setr_epi8(0, 1, 2, 3, 1, 2, 3, 4, 2, 3, 4, 5, 3, 4, 5, 6, 4, 5, 6, 7, 5, 6, 7, 8,
					       6, 7, 8, 9, 7, 8, 9, 10);
	const __m256i pick = _mm256_set1_epi32(static_cast<int>(kPick));
	const __m256i wanted = _mm256_set1_epi32(static_cast<int>((1U << spacing) - 1));
	const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(32 - spacing));
	std::uint32_t mask = 0;
	for (unsigned i = 0; i < kLanes; i += 8) {
		const __m256i bytes =
			_mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(at + i)));
		const __m256i hashes = _mm256_mullo_epi32(_mm256_shuffle_epi8(bytes, words), pick);
		const __m256i equal = _mm256_cmpeq_epi32(_mm256_srl_epi32(hashes, shift), wanted);
		mask |= static_cast<std::uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(equal))) << i;
	}
	return mask;
}
#endif

// Adds the samples of text, whose first byte is at base.
template<KeySize Key>
void scan(std::span<const std::byte> text, std::size_t base, unsigned spacing, std::vector<Sample> &out)
{
	constexpr auto kKey = static_cast<std::size_t>(Key);
	if (text.size() < kKey) {
		return;
	}
	const std::size_t count = text.size() - kKey + 1;
	std::size_t used = out.size();
	const auto room_for = [&](std::size_t more) {
		if (out.size() < used + more) {
			out.resize((2 * out.size()) + 1024);
		}
	};
	const auto add = [&](std::size_t at) {
		out[used++] = {.at = static_cast<std::uint32_t>(base + at), .hash = hash_key<Key>(&text[at])};
	};
	const auto fill_at = [&](std::size_t at) {
		return Key == KeySize::kLong && (base + at) % kFillSpacing == 0 &&
		       std::memcmp(&text[at], &text[at + 1], kKey - 1) == 0;
	};
	std::size_t at = 0;
#if WELD_CPU_X86_64
	if (cpu_features().avx2) {
		static_assert(kFillSpacing % kLanes == 0);
		for (; at + kLanes <= count && at + kLanesRead <= text.size(); at += kLanes) {
			std::uint32_t mask = picks_of_lanes(&text[at], spacing);
			room_for(kLanes + 1);
			if (fill_at(at)) {
				add(at);
			}
			for (; mask != 0; mask &= mask - 1) {
				const std::size_t pos = at + static_cast<std::size_t>(std::countr_zero(mask));
				if (!starts_fill(&text[pos])) {
					add(pos);
				}
			}
		}
	}
#endif
	for (; at < count; ++at) {
		room_for(1);
		if (fill_at(at) || (picks(&text[at], spacing) && !starts_fill(&text[at]))) {
			add(at);
		}
	}
	out.resize(used);
}

} // namespace

void take_samples(std::span<const std::byte> text, unsigned spacing, KeySize key, std::vector<Sample> &out)
{
	if (key == KeySize::kLong) {
		scan<KeySize::kLong>(text, 0, spacing, out);
		return;
	}
	// Compressed data shares little that is short, and looking for it takes as long as the rest of a search.
	constexpr std::size_t kStretch = std::size_t{16} << 10U;
	constexpr unsigned kNoiseSpacing = 6;
	for (std::size_t begin = 0; begin < text.size(); begin += kStretch) {
		const std::span<const std::byte> stretch = text.subspan(
			begin, std::min(kStretch + static_cast<std::size_t>(key) - 1, text.size() - begin));
		scan<KeySize::kShort>(stretch, begin,
				      starts_random(stretch) ? std::max(spacing, kNoiseSpacing) : spacing, out);
	}
}

template<class Index>
SampleIndex<Index>::SampleIndex(std::span<const std::byte> file, const Ranges &parts, unsigned spacing, KeySize key,
				Workers &workers)
{
	// An entry holds a sample's position in its piece of the file above the low bits of its slot. The high bits are
	// the partition the entry is filed under.
	constexpr unsigned kPieceBits = 20;
	constexpr unsigned kLowBits = 32 - kPieceBits;
	constexpr std::size_t kLow = std::size_t{1} << kLowBits;
	constexpr unsigned kMostBits = 24;
	std::uint64_t size = 0;
	for (const auto &[begin, end] : parts) {
		size += end - begin;
	}
	const unsigned bits = std::clamp(static_cast<unsigned>(std::bit_width(size >> spacing)), kLowBits, kMostBits);
	shift_ = 32 - bits;
	const std::size_t partitions = std::size_t{1} << (bits - kLowBits);
	const std::size_t pieces = (file.size() + (std::size_t{1} << kPieceBits) - 1) >> kPieceBits;
	std::vector<std::unique_ptr<std::uint32_t[]>> entries(pieces);
	// Where each partition's entries start in each piece's, and where the last one's end.
	const std::size_t stride = partitions + 1;
	const auto offsets = std::make_unique_for_overwrite<std::uint32_t[]>(pieces * stride);
	std::atomic<std::size_t> next{0};
	workers.run(std::min<std::size_t>(workers.count(), pieces), [&](std::size_t) {
		std::vector<Sample> samples;
		for (std::size_t p = next++; p < pieces; p = next++) {
			const std::uint64_t piece_begin = std::uint64_t{p} << kPieceBits;
			const std::uint64_t piece_end = piece_begin + (std::uint64_t{1} << kPieceBits);
			samples.clear();
			for (auto part = std::ranges::upper_bound(parts, piece_begin, {}, &Ranges::value_type::second);
			     part != parts.end() && part->first < piece_end; ++part) {
				const std::uint64_t begin = std::max(part->first, piece_begin);
				const std::uint64_t end = std::min<std::uint64_t>(
					file.size(),
					std::min(part->second, piece_end) + static_cast<std::uint64_t>(key) - 1);
				const std::size_t first = samples.size();
				take_samples(file.subspan(static_cast<std::size_t>(begin),
							  static_cast<std::size_t>(end - begin)),
					     spacing, key, samples);
				for (Sample &sample : std::span(samples).subspan(first)) {
					sample.at += static_cast<std::uint32_t>(begin - piece_begin);
				}
			}
			const auto partition_of = [&](const Sample &sample) {
				return static_cast<std::size_t>(sample.hash >> shift_) >> kLowBits;
			};
			const std::span<std::uint32_t> starts(&offsets[p * stride], stride);
			std::ranges::fill(starts, 0U);
			for (const Sample &sample : samples) {
				++starts[partition_of(sample)];
			}
			std::uint32_t total = 0;
			for (std::uint32_t &start : starts) {
				total += start;
				start = total;
			}
			entries[p] = std::make_unique_for_overwrite<std::uint32_t[]>(samples.size());
			for (const Sample &sample : std::views::reverse(samples)) {
				entries[p][--starts[partition_of(sample)]] =
					(sample.at << kLowBits) |
					((sample.hash >> shift_) & static_cast<std::uint32_t>(kLow - 1));
			}
		}
	});
	// Partitions side by side share the cache lines of the offsets.
	constexpr std::size_t kTogether = 16;
	const std::size_t groups = (partitions + kTogether - 1) / kTogether;
	std::vector<std::uint32_t> bases(partitions + 1);
	workers.run(groups, [&](std::size_t group) {
		const std::size_t last = std::min(partitions, (group + 1) * kTogether);
		for (std::size_t p = 0; p < pieces; ++p) {
			const std::uint32_t *const starts = &offsets[p * stride];
			for (std::size_t q = group * kTogether; q < last; ++q) {
				bases[q + 1] += starts[q + 1] - starts[q];
			}
		}
	});
	for (std::size_t q = 0; q < partitions; ++q) {
		bases[q + 1] += bases[q];
	}
	starts_ = std::make_unique_for_overwrite<std::uint32_t[]>((partitions * kLow) + 1);
	places_ = std::make_unique_for_overwrite<Index[]>(bases[partitions]);
	starts_[partitions * kLow] = bases[partitions];
	workers.run(groups, [&](std::size_t group) {
		const std::size_t last = std::min(partitions, (group + 1) * kTogether);
		std::array<std::uint32_t, kLow> cursors{};
		for (std::size_t q = group * kTogether; q < last; ++q) {
			const auto each = [&](const auto &visit) {
				for (std::size_t p = 0; p < pieces; ++p) {
					const std::uint32_t *const starts = &offsets[(p * stride) + q];
					for (std::uint32_t i = starts[0]; i < starts[1]; ++i) {
						const std::uint32_t entry = entries[p][i];
						visit(p, entry >> kLowBits,
						      entry & static_cast<std::uint32_t>(kLow - 1));
					}
				}
			};
			cursors.fill(0);
			each([&](std::size_t /*piece*/, std::uint32_t /*at*/, std::uint32_t low) { ++cursors[low]; });
			std::uint32_t start = bases[q];
			for (std::size_t low = 0; low < kLow; ++low) {
				starts_[(q * kLow) + low] = start;
				start += std::exchange(cursors[low], start);
			}
			each([&](std::size_t piece, std::uint32_t at, std::uint32_t low) {
				places_[cursors[low]++] = static_cast<Index>((std::uint64_t{piece} << kPieceBits) | at);
			});
		}
	});
}

template class SampleIndex<std::uint32_t>;
template class SampleIndex<std::uint64_t>;

} // namespace weld::detail
