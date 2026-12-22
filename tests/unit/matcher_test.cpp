#include "match/matcher.hpp"
#include "core/parallel.hpp"
#include "match/quick.hpp"
#include "match/samples.hpp"
#include "match/suffix_array.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace {

using weld::detail::Copy;
using weld::detail::KeySize;
using weld::detail::LiteralPricing;
using weld::detail::Sample;
using weld_test::Bytes;
using weld_test::random_bytes;

template<class Index>
std::vector<Copy> match(const Bytes &old_data, const Bytes &new_data, const weld::detail::SearchHints &hints = {})
{
	std::vector<Index> sa(old_data.size());
	weld::detail::build_suffix_array<Index>(old_data, sa);
	weld::detail::Workers one(1);
	const std::vector<Index> ranges = weld::detail::prefix_ranges<Index>(old_data, sa, one);
	const std::vector<Copy> copies = weld::detail::match<Index>(old_data, sa, ranges, new_data, nullptr, hints);
	const std::vector<std::uint64_t> keys = weld::detail::suffix_keys<Index>(old_data, sa, one);
	weld::detail::SearchHints with_keys = hints;
	with_keys.keys = keys;
	EXPECT_EQ(weld::detail::match<Index>(old_data, sa, ranges, new_data, nullptr, with_keys), copies);
	return copies;
}

weld::detail::SearchHints priced(LiteralPricing pricing)
{
	weld::detail::SearchHints hints;
	hints.pricing = pricing;
	return hints;
}

