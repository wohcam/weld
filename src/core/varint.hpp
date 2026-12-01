#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>
#endif

namespace weld::detail {

void put_uleb(std::vector<std::byte> &out, std::uint64_t value);
std::uint64_t zigzag(std::int64_t value) noexcept;
std::int64_t unzigzag(std::uint64_t value) noexcept;

// Reads one LEB128 value with next, a callable returning std::optional<std::byte>. Returns no value for a missing
// byte, a value over 64 bits or a redundant trailing zero byte, so each value has one encoding.
template<class Next> std::optional<std::uint64_t> get_uleb(const Next &next) noexcept
{
	std::uint64_t value = 0;
	for (unsigned shift = 0; shift < 64; shift += 7) {
		const std::optional<std::byte> byte = next();
		if (!byte) {
			return std::nullopt;
		}
		const auto bits = static_cast<std::uint64_t>(*byte);
		if (shift == 63 && bits > 1) {
			return std::nullopt;
		}
		value |= (bits & 0x7fU) << shift;
		if ((bits & 0x80U) == 0) {
			if (bits == 0 && shift > 0) {
				return std::nullopt;
			}
			return value;
		}
	}
	return std::nullopt;
}

} // namespace weld::detail
