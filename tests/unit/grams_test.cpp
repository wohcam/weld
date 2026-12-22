#include "core/parallel.hpp"
#include "match/blocks.hpp"
#include "match/grams.hpp"
#include "match/matcher.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

namespace {

using weld::detail::Copy;
using weld::detail::Grams;
using weld_test::Bytes;
using weld_test::random_bytes;

TEST(Grams, HoldsEveryStringOfItsTextAndFewOthers)
{
	const Bytes text = random_bytes(1'000'000, 1);
	const Bytes other = random_bytes(1'000'000, 2);
	weld::detail::Workers workers(3);
	Grams grams(text.size());
	grams.add(text, workers);
	std::size_t chance = 0;
	for (std::size_t i = 0; i + Grams::kRead <= text.size(); ++i) {
		ASSERT_TRUE(grams.holds(&text[i])) << i;
		chance += static_cast<std::size_t>(grams.holds(&other[i]));
	}
	EXPECT_LT(chance, text.size() / 6);
}

TEST(Grams, AStringIsTheSameWhateverFollowsIt)
{
	weld::detail::Workers workers(1);
	Bytes text = random_bytes(Grams::kRead, 3);
	Grams grams(text.size());
	grams.add(text, workers);
	text[Grams::kLength] ^= std::byte{1};
	EXPECT_TRUE(grams.holds(text.data()));
}

// Two megabytes of noise that new holds only 40 bytes of, between two texts.
TEST(PackBlocks, LeavesOutNoiseThatNewSharesNothingWith)
{
	Bytes old_data = random_bytes(100'000, 4, 16);
	const Bytes noise = random_bytes(2'000'000, 5);
	const Bytes end = random_bytes(100'000, 6, 16);
	old_data.insert(old_data.end(), noise.begin(), noise.end());
	old_data.insert(old_data.end(), end.begin(), end.end());
	Bytes new_data = random_bytes(50'000, 7, 16);
	constexpr std::ptrdiff_t kShared = 1'000'000;
	new_data.insert(new_data.end(), noise.begin() + kShared, noise.begin() + kShared + 40);
	new_data.insert(new_data.end(), end.begin(), end.begin() + 900);
	weld::detail::Workers one(1);
	weld::detail::Workers five(5);
	const weld::detail::Packed packed = weld::detail::pack(old_data, new_data, {}, one);
	EXPECT_LT(packed.old_view.size(), 240'000U);
	EXPECT_FALSE(std::ranges::search(packed.old_view, std::span(noise).subspan(kShared, 40)).empty());
	EXPECT_FALSE(std::ranges::search(packed.old_view, std::span(end)).empty());
	EXPECT_EQ(packed.new_view.size(), new_data.size());
	const weld::detail::Packed parallel = weld::detail::pack(old_data, new_data, {}, five);
	EXPECT_TRUE(std::ranges::equal(packed.old_view, parallel.old_view));
	const std::vector<Copy> copies = weld::detail::unpack({{0, 100, 50}}, packed, {}, old_data, new_data);
	EXPECT_EQ(copies, (std::vector<Copy>{{0, 100, 50}}));
}

} // namespace
