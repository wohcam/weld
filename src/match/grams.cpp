#include "match/grams.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace weld::detail {
namespace {

void prefetch_bit(const void *address) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(address, 0, 3);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	_mm_prefetch(static_cast<const char *>(address), _MM_HINT_T0);
#else
	(void)address;
#endif
}

} // namespace

Grams::Grams(std::uint64_t size)
	: words_(static_cast<std::size_t>(memory(size) / sizeof(std::uint64_t))),
	  shift_(64 - static_cast<unsigned>(std::countr_zero(8 * memory(size))))
{
}

std::uint64_t Grams::memory(std::uint64_t size) noexcept
{
	// Eight bits a string leave about one string in ten that the text does not hold reported.
	return (std::uint64_t{1} << std::clamp(static_cast<unsigned>(std::bit_width(8 * size)), 16U, 36U)) / 8;
}

std::uint64_t Grams::hash(const std::byte *at) noexcept
{
	std::uint64_t word = 0;
	std::memcpy(&word, at, sizeof(word));
	if constexpr (std::endian::native == std::endian::big) {
		word = std::byteswap(word);
	}
	return (word << (8 * (sizeof(word) - kLength))) * 0x9E3779B97F4A7C15ULL;
}

void Grams::prefetch(const std::byte *at) const noexcept
{
	prefetch_bit(&words_[(hash(at) >> shift_) / 64]);
}

void Grams::add(std::span<const std::byte> text, Workers &workers)
{
	if (text.size() < kRead) {
		return;
	}
	constexpr std::size_t kPiece = std::size_t{256} << 10U;
	const std::size_t count = text.size() - kRead + 1;
	workers.run((count + kPiece - 1) / kPiece, [&](std::size_t piece) {
		std::array<std::uint64_t, 32> batch{};
		const std::size_t end = std::min(count, (piece + 1) * kPiece);
		for (std::size_t i = piece * kPiece; i < end; i += batch.size()) {
			const std::size_t used = std::min(batch.size(), end - i);
			for (std::size_t k = 0; k < used; ++k) {
				batch[k] = hash(&text[i + k]) >> shift_;
				prefetch_bit(&words_[batch[k] / 64]);
			}
			for (std::size_t k = 0; k < used; ++k) {
				std::atomic<std::uint64_t> &word = words_[batch[k] / 64];
				const std::uint64_t bit = std::uint64_t{1} << (batch[k] % 64);
				if ((word.load(std::memory_order_relaxed) & bit) == 0) {
					word.fetch_or(bit, std::memory_order_relaxed);
				}
			}
		}
	});
}

bool starts_random(std::span<const std::byte> text) noexcept
{
	constexpr std::size_t kSample = 1024;
	return text.size() >= kSample && looks_random(text.first(kSample));
}

} // namespace weld::detail
