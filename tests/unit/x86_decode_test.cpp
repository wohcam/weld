#include "test_data.hpp"
#include "exe/cil.hpp"
#include "exe/dex.hpp"
#include "exe/x86_decode.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace {

struct Case {
	std::string_view name;
	std::string_view hex;
	std::uint8_t length;
	std::uint8_t field = 0;
	bool branch = false;
	std::uint8_t immediate = 0;
	std::uint8_t immediate_size = 0;
	std::uint8_t displacement32 = 0;
};

// The lengths of the valid cases are llvm-objdump's.
constexpr Case kCases[] = {
	{"nop", "90", 1},
	{"modrm_register", "48 89 d1", 3},
	{"sib_disp8", "48 89 5c 24 08", 5},
	{"sib_no_base", "48 8d 14 dd 00 00 00 00", 8, 0, false, 0, 0, 4},
	{"disp32", "8b 80 10 00 00 00", 6, 0, false, 0, 0, 2},
	{"rip", "48 8d 05 ad 6b 90 00", 7, 3},
	{"rip_imm32", "48 c7 05 13 6e ad 00 11 00 00 00", 11, 3, false, 7, 4},
	{"rip_imm8", "c6 05 93 a4 ad 00 20", 7, 2, false, 6, 1},
	{"address_size_rip", "67 8b 05 00 00 00 00", 7},
	{"call_rel32", "e8 0d fc ff ff", 5, 1, true},
	{"jmp_rel32", "e9 34 36 00 00", 5, 1, true},
	{"jcc_rel32", "0f 84 00 01 00 00", 6, 2, true},
	{"jcc_rel8", "74 16", 2, 0, true, 1, 1},
	{"loop_rel8", "e2 fe", 2, 0, true, 1, 1},
	{"push_imm8", "6a 01", 2, 0, false, 1, 1},
	{"push_imm32", "68 00 10 00 00", 5, 0, false, 1, 4},
	{"push_imm16", "66 68 00 10", 4, 0, false, 2, 2},
	{"mov_imm64", "48 b8 01 02 03 04 05 06 07 08", 10, 0, false, 2, 8},
	{"mov_imm64_operand_size", "66 48 b8 01 02 03 04 05 06 07 08", 11, 0, false, 3, 8},
	{"mov_imm32", "b8 01 00 00 00", 5, 0, false, 1, 4},
	{"moffs", "a1 01 02 03 04 05 06 07 08", 9, 0, false, 1, 8},
	{"moffs_address_size", "67 a1 01 02 03 04", 6, 0, false, 2, 4},
	{"ret_imm16", "c2 08 00", 3, 0, false, 1, 2},
	{"enter", "c8 20 00 00", 4, 0, false, 1, 3},
	{"test_imm8", "f6 c0 01", 3, 0, false, 2, 1},
	{"not8", "f6 d0", 2},
	{"test_imm32", "f7 c0 00 01 00 00", 6, 0, false, 2, 4},
	{"test_imm16", "66 f7 c0 00 01", 5, 0, false, 3, 2},
	{"imul_imm32", "69 c0 00 01 00 00", 6, 0, false, 2, 4},
	{"group_imm8", "48 83 c4 28", 4, 0, false, 3, 1},
	{"lock", "f0 48 0f b1 0a", 5},
	{"fs_no_base", "64 48 8b 04 25 28 00 00 00", 9, 0, false, 0, 0, 5},
	{"x87", "d9 c0", 2},
	{"xlat", "d7", 1},
	{"syscall", "0f 05", 2},
	{"nopl", "0f 1f 44 00 00", 5},
	{"bt_imm8", "0f ba e0 05", 4, 0, false, 3, 1},
	{"amd3dnow", "0f 0f c1 b4", 4, 0, false, 3, 1},
	{"map38", "66 0f 38 00 c1", 5},
	{"map3a", "66 0f 3a 0f c1 08", 6, 0, false, 5, 1},
	{"map38_rip", "66 0f 38 00 05 00 00 00 00", 9, 5},
	{"vmread", "0f 78 c1", 3},
	{"padlock_xstore", "0f a7 c0", 3},
	{"padlock_xcrypt", "f3 0f a7 c8", 4},
	{"padlock_xsha", "f3 0f a6 c8", 4},
	{"vex2", "c5 f8 77", 3},
	{"vex2_rip", "c5 fd 6f 05 00 00 00 00", 8, 4},
	{"vex3_map3_imm", "c4 e3 7d 18 c1 01", 6, 0, false, 5, 1},
	{"vex_map1_imm", "c5 f9 70 c1 1b", 5, 0, false, 4, 1},
	{"evex_rip", "62 f1 7c 48 10 05 00 00 00 00", 10, 6},
	{"xop_map8", "8f e8 78 c0 c1 05", 6, 0, false, 5, 1},
	{"xop_map9", "8f e9 78 81 c1", 5},
	{"xop_map10", "8f ea 78 10 c1 00 01 00 00", 9, 0, false, 5, 4},
	{"pop_modrm", "8f 00", 2},
	{"fifteen_bytes", "66 66 66 66 66 66 66 66 66 66 66 66 66 66 90", 15},
	{"sixteen_bytes", "66 66 66 66 66 66 66 66 66 66 66 66 66 66 66 90", 0},
	{"invalid_one_byte", "06", 0},
	{"invalid_two_byte", "0f 04", 0},
	{"rex_then_prefix", "48 66 90", 0},
	{"two_rex", "48 48 90", 0},
	{"vex_after_rex", "48 c5 f8 77", 0},
	{"vex_after_operand_size", "66 c5 f8 77", 0},
	{"evex_map4", "62 f4 7c 48 10 c0", 0},
	{"xop_map11", "8f eb 78 10 c1", 0},
	{"truncated", "e8 00 00", 0},
	{"empty", "", 0},
};

