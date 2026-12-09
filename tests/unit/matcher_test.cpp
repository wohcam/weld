#include "match/matcher.hpp"
#include "core/parallel.hpp"
#include "match/suffix_array.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace {

using weld::detail::Copy;
using weld::detail::LiteralPricing;
using weld_test::Bytes;
using weld_test::random_bytes;

template<class Index>
std::vector<Copy> match(const Bytes &old_data, const Bytes &new_data, LiteralPricing pricing = LiteralPricing::kIndex)
{
	std::vector<Index> sa(old_data.size());
	weld::detail::build_suffix_array<Index>(old_data, sa);
	weld::detail::Workers one(1);
	const std::vector<Index> ranges = weld::detail::prefix_ranges<Index>(old_data, sa, one);
	return weld::detail::match<Index>(old_data, sa, ranges, new_data, nullptr, pricing);
}

// Checks the copy list's invariants, rebuilds new from old, the differences and the literals, and returns the number
// of literal bytes.
std::uint64_t replay(const Bytes &old_data, const Bytes &new_data, const std::vector<Copy> &copies)
{
	Bytes differences;
	Bytes literals;
	std::uint64_t at = 0;
	for (const Copy &copy : copies) {
		EXPECT_GT(copy.length, 0U);
		EXPECT_GE(copy.new_pos, at);
		EXPECT_LE(copy.new_pos + copy.length, new_data.size());
		EXPECT_LE(copy.old_pos + copy.length, old_data.size());
		if (copy.new_pos < at || copy.new_pos + copy.length > new_data.size() ||
		    copy.old_pos + copy.length > old_data.size()) {
			return new_data.size();
		}
		literals.insert(literals.end(), new_data.begin() + static_cast<std::ptrdiff_t>(at),
				new_data.begin() + static_cast<std::ptrdiff_t>(copy.new_pos));
		for (std::uint64_t i = 0; i < copy.length; ++i) {
			differences.push_back(
				static_cast<std::byte>(static_cast<unsigned>(new_data[copy.new_pos + i]) -
						       static_cast<unsigned>(old_data[copy.old_pos + i])));
		}
		at = copy.new_pos + copy.length;
	}
	literals.insert(literals.end(), new_data.begin() + static_cast<std::ptrdiff_t>(at), new_data.end());

	Bytes rebuilt;
	std::size_t next_literal = 0;
	std::size_t next_difference = 0;
	at = 0;
	for (const Copy &copy : copies) {
		for (; at < copy.new_pos; ++at) {
			rebuilt.push_back(literals[next_literal++]);
		}
		for (std::uint64_t i = 0; i < copy.length; ++i, ++at) {
			rebuilt.push_back(
				static_cast<std::byte>(static_cast<unsigned>(old_data[copy.old_pos + i]) +
						       static_cast<unsigned>(differences[next_difference++])));
		}
	}
	for (; at < new_data.size(); ++at) {
		rebuilt.push_back(literals[next_literal++]);
	}
	EXPECT_EQ(rebuilt, new_data);
	return literals.size();
}

TEST(LooksRandom, FlatHistogramsOfAtLeastAKibibyte)
{
	EXPECT_TRUE(weld::detail::looks_random(random_bytes(1024, 7)));
	EXPECT_TRUE(weld::detail::looks_random(random_bytes(1 << 20, 8)));
	EXPECT_FALSE(weld::detail::looks_random(random_bytes(1023, 9)));
	EXPECT_FALSE(weld::detail::looks_random(random_bytes(4096, 10, 128)));
	EXPECT_FALSE(weld::detail::looks_random(Bytes(4096)));
}

template<class Index> class Matcher : public testing::Test {};

using Widths = testing::Types<std::uint32_t, std::uint64_t>;
TYPED_TEST_SUITE(Matcher, Widths);

