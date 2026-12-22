#include "core/parallel.hpp"
#include "core/types.hpp"
#include "format/encoder.hpp"
#include "format/format.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>
#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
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

// A repeated block compresses quickly at any level; the contexts zstd sizes do not depend on the bytes.
TEST(ZstdMemory, CoversWhatZstdAllocates)
{
	const Bytes block = weld_test::random_bytes(4096, 81);
	for (const std::size_t size : {std::size_t{300'000}, std::size_t{1'500'000}, std::size_t{5'000'000}}) {
		Bytes body;
		while (body.size() < size) {
			body.insert(body.end(), block.begin(), block.end());
		}
		for (const int level : {3, 19}) {
			const weld::detail::EncodeOptions options{.level = level};
			for (const unsigned workers : {1U, 2U, 3U}) {
				const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(ZSTD_createCCtx(),
												   &ZSTD_freeCCtx);
				ASSERT_EQ(ZSTD_isError(weld::detail::configure(context.get(), options, workers)), 0U);
				Bytes frame(ZSTD_compressBound(body.size()));
				ASSERT_EQ(ZSTD_isError(ZSTD_compress2(context.get(), frame.data(), frame.size(),
								      body.data(), body.size())),
					  0U);
				const std::uint64_t estimate = weld::detail::zstd_memory(body.size(), options, workers);
				const std::size_t allocated = ZSTD_sizeof_CCtx(context.get());
				EXPECT_LE(allocated, estimate) << size << " bytes, level " << level << ", " << workers;
				// With more workers, one that ends a job before the next job starts takes over its context, so the
				// number of contexts zstd makes depends on timing; the model counts one per worker with a job.
				if (level == 19 && workers == 1) {
					EXPECT_GE(allocated, estimate / 10 * 9) << size << " bytes, " << workers;
				}
			}
		}
	}
}

TEST(ZstdMemory, WorkersFitTheBudget)
{
	// At level 19 a 6 MB body keeps the 8 MiB window and goes in three jobs of 2 MiB.
	constexpr std::size_t kBody = 6'000'000;
	weld::detail::EncodeOptions options{.level = 19, .threads = 32};
	EXPECT_EQ(weld::detail::zstd_workers(800'000, options, 0), 1U);
	EXPECT_EQ(weld::detail::zstd_workers(kBody, options, 0), 3U);
	options.memory_budget = 1;
	EXPECT_EQ(weld::detail::zstd_workers(kBody, options, 0), 1U);
	options.memory_budget = 100 + weld::detail::zstd_memory(kBody, options, 2);
	EXPECT_EQ(weld::detail::zstd_workers(kBody, options, 100), 2U);
	EXPECT_EQ(weld::detail::zstd_workers(kBody, options, 101), 1U);
	options.threads = 1;
	options.memory_budget = 0;
	EXPECT_EQ(weld::detail::zstd_workers(kBody, options, 0), 1U);
	options.threads = 32;
	EXPECT_EQ(weld::detail::zstd_workers(std::size_t{32} << 20, options, 0), 16U);
}

// Slow jobs of text before quick ones of noise leave zstd's table of jobs full on some thread counts.
TEST(CompressFrame, NoiseAmongTextGivesTheSameFrameForAnyThreadCount)
{
	Bytes body;
	for (std::uint32_t i = 0; i < 3; ++i) {
		const Bytes text = weld_test::random_bytes(700'000, i, 20);
		const Bytes noise = weld_test::random_bytes(5'000'000, 100 + i);
		body.insert(body.end(), text.begin(), text.end());
		body.insert(body.end(), noise.begin(), noise.end());
	}
	const auto compress = [&](unsigned threads) {
		std::uint64_t window_log = 0;
		return weld::detail::compress_frame(body, {.level = 19, .threads = threads}, 0, window_log)
			.value_or(Bytes{});
	};
	const Bytes one = compress(1);
	for (const unsigned threads : {2U, 20U}) {
		EXPECT_TRUE(compress(threads) == one) << threads;
	}
	EXPECT_LT(one.size(), 3 * (5'010'000U + 400'000U));
	const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context(ZSTD_createDCtx(), &ZSTD_freeDCtx);
	ASSERT_EQ(ZSTD_isError(ZSTD_DCtx_setParameter(context.get(), ZSTD_d_format, ZSTD_f_zstd1_magicless)), 0U);
	Bytes back(body.size());
	ASSERT_EQ(ZSTD_decompressDCtx(context.get(), back.data(), back.size(), one.data(), one.size()), body.size());
	EXPECT_TRUE(back == body);
}

TEST(PreparePatch, ParallelMatchesSerialAcrossChunkBoundaries)
{
	const Bytes old_data = weld_test::random_bytes(20'000, 101);
	const Bytes new_data = weld_test::random_bytes(10'500, 202);
	// Mix copies that end before, land on, straddle one, and span multiple 1024-byte chunk boundaries, plus gaps.
	const std::vector<weld::detail::Copy> copies = {
		{.new_pos = 100, .old_pos = 500, .length = 300},   {.new_pos = 800, .old_pos = 1200, .length = 600},
		{.new_pos = 1400, .old_pos = 1800, .length = 648}, {.new_pos = 2048, .old_pos = 9000, .length = 3500},
		{.new_pos = 7200, .old_pos = 100, .length = 1200}, {.new_pos = 9000, .old_pos = 4000, .length = 1500},
	};
	constexpr std::uint64_t kChunk = 1024;
	const weld::detail::PreparedPatch serial = weld::detail::prepare_patch(old_data, new_data, copies, kChunk);
	for (const unsigned threads : {2U, 4U, 16U}) {
		weld::detail::Workers workers(threads);
		const weld::detail::PreparedPatch parallel =
			weld::detail::prepare_patch(old_data, new_data, copies, kChunk, &workers);
		EXPECT_EQ(parallel.sections, serial.sections) << threads;
		EXPECT_EQ(parallel.chunks, serial.chunks) << threads;
		EXPECT_EQ(parallel.chunk_size, serial.chunk_size) << threads;
		EXPECT_EQ(parallel.max_control, serial.max_control) << threads;
	}
}

} // namespace
