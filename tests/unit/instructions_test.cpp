#include "exe/exe_references.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string_view>

namespace {

using weld::detail::Kind;

struct Case {
	std::string_view name;
	Kind kind;
	std::uint32_t word;
	std::uint64_t address;
	std::uint64_t target;
};

// Words as little-endian 4-byte values and targets as llvm-objdump prints them; a RISC-V low instruction's address is
// its AUIPC's, and its target the offset it adds.
constexpr Case kCases[] = {
	{"bl", Kind::kThumb24, 0xFC0BF000, 0x208DE, 0x210F8},
	{"b_w", Kind::kThumb24, 0xBFD4F000, 0x10180, 0x1112C},
	{"blx", Kind::kThumbBlx, 0xEFD4F000, 0x10184, 0x11130},
	{"beq_w", Kind::kThumb20, 0x87D6F000, 0x1017C, 0x1112C},
	{"bne_w_back", Kind::kThumb20, 0xAFF8F47F, 0x10188, 0x1017C},
	{"bge", Kind::kRvBranch, 0x3CB558E3, 0x1296, 0x1E66},
	{"beq", Kind::kRvBranch, 0x00D60463, 0x129A, 0x12A2},
	{"j_back", Kind::kRvJal, 0xFF9FF06F, 0x129E, 0x1296},
	{"jal", Kind::kRvJal, 0x3C5000EF, 0x12A2, 0x1E66},
	{"auipc", Kind::kRvAuipc, 0x00004597, 0x2B08, 0x6B08},
	{"auipc_back", Kind::kRvAuipc, 0xFFFFE617, 0x2AE4, 0xAE4},
	{"sw_low", Kind::kRvLowS, 0xBA95AC23, 0, 0xFFFFFFFFFFFFFBB8},
	{"addi_low", Kind::kRvLowI, 0x0C860613, 0, 0xC8},
	{"b_n", Kind::kThumb11, 0x0000E02C, 0x208DA, 0x20936},
	{"beq_n", Kind::kThumb8, 0x0000D003, 0x2093E, 0x20948},
	{"cbz", Kind::kThumbCb, 0x0000B140, 0x10000, 0x10014},
	{"cbnz_far", Kind::kThumbCb, 0x0000BBF9, 0x10002, 0x10084},
	{"ldr_literal", Kind::kThumbLdr, 0x0000491C, 0x10AD6, 0x10B48},
	{"adr", Kind::kThumbAdr, 0x0000A210, 0x10002, 0x10044},
	{"c_j", Kind::kRvJump11, 0x0000A035, 0x12434, 0x12460},
	{"c_j_far", Kind::kRvJump11, 0x0000A0B9, 0x1243E, 0x1248C},
	{"c_beqz", Kind::kRvBranch8, 0x0000C511, 0x12494, 0x124A0},
	{"c_bnez_back", Kind::kRvBranch8, 0x0000FD65, 0x12494, 0x1248C},
};

std::uint64_t target_of(const Case &c)
{
	return weld::detail::is_riscv(c.kind) ? weld::detail::riscv::target_of(c.kind, c.word, c.address)
					      : weld::detail::thumb::target_of(c.kind, c.word, c.address);
}

std::optional<std::uint32_t> recode(Kind kind, std::uint32_t word, std::uint64_t address, std::uint64_t target)
{
	return weld::detail::is_riscv(kind) ? weld::detail::riscv::recode(kind, word, address, target)
					    : weld::detail::thumb::recode(kind, word, address, target);
}

bool matches(Kind kind, std::uint32_t word)
{
	return weld::detail::is_riscv(kind) ? weld::detail::riscv::matches(kind, word)
					    : weld::detail::thumb::matches(kind, word);
}

TEST(Instructions, NameTheTargetsObjdumpNames)
{
	for (const Case &c : kCases) {
		EXPECT_TRUE(matches(c.kind, c.word)) << c.name;
		EXPECT_EQ(target_of(c), c.target) << c.name;
	}
}

// A whole AUIPC pair: its target is the AUIPC's upper address plus the low instruction's offset, and recoding the
// pair for a target that moved changes both so that they name it.
TEST(Instructions, RecodeAnAuipcPairForAMovedTarget)
{
	const std::uint32_t auipc = 0x00004597;
	const std::uint32_t store = 0xBA95AC23;
	const std::uint64_t at = 0x2B08;
	const std::uint64_t target = 0x66C0;
	ASSERT_EQ(weld::detail::riscv::target_of(Kind::kRvAuipc, auipc, at) +
			  weld::detail::riscv::target_of(Kind::kRvLowS, store, 0),
		  target);
	for (const std::uint64_t moved : {target + 0x9C0, target - 0x7FF, target + 0x12345678}) {
		const std::optional<std::uint32_t> upper =
			weld::detail::riscv::recode(Kind::kRvAuipc, auipc, at, moved);
		const std::optional<std::uint32_t> low = weld::detail::riscv::recode(Kind::kRvLowS, store, at, moved);
		ASSERT_TRUE(upper.has_value() && low.has_value());
		EXPECT_EQ(weld::detail::riscv::target_of(Kind::kRvAuipc, upper.value_or(0), at) +
				  weld::detail::riscv::target_of(Kind::kRvLowS, low.value_or(0), 0),
			  moved);
	}
}

// Recoding a word's own target gives the word back, for every word of each kind's form that the low bits of a
// counter reach, and a target out of reach or not aligned does not recode.
TEST(Instructions, RecodeTheirOwnTargetsAndRefuseWhatDoesNotFit)
{
	constexpr Kind kKinds[] = {Kind::kThumb24, Kind::kThumbBlx, Kind::kThumb20,  Kind::kThumb11, Kind::kThumb8,
				   Kind::kThumbCb, Kind::kThumbLdr, Kind::kThumbAdr, Kind::kRvJal,   Kind::kRvBranch,
				   Kind::kRvAuipc, Kind::kRvJump11, Kind::kRvBranch8};
	std::uint64_t state = 0x57454C44;
	for (const Kind kind : kKinds) {
		int seen = 0;
		for (int i = 0; i < 2'000'000 && seen < 20'000; ++i) {
			state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
			const auto word = static_cast<std::uint32_t>(state >> 32U);
			if (!matches(kind, word)) {
				continue;
			}
			++seen;
			const std::uint64_t address = 0x100000 + ((state >> 8U) & 0xFFFFEU);
			const std::uint64_t target = weld::detail::is_riscv(kind)
							     ? weld::detail::riscv::target_of(kind, word, address)
							     : weld::detail::thumb::target_of(kind, word, address);
			ASSERT_EQ(recode(kind, word, address, target), word) << static_cast<int>(kind) << " " << word;
		}
		EXPECT_GT(seen, 1000) << static_cast<int>(kind);
	}
	EXPECT_FALSE(recode(Kind::kThumb24, 0xFC0BF000, 0x10000, 0x10000 + 4 + (std::uint64_t{1} << 24)));
	EXPECT_FALSE(recode(Kind::kThumb24, 0xFC0BF000, 0x10000, 0x10005));
	EXPECT_FALSE(recode(Kind::kThumbBlx, 0xEFD4F000, 0x10000, 0x10006));
	EXPECT_FALSE(recode(Kind::kThumb20, 0x87D6F000, 0x10000, 0x10000 + 4 + (std::uint64_t{1} << 20)));
	EXPECT_FALSE(recode(Kind::kRvJal, 0x3C5000EF, 0x10000, 0x10000 + (std::uint64_t{1} << 20)));
	EXPECT_FALSE(recode(Kind::kRvBranch, 0x3CB558E3, 0x10000, 0x10000 + 4096));
	EXPECT_FALSE(recode(Kind::kRvBranch, 0x3CB558E3, 0x10000, 0x10001));
	EXPECT_FALSE(recode(Kind::kThumb11, 0xE02C, 0x10000, 0x10000 + 4 + 2048));
	EXPECT_FALSE(recode(Kind::kThumb8, 0xD003, 0x10000, 0x10000 + 4 - 258));
	EXPECT_FALSE(recode(Kind::kThumbCb, 0xB140, 0x10000, 0x10000 + 2));
	EXPECT_FALSE(recode(Kind::kThumbCb, 0xB140, 0x10000, 0x10000 + 4 + 128));
	EXPECT_FALSE(recode(Kind::kThumbLdr, 0x491C, 0x10000, 0x10000 + 4 + 1024));
	EXPECT_FALSE(recode(Kind::kThumbAdr, 0xA210, 0x10000, 0x10000 + 6));
	EXPECT_FALSE(recode(Kind::kRvJump11, 0xA035, 0x10000, 0x10000 + 2048));
	EXPECT_FALSE(recode(Kind::kRvBranch8, 0xC511, 0x10000, 0x10000 - 258));
}

// An instruction of 2 bytes is the low halfword of its word: recoding it leaves the other halfword as it is.
TEST(Instructions, RecodeOnlyTheLowHalfwordOfANarrowField)
{
	for (const Case &c : kCases) {
		if (!weld::detail::is_narrow(c.kind)) {
			continue;
		}
		const std::uint32_t word = c.word | 0xF7A50000U;
		const std::uint64_t moved = c.target + (c.kind == Kind::kThumbCb ? 0 : 4);
		const std::optional<std::uint32_t> recoded = recode(c.kind, word, c.address, moved);
		ASSERT_TRUE(recoded.has_value()) << c.name;
		EXPECT_EQ(recoded.value_or(0) >> 16U, 0xF7A5U) << c.name;
		const Case recoded_case{.name = c.name,
					.kind = c.kind,
					.word = recoded.value_or(0),
					.address = c.address,
					.target = moved};
		EXPECT_EQ(target_of(recoded_case), moved) << c.name;
	}
}

} // namespace