weld::detail::SearchHints between(std::span<const weld::detail::Seam> seams, bool text = false)
{
	weld::detail::SearchHints hints;
	hints.text = text;
	hints.seams = seams;
	return hints;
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

TYPED_TEST(Matcher, SampleIndexHoldsEverySampleOfItsPartsInOrder)
{
	const Bytes data = random_bytes((std::size_t{2} << 20) + 12'345, 21, 40);
	const weld::detail::Ranges parts{{5, 700'000}, {1'000'000, 1'000'020}, {1'048'570, 2'100'000}};
	for (const KeySize key : {KeySize::kShort, KeySize::kLong}) {
		weld::detail::Workers one(1);
		weld::detail::Workers four(4);
		const weld::detail::SampleIndex<TypeParam> serial(data, parts, 4, key, one);
		const weld::detail::SampleIndex<TypeParam> parallel(data, parts, 4, key, four);
		std::vector<Sample> samples;
		weld::detail::take_samples(data, 4, key, samples);
		std::size_t inside = 0;
		for (const Sample &sample : samples) {
			const auto places = serial.places(sample.hash);
			EXPECT_TRUE(std::ranges::is_sorted(places));
			EXPECT_TRUE(std::ranges::equal(places, parallel.places(sample.hash)));
			const bool indexed = std::ranges::any_of(parts, [&](const auto &part) {
				return sample.at >= part.first && sample.at < part.second;
			});
			EXPECT_EQ(std::ranges::binary_search(places, TypeParam{sample.at}), indexed) << sample.at;
			inside += static_cast<std::size_t>(indexed);
		}
		EXPECT_GT(inside, 50'000U);
	}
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
	const std::vector<Copy> expected{{0, 0, 661},      {662, 694, 59},   {721, 765, 65},    {786, 905, 233},
					 {1019, 662, 32},  {1085, 754, 11},  {1144, 1140, 159}, {1303, 1354, 99},
					 {1403, 1483, 61}, {1465, 1552, 489}};
	weld::detail::Workers workers(2);
	std::vector<TypeParam> order(old_data.size());
	weld::detail::build_suffix_array<TypeParam>(old_data, order);
	const auto ranges = weld::detail::prefix_ranges<TypeParam>(old_data, order, workers);
	weld::detail::MatchScratch scratch(64);
	for (const auto mode : {LiteralPricing::kIndex, LiteralPricing::kPlain, LiteralPricing::kIndex}) {
		EXPECT_EQ(weld::detail::match<TypeParam>(old_data, order, ranges, edited, &scratch, priced(mode)),
			  expected);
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

TYPED_TEST(Matcher, TakesTheNearestOfEqualMatches)
{
	const Bytes text = random_bytes(200, 13);
	Bytes old_data;
	for (std::uint32_t i = 0; i < 9; ++i) {
		const Bytes between = random_bytes(3000, 14 + i);
		old_data.insert(old_data.end(), between.begin(), between.end());
		old_data.insert(old_data.end(), text.begin(), text.end());
	}
	// Old goes on 1000 bytes before the text's sixth occurrence.
	Bytes new_data(old_data.begin() + 17'500, old_data.begin() + 18'000);
	new_data.insert(new_data.end(), text.begin(), text.end());
	EXPECT_EQ(match<TypeParam>(old_data, new_data), (std::vector<Copy>{{0, 17'500, 500}, {500, 19'000, 200}}));
}

TYPED_TEST(Matcher, GoesOnFromASeam)
{
	const Bytes text = random_bytes(100, 23);
	Bytes old_data;
	for (std::uint32_t i = 0; i < 4; ++i) {
		const Bytes between = random_bytes(5000, 24 + i);
		old_data.insert(old_data.end(), between.begin(), between.end());
		old_data.insert(old_data.end(), text.begin(), text.end());
	}
	Bytes new_data = random_bytes(50, 28);
	new_data.insert(new_data.end(), text.begin(), text.end());
	for (std::uint64_t i = 0; i < 4; ++i) {
		const std::uint64_t old_pos = 5000 + (i * 5100);
		const std::vector<weld::detail::Seam> seams{{.new_pos = 0, .old_pos = old_pos}};
		EXPECT_EQ(match<TypeParam>(old_data, new_data, between(seams)),
			  (std::vector<Copy>{{50, old_pos, 100}}));
	}
}

// Every fourth byte differs, so no match is long enough to be found.
TYPED_TEST(Matcher, LengthensASeamOnBothSides)
{
	const Bytes old_data = random_bytes(4000, 33);
	Bytes new_data(old_data.begin() + 1000, old_data.begin() + 1400);
	for (std::size_t i = 0; i < new_data.size(); i += 4) {
		new_data[i] ^= std::byte{0x21};
	}
	EXPECT_EQ(replay(old_data, new_data, match<TypeParam>(old_data, new_data)), new_data.size());
	const std::vector<weld::detail::Seam> seams{{.new_pos = 200, .old_pos = 1200}};
	EXPECT_LE(replay(old_data, new_data, match<TypeParam>(old_data, new_data, between(seams))), 8U);
	EXPECT_EQ(replay(old_data, new_data, match<TypeParam>(old_data, new_data, between(seams, true))),
		  new_data.size());
}

TYPED_TEST(Matcher, SeamsPastTheEndOfOldOrInsideACopyReplay)
{
	const Bytes old_data = random_bytes(3000, 34);
	Bytes new_data = random_bytes(300, 35);
	new_data.insert(new_data.end(), old_data.begin() + 100, old_data.begin() + 1100);
	const Bytes tail = random_bytes(300, 36);
	new_data.insert(new_data.end(), tail.begin(), tail.end());
	const std::vector<weld::detail::Seam> seams{{0, 3000},   {200, 2990}, {200, 0},
						    {700, 2900}, {900, 700},  {1599, 3000}};
	for (const bool text : {false, true}) {
		EXPECT_LE(replay(old_data, new_data, match<TypeParam>(old_data, new_data, between(seams, text))), 600U);
	}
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
		replay(old_data, new_data, match<TypeParam>(old_data, new_data, priced(LiteralPricing::kPlain)));
	EXPECT_LT(plain, indexed);
}

// A text of up to 39 bytes is sampled a position at a time, and a longer one many at once.
TEST(Samples, AreTheSameHoweverTheTextIsCut)
{
	Bytes text = random_bytes(9000, 31, 30);
	std::fill_n(text.begin() + 5000, 3000, std::byte{7});
	for (const KeySize key : {KeySize::kShort, KeySize::kLong}) {
		const std::size_t reads = static_cast<std::size_t>(key) - 1;
		for (const unsigned spacing : {1U, 3U, 7U}) {
			std::vector<std::pair<std::uint32_t, std::uint32_t>> whole;
			std::vector<Sample> samples;
			weld::detail::take_samples(text, spacing, key, samples);
			whole.reserve(samples.size());
			for (const Sample &sample : samples) {
				whole.emplace_back(sample.at, sample.hash);
			}
			std::vector<std::pair<std::uint32_t, std::uint32_t>> cut;
			for (std::size_t at = 0; at + reads < text.size(); at += 39 - reads) {
				samples.clear();
				weld::detail::take_samples(
					std::span(text).subspan(at, std::min<std::size_t>(39, text.size() - at)),
					spacing, key, samples);
				for (const Sample &sample : samples) {
					cut.emplace_back(static_cast<std::uint32_t>(at) + sample.at, sample.hash);
				}
			}
			// With long keys a text's first byte is sampled where a run of one byte starts it.
			if (key == KeySize::kLong) {
				const auto in_run = [](const auto &sample) {
					return sample.first >= 5000 && sample.first < 8000;
				};
				EXPECT_EQ(std::ranges::count_if(whole, in_run), 0);
				std::erase_if(cut, in_run);
			}
			EXPECT_EQ(whole, cut);
			EXPECT_FALSE(whole.empty());
		}
	}
}

TEST(Samples, LongKeysMeetInEveryPageOfOneByte)
{
	std::vector<Sample> samples;
	weld::detail::take_samples(Bytes(10'000), 7, KeySize::kLong, samples);
	ASSERT_EQ(samples.size(), 3U);
	EXPECT_EQ(samples[1].at, 4096U);
	EXPECT_EQ(samples[1].hash, samples[2].hash);
	samples.clear();
	weld::detail::take_samples(Bytes(10'000), 3, KeySize::kShort, samples);
	EXPECT_TRUE(samples.empty());
}

std::vector<Copy> quick(const Bytes &old_data, const Bytes &new_data)
{
	std::vector<Copy> copies;
	for (const unsigned threads : {1U, 2U, 7U}) {
		weld::detail::Workers workers(threads);
		std::vector<Copy> again = weld::detail::quick_copies(old_data, new_data, workers, {});
		if (threads == 1) {
			copies = std::move(again);
		} else {
			EXPECT_EQ(again, copies) << threads << " threads";
		}
	}
	return copies;
}

TEST(QuickCopies, FindMovedAndEditedText)
{
	const Bytes old_data = random_bytes(3'000'000, 3, 60);
	Bytes new_data = random_bytes(100, 4);
	new_data.insert(new_data.end(), old_data.begin() + 1'500'000, old_data.end());
	new_data.insert(new_data.end(), old_data.begin() + 1000, old_data.begin() + 1'200'000);
	for (std::size_t at = 500; at < new_data.size(); at += 4000) {
		new_data[at] = static_cast<std::byte>(std::to_integer<unsigned>(new_data[at]) + 1);
	}
	for (std::size_t at = 700; at < new_data.size(); at += 90'000) {
		new_data.erase(new_data.begin() + static_cast<std::ptrdiff_t>(at));
	}
	const std::vector<Copy> copies = quick(old_data, new_data);
	EXPECT_LT(replay(old_data, new_data, copies), 1500U);
	EXPECT_LT(copies.size(), 200U);
}

TEST(QuickCopies, FindShortTextBetweenLongRuns)
{
	const Bytes old_data = random_bytes(2'500'000, 5, 60);
	Bytes new_data = old_data;
	for (std::size_t at = 10'000; at + 300 < new_data.size(); at += 20'000) {
		// The bytes a changed stretch keeps lie 60 bytes further on.
		std::ranges::copy(random_bytes(60, static_cast<std::uint32_t>(at)),
				  new_data.begin() + static_cast<std::ptrdiff_t>(at));
		std::copy_n(old_data.begin() + static_cast<std::ptrdiff_t>(at), 200,
			    new_data.begin() + static_cast<std::ptrdiff_t>(at) + 60);
	}
	EXPECT_LT(replay(old_data, new_data, quick(old_data, new_data)), 125U * 90U);
}

TEST(QuickCopies, RunsTellOfBytesWithoutSamples)
{
	Bytes pattern(20'000, std::byte{1});
	for (std::size_t i = 0; i < pattern.size(); i += 2) {
		pattern[i] = std::byte{2};
	}
	std::vector<Sample> samples;
	weld::detail::take_samples(pattern, 7, KeySize::kLong, samples);
	ASSERT_TRUE(samples.empty());
	const Bytes shared = random_bytes(1'500'000, 63);
	Bytes old_data = shared;
	old_data.insert(old_data.end(), pattern.begin(), pattern.end());
	Bytes new_data = random_bytes(700'000, 64);
	new_data.insert(new_data.end(), shared.begin(), shared.end());
	weld::detail::Workers workers(3);
	const weld::detail::SampledRuns found = weld::detail::quick_runs(old_data, new_data, 1024, workers);
	EXPECT_TRUE(found.complete);
	EXPECT_EQ(found.copies, (std::vector<Copy>{{700'000, 0, shared.size()}}));
	new_data.insert(new_data.begin() + 400'000, pattern.begin(), pattern.end());
	const weld::detail::SampledRuns missed = weld::detail::quick_runs(old_data, new_data, 1024, workers);
	EXPECT_FALSE(missed.complete);
	EXPECT_EQ(missed.copies, (std::vector<Copy>{{720'000, 0, shared.size()}}));
}

TEST(QuickCopies, SmallAndEmptyInputs)
{
	const Bytes some = random_bytes(5000, 6);
	EXPECT_TRUE(quick({}, {}).empty());
	EXPECT_TRUE(quick(some, {}).empty());
	EXPECT_TRUE(quick({}, some).empty());
	EXPECT_EQ(quick(some, some), (std::vector<Copy>{{0, 0, some.size()}}));
	const Bytes tiny = random_bytes(5, 7);
	EXPECT_EQ(replay(tiny, some, quick(tiny, some)), some.size());
	EXPECT_EQ(replay(some, tiny, quick(some, tiny)), tiny.size());
}

TEST(QuickCopies, RunsOfOneByteAreCopied)
{
	Bytes old_data = random_bytes(1'500'000, 8);
	old_data.resize(4'000'000);
	Bytes new_data(old_data.begin() + 400'000, old_data.end());
	const Bytes tail = random_bytes(1000, 9);
	new_data.insert(new_data.end(), tail.begin(), tail.end());
	EXPECT_LT(replay(old_data, new_data, quick(old_data, new_data)), 1100U);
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
