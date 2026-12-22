#include "format/encoder.hpp"
#include "match/matcher.hpp"
#include "engine/memory_io.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

using weld_test::Bytes;
using weld_test::random_bytes;

// Applies through a reader, so that the old file is read through the applier's buffers rather than in place, on the
// threads given.
std::expected<Bytes, weld::Error> apply_through_reader(const Bytes &old_data, const Bytes &patch,
						       const weld::ApplyOptions &options = {},
						       const weld::detail::ApplyThreads &threads = {},
						       const weld::detail::BufferSizes &sizes = {})
{
	struct Old {
		const Bytes *data;
		std::uint64_t size() const { return data->size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) const
		{
			std::copy_n(data->begin() + static_cast<std::ptrdiff_t>(offset), buffer.size(), buffer.begin());
			return true;
		}
	};
	Old old_file{&old_data};
	std::size_t at = 0;
	Bytes rebuilt;
	auto read = [&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
		const std::size_t count = std::min(buffer.size(), patch.size() - at);
		std::copy_n(patch.begin() + static_cast<std::ptrdiff_t>(at), count, buffer.begin());
		at += count;
		return count;
	};
	auto write = [&](std::span<const std::byte> data) {
		rebuilt.insert(rebuilt.end(), data.begin(), data.end());
		return true;
	};
	const auto applied = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
							  weld::detail::patch_reader(read), weld::detail::writer(write),
							  options, threads, sizes);
	if (!applied) {
		return std::unexpected(applied.error());
	}
	return rebuilt;
}

void expect_round_trip(const Bytes &old_data, const Bytes &new_data, const std::string &what, int level = 19,
		       weld::Profile profile = weld::Profile::kBalanced)
{
	const auto patch = weld::diff(old_data, new_data, {.profile = profile, .level = level});
	ASSERT_TRUE(patch.has_value()) << what << ": " << patch.error().detail;
	const auto info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value()) << what << ": " << info.error().detail;
	EXPECT_EQ(info->version, 1U);
	EXPECT_EQ(info->old_size, old_data.size());
	EXPECT_EQ(info->new_size, new_data.size());
	EXPECT_FALSE(info->executable_aware);
	EXPECT_LE(info->memory, std::uint64_t{64} << 20);
	const auto rebuilt = weld::apply(old_data, *patch);
	ASSERT_TRUE(rebuilt.has_value()) << what << ": " << rebuilt.error().detail;
	EXPECT_EQ(*rebuilt, new_data) << what;
	for (const std::uint64_t stream_percent : {std::uint64_t{0}, weld::detail::BufferSizes{}.stream_percent,
						   weld::detail::kSmallStreamed.stream_percent}) {
		for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
			const auto read =
				apply_through_reader(old_data, *patch, {}, threads, {.stream_percent = stream_percent});
			ASSERT_TRUE(read.has_value()) << what << ": " << read.error().detail;
			EXPECT_EQ(*read, new_data) << what;
		}
	}

	// Small chunks and buffers, checked through them, so that the input crosses their boundaries many times.
	const auto chunked = weld::detail::diff(old_data, new_data, {.profile = profile, .level = level},
						{.chunk_size = 1024, .check_buffers = weld::detail::kSmallBuffers});
	ASSERT_TRUE(chunked.has_value()) << what << ": " << chunked.error().detail;
	for (const weld::detail::BufferSizes &sizes :
	     {weld::detail::kSmallBuffers, weld::detail::kSmallGathered, weld::detail::kSmallStreamed}) {
		for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
			const auto read = apply_through_reader(old_data, *chunked, {}, threads, sizes);
			ASSERT_TRUE(read.has_value()) << what << ": " << read.error().detail;
			EXPECT_EQ(*read, new_data) << what;
		}
	}
	const auto in_memory = weld::apply(old_data, *chunked);
	ASSERT_TRUE(in_memory.has_value()) << what << ": " << in_memory.error().detail;
	EXPECT_EQ(*in_memory, new_data) << what;
}