constexpr Case kCases32[] = {
	{"inc", "40", 1},
	{"push_es", "06", 1},
	{"pusha", "60", 1},
	{"into", "ce", 1},
	{"salc", "d6", 1},
	{"aam", "d4 0a", 2, 0, false, 1, 1},
	{"arpl", "63 c0", 2},
	{"group_82", "82 c0 01", 3, 0, false, 2, 1},
	{"absolute", "8b 05 10 20 30 40", 6, 0, false, 0, 0, 2},
	{"sib_no_base", "8b 04 25 28 00 00 00", 7, 0, false, 0, 0, 3},
	{"disp32", "8b 80 10 00 00 00", 6, 0, false, 0, 0, 2},
	{"call_rel32", "e8 0d fc ff ff", 5, 1, true},
	{"call_rel16", "66 e8 00 01", 4, 0, true, 2, 2},
	{"jcc_rel32", "0f 84 00 01 00 00", 6, 2, true},
	{"jcc_rel16", "66 0f 84 00 01", 5, 0, true, 3, 2},
	{"moffs", "a1 01 02 03 04", 5, 0, false, 1, 4},
	{"moffs_address_size", "67 a1 01 02", 4, 0, false, 2, 2},
	{"mov_imm32", "b8 01 02 03 04", 5, 0, false, 1, 4},
	{"mov_imm16", "66 b8 01 02", 4, 0, false, 2, 2},
	{"address16_disp16", "67 8b 06 34 12", 5},
	{"address16_disp8", "67 8b 46 08", 4},
	{"address16_mod2", "67 8b 80 34 12", 5},
	{"les", "c4 06", 2},
	{"vex2", "c5 f8 77", 3},
	{"vex3_map3_imm", "c4 e3 7d 18 c1 01", 6, 0, false, 5, 1},
	{"evex_absolute", "62 f1 7c 48 10 05 00 00 00 00", 10, 0, false, 0, 0, 6},
	{"far_call", "9a 01 02 03 04 05 06", 7, 0, false, 1, 6},
	{"far_jmp16", "66 ea 01 02 03 04", 6, 0, false, 2, 4},
	{"truncated", "e8 00 00", 0},
	{"empty", "", 0},
};

