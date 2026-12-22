#include "core/parallel.hpp"
#include "match/suffix_array.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using weld_test::Bytes;
using weld_test::from_string;
using weld_test::random_bytes;

Bytes fibonacci_word(std::size_t size)
{
	std::string a = "a";
	std::string b = "ab";
	while (b.size() < size) {
		std::string next = b;
		next += a;
		a = std::exchange(b, std::move(next));
	}
	b.resize(size);
	return from_string(b);
}

Bytes periodic_with_mutations(std::size_t size, std::size_t period, std::uint32_t seed)
{
	const Bytes pattern = random_bytes(period, seed);
	Bytes bytes(size);
	for (std::size_t i = 0; i < size; ++i) {
		bytes[i] = pattern[i % period];
	}
	std::mt19937 rng(seed + 1);
	for (int i = 0; i < 4 && size > 0; ++i) {
		bytes[rng() % size] = static_cast<std::byte>(rng());
	}
	return bytes;
}

template<class Index> std::vector<Index> naive_suffix_array(std::span<const std::byte> text)
{
	std::vector<Index> sa(text.size());
	std::iota(sa.begin(), sa.end(), Index{0});
	std::ranges::sort(sa, [&](Index a, Index b) {
		return std::ranges::lexicographical_compare(text.subspan(a), text.subspan(b));
	});
	return sa;
}

template<class Index> std::vector<Index> sais(std::span<const std::byte> text)
{
	std::vector<Index> sa(text.size());
	weld::detail::build_suffix_array<Index>(text, sa);
	return sa;
}

template<class Index> class SuffixArray : public testing::Test {};

using Widths = testing::Types<std::uint32_t, std::uint64_t>;
TYPED_TEST_SUITE(SuffixArray, Widths);

TYPED_TEST(SuffixArray, EmptyText)
{
	EXPECT_TRUE(sais<TypeParam>({}).empty());
}

TYPED_TEST(SuffixArray, ShortStrings)
{
	for (std::string_view text : {"a", "ab", "ba", "aa", "aaa", "abab", "baba", "banana", "mississippi",
				      "abracadabra", "zyxwvutsrqponmlkjihgfedcba", "aabbaabbaabb", "abcabcabcabd"}) {
		const Bytes bytes = from_string(text);
		EXPECT_EQ(sais<TypeParam>(bytes), naive_suffix_array<TypeParam>(bytes)) << text;
	}
}

TYPED_TEST(SuffixArray, EveryBinaryStringUpToTwelveBytes)
{
	for (std::size_t size = 1; size <= 12; ++size) {
		for (std::uint32_t bits = 0; bits < (1U << size); ++bits) {
			Bytes bytes(size);
			for (std::size_t i = 0; i < size; ++i) {
				bytes[i] = static_cast<std::byte>((bits >> i) & 1U);
			}
			ASSERT_EQ(sais<TypeParam>(bytes), naive_suffix_array<TypeParam>(bytes)) << size << ' ' << bits;
		}
	}
}

TYPED_TEST(SuffixArray, RandomTexts)
{
	for (unsigned alphabet : {2U, 4U, 16U, 256U}) {
		for (std::uint32_t seed = 0; seed < 20; ++seed) {
			const Bytes bytes = random_bytes(1 + ((seed * 97) % 3000), seed, alphabet);
			ASSERT_EQ(sais<TypeParam>(bytes), naive_suffix_array<TypeParam>(bytes))
				<< alphabet << ' ' << seed;
		}
	}
}

TYPED_TEST(SuffixArray, RepetitiveTexts)
{
	for (std::size_t size : {1U, 2U, 3U, 255U, 256U, 257U, 2000U}) {
		const Bytes zeros(size, std::byte{0});
		const Bytes high(size, std::byte{0xff});
		EXPECT_EQ(sais<TypeParam>(zeros), naive_suffix_array<TypeParam>(zeros)) << size;
		EXPECT_EQ(sais<TypeParam>(high), naive_suffix_array<TypeParam>(high)) << size;
	}
	for (std::size_t period : {2U, 3U, 7U, 64U, 333U}) {
		const Bytes bytes = periodic_with_mutations(2500, period, static_cast<std::uint32_t>(period));
		EXPECT_EQ(sais<TypeParam>(bytes), naive_suffix_array<TypeParam>(bytes)) << period;
	}
}

TYPED_TEST(SuffixArray, AdversarialTexts)
{
	for (std::size_t size : {1U, 5U, 89U, 1000U, 2584U}) {
		const Bytes bytes = fibonacci_word(size);
		EXPECT_EQ(sais<TypeParam>(bytes), naive_suffix_array<TypeParam>(bytes)) << size;
	}
	Bytes descending(256);
	Bytes ascending(256);
	for (std::size_t i = 0; i < 256; ++i) {
		descending[i] = static_cast<std::byte>(255 - i);
		ascending[i] = static_cast<std::byte>(i);
	}
	EXPECT_EQ(sais<TypeParam>(descending), naive_suffix_array<TypeParam>(descending));
	EXPECT_EQ(sais<TypeParam>(ascending), naive_suffix_array<TypeParam>(ascending));
}

Bytes runs_and_noise(std::size_t size, std::uint32_t seed)
{
	Bytes bytes = random_bytes(size, seed);
	std::mt19937 rng(seed);
	for (std::size_t at = 0; at < size;) {
		const std::size_t run = std::min<std::size_t>(rng() % 40000, size - at);
		std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(at), run, std::byte{0});
		at += run + (rng() % 3000);
	}
	return bytes;
}

