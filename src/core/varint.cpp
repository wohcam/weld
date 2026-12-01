#include "core/varint.hpp"

#if !WELD_IMPORT_STD
#include <cstddef>
#include <cstdint>
#include <vector>
#endif

namespace weld::detail {

void put_uleb(std::vector<std::byte> &out, std::uint64_t value)
{
	while (value >= 0x80U) {
		out.push_back(static_cast<std::byte>((value & 0x7fU) | 0x80U));
		value >>= 7;
	}
	out.push_back(static_cast<std::byte>(value));
}

std::uint64_t zigzag(std::int64_t value) noexcept
{
	return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
}

std::int64_t unzigzag(std::uint64_t value) noexcept
{
	return static_cast<std::int64_t>((value >> 1) ^ (~(value & 1U) + 1U));
}

} // namespace weld::detail
