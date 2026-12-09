#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <optional>
#endif

namespace weld::detail::arm64 {

constexpr bool is_branch26(std::uint32_t w) noexcept
{
	return (w & 0x7C000000U) == 0x14000000U;
}

// B.cond, CBZ and CBNZ, and LDR (literal), LDRSW (literal) and PRFM (literal).
constexpr bool is_branch19(std::uint32_t w) noexcept
{
	return (w & 0xFF000010U) == 0x54000000U || (w & 0x7E000000U) == 0x34000000U || (w & 0x3B000000U) == 0x18000000U;
}

constexpr bool is_literal_load(std::uint32_t w) noexcept
{
	return (w & 0x3B000000U) == 0x18000000U;
}

constexpr bool is_branch14(std::uint32_t w) noexcept
{
	return (w & 0x7E000000U) == 0x36000000U;
}

constexpr bool is_adr(std::uint32_t w) noexcept
{
	return (w & 0x9F000000U) == 0x10000000U;
}

constexpr bool is_adrp(std::uint32_t w) noexcept
{
	return (w & 0x9F000000U) == 0x90000000U;
}

// ADD (immediate) of 64 bits without a shift.
constexpr bool is_add_low12(std::uint32_t w) noexcept
{
	return (w & 0xFFC00000U) == 0x91000000U;
}

// A load or store (unsigned offset) of a general or a SIMD register.
constexpr bool is_load_low12(std::uint32_t w) noexcept
{
	return (w & 0x3B000000U) == 0x39000000U;
}

// Whether a load or store (unsigned offset) or a literal load writes general register w & 31.
constexpr bool loads_general(std::uint32_t w) noexcept
{
	return (w & 0x04000000U) == 0 && (w & 0x00C00000U) != 0;
}

// log2 of the bytes a load or store (unsigned offset) moves, by which its offset is scaled.
constexpr unsigned load_scale(std::uint32_t w) noexcept
{
	const unsigned size = w >> 30U;
	const bool vector = (w & 0x04000000U) != 0;
	const unsigned opc = (w >> 22U) & 3U;
	return vector && size == 0 && opc >= 2 ? 4U : size;
}

constexpr unsigned rd(std::uint32_t w) noexcept
{
	return w & 31U;
}

constexpr unsigned rn(std::uint32_t w) noexcept
{
	return (w >> 5U) & 31U;
}

constexpr std::int64_t sign_extend(std::uint64_t value, unsigned bits) noexcept
{
	const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
	return static_cast<std::int64_t>((value & (sign - 1)) - (value & sign));
}

constexpr std::uint64_t page(std::uint64_t address) noexcept
{
	return address & ~std::uint64_t{0xFFF};
}

// Whether w is an instruction of the kind's class.
constexpr bool matches(Kind kind, std::uint32_t w) noexcept
{
	switch (kind) {
	case Kind::kBranch26:
		return is_branch26(w);
	case Kind::kBranch19:
		return is_branch19(w);
	case Kind::kBranch14:
		return is_branch14(w);
	case Kind::kAdr:
		return is_adr(w);
	case Kind::kAdrp:
		return is_adrp(w);
	case Kind::kAddLow12:
		return is_add_low12(w);
	case Kind::kLoadLow12:
		return is_load_low12(w);
	default:
		return false;
	}
}

constexpr std::int64_t adr_immediate(std::uint32_t w) noexcept
{
	return sign_extend((((w >> 5U) & 0x7FFFFU) << 2U) | ((w >> 29U) & 3U), 21);
}

// The address an instruction of kind at address names: a target, for ADRP its page, and for a low-12 instruction the
// offset it adds to the page.
constexpr std::uint64_t target_of(Kind kind, std::uint32_t w, std::uint64_t address) noexcept
{
	switch (kind) {
	case Kind::kBranch26:
		return address + static_cast<std::uint64_t>(sign_extend(w & 0x3FFFFFFU, 26) * 4);
	case Kind::kBranch19:
		return address + static_cast<std::uint64_t>(sign_extend((w >> 5U) & 0x7FFFFU, 19) * 4);
	case Kind::kBranch14:
		return address + static_cast<std::uint64_t>(sign_extend((w >> 5U) & 0x3FFFU, 14) * 4);
	case Kind::kAdr:
		return address + static_cast<std::uint64_t>(adr_immediate(w));
	case Kind::kAdrp:
		return page(address) + static_cast<std::uint64_t>(adr_immediate(w) * 4096);
	case Kind::kAddLow12:
		return (w >> 10U) & 0xFFFU;
	case Kind::kLoadLow12:
		return ((w >> 10U) & 0xFFFU) << load_scale(w);
	default:
		return 0;
	}
}

constexpr bool fits_signed(std::int64_t value, unsigned bits) noexcept
{
	const std::int64_t half = std::int64_t{1} << (bits - 1);
	return value >= -half && value < half;
}

// w with its immediate coding target for an instruction at address, if it can.
constexpr std::optional<std::uint32_t> recode(Kind kind, std::uint32_t w, std::uint64_t address,
					      std::uint64_t target) noexcept
{
	const auto distance = static_cast<std::int64_t>(target - address);
	const auto branch = [&](unsigned bits, unsigned at) -> std::optional<std::uint32_t> {
		if ((distance & 3) != 0 || !fits_signed(distance / 4, bits)) {
			return std::nullopt;
		}
		const std::uint32_t mask = ((std::uint32_t{1} << bits) - 1U) << at;
		return (w & ~mask) | ((static_cast<std::uint32_t>(distance / 4) << at) & mask);
	};
	const auto adr = [&](std::int64_t immediate) -> std::optional<std::uint32_t> {
		if (!fits_signed(immediate, 21)) {
			return std::nullopt;
		}
		const auto bits = static_cast<std::uint32_t>(immediate);
		return (w & 0x9F00001FU) | ((bits & 3U) << 29U) | (((bits >> 2U) & 0x7FFFFU) << 5U);
	};
	const std::uint32_t low_mask = 0xFFFU << 10U;
	switch (kind) {
	case Kind::kBranch26:
		return branch(26, 0);
	case Kind::kBranch19:
		return branch(19, 5);
	case Kind::kBranch14:
		return branch(14, 5);
	case Kind::kAdr:
		return adr(distance);
	case Kind::kAdrp:
		return adr(static_cast<std::int64_t>(page(target) - page(address)) / 4096);
	case Kind::kAddLow12:
		return (w & ~low_mask) | (static_cast<std::uint32_t>(target & 0xFFFU) << 10U);
	case Kind::kLoadLow12: {
		const unsigned scale = load_scale(w);
		if ((target & ((std::uint64_t{1} << scale) - 1)) != 0) {
			return std::nullopt;
		}
		return (w & ~low_mask) | (static_cast<std::uint32_t>((target & 0xFFFU) >> scale) << 10U);
	}
	default:
		return std::nullopt;
	}
}

} // namespace weld::detail::arm64
