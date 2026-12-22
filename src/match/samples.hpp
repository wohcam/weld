#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/parallel.hpp"
#include "core/types.hpp" // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#endif

namespace weld::detail {

// A position in a text and the hash of the key there, the bytes from it on.
struct Sample {
	std::uint32_t at = 0;
	std::uint32_t hash = 0;
};

// The bytes of a key: few find what little two texts share, many find where a text went as a whole.
enum class KeySize : std::uint8_t { kShort = 8, kLong = 32 };

// Appends the positions of text, at most 4 GiB, whose first four bytes hash to one value in 2^spacing, in order. A string
// holds the same ones wherever it occurs, so two texts that share it meet at them. Runs of one byte hold none, but for
// one every 4 KiB of text with long keys, and stretches that look random hold fewer with short ones.
void take_samples(std::span<const std::byte> text, unsigned spacing, KeySize key, std::vector<Sample> &out);

// The samples of parts of a file by hash, those of one hash in the order of their positions. Index must hold any
// position in the file.
template<class Index> class SampleIndex {
public:
	// The parts are in order and do not overlap.
	SampleIndex(std::span<const std::byte> file, const Ranges &parts, unsigned spacing, KeySize key,
		    Workers &workers);

	// Where the file may hold the key that hashes to hash. Other keys can share its slot.
	std::span<const Index> places(std::uint32_t hash) const noexcept
	{
		const std::uint32_t *const start = slot(hash);
		return {places_.get() + start[0], start[1] - start[0]};
	}
	const std::uint32_t *slot(std::uint32_t hash) const noexcept { return &starts_[hash >> shift_]; }

private:
	std::unique_ptr<std::uint32_t[]> starts_;
	std::unique_ptr<Index[]> places_;
	unsigned shift_ = 0;
};

extern template class SampleIndex<std::uint32_t>;
extern template class SampleIndex<std::uint64_t>;

} // namespace weld::detail
