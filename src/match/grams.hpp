#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#endif

namespace weld::detail {

class Workers;

// Which strings of kLength bytes some text holds, by a bit for each hash: it can report a string that the text does not
// hold, but never misses one that it does.
class Grams {
public:
	static constexpr std::size_t kLength = 6;
	// Bytes that must be readable at a string.
	static constexpr std::size_t kRead = 8;

	// For texts of about size bytes in all.
	explicit Grams(std::uint64_t size);
	// The bytes that takes.
	static std::uint64_t memory(std::uint64_t size) noexcept;

	void add(std::span<const std::byte> text, Workers &workers);

	bool holds(const std::byte *at) const noexcept
	{
		const std::uint64_t bit = hash(at) >> shift_;
		return ((words_[bit / 64].load(std::memory_order_relaxed) >> (bit % 64)) & 1U) != 0;
	}
	void prefetch(const std::byte *at) const noexcept;

private:
	static std::uint64_t hash(const std::byte *at) noexcept;

	std::vector<std::atomic<std::uint64_t>> words_;
	unsigned shift_ = 0;
};

// Whether a stretch of text looks random at its start.
bool starts_random(std::span<const std::byte> text) noexcept;

} // namespace weld::detail
