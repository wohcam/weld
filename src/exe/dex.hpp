#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#endif

// Dalvik bytecode: how many 16-bit code units each instruction has, and which of them hold an index of a DEX file's
// pools.
namespace weld::detail::dex {

// The index spaces of a DEX file; a file offset is an index of kOffset.
enum class Space : std::uint8_t { kOffset, kString, kType, kProto, kField, kMethod, kCallSite, kMethodHandle };

constexpr std::uint64_t base(Space space) noexcept
{
	return std::uint64_t{static_cast<std::uint8_t>(space)} << kSpaceShift;
}

// An instruction's code units, and the space of the index in its second code unit (kOffset when it has none).
struct Format {
	std::uint8_t units = 1;
	Space index = Space::kOffset;
};

// The format of opcode op. const-string/jumbo (1B) holds its index in its second and third code units, and
// invoke-polymorphic (FA, FB) a proto index in its fourth as well.
constexpr Format format(unsigned op) noexcept
{
	if (op == 0x1A) {
		return {.units = 2, .index = Space::kString};
	}
	if (op == 0x1B) {
		return {.units = 3, .index = Space::kString};
	}
	if (op == 0x1C || op == 0x1F || op == 0x22) {
		return {.units = 2, .index = Space::kType};
	}
	if (op == 0x20 || op == 0x23) {
		return {.units = 2, .index = Space::kType};
	}
	if (op == 0x24 || op == 0x25) {
		return {.units = 3, .index = Space::kType};
	}
	if (op >= 0x52 && op <= 0x6D) {
		return {.units = 2, .index = Space::kField};
	}
	if ((op >= 0x6E && op <= 0x72) || (op >= 0x74 && op <= 0x78)) {
		return {.units = 3, .index = Space::kMethod};
	}
	if (op == 0xFA || op == 0xFB) {
		return {.units = 4, .index = Space::kMethod};
	}
	if (op == 0xFC || op == 0xFD) {
		return {.units = 3, .index = Space::kCallSite};
	}
	if (op == 0xFE) {
		return {.units = 2, .index = Space::kMethodHandle};
	}
	if (op == 0xFF) {
		return {.units = 2, .index = Space::kProto};
	}
	if (op == 0x18) {
		return {.units = 5};
	}
	if (op == 0x03 || op == 0x06 || op == 0x09 || op == 0x14 || op == 0x17 || op == 0x26 || op == 0x2A ||
	    op == 0x2B || op == 0x2C) {
		return {.units = 3};
	}
	if (op == 0x02 || op == 0x05 || op == 0x08 || op == 0x13 || op == 0x15 || op == 0x16 || op == 0x19 ||
	    op == 0x29 || (op >= 0x2D && op <= 0x3D) || (op >= 0x44 && op <= 0x51) || (op >= 0x90 && op <= 0xAF) ||
	    (op >= 0xD0 && op <= 0xE2)) {
		return {.units = 2};
	}
	return {};
}

// The code units of a payload that starts with ident, given the code units after it, or 0 when ident starts none:
// packed-switch (0100), sparse-switch (0200) and fill-array-data (0300) payloads.
constexpr std::uint64_t payload_units(unsigned ident, std::uint64_t second, std::uint64_t size32) noexcept
{
	switch (ident) {
	case 0x0100:
		return 4 + (2 * second);
	case 0x0200:
		return 2 + (4 * second);
	case 0x0300:
		return 4 + (((size32 * second) + 1) / 2);
	default:
		return 0;
	}
}

} // namespace weld::detail::dex
