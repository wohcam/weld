#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <optional>
#endif

// RISC-V instructions of 4 bytes whose immediate names an address: JAL, the conditional branches, AUIPC, and the
// instructions that add the low 12 bits of an address to an AUIPC's register.
namespace weld::detail::riscv {

constexpr std::uint32_t opcode(std::uint32_t w) noexcept
{
	return w & 0x7FU;
}

constexpr unsigned rd(std::uint32_t w) noexcept
{
	return (w >> 7U) & 31U;
}

constexpr unsigned rs1(std::uint32_t w) noexcept
{
	return (w >> 15U) & 31U;
}

constexpr unsigned funct3(std::uint32_t w) noexcept
{
	return (w >> 12U) & 7U;
}

// Whether a parcel starts an instruction of 4 bytes rather than a compressed one of 2.
constexpr bool is_wide(std::uint32_t parcel) noexcept
{
	return (parcel & 3U) == 3U;
}

constexpr bool is_jal(std::uint32_t w) noexcept
{
	return opcode(w) == 0x6FU;
}

constexpr bool is_branch(std::uint32_t w) noexcept
{
	return opcode(w) == 0x63U && funct3(w) != 2 && funct3(w) != 3;
}

constexpr bool is_auipc(std::uint32_t w) noexcept
{
	return opcode(w) == 0x17U;
}

// Whether a floating-point load or store, whose funct3 is from 1 to 4, and not a vector one, which shares its opcode.
constexpr bool is_scalar_float(std::uint32_t w) noexcept
{
	return funct3(w) >= 1 && funct3(w) <= 4;
}

// ADDI, JALR and the integer and floating-point loads: an I-type immediate.
constexpr bool is_low_i(std::uint32_t w) noexcept
{
	return (opcode(w) == 0x13U && funct3(w) == 0) || (opcode(w) == 0x67U && funct3(w) == 0) || opcode(w) == 0x03U ||
	       (opcode(w) == 0x07U && is_scalar_float(w));
}

// The integer and floating-point stores: an S-type immediate.
constexpr bool is_low_s(std::uint32_t w) noexcept
{
	return opcode(w) == 0x23U || (opcode(w) == 0x27U && is_scalar_float(w));
}

constexpr bool matches(Kind kind, std::uint32_t w) noexcept
{
	switch (kind) {
	case Kind::kRvJal:
		return is_jal(w);
	case Kind::kRvBranch:
		return is_branch(w);
	case Kind::kRvAuipc:
		return is_auipc(w);
	case Kind::kRvLowI:
		return is_low_i(w);
	case Kind::kRvLowS:
		return is_low_s(w);
	default:
		return false;
	}
}

constexpr std::int64_t sign_extend(std::uint64_t value, unsigned bits) noexcept
{
	const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
	return static_cast<std::int64_t>((value & (sign - 1)) - (value & sign));
}

constexpr std::int64_t low_of(Kind kind, std::uint32_t w) noexcept
{
	return kind == Kind::kRvLowS ? sign_extend(((w >> 20U) & 0xFE0U) | ((w >> 7U) & 31U), 12)
				     : sign_extend(w >> 20U, 12);
}

// The address an instruction of kind at address names: a target, for AUIPC its upper part, and for a low
// instruction the offset it adds.
constexpr std::uint64_t target_of(Kind kind, std::uint32_t w, std::uint64_t address) noexcept
{
	switch (kind) {
	case Kind::kRvJal: {
		const std::uint32_t bits = ((w >> 31U) << 20U) | (((w >> 21U) & 0x3FFU) << 1U) |
					   (((w >> 20U) & 1U) << 11U) | (w & 0xFF000U);
		return address + static_cast<std::uint64_t>(sign_extend(bits, 21));
	}
	case Kind::kRvBranch: {
		const std::uint32_t bits = ((w >> 31U) << 12U) | (((w >> 25U) & 0x3FU) << 5U) |
					   (((w >> 8U) & 0xFU) << 1U) | (((w >> 7U) & 1U) << 11U);
		return address + static_cast<std::uint64_t>(sign_extend(bits, 13));
	}
	case Kind::kRvAuipc:
		return address + static_cast<std::uint64_t>(sign_extend(w & 0xFFFFF000U, 32));
	case Kind::kRvLowI:
	case Kind::kRvLowS:
		return static_cast<std::uint64_t>(low_of(kind, w));
	default:
		return 0;
	}
}

constexpr bool fits_signed(std::int64_t value, unsigned bits) noexcept
{
	const std::int64_t half = std::int64_t{1} << (bits - 1);
	return value >= -half && value < half;
}

// w with its immediate coding target, if it can: for JAL and the branches from w's own address, for AUIPC and the
// low instructions from the AUIPC's address, the upper part rounded so that the low 12 bits, signed, add the rest.
constexpr std::optional<std::uint32_t> recode(Kind kind, std::uint32_t w, std::uint64_t address,
					      std::uint64_t target) noexcept
{
	const auto distance = static_cast<std::int64_t>(target - address);
	const auto d = static_cast<std::uint32_t>(distance);
	switch (kind) {
	case Kind::kRvJal:
		if ((distance & 1) != 0 || !fits_signed(distance, 21)) {
			return std::nullopt;
		}
		return (w & 0xFFFU) | (((d >> 20U) & 1U) << 31U) | (((d >> 1U) & 0x3FFU) << 21U) |
		       (((d >> 11U) & 1U) << 20U) | (d & 0xFF000U);
	case Kind::kRvBranch:
		if ((distance & 1) != 0 || !fits_signed(distance, 13)) {
			return std::nullopt;
		}
		return (w & 0x01FFF07FU) | (((d >> 12U) & 1U) << 31U) | (((d >> 5U) & 0x3FU) << 25U) |
		       (((d >> 1U) & 0xFU) << 8U) | (((d >> 11U) & 1U) << 7U);
	case Kind::kRvAuipc:
		if (!fits_signed(distance + 0x800, 32)) {
			return std::nullopt;
		}
		return (w & 0xFFFU) | (static_cast<std::uint32_t>(distance + 0x800) & 0xFFFFF000U);
	case Kind::kRvLowI:
		return (w & 0x000FFFFFU) | ((d & 0xFFFU) << 20U);
	case Kind::kRvLowS:
		return (w & 0x01FFF07FU) | (((d >> 5U) & 0x7FU) << 25U) | ((d & 31U) << 7U);
	default:
		return std::nullopt;
	}
}

} // namespace weld::detail::riscv
