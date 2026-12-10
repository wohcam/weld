#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <optional>
#endif

// LEB128 numbers inside the files the rules read: WebAssembly modules and DEX files.
namespace weld::detail::leb {

// A number and the bytes that hold it.
struct Number {
	std::uint64_t value = 0;
	unsigned bytes = 0;
};

// The unsigned LEB128 number of at most most bytes that starts at at and ends before end, if one does.
template<class Src>
std::optional<Number> read_unsigned(Src &src, std::uint64_t at, std::uint64_t end, unsigned most) noexcept
{
	std::uint64_t value = 0;
	for (unsigned i = 0; i < most && at < end && end - at > i; ++i) {
		const auto b = std::to_integer<std::uint64_t>(src.at(at + i));
		value |= (b & 0x7FU) << (7U * i);
		if (b < 0x80U) {
			return Number{.value = value, .bytes = i + 1};
		}
	}
	return std::nullopt;
}

// The signed LEB128 number of at most most bytes that starts at at and ends before end, if one does.
template<class Src>
std::optional<Number> read_signed(Src &src, std::uint64_t at, std::uint64_t end, unsigned most) noexcept
{
	std::uint64_t value = 0;
	for (unsigned i = 0; i < most && at < end && end - at > i; ++i) {
		const auto b = std::to_integer<std::uint64_t>(src.at(at + i));
		value |= (b & 0x7FU) << (7U * i);
		if (b < 0x80U) {
			const unsigned bits = 7U * (i + 1);
			if (bits < 64 && (b & 0x40U) != 0) {
				value |= ~std::uint64_t{0} << bits;
			}
			return Number{.value = value, .bytes = i + 1};
		}
	}
	return std::nullopt;
}

// value as a LEB128 number of exactly bytes bytes, from 1 to 8, the first in the low byte, when it fits: below
// 2^(7 * bytes), or signed from -2^(7 * bytes - 1) up to 2^(7 * bytes - 1) - 1.
constexpr std::optional<std::uint64_t> encode(std::uint64_t value, unsigned bytes, bool is_signed) noexcept
{
	const unsigned bits = 7U * bytes;
	if (is_signed) {
		const auto v = static_cast<std::int64_t>(value);
		const std::int64_t half = std::int64_t{1} << (bits - 1);
		if (v < -half || v >= half) {
			return std::nullopt;
		}
	} else if ((value >> bits) != 0) {
		return std::nullopt;
	}
	std::uint64_t out = 0;
	for (unsigned i = 0; i < bytes; ++i) {
		const std::uint64_t group = (value >> (7U * i)) & 0x7FU;
		out |= (group | (i + 1 < bytes ? 0x80U : 0U)) << (8U * i);
	}
	return out;
}

} // namespace weld::detail::leb
