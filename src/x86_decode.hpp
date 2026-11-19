#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <span>
#endif

namespace weld::detail {

// The parts of a 64-bit-mode instruction that references need. Offsets count from the instruction's first byte;
// 0 means there is no such part.
struct Instruction {
	std::uint8_t length = 0;
	// A rel32 branch displacement or a RIP-relative disp32, relative to the end of the instruction.
	std::uint8_t field = 0;
	bool branch = false;
	// A rel8 branch displacement counts as an immediate.
	std::uint8_t immediate = 0;
	std::uint8_t immediate_size = 0;
	// A disp32 that is not RIP-relative: ModRM mod 2, or a SIB byte with no base.
	std::uint8_t displacement32 = 0;
};

// Decodes the instruction at the start of code. Returns length 0 for bytes that are not a valid instruction or that
// run past the end of code. Reads at most 15 bytes and never past code.
Instruction decode_instruction(std::span<const std::byte> code) noexcept;

} // namespace weld::detail
