#include "encoder.hpp"
#include "format.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

namespace {

using weld::detail::DifferencePair;
using weld_test::Bytes;

// The split over the differences laid out in full, one byte at a time.
void split_in_full(const Bytes &differences, Bytes &runs, Bytes &others)
{
	const auto zeros_at = [&](std::size_t at) {
		std::size_t count = 0;
		while (at + count < differences.size() && differences[at + count] == std::byte{0}) {
			++count;
		}
		return count;
	};
	for (std::size_t at = 0; at < differences.size();) {
		const std::size_t zeros = zeros_at(at);
		std::size_t other = 0;
		while (at + zeros + other < differences.size()) {
			const std::size_t run = zeros_at(at + zeros + other);
			if (run == 0 || (run == 1 && at + zeros + other + 1 < differences.size())) {
				++other;
			} else {
				break;
			}
		}
		weld::detail::put_uleb(runs, zeros);
		weld::detail::put_uleb(runs, other);
		const auto from = differences.begin() + static_cast<std::ptrdiff_t>(at + zeros);
		others.insert(others.end(), from, from + static_cast<std::ptrdiff_t>(other));
		at += zeros + other;
	}
}

// Splits random sequences of differences, cut into random pairs, and compares with the split laid out in full.
void check_random_sequences(std::uint32_t seed, int rounds)
{
	std::mt19937 rng(seed);
	for (int round = 0; round < rounds; ++round) {
		const std::size_t size = rng() % 300;
		const auto same_percent = static_cast<unsigned>(rng() % 101);
		const Bytes old_data = weld_test::random_bytes(size, static_cast<std::uint32_t>(rng()));
		Bytes new_data = old_data;
		Bytes differences(size);
		for (std::size_t i = 0; i < size; ++i) {
			if (rng() % 100 >= same_percent) {
				const auto change = static_cast<std::uint8_t>(1 + (rng() % 255));
				new_data[i] = static_cast<std::byte>(static_cast<std::uint8_t>(old_data[i]) + change);
				differences[i] = static_cast<std::byte>(change);
			}
		}
		const std::size_t longest = rng() % 2 == 0 ? 3 : 40;
		std::vector<DifferencePair> pairs;
		for (std::size_t at = 0; at < size;) {
			const std::size_t length = 1 + (rng() % std::min(size - at, longest));
			pairs.push_back(
				{std::span(new_data).subspan(at, length), std::span(old_data).subspan(at, length)});
			at += length;
		}
		Bytes runs;
		Bytes others;
		weld::detail::split_zero_runs(pairs, runs, others);
		Bytes expected_runs;
		Bytes expected_others;
		split_in_full(differences, expected_runs, expected_others);
		ASSERT_EQ(runs, expected_runs) << "round " << round;
		ASSERT_EQ(others, expected_others) << "round " << round;
	}
}

TEST(SplitZeroRuns, SameAsTheDifferencesLaidOutInFull)
{
	check_random_sequences(11, 3000);
}

} // namespace