TEST(RoundTrip, EdgeCases)
{
	const Bytes some = random_bytes(3000, 1);
	expect_round_trip({}, {}, "both empty");
	expect_round_trip({}, some, "empty old");
	expect_round_trip(some, {}, "empty new");
	expect_round_trip(some, some, "identical");
	expect_round_trip({std::byte{1}}, {std::byte{1}}, "one byte, same");
	expect_round_trip({std::byte{1}}, {std::byte{2}}, "one byte, changed");
	expect_round_trip({}, {std::byte{7}}, "one new byte");
	expect_round_trip({std::byte{7}}, {}, "one old byte");
}

TEST(RoundTrip, GeneratedPairs)
{
	for (std::uint32_t seed = 0; seed < 40; ++seed) {
		const Bytes old_data = random_bytes(1 + ((seed * 7919) % 50000), seed, seed % 4 == 0 ? 3 : 256);
		const Bytes new_data = weld_test::mutate(old_data, seed + 500, 1 + static_cast<int>(seed % 12));
		expect_round_trip(old_data, new_data, "seed " + std::to_string(seed));
	}
}

TEST(RoundTrip, FastProfile)
{
	constexpr weld::Profile kFast = weld::Profile::kFast;
	const Bytes some = random_bytes(3000, 1);
	expect_round_trip({}, {}, "fast, both empty", 0, kFast);
	expect_round_trip({}, some, "fast, empty old", 0, kFast);
	expect_round_trip(some, {}, "fast, empty new", 0, kFast);
	expect_round_trip(some, some, "fast, identical", 0, kFast);
	expect_round_trip({std::byte{1}}, {std::byte{2}}, "fast, one byte", 0, kFast);
	for (std::uint32_t seed = 0; seed < 20; ++seed) {
		const Bytes old_data = random_bytes(1 + ((seed * 7919) % 50000), seed, seed % 4 == 0 ? 3 : 256);
		const Bytes new_data = weld_test::mutate(old_data, seed + 500, 1 + static_cast<int>(seed % 12));
		expect_round_trip(old_data, new_data, "fast, seed " + std::to_string(seed), 0, kFast);
	}
	const Bytes old_data = random_bytes(3'000'000, 11, 16);
	const Bytes new_data = weld_test::mutate(old_data, 12, 30);
	expect_round_trip(old_data, new_data, "fast, three megabytes", 3, kFast);
}

