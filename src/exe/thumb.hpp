#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <optional>
#endif

// Thumb instructions that name an address: branches of 4 bytes, and instructions of 2 bytes held in the low halfword
// of a 4-byte word. w is the 4 bytes as a little-endian word: the first halfword in its low 16 bits.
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

// Instructions of 2 bytes, in a halfword h: B (encoding T2); B<c> (T1) whose condition is not 14 or 15; CBZ and
// CBNZ; LDR (literal, T1); ADR (T1).
constexpr bool is_branch11(std::uint32_t h) noexcept
{
	return (h & 0xF800U) == 0xE000U;
}

constexpr bool is_branch8(std::uint32_t h) noexcept
{
	return (h & 0xF000U) == 0xD000U && ((h >> 9U) & 7U) != 7U;
}

constexpr bool is_compare_branch(std::uint32_t h) noexcept
{
	return (h & 0xF500U) == 0xB100U;
}

constexpr bool is_load_literal(std::uint32_t h) noexcept
{
	return (h & 0xF800U) == 0x4800U;
}

constexpr bool is_adr(std::uint32_t h) noexcept
{
	return (h & 0xF800U) == 0xA000U;
}

// The kind of a halfword that is an instruction of 2 bytes naming an address, if it is one.
constexpr std::optional<Kind> narrow_kind(std::uint32_t h) noexcept
{
	if (is_branch11(h)) {
		return Kind::kThumb11;
	}
	if (is_branch8(h)) {
		return Kind::kThumb8;
	}
	if (is_compare_branch(h)) {
		return Kind::kThumbCb;
	}
	if (is_load_literal(h)) {
		return Kind::kThumbLdr;
	}
	if (is_adr(h)) {
		return Kind::kThumbAdr;
	}
	return std::nullopt;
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
	case Kind::kThumb11:
		return is_branch11(first(w));
	case Kind::kThumb8:
		return is_branch8(first(w));
	case Kind::kThumbCb:
		return is_compare_branch(first(w));
	case Kind::kThumbLdr:
		return is_load_literal(first(w));
	case Kind::kThumbAdr:
		return is_adr(first(w));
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
	const std::uint32_t h = first(w);
	const std::uint64_t aligned = (address + 4) & ~std::uint64_t{3};
	switch (kind) {
	case Kind::kThumb24:
		return address + 4 + static_cast<std::uint64_t>(offset24(w));
	case Kind::kThumbBlx:
		return aligned + static_cast<std::uint64_t>(offset24(w));
	case Kind::kThumb20:
		return address + 4 + static_cast<std::uint64_t>(offset20(w));
	case Kind::kThumb11:
		return address + 4 + static_cast<std::uint64_t>(sign_extend((h & 0x7FFU) << 1U, 12));
	case Kind::kThumb8:
		return address + 4 + static_cast<std::uint64_t>(sign_extend((h & 0xFFU) << 1U, 9));
	case Kind::kThumbCb:
		return address + 4 + ((((h >> 9U) & 1U) << 6U) | (((h >> 3U) & 0x1FU) << 1U));
	case Kind::kThumbLdr:
	case Kind::kThumbAdr:
		return aligned + ((h & 0xFFU) << 2U);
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
// The low halfword of w with the offset of an instruction of 2 bytes coding target, if it can.
constexpr std::optional<std::uint32_t> recode_narrow(Kind kind, std::uint32_t w, std::uint64_t address,
						     std::uint64_t target) noexcept
{
	const bool literal = kind == Kind::kThumbLdr || kind == Kind::kThumbAdr;
	const std::uint64_t from = literal ? (address + 4) & ~std::uint64_t{3} : address + 4;
	const auto distance = static_cast<std::int64_t>(target - from);
	const auto d = static_cast<std::uint32_t>(distance);
	const std::uint32_t h = first(w);
	std::uint32_t coded = 0;
	switch (kind) {
	case Kind::kThumb11:
		if ((distance & 1) != 0 || !fits_signed(distance, 12)) {
			return std::nullopt;
		}
		coded = (h & 0xF800U) | ((d >> 1U) & 0x7FFU);
		break;
	case Kind::kThumb8:
		if ((distance & 1) != 0 || !fits_signed(distance, 9)) {
			return std::nullopt;
		}
		coded = (h & 0xFF00U) | ((d >> 1U) & 0xFFU);
		break;
	case Kind::kThumbCb:
		if ((distance & 1) != 0 || distance < 0 || distance > 126) {
			return std::nullopt;
		}
		coded = (h & 0xFD07U) | (((d >> 6U) & 1U) << 9U) | (((d >> 1U) & 0x1FU) << 3U);
		break;
	default:
		if ((distance & 3) != 0 || distance < 0 || distance > 1020) {
			return std::nullopt;
		}
		coded = (h & 0xFF00U) | (d >> 2U);
		break;
	}
	return (w & 0xFFFF0000U) | coded;
}

// w with its offset coding target for an instruction at address, if it can.
constexpr std::optional<std::uint32_t> recode(Kind kind, std::uint32_t w, std::uint64_t address,
					      std::uint64_t target) noexcept
{
	if (is_narrow(kind)) {
		return recode_narrow(kind, w, address, target);
	}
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
