#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <optional>
#endif

// Thumb-2 branches of 4 bytes. w is the 4 bytes as a little-endian word: the first halfword in its low 16 bits.
namespace weld::detail::thumb {

constexpr std::uint32_t first(std::uint32_t w) noexcept
{
	return w & 0xFFFFU;
}

constexpr std::uint32_t second(std::uint32_t w) noexcept
{
	return w >> 16U;
}

// Whether a halfword starts an instruction of 4 bytes.
constexpr bool is_wide(std::uint32_t halfword) noexcept
{
	return (halfword >> 11U) >= 0x1DU;
}

// BL, and B.W (encoding T4).
constexpr bool is_branch24(std::uint32_t w) noexcept
{
	return (first(w) & 0xF800U) == 0xF000U && (second(w) & 0x9000U) == 0x9000U;
}

// BLX (immediate), to ARM code at a multiple of 4.
constexpr bool is_blx(std::uint32_t w) noexcept
{
	return (first(w) & 0xF800U) == 0xF000U && (second(w) & 0xD001U) == 0xC000U;
}

// B<c>.W (encoding T3), whose condition is not 14 or 15.
constexpr bool is_branch20(std::uint32_t w) noexcept
{
	return (first(w) & 0xF800U) == 0xF000U && (second(w) & 0xD000U) == 0x8000U && ((first(w) >> 7U) & 7U) != 7U;
}

constexpr bool matches(Kind kind, std::uint32_t w) noexcept
{
	switch (kind) {
	case Kind::kThumb24:
		return is_branch24(w);
	case Kind::kThumbBlx:
		return is_blx(w);
	case Kind::kThumb20:
		return is_branch20(w);
	default:
		return false;
	}
}

constexpr std::int64_t sign_extend(std::uint64_t value, unsigned bits) noexcept
{
	const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
	return static_cast<std::int64_t>((value & (sign - 1)) - (value & sign));
}

// The 25-bit offset of BL, B.W and BLX: S:I1:I2:imm10:imm11:0, where I1 = !(J1 ^ S) and I2 = !(J2 ^ S).
constexpr std::int64_t offset24(std::uint32_t w) noexcept
{
	const std::uint32_t s = (first(w) >> 10U) & 1U;
	const std::uint32_t i1 = ~(((second(w) >> 13U) & 1U) ^ s) & 1U;
	const std::uint32_t i2 = ~(((second(w) >> 11U) & 1U) ^ s) & 1U;
	const std::uint32_t bits = (s << 24U) | (i1 << 23U) | (i2 << 22U) | ((first(w) & 0x3FFU) << 12U) |
				   ((second(w) & 0x7FFU) << 1U);
	return sign_extend(bits, 25);
}

// The 21-bit offset of B<c>.W: S:J2:J1:imm6:imm11:0.
constexpr std::int64_t offset20(std::uint32_t w) noexcept
{
	const std::uint32_t bits = (((first(w) >> 10U) & 1U) << 20U) | (((second(w) >> 11U) & 1U) << 19U) |
				   (((second(w) >> 13U) & 1U) << 18U) | ((first(w) & 0x3FU) << 12U) |
				   ((second(w) & 0x7FFU) << 1U);
	return sign_extend(bits, 21);
}

// The address an instruction of kind at address branches to: from the address plus 4, for BLX rounded down to a
// multiple of 4.
constexpr std::uint64_t target_of(Kind kind, std::uint32_t w, std::uint64_t address) noexcept
{
	switch (kind) {
	case Kind::kThumb24:
		return address + 4 + static_cast<std::uint64_t>(offset24(w));
	case Kind::kThumbBlx:
		return ((address + 4) & ~std::uint64_t{3}) + static_cast<std::uint64_t>(offset24(w));
	case Kind::kThumb20:
		return address + 4 + static_cast<std::uint64_t>(offset20(w));
	default:
		return 0;
	}
}

constexpr bool fits_signed(std::int64_t value, unsigned bits) noexcept
{
	const std::int64_t half = std::int64_t{1} << (bits - 1);
	return value >= -half && value < half;
}

// w with its offset coding target for an instruction at address, if it can.
constexpr std::optional<std::uint32_t> recode(Kind kind, std::uint32_t w, std::uint64_t address,
					      std::uint64_t target) noexcept
{
	const std::uint64_t from = kind == Kind::kThumbBlx ? (address + 4) & ~std::uint64_t{3} : address + 4;
	const auto distance = static_cast<std::int64_t>(target - from);
	const unsigned bits = kind == Kind::kThumb20 ? 21 : 25;
	if ((distance & (kind == Kind::kThumbBlx ? 3 : 1)) != 0 || !fits_signed(distance, bits)) {
		return std::nullopt;
	}
	const auto d = static_cast<std::uint32_t>(distance);
	const std::uint32_t s = (d >> (bits - 1)) & 1U;
	std::uint32_t hw1 = first(w);
	std::uint32_t hw2 = second(w);
	if (kind == Kind::kThumb20) {
		hw1 = (hw1 & 0xFBC0U) | (s << 10U) | ((d >> 12U) & 0x3FU);
		hw2 = (hw2 & 0xD000U) | (((d >> 18U) & 1U) << 13U) | (((d >> 19U) & 1U) << 11U) | ((d >> 1U) & 0x7FFU);
	} else {
		const std::uint32_t j1 = (~(d >> 23U) & 1U) ^ s;
		const std::uint32_t j2 = (~(d >> 22U) & 1U) ^ s;
		hw1 = (hw1 & 0xF800U) | (s << 10U) | ((d >> 12U) & 0x3FFU);
		hw2 = (hw2 & 0xD000U) | (j1 << 13U) | (j2 << 11U) | ((d >> 1U) & 0x7FFU);
	}
	return hw1 | (hw2 << 16U);
}

} // namespace weld::detail::thumb
