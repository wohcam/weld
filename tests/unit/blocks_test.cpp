#include "match/blocks.hpp"
#include "match/matcher.hpp"
#include "core/parallel.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace {

using weld::detail::Copy;
using weld_test::Bytes;
using weld_test::random_bytes;

std::uint64_t check_copies(const Bytes &old_data, const Bytes &new_data, const std::vector<Copy> &copies)
{
	std::uint64_t covered = 0;
	std::uint64_t at = 0;
	for (const Copy &copy : copies) {
		EXPECT_GT(copy.length, 0U);
		EXPECT_GE(copy.new_pos, at);
		EXPECT_LE(copy.new_pos + copy.length, new_data.size());
		EXPECT_LE(copy.old_pos + copy.length, old_data.size());
		for (std::uint64_t i = 0; i < copy.length; ++i) {
			EXPECT_EQ(old_data[copy.old_pos + i], new_data[copy.new_pos + i]);
		}
		at = copy.new_pos + copy.length;
		covered += copy.length;
	}
	return covered;
}

TEST(MatchBlocks, FindsTheIdenticalRuns)
{
	const Bytes old_data = random_bytes(200000, 1);
	Bytes new_data = old_data;
	new_data[30000] ^= std::byte{1};
	const Bytes block = random_bytes(777, 2);
	new_data.insert(new_data.begin() + 60000, block.begin(), block.end());
	new_data.erase(new_data.begin() + 150000, new_data.begin() + 150100);
	weld::detail::Workers one(1);
	const std::vector<Copy> copies = weld::detail::match_blocks(old_data, new_data, one);
	EXPECT_EQ(copies.size(), 4U);
	EXPECT_GE(check_copies(old_data, new_data, copies), new_data.size() - 777 - (3 * weld::detail::kBlockSize));
}

TEST(MatchBlocks, SameForAnyThreadCount)
{
	const Bytes old_data = random_bytes(3'000'000, 3, 4);
	const Bytes new_data = weld_test::mutate(old_data, 4, 25);
	weld::detail::Workers single(1);
	weld::detail::Workers two(2);
	weld::detail::Workers seven(7);
	const std::vector<Copy> one = weld::detail::match_blocks(old_data, new_data, single);
	EXPECT_FALSE(one.empty());
	check_copies(old_data, new_data, one);
	EXPECT_EQ(weld::detail::match_blocks(old_data, new_data, two), one);
	EXPECT_EQ(weld::detail::match_blocks(old_data, new_data, seven), one);
}

TEST(MatchBlocks, SearchesBetweenKnownCopies)
{
	const Bytes old_data = random_bytes(3'000'000, 14);
	const Bytes &new_data = old_data;
	const std::vector<Copy> known{{100'000, 100'000, 1'500'000}, {1'600'500, 1'600'500, 200}};
	weld::detail::Workers one(1);
	weld::detail::Workers four(4);
	EXPECT_EQ(weld::detail::match_blocks(old_data, new_data, one, nullptr, std::span(known).first(1)),
		  (std::vector<Copy>{{0, 0, old_data.size()}}));
	// The 500 bytes between two known copies are fewer than a block.
	const std::vector<Copy> copies =
		weld::detail::match_blocks(old_data, new_data, one, nullptr, std::span(known).first(2));
	EXPECT_EQ(copies, (std::vector<Copy>{{0, 0, 1'600'000}, {1'600'500, 1'600'500, 1'399'500}}));
	EXPECT_EQ(weld::detail::match_blocks(old_data, new_data, four, nullptr, std::span(known).first(2)), copies);
	const Bytes small = random_bytes(100, 15);
	const std::vector<Copy> all{{0, 0, 100}};
	EXPECT_EQ(weld::detail::match_blocks(small, small, one, nullptr, all), all);
}

TEST(MatchBlocks, NothingBelowABlock)
{
	weld::detail::Workers one(1);
	const Bytes data = random_bytes(weld::detail::kBlockSize - 1, 5);
	EXPECT_TRUE(weld::detail::match_blocks(data, data, one).empty());
	EXPECT_TRUE(weld::detail::match_blocks({}, data, one).empty());
	const Bytes block = random_bytes(weld::detail::kBlockSize, 6);
	EXPECT_EQ(weld::detail::match_blocks(block, block, one), (std::vector<Copy>{{0, 0, block.size()}}));
}