TYPED_TEST(Matcher, SerialAndParallelPrefixRangesAgreeIncludingTheLastByte)
{
	for (const Bytes &data : {Bytes{}, Bytes{std::byte{0}}, Bytes{std::byte{255}},
				  Bytes{std::byte{'a'}, std::byte{0}, std::byte{'a'}}, random_bytes(65536, 712)}) {
		std::vector<TypeParam> suffixes(data.size());
		weld::detail::build_suffix_array<TypeParam>(data, suffixes);
		weld::detail::Workers one(1);
		weld::detail::Workers four(4);
		const auto ranges = weld::detail::prefix_ranges<TypeParam>(data, suffixes, one);
		EXPECT_EQ(ranges, weld::detail::prefix_ranges<TypeParam>(data, suffixes, four));
		ASSERT_EQ(ranges.size(), 65537U);
		EXPECT_TRUE(std::ranges::is_sorted(ranges));
		EXPECT_EQ(ranges.front(), 0U);
		EXPECT_EQ(ranges.back(), data.size());
		for (std::size_t i = 0; i < suffixes.size(); ++i) {
			const std::size_t at = suffixes[i];
			const auto first = std::to_integer<unsigned>(data[at]);
			const unsigned second = at + 1 < data.size() ? std::to_integer<unsigned>(data[at + 1]) : 0;
			const auto key = (first << 8U) | second;
			EXPECT_LE(ranges[key], i);
			EXPECT_GT(ranges[key + 1], i);
		}
	}
}

TYPED_TEST(Matcher, EmptyInputs)
{
	const Bytes some = random_bytes(100, 1);
	EXPECT_TRUE(match<TypeParam>({}, {}).empty());
	EXPECT_TRUE(match<TypeParam>(some, {}).empty());
	EXPECT_TRUE(match<TypeParam>({}, some).empty());
}

TYPED_TEST(Matcher, IdenticalFilesAreOneCopy)
{
	for (std::size_t size : {100U, 70000U}) {
		const Bytes data = random_bytes(size, static_cast<std::uint32_t>(size));
		EXPECT_EQ(match<TypeParam>(data, data), (std::vector<Copy>{{0, 0, size}})) << size;
	}
}

