#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#endif

namespace weld::detail {

// New bytes [new_pos, new_pos + length) are old bytes [old_pos, old_pos + length) plus a difference.
struct Copy {
	std::uint64_t new_pos = 0;
	std::uint64_t old_pos = 0;
	std::uint64_t length = 0;

	friend bool operator==(const Copy &, const Copy &) = default;
};

// How many leading bytes a and b share, at most the shorter length.
inline std::size_t common_prefix(std::span<const std::byte> a, std::span<const std::byte> b) noexcept
{
	const std::size_t limit = std::min(a.size(), b.size());
	std::size_t i = 0;
	while (i + sizeof(std::uint64_t) <= limit) {
		std::uint64_t x = 0;
		std::uint64_t y = 0;
		std::memcpy(&x, &a[i], sizeof x);
		std::memcpy(&y, &b[i], sizeof y);
		if (x != y) {
			const int bits = std::endian::native == std::endian::little ? std::countr_zero(x ^ y)
										    : std::countl_zero(x ^ y);
			return i + (static_cast<std::size_t>(bits) / 8);
		}
		i += sizeof(std::uint64_t);
	}
	while (i < limit && a[i] == b[i]) {
		++i;
	}
	return i;
}

} // namespace weld::detail