TEST(MatchBlocks, PrefersCollinearContinuationOnPeriodicData)
{
	const Bytes period = random_bytes(256, 71);
	Bytes old_data;
	old_data.reserve(std::size_t{3} << 20);
	while (old_data.size() < (std::size_t{3} << 20)) {
		old_data.insert(old_data.end(), period.begin(), period.end());
	}
	Bytes new_data = old_data;
	std::size_t mutated = 0;
	for (std::size_t pos = 2000; pos < new_data.size(); pos += 300'000) {
		new_data[pos] ^= std::byte{0x5A};
		++mutated;
		if (pos + 200 < new_data.size()) {
			new_data[pos + 200] ^= std::byte{0x3C};
			++mutated;
		}
	}
	weld::detail::Workers one(1);
	weld::detail::Workers four(4);
	const std::vector<Copy> copies = weld::detail::match_blocks(old_data, new_data, one);
	ASSERT_GT(copies.size(), 5U);
	for (const Copy &copy : copies) {
		EXPECT_EQ(copy.old_pos, copy.new_pos);
	}
	EXPECT_EQ(check_copies(old_data, new_data, copies), new_data.size() - mutated);
	EXPECT_EQ(weld::detail::match_blocks(old_data, new_data, four), copies);

	// New larger than old crosses chunks past old.size() without overflowing collinear checks.
	Bytes longer_new = new_data;
	longer_new.insert(longer_new.end(), period.begin(), period.end());
	const Bytes short_old(old_data.begin(), old_data.begin() + (4 * weld::detail::kBlockSize));
	const std::vector<Copy> short_copies = weld::detail::match_blocks(short_old, longer_new, four);
	EXPECT_GT(check_copies(short_old, longer_new, short_copies), 0U);
}

TEST(Pack, LeavesOutTheBlocksAndMapsCopiesBack)
{
	const Bytes old_data = random_bytes(5000, 7);
	const Bytes new_data = random_bytes(5000, 8);
	const std::vector<Copy> blocks{{1000, 1500, 1000}, {3000, 4000, 1000}};
	weld::detail::Workers one(1);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, blocks, one);
	ASSERT_EQ(packed.new_view.size(), 3000U);
	ASSERT_EQ(packed.old_view.size(), 3000U);
	EXPECT_EQ(packed.seams,
		  (std::vector<weld::detail::Seam>{{1000, 1500}, {1000, 1500}, {2000, 3000}, {2000, 3000}}));
	for (const weld::detail::Segment &segment : packed.new_segments) {
		for (std::uint64_t i = 0; i < segment.length; ++i) {
			EXPECT_EQ(packed.new_view[segment.packed + i], new_data[segment.real + i]);
		}
	}
	for (const weld::detail::Segment &segment : packed.old_segments) {
		for (std::uint64_t i = 0; i < segment.length; ++i) {
			EXPECT_EQ(packed.old_view[segment.packed + i], old_data[segment.real + i]);
		}
	}

	// A packed copy over new 500..2500 and old 700..2700 crosses two removed blocks in new and one in old.
	const std::vector<Copy> copies = weld::detail::unpack({{500, 700, 2000}}, packed, blocks, old_data, new_data);
	ASSERT_EQ(copies.size(), 6U);
	std::uint64_t total = 0;
	for (const Copy &copy : copies) {
		total += copy.length;
		if (copy.length == 1000) {
			continue;
		}
		std::uint64_t packed_new = copy.new_pos;
		if (copy.new_pos >= 3000) {
			packed_new -= 2000;
		} else if (copy.new_pos >= 1000) {
			packed_new -= 1000;
		}
		const std::uint64_t packed_old = copy.old_pos < 1500 ? copy.old_pos : copy.old_pos - 1000;
		for (std::uint64_t i = 0; i < copy.length; ++i) {
			EXPECT_EQ(new_data[copy.new_pos + i], packed.new_view[packed_new + i]);
			EXPECT_EQ(old_data[copy.old_pos + i], packed.old_view[packed_old + i]);
		}
	}
	EXPECT_EQ(total, 4000U);
	EXPECT_EQ(copies[0], (Copy{500, 700, 500}));
	EXPECT_EQ(copies[1], blocks[0]);
	EXPECT_EQ(copies[2], (Copy{2000, 1200, 300}));
	EXPECT_EQ(copies[3], (Copy{2300, 2500, 700}));
	EXPECT_EQ(copies[4], blocks[1]);
	EXPECT_EQ(copies[5], (Copy{4000, 3200, 500}));
}