TYPED_TEST(Matcher, HashIndexFindsMovedAndEditedCopies)
{
	const Bytes old_data = random_bytes(200'000, 3);
	Bytes new_data = random_bytes(100, 4);
	new_data.insert(new_data.end(), old_data.begin() + 150'000, old_data.end());
	new_data.insert(new_data.end(), old_data.begin() + 1000, old_data.begin() + 120'000);
	for (std::size_t at = 500; at < new_data.size(); at += 4000) {
		new_data[at] = static_cast<std::byte>(std::to_integer<unsigned>(new_data[at]) + 1);
	}
	weld::detail::Workers one(1);
	weld::detail::Workers four(4);
	const weld::detail::HashIndex<TypeParam> serial(old_data, one);
	const weld::detail::HashIndex<TypeParam> parallel(old_data, four);
	const std::vector<Copy> copies = weld::detail::match<TypeParam>(old_data, serial, new_data);
	EXPECT_EQ(copies, weld::detail::match<TypeParam>(old_data, parallel, new_data));
	EXPECT_LT(replay(old_data, new_data, copies), 1000U);
	EXPECT_TRUE(weld::detail::match<TypeParam>({}, weld::detail::HashIndex<TypeParam>({}, one), new_data).empty());
	const Bytes tiny = random_bytes(5, 5);
	EXPECT_EQ(replay(tiny, new_data,
			 weld::detail::match<TypeParam>(tiny, weld::detail::HashIndex<TypeParam>(tiny, one), new_data)),
		  new_data.size());
}

TYPED_TEST(Matcher, UnrelatedFilesAreMostlyLiterals)
{
	const Bytes old_data = random_bytes(5000, 1);
	const Bytes new_data = random_bytes(5000, 2);
	EXPECT_GT(replay(old_data, new_data, match<TypeParam>(old_data, new_data)), 4000U);
}

TYPED_TEST(Matcher, InsertedBlockIsTheOnlyLiteral)
{
	const Bytes old_data = random_bytes(20000, 3);
	const Bytes block = random_bytes(500, 4);
	Bytes new_data = old_data;
	new_data.insert(new_data.begin() + 7000, block.begin(), block.end());
	EXPECT_LE(replay(old_data, new_data, match<TypeParam>(old_data, new_data)), 520U);
}

TYPED_TEST(Matcher, DeletedAndMovedBlocksNeedFewLiterals)
{
	const Bytes old_data = random_bytes(30000, 5);
	Bytes new_data(old_data.begin() + 20000, old_data.end());
	new_data.insert(new_data.end(), old_data.begin(), old_data.begin() + 9000);
	new_data.insert(new_data.end(), old_data.begin() + 12000, old_data.begin() + 20000);
	EXPECT_LE(replay(old_data, new_data, match<TypeParam>(old_data, new_data)), 64U);
}

TYPED_TEST(Matcher, SparseChangesStayInsideCopies)
{
	const Bytes old_data = random_bytes(20000, 6);
	Bytes new_data = old_data;
	for (std::size_t i = 50; i < new_data.size(); i += 97) {
		new_data[i] ^= std::byte{0x5a};
	}
	EXPECT_LE(replay(old_data, new_data, match<TypeParam>(old_data, new_data)), 200U);
}

TYPED_TEST(Matcher, RandomEditsReplay)
{
	for (std::uint32_t seed = 0; seed < 60; ++seed) {
		const Bytes old_data = random_bytes(1 + ((seed * 131) % 4000), seed, seed % 3 == 0 ? 4 : 256);
		const Bytes new_data = weld_test::mutate(old_data, seed + 1000, 1 + static_cast<int>(seed % 10));
		replay(old_data, new_data, match<TypeParam>(old_data, new_data));
	}
}

TYPED_TEST(Matcher, ReusedScratchPreservesCopyChoicesAfterEdits)
{
	const Bytes old_data = random_bytes(2048, 97, 9);
	Bytes edited = weld_test::mutate(old_data, 3, 14);
	for (std::size_t i = 31; i < edited.size(); i += 9) {
		edited[i] ^= std::byte{13};
	}
	const std::vector<Copy> expected{{0, 0, 661},      {662, 694, 59},   {725, 769, 61},
					 {788, 907, 231},  {1022, 665, 26},  {1144, 1140, 156},
					 {1303, 1354, 96}, {1403, 1483, 59}, {1465, 1552, 489}};
	const std::vector<Copy> fast{{0, 0, 661}, {1022, 665, 26}, {1148, 1144, 152}, {1465, 1552, 489}};
	weld::detail::Workers workers(2);
	std::vector<TypeParam> order(old_data.size());
	weld::detail::build_suffix_array<TypeParam>(old_data, order);
	const auto ranges = weld::detail::prefix_ranges<TypeParam>(old_data, order, workers);
	const weld::detail::HashIndex<TypeParam> index(old_data, workers);
	weld::detail::MatchScratch scratch(64);
	for (const auto mode : {LiteralPricing::kIndex, LiteralPricing::kPlain, LiteralPricing::kIndex}) {
		EXPECT_EQ(weld::detail::match<TypeParam>(old_data, order, ranges, edited, &scratch, mode), expected);
		EXPECT_EQ(weld::detail::match<TypeParam>(old_data, index, edited, &scratch), fast);
	}
}

TYPED_TEST(Matcher, OneByteSuffixOfOldStaysInBounds)
{
	Bytes old_data = random_bytes(3000, 11, 4);
	old_data.back() = std::byte{0x7a};
	Bytes new_data(20, std::byte{0});
	new_data[0] = std::byte{0x79};
	new_data[1] = std::byte{0xff};
	new_data[10] = std::byte{0x7a};
	new_data.insert(new_data.end(), old_data.begin(), old_data.begin() + 1000);
	replay(old_data, new_data, match<TypeParam>(old_data, new_data));
}

TYPED_TEST(Matcher, RepetitiveInputsReplay)
{
	const Bytes zeros(3000, std::byte{0});
	Bytes ones(2000, std::byte{1});
	ones.insert(ones.end(), zeros.begin(), zeros.end());
	replay(zeros, ones, match<TypeParam>(zeros, ones));
	replay(ones, zeros, match<TypeParam>(ones, zeros));
	const Bytes two_letters = random_bytes(3000, 9, 2);
	const Bytes edited = weld_test::mutate(two_letters, 10);
	replay(two_letters, edited, match<TypeParam>(two_letters, edited));
}

constexpr std::size_t kRecordSize = 64;
constexpr std::size_t kRepeats = 16;

// Structured 4-byte records where each 64-byte slice in new repeats verbatim across pages while matching old only at
// ~65% equality (exact 8-byte prefix plus 1-2 mutated bytes per 4-byte word).
std::pair<Bytes, Bytes> repeated_records()
{
	const Bytes pattern = random_bytes(kRecordSize, 42);
	Bytes old_data;
	Bytes new_data;
	old_data.reserve(kRecordSize * kRepeats * 2);
	new_data.reserve(kRecordSize * kRepeats * 2);
	for (std::size_t r = 0; r < kRepeats; ++r) {
		const Bytes sep_old = random_bytes(kRecordSize, static_cast<std::uint32_t>(100 + r));
		const Bytes sep_new = random_bytes(kRecordSize, static_cast<std::uint32_t>(200 + r));
		old_data.insert(old_data.end(), sep_old.begin(), sep_old.end());
		new_data.insert(new_data.end(), sep_new.begin(), sep_new.end());
		Bytes noisy_old = pattern;
		for (std::size_t i = 8; i < kRecordSize; i += 4) {
			noisy_old[i] ^= static_cast<std::byte>(0x13 + r);
			noisy_old[i + 1] ^= static_cast<std::byte>(0x57 + (r * 3));
		}
		old_data.insert(old_data.end(), noisy_old.begin(), noisy_old.end());
		new_data.insert(new_data.end(), pattern.begin(), pattern.end());
	}
	return {old_data, new_data};
}

TYPED_TEST(Matcher, DropsNoisyCopiesWhenNewRepeatsStructuredRecords)
{
	const auto [old_data, new_data] = repeated_records();
	const std::vector<Copy> copies = match<TypeParam>(old_data, new_data);
	const std::uint64_t literals = replay(old_data, new_data, copies);
	// Repeating records should mostly fall back to literals rather than noisy copies.
	EXPECT_GT(literals, kRecordSize * kRepeats * 3 / 2);
}

TYPED_TEST(Matcher, PlainPricingKeepsNoisyCopiesOfRepeatedRecords)
{
	const auto [old_data, new_data] = repeated_records();
	const std::uint64_t indexed = replay(old_data, new_data, match<TypeParam>(old_data, new_data));
	const std::uint64_t plain =
		replay(old_data, new_data, match<TypeParam>(old_data, new_data, LiteralPricing::kPlain));
	EXPECT_LT(plain, indexed);
}

TEST(LiteralPrices, AgreeByteByByteAndNeverFall)
{
	for (std::uint32_t seed = 0; seed < 24; ++seed) {
		const Bytes history = random_bytes(std::size_t{700} * (seed % 4), seed, seed % 2 == 0 ? 256 : 5);
		// A small alphabet makes runs, and runs of 0 and 255 are priced apart from runs of other values.
		Bytes bytes = random_bytes(400 + (seed * 97), seed + 100, seed % 3 == 0 ? 256 : 2 + (seed % 7));
		std::ranges::replace(bytes, std::byte{1}, std::byte{255});
		const auto prices = weld::detail::literal_prefix_prices(history, bytes);
		ASSERT_EQ(prices.size(), bytes.size() + 1);
		std::size_t last = 0;
		for (std::size_t n = 0; n < prices.size(); ++n) {
			ASSERT_EQ(prices[n].first, prices[n].second) << "seed " << seed << ", " << n << " bytes";
			ASSERT_GE(prices[n].first, last) << "seed " << seed << ", " << n << " bytes";
			last = prices[n].first;
		}
	}
}

} // namespace