weld_test::Bytes from_hex(std::string_view hex)
{
	weld_test::Bytes bytes;
	const auto nibble = [](char c) {
		return c <= '9' ? c - '0' : c - 'a' + 10;
	};
	for (std::size_t at = 0; at + 1 < hex.size(); at += 3) {
		bytes.push_back(static_cast<std::byte>((nibble(hex[at]) << 4) | nibble(hex[at + 1])));
	}
	return bytes;
}

void expect_case(const weld::detail::Instruction &got, const Case &c)
{
	EXPECT_EQ(got.length, c.length) << c.name;
	if (c.length == 0) {
		return;
	}
	EXPECT_EQ(got.field, c.field) << c.name;
	EXPECT_EQ(got.branch, c.branch) << c.name;
	EXPECT_EQ(got.immediate, c.immediate) << c.name;
	EXPECT_EQ(got.immediate_size, c.immediate_size) << c.name;
	EXPECT_EQ(got.displacement32, c.displacement32) << c.name;
}

TEST(X86Decode, EveryCase)
{
	for (const Case &c : kCases) {
		expect_case(weld::detail::decode_instruction(from_hex(c.hex)), c);
	}
}

TEST(X86Decode, EveryCaseIn32BitMode)
{
	for (const Case &c : kCases32) {
		expect_case(weld::detail::decode_instruction32(from_hex(c.hex)), c);
		const weld_test::Bytes bytes = from_hex(c.hex);
		for (std::size_t size = 0; size < c.length; ++size) {
			EXPECT_EQ(weld::detail::decode_instruction32(std::span(bytes).first(size)).length, 0)
				<< c.name << " " << size;
		}
	}
}

TEST(X86Decode, BytesAfterTheInstructionDoNotMatter)
{
	for (const Case &c : kCases) {
		if (c.length == 0) {
			continue;
		}
		weld_test::Bytes bytes = from_hex(c.hex);
		bytes.resize(bytes.size() + 16, std::byte{0xE8});
		expect_case(weld::detail::decode_instruction(bytes), c);
	}
}

TEST(X86Decode, EveryTruncationIsInvalid)
{
	for (const Case &c : kCases) {
		const weld_test::Bytes bytes = from_hex(c.hex);
		for (std::size_t size = 0; size < c.length; ++size) {
			EXPECT_EQ(weld::detail::decode_instruction(std::span(bytes).first(size)).length, 0)
				<< c.name << " " << size;
		}
	}
}

void expect_same(const weld::detail::Instruction &fast, const weld::detail::Instruction &ref)
{
	ASSERT_EQ(fast.length, ref.length);
	ASSERT_EQ(fast.field, ref.field);
	ASSERT_EQ(fast.branch, ref.branch);
	ASSERT_EQ(fast.immediate, ref.immediate);
	ASSERT_EQ(fast.immediate_size, ref.immediate_size);
	ASSERT_EQ(fast.displacement32, ref.displacement32);
}