TYPED_TEST(SuffixArray, ThreadsBuildTheSameArray)
{
	std::vector<Bytes> texts;
	for (unsigned alphabet : {2U, 4U, 256U}) {
		texts.push_back(random_bytes(300000, alphabet, alphabet));
	}
	texts.push_back(runs_and_noise(400000, 3));
	texts.push_back(periodic_with_mutations(250000, 3, 5));
	texts.push_back(periodic_with_mutations(250000, 1000, 6));
	texts.push_back(fibonacci_word(200000));
	// Over a million equal LMS substrings.
	texts.push_back(periodic_with_mutations(2200000, 2, 7));
	// Copied blocks leave some suffixes tied past their LMS substrings. With alternating high and low bytes nearly
	// every other suffix is LMS, which leaves the least room beside the names.
	for (const bool alternating : {false, true}) {
		Bytes copied = random_bytes(300000, 10, alternating ? 256 : 4);
		for (std::size_t i = 0; alternating && i < copied.size(); i += 2) {
			copied[i] |= std::byte{128};
			copied[i + 1] &= std::byte{127};
		}
		for (std::size_t at = 4000; at + 300 < copied.size(); at += 2000) {
			const std::size_t from = 2 * ((at * 2654435761U) % ((at / 2) - 300));
			std::copy_n(copied.begin() + static_cast<std::ptrdiff_t>(from), 300,
				    copied.begin() + static_cast<std::ptrdiff_t>(at));
		}
		texts.push_back(std::move(copied));
	}
	texts.emplace_back(150000, std::byte{0x41});
	texts.push_back(random_bytes(65535, 8, 3));
	texts.push_back(random_bytes(65536, 9, 3));
	Bytes descending(140000);
	for (std::size_t i = 0; i < descending.size(); ++i) {
		descending[i] = static_cast<std::byte>(255 - ((i / 512) % 256));
	}
	texts.push_back(std::move(descending));
	for (unsigned threads : {2U, 3U, 8U, 16U, 20U, 32U}) {
		weld::detail::Workers workers(threads);
		for (std::size_t t = 0; t < texts.size(); ++t) {
			std::vector<TypeParam> sa(texts[t].size());
			weld::detail::build_suffix_array<TypeParam>(texts[t], sa, workers);
			ASSERT_EQ(sa, sais<TypeParam>(texts[t])) << threads << ' ' << t;
		}
	}
}

template<class Index> void check_ranks(const Bytes &text, const std::vector<Index> &order)
{
	// Rank zero belongs to the implicit empty suffix. Equal initial bytes must be
	// ordered by the ranks of the suffixes one byte to their right.
	std::vector<std::size_t> rank(text.size() + 1);
	for (std::size_t i = 0; i < order.size(); ++i) {
		ASSERT_LT(order[i], text.size());
		ASSERT_EQ(rank[order[i]], 0U);
		rank[order[i]] = i + 1;
	}
	for (std::size_t i = 1; i < order.size(); ++i) {
		const auto a = order[i - 1];
		const auto b = order[i];
		ASSERT_TRUE(text[a] < text[b] || (text[a] == text[b] && rank[a + 1] < rank[b + 1])) << i;
	}
}

TYPED_TEST(SuffixArray, PackedBucketCountsAndOverflowPreserveRanks)
{
	// Each triple contributes one LMS suffix. The reduced text leaves five words per symbol.
	// The longer run exceeds half a 32-bit word, so that case must reconstruct the counts.
	for (const unsigned distinct : {5000U, 15000U}) {
		Bytes text;
		const auto append = [&](unsigned low, unsigned high) {
			text.push_back(std::byte{255});
			text.push_back(static_cast<std::byte>(low));
			text.push_back(static_cast<std::byte>(high));
		};
		append(101, 250);
		for (unsigned i = 0; i < (distinct * 9) / 2; ++i) {
			append(1, 2);
		}
		for (unsigned i = 0; i < distinct; ++i) {
			append(2 + (i % 100), 102 + (i / 100));
		}
		check_ranks(text, sais<TypeParam>(text));
	}
}

TYPED_TEST(SuffixArray, ReducedAlphabetsAndWorkerLimitsPreserveSuffixRanks)
{
	weld::detail::Workers workers(5);
	// Alternating small and large symbols leave almost no space between the two child arrays.
	// Repeated substrings with isolated changes mix unique and shared names at several depths.
	Bytes alternating = random_bytes(131073, 41, 128);
	for (std::size_t i = 0; i < alternating.size(); i += 2) {
		alternating[i] |= std::byte{128};
	}
	for (const Bytes &text : {alternating, periodic_with_mutations(131073, 991, 9), random_bytes(131073, 29)}) {
		for (const unsigned limit : {1U, 3U, 8U}) {
			std::vector<TypeParam> order(text.size());
			weld::detail::build_suffix_array<TypeParam>(text, order, workers, limit);
			SCOPED_TRACE(limit);
			check_ranks(text, order);
		}
	}
}

TYPED_TEST(SuffixArray, LargeTextIsSortedPermutation)
{
	Bytes bytes = random_bytes(200000, 7, 4);
	const Bytes block(bytes.begin(), bytes.begin() + 2000);
	for (std::size_t at = 20000; at + block.size() < bytes.size(); at += 30011) {
		std::ranges::copy(block, bytes.begin() + static_cast<std::ptrdiff_t>(at));
	}
	const std::vector<TypeParam> sa = sais<TypeParam>(bytes);
	std::vector<bool> seen(bytes.size());
	for (TypeParam index : sa) {
		ASSERT_LT(index, bytes.size());
		ASSERT_FALSE(seen[index]);
		seen[index] = true;
	}
	const std::span<const std::byte> text(bytes);
	for (std::size_t i = 1; i < sa.size(); ++i) {
		ASSERT_TRUE(std::ranges::lexicographical_compare(text.subspan(sa[i - 1]), text.subspan(sa[i]))) << i;
	}
}

} // namespace
