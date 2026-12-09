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
	constexpr Kind kKinds[] = {Kind::kThumb24, Kind::kThumbBlx, Kind::kThumb20,
				   Kind::kRvJal,   Kind::kRvBranch, Kind::kRvAuipc};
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
}

} // namespace
