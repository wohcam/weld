#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#endif

namespace weld::detail {

// The parts of a 64-bit-mode or 32-bit-mode instruction that references need. Offsets count from the instruction's
// first byte; 0 means there is no such part.
struct Instruction {
	std::uint8_t length = 0;
	// A rel32 branch displacement or a RIP-relative disp32, relative to the end of the instruction.
	std::uint8_t field = 0;
	bool branch = false;
	// A rel8 or rel16 branch displacement counts as an immediate.
	std::uint8_t immediate = 0;
	std::uint8_t immediate_size = 0;
	// A disp32 that is not RIP-relative: ModRM mod 2, a SIB byte with no base, or in 32-bit mode ModRM mod 0 rm 5.
	std::uint8_t displacement32 = 0;
};

// Operand forms, one letter per opcode: n none, m ModRM, b imm8, z imm16/32, B ModRM imm8, Z ModRM imm16/32,
// w imm16, e imm16 imm8, v imm16/32/64 (B8+r), o 64-bit moffs, r rel8, R rel32, 6 and 7 the F6 and F7 groups,
// x invalid, p legacy prefix, X REX, V VEX or EVEX, f the 0F escape, T and U the 0F 38 and 0F 3A maps, D 3DNow!;
// in 32-bit mode also L, VEX or EVEX when the next byte's top two bits are set and ModRM otherwise, and F a far
// pointer, imm16/32 then imm16. The tables and the decoder are part of the patch format: a change to either changes
// the old file that executable-aware patches were made against.
namespace x86 {

inline constexpr std::string_view kOneByte = "mmmmbzxxmmmmbzxf"
					     "mmmmbzxxmmmmbzxx"
					     "mmmmbzpxmmmmbzpx"
					     "mmmmbzpxmmmmbzpx"
					     "XXXXXXXXXXXXXXXX"
					     "nnnnnnnnnnnnnnnn"
					     "xxVmppppzZbBnnnn"
					     "rrrrrrrrrrrrrrrr"
					     "BZxBmmmmmmmmmmmm"
					     "nnnnnnnnnnxnnnnn"
					     "oooonnnnbznnnnnn"
					     "bbbbbbbbvvvvvvvv"
					     "BBwnVVBZenwnnbxn"
					     "mmmmxxxnmmmmmmmm"
					     "rrrrbbbbRRxrnnnn"
					     "pnppnn67nnnnnnmm";

inline constexpr std::string_view kTwoByte = "mmmmxnnnnnxnxmnD"
					     "mmmmmmmmmmmmmmmm"
					     "mmmmxxxxmmmmmmmm"
					     "nnnnnnxnTxUxxxxx"
					     "mmmmmmmmmmmmmmmm"
					     "mmmmmmmmmmmmmmmm"
					     "mmmmmmmmmmmmmmmm"
					     "BBBBmmmnmmxxmmmm"
					     "RRRRRRRRRRRRRRRR"
					     "mmmmmmmmmmmmmmmm"
					     "nnnmBmmmnnnmBmmm"
					     "mmmmmmmmmmBmmmmm"
					     "mmBmBBBmnnnnnnnn"
					     "mmmmmmmmmmmmmmmm"
					     "mmmmmmmmmmmmmmmm"
					     "mmmmmmmmmmmmmmmm";

inline constexpr std::string_view kOneByte32 = "mmmmbznnmmmmbznf"
					       "mmmmbznnmmmmbznn"
					       "mmmmbzpnmmmmbzpn"
					       "mmmmbzpnmmmmbzpn"
					       "nnnnnnnnnnnnnnnn"
					       "nnnnnnnnnnnnnnnn"
					       "nnLmppppzZbBnnnn"
					       "rrrrrrrrrrrrrrrr"
					       "BZBBmmmmmmmmmmmm"
					       "nnnnnnnnnnFnnnnn"
					       "oooonnnnbznnnnnn"
					       "bbbbbbbbvvvvvvvv"
					       "BBwnLLBZenwnnbnn"
					       "mmmmbbnnmmmmmmmm"
					       "rrrrbbbbRRFrnnnn"
					       "pnppnn67nnnnnnmm";

static_assert(kOneByte.size() == 256 && kTwoByte.size() == 256 && kOneByte32.size() == 256);

// Packed ModRM byte info (256 bytes): bits 0..2 = extra bytes after ModRM, bit 3 = SIB may have no base
// (mod == 0 && rm == 4), bit 4 = RIP-relative disp32 (mod == 0 && rm == 5), bit 5 = disp32 (mod == 2).
constexpr std::array<std::uint8_t, 256> make_modrm_table() noexcept
{
	std::array<std::uint8_t, 256> table{};
	for (unsigned b = 0; b < 256; ++b) {
		const unsigned mod = b >> 6U;
		const unsigned rm = b & 7U;
		std::uint8_t value = 0;
		if (mod == 0) {
			if (rm == 4) {
				value = 1U | 8U;
			} else if (rm == 5) {
				value = 4U | 16U;
			}
		} else if (mod == 1) {
			value = rm == 4 ? 2U : 1U;
		} else if (mod == 2) {
			value = (rm == 4 ? 5U : 4U) | 32U;
		}
		table[b] = value;
	}
	return table;
}

// Packed opcode fast-path tag (0 = delegate to full decoder): bits 0..2 = imm kind (0 none, 1..3 fixed, 4 z,
// 5 v, 6 o, 7 rel32), bit 3 = has ModRM, bit 4 = branch, bit 7 = valid fast op.
constexpr std::uint8_t encode_fast_form(char form) noexcept
{
	switch (form) {
	case 'n':
		return 128U | 0U;
	case 'm':
		return 128U | 8U | 0U;
	case 'b':
		return 128U | 1U;
	case 'z':
		return 128U | 4U;
	case 'B':
	case 'D':
		return 128U | 8U | 1U;
	case 'Z':
		return 128U | 8U | 4U;
	case 'w':
		return 128U | 2U;
	case 'e':
		return 128U | 3U;
	case 'v':
		return 128U | 5U;
	case 'o':
		return 128U | 6U;
	case 'r':
		return 128U | 16U | 1U;
	case 'R':
		return 128U | 16U | 7U;
	default:
		return 0;
	}
}

constexpr std::array<std::uint8_t, 256> make_fast_one_byte(std::string_view forms) noexcept
{
	std::array<std::uint8_t, 256> table{};
	for (unsigned op = 0; op < 256; ++op) {
		table[op] = op == 0x8F ? 0 : encode_fast_form(forms[op]);
	}
	return table;
}

constexpr std::array<std::uint8_t, 256> make_fast_two_byte() noexcept
{
	std::array<std::uint8_t, 256> table{};
	for (unsigned op = 0; op < 256; ++op) {
		table[op] = encode_fast_form(kTwoByte[op]);
	}
	return table;
}

inline constexpr std::array<std::uint8_t, 256> kModRm = make_modrm_table();
inline constexpr std::array<std::uint8_t, 256> kFastOneByte = make_fast_one_byte(kOneByte);
inline constexpr std::array<std::uint8_t, 256> kFastOneByte32 = make_fast_one_byte(kOneByte32);
inline constexpr std::array<std::uint8_t, 256> kFastTwoByte = make_fast_two_byte();

} // namespace x86

// Decodes the instruction at the start of code. Returns length 0 for bytes that are not a valid instruction or that
// run past the end of code. Reads at most 15 bytes and never past code.
Instruction decode_instruction(std::span<const std::byte> code) noexcept;
// The same in 32-bit mode, where there is no REX and no RIP-relative operand, 67 selects 16-bit addressing, a moffs
// has 4 bytes and 66 makes a near branch's displacement 2 bytes.
Instruction decode_instruction32(std::span<const std::byte> code) noexcept;

// Fast branchless inline path when at least 15 bytes are readable at code. Handles 0 or 1 REX prefix followed by
// any common 1-byte or 0F 2-byte opcode (over 90% of x86-64 code) from a single 8-byte load and delegates legacy
// prefixes, F6/F7, 8F, 0F 38/3A, VEX/EVEX and invalid encodings to decode_instruction. Always agrees with
// decode_instruction({code, 15}).
inline Instruction decode_instruction_15(const std::byte *code) noexcept
{
	std::uint64_t word = 0;
	std::memcpy(&word, code, sizeof word);
	if constexpr (std::endian::native == std::endian::big) {
		word = std::byteswap(word);
	}
	const auto b0 = static_cast<std::uint8_t>(word);
	const std::uint8_t is_rex = (b0 & 0xF0U) == 0x40U ? 1U : 0U;
	std::uint8_t at = is_rex;
	word >>= static_cast<unsigned>(is_rex) << 3U;
	const unsigned rex_w = static_cast<unsigned>(is_rex) & static_cast<unsigned>((b0 >> 3U) & 1U);
	const auto op = static_cast<std::uint8_t>(word);
	const auto op2 = static_cast<std::uint8_t>(word >> 8U);
	const std::uint8_t is_0f = op == 0x0F ? 1U : 0U;
	const std::uint8_t f1 = x86::kFastOneByte[op];
	const std::uint8_t f2 = x86::kFastTwoByte[op2];
	const std::uint8_t form = is_0f != 0 ? f2 : f1;
	if (form != 0) [[likely]] {
		const auto op_bytes = static_cast<std::uint8_t>(1U + is_0f);
		at = static_cast<std::uint8_t>(at + op_bytes);
		word >>= static_cast<unsigned>(op_bytes) << 3U;
		const auto has_m = static_cast<std::uint8_t>((form >> 3U) & 1U);
		const auto minfo = static_cast<std::uint8_t>(x86::kModRm[static_cast<std::uint8_t>(word)] &
							     static_cast<std::uint8_t>(0U - has_m));
		at = static_cast<std::uint8_t>(at + has_m);
		const unsigned no_base = static_cast<unsigned>((minfo >> 3U) & 1U) &
					 static_cast<unsigned>((static_cast<std::uint8_t>(word >> 8U) & 7U) == 5U);
		at = static_cast<std::uint8_t>(at + (minfo & 7U) + (no_base << 2U));
		const auto disp = static_cast<std::uint8_t>(at - 4U);
		const unsigned imm_kind = form & 7U;
		const std::uint32_t imm_lut = rex_w != 0 ? 0x08843210U : 0x08443210U;
		const auto imm_size = static_cast<std::uint8_t>((imm_lut >> (imm_kind << 2U)) & 0xFU);
		const bool is_rel32 = imm_kind == 7U;
		const std::uint8_t rip_field = (minfo & 16U) != 0 ? disp : std::uint8_t{0};
		Instruction out;
		out.field = is_rel32 ? at : rip_field;
		out.branch = (form & 16U) != 0;
		out.immediate = imm_size != 0 ? at : std::uint8_t{0};
		out.immediate_size = imm_size;
		out.displacement32 = (static_cast<unsigned>((minfo >> 5U) & 1U) | no_base) != 0 ? disp
												: std::uint8_t{0};
		out.length = static_cast<std::uint8_t>(at + imm_size + (is_rel32 ? 4U : 0U));
		return out;
	}
	return decode_instruction({code, 15});
}

// decode_instruction_15 for 32-bit mode: any common 1-byte or 0F 2-byte opcode without prefixes, always agreeing with
// decode_instruction32({code, 15}).
inline Instruction decode_instruction32_15(const std::byte *code) noexcept
{
	std::uint32_t word = 0;
	std::memcpy(&word, code, sizeof word);
	if constexpr (std::endian::native == std::endian::big) {
		word = std::byteswap(word);
	}
	const auto op = static_cast<std::uint8_t>(word);
	const auto op2 = static_cast<std::uint8_t>(word >> 8U);
	const std::uint8_t is_0f = op == 0x0F ? 1U : 0U;
	const std::uint8_t form = is_0f != 0 ? x86::kFastTwoByte[op2] : x86::kFastOneByte32[op];
	if (form != 0) [[likely]] {
		auto at = static_cast<std::uint8_t>(1U + is_0f);
		word >>= static_cast<unsigned>(at) << 3U;
		const auto has_m = static_cast<std::uint8_t>((form >> 3U) & 1U);
		const auto minfo = static_cast<std::uint8_t>(x86::kModRm[static_cast<std::uint8_t>(word)] &
							     static_cast<std::uint8_t>(0U - has_m));
		at = static_cast<std::uint8_t>(at + has_m);
		const unsigned no_base = static_cast<unsigned>((minfo >> 3U) & 1U) &
					 static_cast<unsigned>((static_cast<std::uint8_t>(word >> 8U) & 7U) == 5U);
		at = static_cast<std::uint8_t>(at + (minfo & 7U) + (no_base << 2U));
		const auto disp = static_cast<std::uint8_t>(at - 4U);
		const unsigned imm_kind = form & 7U;
		const auto imm_size = static_cast<std::uint8_t>((0x04443210U >> (imm_kind << 2U)) & 0xFU);
		const bool is_rel32 = imm_kind == 7U;
		Instruction out;
		out.field = is_rel32 ? at : std::uint8_t{0};
		out.branch = (form & 16U) != 0;
		out.immediate = imm_size != 0 ? at : std::uint8_t{0};
		out.immediate_size = imm_size;
		out.displacement32 = (static_cast<unsigned>((minfo >> 4U) & 3U) | no_base) != 0 ? disp
												: std::uint8_t{0};
		out.length = static_cast<std::uint8_t>(at + imm_size + (is_rel32 ? 4U : 0U));
		return out;
	}
	return decode_instruction32({code, 15});
}

} // namespace weld::detail