TEST(RoundTrip, FastProfileFindsCopiesAmidNoise)
{
	const Bytes old_data = random_bytes(300'000, 61);
	Bytes new_data = random_bytes(40'000, 62);
	new_data.insert(new_data.end(), old_data.begin() + 50'000, old_data.begin() + 150'000);
	const Bytes tail = random_bytes(40'000, 63);
	new_data.insert(new_data.end(), tail.begin(), tail.end());
	const auto patch = weld::diff(old_data, new_data, {.profile = weld::Profile::kFast});
	ASSERT_TRUE(patch.has_value());
	EXPECT_LT(patch->size(), 90'000U);
	const auto rebuilt = weld::apply(old_data, *patch);
	ASSERT_TRUE(rebuilt.has_value());
	EXPECT_EQ(*rebuilt, new_data);
}

TEST(RoundTrip, TheMaxProfileCodesOtherFilesAsTheBalancedOne)
{
	const Bytes old_data = random_bytes(200'000, 71, 16);
	const Bytes new_data = weld_test::mutate(old_data, 72, 10);
	const auto max = weld::diff(old_data, new_data,
				    {.profile = weld::Profile::kMax, .level = 19, .codec = weld::Codec::kZstd});
	ASSERT_TRUE(max.has_value());
	EXPECT_EQ(*max, *weld::diff(old_data, new_data, {.level = 19}));
	expect_round_trip(old_data, new_data, "max", 0, weld::Profile::kMax);
}

TEST(RoundTrip, ManyChunks)
{
	const Bytes old_data = random_bytes(3'000'000, 11, 16);
	const Bytes new_data = weld_test::mutate(old_data, 12, 30);
	expect_round_trip(old_data, new_data, "three megabytes", 3);
}

TEST(RoundTrip, MappedBuffers)
{
	const Bytes old_data = random_bytes(200'000, 81);
	const Bytes new_data = weld_test::mutate(old_data, 82, 20);
	const auto patch = weld::diff(old_data, new_data, {.level = 3});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	const auto chunked = weld::detail::diff(old_data, new_data, {.level = 3},
						{.chunk_size = 1024, .check_buffers = weld::detail::kSmallBuffers});
	ASSERT_TRUE(chunked.has_value()) << chunked.error().detail;
	weld::detail::BufferSizes small = weld::detail::kSmallBuffers;
	small.map_from = 1;
	for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
		const auto read = apply_through_reader(old_data, *patch, {}, threads, {.map_from = 1});
		ASSERT_TRUE(read.has_value()) << read.error().detail;
		EXPECT_EQ(*read, new_data);
		const auto small_read = apply_through_reader(old_data, *chunked, {}, threads, small);
		ASSERT_TRUE(small_read.has_value()) << small_read.error().detail;
		EXPECT_EQ(*small_read, new_data);
	}
}

TEST(RoundTrip, StreamingMatchesMemory)
{
	const Bytes old_data = random_bytes(20000, 21);
	const Bytes new_data = weld_test::mutate(old_data, 22);
	const auto patch = weld::diff(old_data, new_data);
	ASSERT_TRUE(patch.has_value());

	Bytes streamed;
	const auto written = weld::diff(old_data, new_data, [&](std::span<const std::byte> data) {
		streamed.insert(streamed.end(), data.begin(), data.end());
		return true;
	});
	ASSERT_TRUE(written.has_value());
	EXPECT_EQ(streamed, *patch);

	struct Old {
		const Bytes *data;
		std::uint64_t size() const { return data->size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) const
		{
			std::copy_n(data->begin() + static_cast<std::ptrdiff_t>(offset), buffer.size(), buffer.begin());
			return true;
		}
	};
	std::size_t at = 0;
	Bytes rebuilt;
	const auto applied = weld::apply(
		Old{&old_data},
		[&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
			const auto count = std::min<std::size_t>({buffer.size(), patch->size() - at, 7});
			std::copy_n(patch->begin() + static_cast<std::ptrdiff_t>(at), count, buffer.begin());
			at += count;
			return count;
		},
		[&](std::span<const std::byte> data) {
			rebuilt.insert(rebuilt.end(), data.begin(), data.end());
			return true;
		});
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(rebuilt, new_data);
}

TEST(RoundTrip, SamePatchEveryTime)
{
	const Bytes old_data = random_bytes(40000, 31);
	const Bytes new_data = weld_test::mutate(old_data, 32);
	const auto first = weld::diff(old_data, new_data);
	const auto second = weld::diff(old_data, new_data);
	ASSERT_TRUE(first.has_value() && second.has_value());
	EXPECT_EQ(*first, *second);
}

TEST(RoundTrip, SamePatchForAnyThreadCount)
{
	const Bytes old_data = random_bytes(10'000'000, 51, 8);
	const Bytes new_data = weld_test::mutate(old_data, 52, 40);
	const auto one = weld::diff(old_data, new_data, {.level = 1, .threads = 1});
	const auto two = weld::diff(old_data, new_data, {.level = 1, .threads = 2});
	const auto all = weld::diff(old_data, new_data, {.level = 1, .threads = 0});
	ASSERT_TRUE(one.has_value() && two.has_value() && all.has_value());
	EXPECT_EQ(*one, *two);
	EXPECT_EQ(*one, *all);
	EXPECT_EQ(weld::diff(old_data, new_data, {.threads = -1}).error().code, weld::ErrorCode::kInvalidArgument);
	const auto rebuilt = weld::apply(old_data, *all);
	ASSERT_TRUE(rebuilt.has_value());
	EXPECT_EQ(*rebuilt, new_data);

	// Nothing shared, so the body is 3 MB of literals and the compressor splits it into several jobs.
	const Bytes unrelated = random_bytes(3'000'000, 53);
	const auto serial = weld::diff(old_data, unrelated, {.level = 1, .threads = 1});
	const auto parallel = weld::diff(old_data, unrelated, {.level = 1, .threads = 0});
	ASSERT_TRUE(serial.has_value() && parallel.has_value());
	EXPECT_EQ(*serial, *parallel);
}

TEST(RoundTrip, FastProfileSamePatchForAnyThreadCount)
{
	const Bytes old_data = random_bytes(10'000'000, 51, 8);
	const Bytes new_data = weld_test::mutate(old_data, 52, 40);
	const weld::DiffOptions fast{.profile = weld::Profile::kFast};
	weld::DiffOptions options = fast;
	options.threads = 1;
	const auto one = weld::diff(old_data, new_data, options);
	options.threads = 2;
	const auto two = weld::diff(old_data, new_data, options);
	const auto all = weld::diff(old_data, new_data, fast);
	ASSERT_TRUE(one.has_value() && two.has_value() && all.has_value());
	EXPECT_EQ(*one, *two);
	EXPECT_EQ(*one, *all);
	const auto rebuilt = weld::apply(old_data, *all);
	ASSERT_TRUE(rebuilt.has_value());
	EXPECT_EQ(*rebuilt, new_data);
}

// Old is over a megabyte, from which the suffixes are sorted on several threads, and holds long repeats, short ones or
// none, which take different paths through the sort.
TEST(RoundTrip, SamePatchForAnyThreadCountInEveryProfile)
{
	constexpr std::size_t kSize = 1'300'000;
	Bytes repeats = random_bytes(kSize, 61, 4);
	for (std::size_t at = 5000; at + 400 < repeats.size(); at += 1000) {
		std::copy_n(repeats.begin() + static_cast<std::ptrdiff_t>((at * 7919) % (at - 400)), 400,
			    repeats.begin() + static_cast<std::ptrdiff_t>(at));
	}
	for (const Bytes &old_data : {repeats, random_bytes(kSize, 62, 8), random_bytes(kSize, 63)}) {
		const Bytes new_data = weld_test::mutate(old_data, 64, 20);
		for (const weld::Profile profile :
		     {weld::Profile::kFast, weld::Profile::kBalanced, weld::Profile::kMax}) {
			weld::DiffOptions options{.profile = profile, .level = 1, .threads = 1};
			const auto one = weld::diff(old_data, new_data, options);
			ASSERT_TRUE(one.has_value());
			for (const int threads : {2, 3, 8, 20}) {
				options.threads = threads;
				const auto many = weld::diff(old_data, new_data, options);
				ASSERT_TRUE(many.has_value());
				EXPECT_EQ(*many, *one) << static_cast<int>(profile) << ' ' << threads;
			}
		}
	}
}

TEST(RoundTrip, SamePatchForAnyMemoryBudget)
{
	const Bytes old_data = random_bytes(4'000'000, 54, 8);
	const Bytes new_data = weld_test::mutate(old_data, 55, 40);
	const Bytes unrelated = random_bytes(2'000'000, 56);
	for (const Bytes *target : {&new_data, &unrelated}) {
		const auto none = weld::diff(old_data, *target, {.level = 1});
		ASSERT_TRUE(none.has_value());
		for (const std::uint64_t budget :
		     {std::uint64_t{1}, std::uint64_t{40} << 20, std::uint64_t{90} << 20}) {
			const auto within = weld::diff(old_data, *target, {.level = 1, .memory_budget = budget});
			ASSERT_TRUE(within.has_value());
			EXPECT_EQ(*within, *none) << budget;
		}
	}
}

// The same short copy far behind the window in every chunk of many: each chunk must reload the back window, whose
// storage the previous chunk's output wrote over. The copies are laid out by hand and the chunks kept small, so the
// patch crosses many chunk boundaries with a few MB.
TEST(RoundTrip, BackWindowInEveryChunk)
{
	const Bytes old_data = random_bytes(4'000'000, 71);
	Bytes new_data;
	std::vector<weld::detail::Copy> copies;
	const auto take = [&](std::size_t at, std::size_t length) {
		copies.push_back({.new_pos = new_data.size(), .old_pos = at, .length = length});
		new_data.insert(new_data.end(), old_data.begin() + static_cast<std::ptrdiff_t>(at),
				old_data.begin() + static_cast<std::ptrdiff_t>(at + length));
	};
	for (std::size_t at = 1'500'000; at + 20'000 <= 3'900'000; at += 20'000) {
		take(at, 20'000);
		if ((at / 20'000) % 4 == 0) {
			take(100, 1000);
		}
	}
	const auto patch = weld::detail::encode(old_data, new_data, copies, {.level = 1, .chunk_size = 64 << 10});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	for (const std::uint64_t stream_percent : {std::uint64_t{0}, weld::detail::kSmallStreamed.stream_percent}) {
		for (const bool verify : {true, false}) {
			for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
				const auto rebuilt = apply_through_reader(old_data, *patch, {.verify_old = verify},
									  threads, {.stream_percent = stream_percent});
				ASSERT_TRUE(rebuilt.has_value()) << rebuilt.error().detail;
				EXPECT_EQ(*rebuilt, new_data);
			}
		}
	}
}

// Chunks whose copies keep to old order, which stream, between chunks of short copies in reverse old order, which
// gather: the back window moves between the output and source buffers and must be reloaded each time.
TEST(RoundTrip, StreamedAndGatheredChunks)
{
	constexpr std::size_t kChunk = 64 << 10;
	const Bytes old_data = random_bytes(3'000'000, 73);
	Bytes new_data;
	std::vector<weld::detail::Copy> copies;
	const auto take = [&](std::size_t at, std::size_t length) {
		copies.push_back({.new_pos = new_data.size(), .old_pos = at, .length = length});
		new_data.insert(new_data.end(), old_data.begin() + static_cast<std::ptrdiff_t>(at),
				old_data.begin() + static_cast<std::ptrdiff_t>(at + length));
	};
	for (std::size_t chunk = 0; chunk < 24; ++chunk) {
		if (chunk % 2 == 0) {
			for (std::size_t piece = 0; piece < 4; ++piece) {
				take(1'000'000 + (chunk * kChunk) + (piece * (kChunk / 4)), kChunk / 4);
			}
		} else {
			for (std::size_t piece = 64; piece > 0; --piece) {
				take((piece * 40'000) + (chunk * 7), kChunk / 64);
			}
		}
	}
	const auto patch = weld::detail::encode(old_data, new_data, copies, {.level = 1, .chunk_size = kChunk});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	for (const std::uint64_t stream_percent : {std::uint64_t{0}, weld::detail::BufferSizes{}.stream_percent,
						   weld::detail::kSmallStreamed.stream_percent}) {
		for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
			const auto rebuilt =
				apply_through_reader(old_data, *patch, {}, threads, {.stream_percent = stream_percent});
			ASSERT_TRUE(rebuilt.has_value()) << rebuilt.error().detail;
			EXPECT_EQ(*rebuilt, new_data);
		}
	}
}

// The differ checks the patch through small buffers, so a short copy far behind the window in many chunks, whose
// back window the previous chunk's output wrote over, fails the diff itself if the applier mishandles it. The first
// chunk has none, so that the window follows the run of copies from the start.
TEST(RoundTrip, DiffChecksThroughSmallBuffers)
{
	const Bytes old_data = random_bytes(40'000, 72);
	Bytes new_data;
	const auto take = [&](std::size_t at, std::size_t length) {
		new_data.insert(new_data.end(), old_data.begin() + static_cast<std::ptrdiff_t>(at),
				old_data.begin() + static_cast<std::ptrdiff_t>(at + length));
	};
	for (std::size_t at = 20'000; at + 200 <= 39'000; at += 200) {
		take(at, 200);
		if (at >= 22'000 && (at / 200) % 4 == 0) {
			take(100, 100);
		}
	}
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 1},
					      {.chunk_size = 1024, .check_buffers = weld::detail::kSmallBuffers});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	const auto rebuilt = weld::apply(old_data, *patch);
	ASSERT_TRUE(rebuilt.has_value()) << rebuilt.error().detail;
	EXPECT_EQ(*rebuilt, new_data);
}

// Copies far ahead of and behind the run of old bytes the applier's window follows, across two chunks.
TEST(RoundTrip, CopiesAwayFromTheWindow)
{
	const Bytes old_data = random_bytes(10'000'000, 61, 8);
	Bytes new_data;
	const auto take = [&](std::size_t at, std::size_t length) {
		new_data.insert(new_data.end(), old_data.begin() + static_cast<std::ptrdiff_t>(at),
				old_data.begin() + static_cast<std::ptrdiff_t>(at + length));
	};
	take(0, 2'000'000);
	take(9'000'000, 100);
	take(2'000'000, 6'500'000);
	take(500'000, 100);
	take(8'500'000, 1'000'000);
	const auto patch = weld::diff(old_data, new_data, {.level = 1});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	for (const bool verify : {true, false}) {
		for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
			const auto rebuilt = apply_through_reader(old_data, *patch, {.verify_old = verify}, threads);
			ASSERT_TRUE(rebuilt.has_value()) << rebuilt.error().detail;
			EXPECT_EQ(*rebuilt, new_data);
		}
		const auto in_memory = weld::apply(old_data, *patch, {.verify_old = verify});
		ASSERT_TRUE(in_memory.has_value()) << in_memory.error().detail;
		EXPECT_EQ(*in_memory, new_data);
	}
	Bytes changed = old_data;
	changed[9'500'000] ^= std::byte{1};
	EXPECT_EQ(apply_through_reader(changed, *patch).error().code, weld::ErrorCode::kOldMismatch);
	for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
		EXPECT_EQ(apply_through_reader(changed, *patch, {}, threads).error().code,
			  weld::ErrorCode::kOldMismatch);
	}
	EXPECT_EQ(weld::apply(changed, *patch).error().code, weld::ErrorCode::kOldMismatch);
}

TEST(RoundTrip, LevelAndWindowOptions)
{
	const Bytes old_data = random_bytes(30000, 41);
	const Bytes new_data = weld_test::mutate(old_data, 42);
	for (int level : {1, 3, 19, 22}) {
		const auto patch = weld::diff(old_data, new_data, {.level = level, .window_log = 10});
		ASSERT_TRUE(patch.has_value()) << level;
		const auto rebuilt = weld::apply(old_data, *patch);
		ASSERT_TRUE(rebuilt.has_value()) << level;
		EXPECT_EQ(*rebuilt, new_data);
	}
	EXPECT_EQ(*weld::diff(old_data, new_data, {.level = 0}), *weld::diff(old_data, new_data, {.level = 19}));
	EXPECT_EQ(weld::diff(old_data, new_data, {.level = -1}).error().code, weld::ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::diff(old_data, new_data, {.level = 23}).error().code, weld::ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::diff(old_data, new_data, {.window_log = 9}).error().code, weld::ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::diff(old_data, new_data, {.window_log = 32}).error().code, weld::ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::diff(old_data, new_data, {.window_log = -1}).error().code, weld::ErrorCode::kInvalidArgument);
	EXPECT_EQ(*weld::diff(old_data, new_data, {.window_log = 0}),
		  *weld::diff(old_data, new_data, {.window_log = 23}));
	// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a codec that the library does not know.
	EXPECT_EQ(weld::diff(old_data, new_data, {.codec = static_cast<weld::Codec>(5)}).error().code,
		  weld::ErrorCode::kUnsupported);
	// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a profile that the library does not know.
	EXPECT_EQ(weld::diff(old_data, new_data, {.profile = static_cast<weld::Profile>(9)}).error().code,
		  weld::ErrorCode::kUnsupported);
}

TEST(RoundTrip, TheDefaultCodecIsLzma2ForTheMaxProfileAndZstdForTheOthers)
{
	const Bytes old_data = random_bytes(30000, 43, 64);
	Bytes new_data = old_data;
	const Bytes text = random_bytes(16, 44, 64);
	for (int i = 0; i < 1000; ++i) {
		new_data.insert(new_data.end(), text.begin(), text.end());
	}
	const auto with = [&](const weld::DiffOptions &options) {
		return weld::diff(old_data, new_data, options).value_or(Bytes{});
	};
	EXPECT_EQ(with({}), with({.codec = weld::Codec::kZstd}));
	EXPECT_EQ(with({.profile = weld::Profile::kFast}),
		  with({.profile = weld::Profile::kFast, .codec = weld::Codec::kZstd}));
	EXPECT_EQ(with({.profile = weld::Profile::kMax}),
		  with({.profile = weld::Profile::kMax, .codec = weld::Codec::kLzma2}));
	EXPECT_NE(with({.profile = weld::Profile::kMax}),
		  with({.profile = weld::Profile::kMax, .codec = weld::Codec::kZstd}));
	EXPECT_FALSE(with({}).empty());
}

} // namespace