TEST(Pack, KeepsTheEndsOfCopiesInOld)
{
	const Bytes old_data = random_bytes(20'000, 7);
	const Bytes new_data = random_bytes(20'000, 8);
	const std::vector<Copy> blocks{{1000, 1500, 5000}, {7000, 8000, 1100}};
	weld::detail::Workers one(1);
	// An eighth of the 13,900 bytes left, shared by four ends.
	const weld::detail::Packed eighth =
		weld::detail::pack(old_data, new_data, blocks, one, std::uint64_t{1} << 30, {.most = 1024});
	EXPECT_EQ(eighth.old_view.size(), 20'000U - (5000U - (2 * 434U)) - (1100U - (2 * 434U)));
	EXPECT_EQ(eighth.new_view.size(), 20'000U - 6100U);
	EXPECT_EQ(eighth.seams,
		  (std::vector<weld::detail::Seam>{{1000, 1500}, {1000, 2368}, {2000, 3868}, {2000, 4736}}));
	const weld::detail::Packed whole = weld::detail::pack(old_data, new_data, blocks, one, std::uint64_t{1} << 30,
							      {.most = 2500, .room = 10'000});
	EXPECT_EQ(whole.old_view.data(), old_data.data());
	EXPECT_EQ(whole.seams,
		  (std::vector<weld::detail::Seam>{{1000, 1500}, {1000, 6500}, {2000, 8000}, {2000, 9100}}));
}

TEST(Pack, SameViewsForAnyThreadCount)
{
	const Bytes old_data = random_bytes(3'000'000, 12, 4);
	const Bytes new_data = weld_test::mutate(old_data, 13, 25);
	weld::detail::Workers one(1);
	weld::detail::Workers seven(7);
	const std::vector<Copy> blocks = weld::detail::match_blocks(old_data, new_data, one);
	ASSERT_GT(blocks.size(), 2U);
	const weld::detail::Packed serial = weld::detail::pack(old_data, new_data, blocks, one);
	const weld::detail::Packed parallel = weld::detail::pack(old_data, new_data, blocks, seven);
	ASSERT_GT(serial.old_view.size(), std::size_t{1} << 20);
	EXPECT_TRUE(std::ranges::equal(serial.old_view, parallel.old_view));
	EXPECT_TRUE(std::ranges::equal(serial.new_view, parallel.new_view));
	for (const weld::detail::Segment &segment : parallel.old_segments) {
		ASSERT_TRUE(std::ranges::equal(parallel.old_view.subspan(segment.packed, segment.length),
					       std::span(old_data).subspan(segment.real, segment.length)));
	}
	for (const weld::detail::Segment &segment : parallel.new_segments) {
		ASSERT_TRUE(std::ranges::equal(parallel.new_view.subspan(segment.packed, segment.length),
					       std::span(new_data).subspan(segment.real, segment.length)));
	}
}

TEST(Pack, LeavesTheViewsEmptyWhenTheyWouldNotFit)
{
	const Bytes old_data = random_bytes(5000, 7);
	const Bytes new_data = random_bytes(5000, 8);
	const std::vector<Copy> blocks{{1000, 1500, 1000}, {3000, 4000, 1000}};
	weld::detail::Workers one(1);
	// 3000 bytes of each view and four bytes of suffix array per packed old byte.
	EXPECT_EQ(weld::detail::pack(old_data, new_data, blocks, one, 18'000).old_view.size(), 3000U);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, blocks, one, 17'999);
	EXPECT_TRUE(packed.old_view.empty() && packed.new_view.empty());
	EXPECT_EQ(weld::detail::unpack({}, packed, blocks, old_data, new_data), blocks);
	EXPECT_TRUE(weld::detail::pack(old_data, new_data, {}, one, 19'999).old_view.empty());
	EXPECT_EQ(weld::detail::pack(old_data, new_data, {}, one, 20'000).old_view.data(), old_data.data());
}

// Old holds one text three times, each copy at another offset from a block's start, and new none of it.
TEST(Pack, LeavesOutWhatOldRepeats)
{
	const Bytes text = random_bytes(8'000'000, 50, 16);
	Bytes old_data;
	for (const std::size_t gap : {std::size_t{0}, std::size_t{100}, std::size_t{1500}}) {
		const Bytes between = random_bytes(gap, 51, 16);
		old_data.insert(old_data.end(), between.begin(), between.end());
		old_data.insert(old_data.end(), text.begin(), text.end());
	}
	const Bytes new_data = random_bytes(5000, 52, 16);
	weld::detail::Workers one(1);
	weld::detail::Workers many(5);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, {}, one);
	EXPECT_TRUE(std::ranges::equal(packed.old_view.first(text.size()), text));
	EXPECT_LT(packed.old_view.size(), text.size() + 60'000);
	for (const weld::detail::Segment &segment : packed.old_segments) {
		EXPECT_TRUE(std::ranges::equal(packed.old_view.subspan(segment.packed, segment.length),
					       std::span(old_data).subspan(segment.real, segment.length)));
	}
	const weld::detail::Packed parallel = weld::detail::pack(old_data, new_data, {}, many);
	EXPECT_TRUE(std::ranges::equal(parallel.old_view, packed.old_view));
}

TEST(Pack, KeepsNoiseWhenItsFilterWouldNotFit)
{
	const Bytes old_data = random_bytes(2'000'000, 48);
	const Bytes new_data = random_bytes(8'000'000, 49);
	weld::detail::Workers one(1);
	EXPECT_LT(weld::detail::pack(old_data, new_data, {}, one).old_view.size(), old_data.size() / 10);
	const std::uint64_t index = 4 * std::uint64_t{old_data.size()};
	EXPECT_EQ(weld::detail::pack(old_data, new_data, {}, one, index).old_view.size(), old_data.size());
}

TEST(Pack, NothingToPackKeepsTheInputs)
{
	const Bytes old_data = random_bytes(100, 9);
	const Bytes new_data = random_bytes(100, 10);
	weld::detail::Workers one(1);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, {}, one);
	EXPECT_EQ(packed.old_view.data(), old_data.data());
	EXPECT_EQ(packed.new_view.data(), new_data.data());
	const std::vector<Copy> copies = weld::detail::unpack({{5, 7, 20}}, packed, {}, old_data, new_data);
	EXPECT_EQ(copies, (std::vector<Copy>{{5, 7, 20}}));
}

// Old with a run of 4096 zero blocks, the shortest run the search leaves out, and a run of 4095 equal blocks, each
// aligned, among other bytes. None look like noise.
Bytes old_with_runs()
{
	constexpr std::size_t kBlock = weld::detail::kBlockSize;
	Bytes old_data = random_bytes(2 * kBlock, 43, 16);
	old_data.resize(4098 * kBlock);
	const Bytes between = random_bytes(3 * kBlock, 44, 16);
	old_data.insert(old_data.end(), between.begin(), between.end());
	const Bytes block = random_bytes(kBlock, 45, 16);
	for (int i = 0; i < 4095; ++i) {
		old_data.insert(old_data.end(), block.begin(), block.end());
	}
	const Bytes tail = random_bytes(kBlock + 500, 46, 16);
	old_data.insert(old_data.end(), tail.begin(), tail.end());
	return old_data;
}

TEST(Pack, LeavesOutTheInsideOfLongRunsOfEqualBlocks)
{
	constexpr std::size_t kBlock = weld::detail::kBlockSize;
	const Bytes old_data = old_with_runs();
	const Bytes new_data = random_bytes(5000, 47);
	weld::detail::Workers one(1);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, {}, one);
	EXPECT_EQ(packed.new_view.data(), new_data.data());
	EXPECT_TRUE(packed.new_segments.empty());
	const std::vector<weld::detail::Segment> expected{{0, 0, 3 * kBlock},
							  {3 * kBlock, 4097 * kBlock,
							   old_data.size() - (4097 * kBlock)}};
	ASSERT_EQ(packed.old_segments.size(), expected.size());
	for (std::size_t i = 0; i < expected.size(); ++i) {
		EXPECT_EQ(packed.old_segments[i].packed, expected[i].packed);
		EXPECT_EQ(packed.old_segments[i].real, expected[i].real);
		EXPECT_EQ(packed.old_segments[i].length, expected[i].length);
		EXPECT_TRUE(std::ranges::equal(packed.old_view.subspan(expected[i].packed, expected[i].length),
					       std::span(old_data).subspan(expected[i].real, expected[i].length)));
	}
	EXPECT_EQ(packed.old_view.size(), old_data.size() - (4094 * kBlock));

	// A packed copy over the zero run's first and last block maps back to both.
	const std::vector<Copy> copies =
		weld::detail::unpack({{0, (2 * kBlock) + 100, kBlock}}, packed, {}, old_data, Bytes(5000));
	EXPECT_EQ(copies,
		  (std::vector<Copy>{{0, (2 * kBlock) + 100, kBlock - 100}, {kBlock - 100, 4097 * kBlock, 100}}));
}

TEST(Pack, SameRunsForAnyThreadCount)
{
	// A long run of zeros crosses the groups of blocks the workers take; a short one stays.
	Bytes old_data = random_bytes(12'000'000, 48);
	std::fill(old_data.begin() + 1'000'000, old_data.begin() + 6'500'000, std::byte{0});
	std::fill(old_data.begin() + 7'000'000, old_data.begin() + 7'005'000, std::byte{0});
	Bytes new_data = old_data;
	const Bytes changed = random_bytes(6'500'000, 49);
	std::ranges::copy(changed, new_data.begin() + 1'000'000);
	weld::detail::Workers one(1);
	weld::detail::Workers seven(7);
	const std::vector<Copy> blocks = weld::detail::match_blocks(old_data, new_data, one);
	const weld::detail::Packed serial = weld::detail::pack(old_data, new_data, blocks, one);
	const weld::detail::Packed parallel = weld::detail::pack(old_data, new_data, blocks, seven);
	EXPECT_TRUE(std::ranges::equal(serial.old_view, parallel.old_view));
	EXPECT_TRUE(std::ranges::equal(serial.new_view, parallel.new_view));
	// Of the 6.5 MB new does not copy, old keeps the random bytes, the short run and about two blocks of the long one.
	EXPECT_GT(serial.old_view.size(), 1'000'000U);
	EXPECT_LT(serial.old_view.size(), 1'000'000U + (8 * weld::detail::kBlockSize));
}

TEST(Pack, LinksCollinearCopiesAcrossACheapGap)
{
	Bytes old_data = random_bytes(4000, 11);
	Bytes new_data = old_data;
	new_data[2000] ^= std::byte{1};
	weld::detail::Workers one(1);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, {}, one);
	std::vector<Copy> copies =
		weld::detail::unpack({{0, 0, 2000}, {2001, 2001, 1999}}, packed, {}, old_data, new_data);
	EXPECT_EQ(copies, (std::vector<Copy>{{0, 0, 4000}}));
	// Two hundred changed bytes cost more than a control entry, so the copies stay apart.
	for (std::size_t i = 2000; i < 2200; ++i) {
		new_data[i] ^= std::byte{0x55};
	}
	copies = weld::detail::unpack({{0, 0, 2000}, {2200, 2200, 1800}}, packed, {}, old_data, new_data);
	EXPECT_EQ(copies.size(), 2U);
}

TEST(Pack, OverlappingOldCopiesRestartAtTheirOwnSegment)
{
	const Bytes old_data = random_bytes(1024, 37);
	Bytes new_data = random_bytes(256, 38);
	weld::detail::Packed packed;
	packed.old_segments = {{0, 0, 64}, {64, 256, 64}};
	// The first old range spans two segments; the next starts back in the first segment.
	const std::vector<Copy> expected{{0, 16, 48}, {48, 256, 48}, {192, 32, 16}};
	for (const Copy &copy : expected) {
		std::ranges::copy(std::span(old_data).subspan(copy.old_pos, copy.length),
				  new_data.begin() + static_cast<std::ptrdiff_t>(copy.new_pos));
	}
	const std::vector<Copy> actual =
		weld::detail::unpack({{0, 16, 96}, {192, 32, 16}}, packed, {}, old_data, new_data);
	EXPECT_EQ(actual, expected);
	check_copies(old_data, new_data, actual);
}

TEST(Pack, EqualOldStartsDoNotDependOnSortOrder)
{
	const Bytes old_data = random_bytes(1024, 39);
	Bytes new_data = random_bytes(256, 40);
	weld::detail::Packed packed;
	packed.old_segments = {{0, 0, 64}, {64, 256, 64}};
	const std::vector<Copy> expected{{0, 16, 48}, {48, 256, 48}, {192, 16, 16}};
	for (const Copy &copy : expected) {
		std::ranges::copy(std::span(old_data).subspan(copy.old_pos, copy.length),
				  new_data.begin() + static_cast<std::ptrdiff_t>(copy.new_pos));
	}
	std::vector<Copy> input{{0, 16, 96}, {192, 16, 16}};
	EXPECT_EQ(weld::detail::unpack(input, packed, {}, old_data, new_data), expected);
	std::ranges::reverse(input);
	EXPECT_EQ(weld::detail::unpack(input, packed, {}, old_data, new_data), expected);
}

TEST(Pack, EmptyCopyAtTheEndDoesNotAccessASegment)
{
	const Bytes old_data = random_bytes(1024, 41);
	const Bytes new_data = random_bytes(256, 42);
	weld::detail::Packed packed;
	packed.old_segments = {{0, 0, 64}, {64, 256, 64}};
	EXPECT_TRUE(weld::detail::unpack({{0, 128, 0}}, packed, {}, old_data, new_data).empty());
}

} // namespace