TEST(X86Decode, Fast15MatchesReferenceOracle)
{
	const auto check = [](const std::array<std::byte, 15> &buf) {
		expect_same(weld::detail::decode_instruction_15(buf.data()), weld::detail::decode_instruction(buf));
		expect_same(weld::detail::decode_instruction32_15(buf.data()), weld::detail::decode_instruction32(buf));
	};

	for (const Case &c : kCases) {
		const weld_test::Bytes bytes = from_hex(c.hex);
		std::array<std::byte, 15> buf{};
		for (std::size_t i = 0; i < bytes.size() && i < buf.size(); ++i) {
			buf[i] = bytes[i];
		}
		check(buf);
	}

	constexpr std::array<std::uint8_t, 10> kModRms = {0x00, 0x04, 0x05, 0x40, 0x44, 0x45, 0x80, 0x84, 0x85, 0xC0};
	constexpr std::array<std::uint8_t, 5> kPrefixes = {0x00, 0x66, 0x67, 0xF3, 0x48};
	for (std::uint8_t p0 : kPrefixes) {
		for (std::uint8_t p1 : kPrefixes) {
			for (unsigned op = 0; op < 256; ++op) {
				for (std::uint8_t modrm : kModRms) {
					std::array<std::byte, 15> buf{};
					std::size_t at = 0;
					if (p0 != 0) {
						buf[at++] = static_cast<std::byte>(p0);
					}
					if (p1 != 0) {
						buf[at++] = static_cast<std::byte>(p1);
					}
					buf[at++] = static_cast<std::byte>(op);
					buf[at++] = static_cast<std::byte>(modrm);
					buf[at++] = std::byte{0x25}; // SIB no-base (base == 5)
					check(buf);
				}
			}
		}
	}

	// Exhaustive 2-byte (0F xx) opcodes with prefix and ModRM variants.
	for (std::uint8_t p0 : {std::uint8_t{0}, std::uint8_t{0x66}, std::uint8_t{0x67}, std::uint8_t{0x48}}) {
		for (unsigned op2 = 0; op2 < 256; ++op2) {
			for (std::uint8_t modrm : kModRms) {
				std::array<std::byte, 15> buf{};
				std::size_t at = 0;
				if (p0 != 0) {
					buf[at++] = static_cast<std::byte>(p0);
				}
				buf[at++] = std::byte{0x0F};
				buf[at++] = static_cast<std::byte>(op2);
				buf[at++] = static_cast<std::byte>(modrm);
				buf[at++] = std::byte{0x25};
				check(buf);
			}
		}
	}

	// 1,000,000 random 15-byte sequences (covering 3+ prefixes, VEX/EVEX, XOP, 0F 38/3A, etc.).
	std::uint64_t state = 0x57454C44ULL;
	const auto next_u64 = [&]() noexcept {
		state += 0x9E3779B97F4A7C15ULL;
		std::uint64_t z = state;
		z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31U);
	};
	for (std::size_t i = 0; i < 1'000'000; ++i) {
		const std::uint64_t lo = next_u64();
		const std::uint64_t hi = next_u64();
		std::array<std::byte, 15> buf{};
		for (std::size_t b = 0; b < 8; ++b) {
			buf[b] = static_cast<std::byte>((lo >> (b * 8)) & 0xFFU);
		}
		for (std::size_t b = 0; b < 7; ++b) {
			buf[8 + b] = static_cast<std::byte>((hi >> (b * 8)) & 0xFFU);
		}
		check(buf);
	}
}

// FORMAT.md makes the tables of these headers part of prediction rules 1 as of v1.0.0, so a change to any of them
// is a change of the format: this digest of them must not change.
TEST(RuleTables, KeepTheirOnePointZeroContent)
{
	std::uint64_t digest = 0xCBF29CE484222325U;
	const auto add = [&](unsigned value) {
		digest = (digest ^ (value & 0xFFU)) * 0x100000001B3U;
	};
	for (const std::string_view table :
	     {weld::detail::x86::kOneByte, weld::detail::x86::kTwoByte, weld::detail::x86::kOneByte32}) {
		for (const char c : table) {
			add(static_cast<unsigned char>(c));
		}
	}
	for (const std::uint8_t v : weld::detail::x86::kModRm) {
		add(v);
	}
	for (unsigned op = 0; op < 256; ++op) {
		add(static_cast<unsigned>(weld::detail::cil::operand(op)));
		add(static_cast<unsigned>(weld::detail::cil::operand_fe(op)));
		const weld::detail::dex::Format format = weld::detail::dex::format(op);
		add(format.units);
		add(static_cast<unsigned>(format.index));
	}
	for (const weld::detail::cil::TableSpec &table : weld::detail::cil::kTableSpecs) {
		add(table.count);
		for (const weld::detail::cil::ColumnSpec &column : table.columns) {
			add(static_cast<unsigned>(column.column));
			add(column.of);
		}
	}
	for (const weld::detail::cil::FamilySpec &family : weld::detail::cil::kFamilySpecs) {
		add(family.bits);
		add(family.count);
		for (const std::uint8_t table : family.tables) {
			add(table);
		}
	}
	EXPECT_EQ(digest, 4682257225897742428U);
}

} // namespace
