#include "engine/memory_io.hpp"
#include "inplace/inplace.hpp"
#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <vector>

namespace {

using weld::ErrorCode;
using weld_test::Bytes;
namespace fs = std::filesystem;

void write_file(const fs::path &path, const Bytes &bytes)
{
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

Bytes read_file(const fs::path &path)
{
	std::ifstream file(path, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

// A patch of chunks of 4 KiB, so that a few tens of KB of new make many chunks.
Bytes small_chunks(const Bytes &old_data, const Bytes &new_data, bool executable_aware = false)
{
	return *weld::detail::diff(old_data, new_data, {.level = 3, .executable_aware = executable_aware},
				   {.chunk_size = 4096, .check_buffers = std::nullopt});
}

// Moves whole blocks of old to new places, so that some chunks read where others are written and the other way
// round, and grows the file.
Bytes swapped(const Bytes &old_data)
{
	Bytes data;
	const std::size_t quarter = old_data.size() / 4;
	const auto at = [&](std::size_t i) {
		return old_data.begin() + static_cast<std::ptrdiff_t>(i);
	};
	data.insert(data.end(), at(2 * quarter), at(3 * quarter));
	data.insert(data.end(), at(quarter), at(2 * quarter));
	data.insert(data.end(), at(0), at(quarter));
	const Bytes noise = weld_test::random_bytes(3000, 77);
	data.insert(data.end(), noise.begin(), noise.end());
	data.insert(data.end(), at(3 * quarter), old_data.end());
	return data;
}

class InPlace : public testing::Test {
protected:
	void SetUp() override
	{
		const testing::TestInfo *info = testing::UnitTest::GetInstance()->current_test_info();
		// Unique to the process, as builds of other compilers can run the same tests at once.
		folder_ = fs::path(testing::TempDir()) /
			  (std::string("weld-in-place-") + info->name() + "-" + std::to_string(std::random_device{}()));
		fs::remove_all(folder_);
		fs::create_directories(folder_);
	}

	void TearDown() override { fs::remove_all(folder_); }

	fs::path file() const { return folder_ / "file"; }
	fs::path journal() const { return folder_ / "file.weld-journal"; }
	fs::path patch_path() const { return folder_ / "patch.weld"; }

	// Rebuilds new over old in place, then checks the file and that no journal is left.
	void round_trip(const Bytes &old_data, const Bytes &new_data, const Bytes &patch,
			const weld::InPlaceOptions &in_place = {})
	{
		write_file(file(), old_data);
		write_file(patch_path(), patch);
		const std::expected<void, weld::Error> applied =
			weld::apply_in_place(file(), patch_path(), {}, in_place);
		ASSERT_TRUE(applied) << applied.error().detail;
		EXPECT_EQ(read_file(file()), new_data);
		EXPECT_FALSE(fs::exists(journal()));
	}

	// Stops the apply at every step in turn, as a crash would, then runs it again, which must finish the file.
	void every_cut_point(const Bytes &old_data, const Bytes &new_data, const Bytes &patch, bool flush,
			     std::uint64_t second_cut = 0)
	{
		write_file(patch_path(), patch);
		const weld::InPlaceOptions in_place{.flush = flush};
		for (std::uint64_t steps = 0;; ++steps) {
			write_file(file(), old_data);
			fs::remove(journal());
			weld::detail::InPlaceFaults faults{.steps = steps};
			const std::expected<void, weld::Error> first =
				weld::detail::apply_in_place(file(), patch_path(), {}, in_place, &faults);
			if (!faults.hit) {
				ASSERT_TRUE(first) << first.error().detail;
				EXPECT_EQ(read_file(file()), new_data);
				EXPECT_GT(steps, 4U);
				return;
			}
			ASSERT_FALSE(first);
			if (second_cut != 0) {
				weld::detail::InPlaceFaults again{.steps = second_cut};
				const std::expected<void, weld::Error> second =
					weld::detail::apply_in_place(file(), patch_path(), {}, in_place, &again);
				ASSERT_EQ(static_cast<bool>(second), !again.hit) << "cut at " << steps;
				if (!again.hit) {
					ASSERT_EQ(read_file(file()), new_data) << "cut at " << steps;
					continue;
				}
			}
			const std::expected<void, weld::Error> resumed =
				weld::apply_in_place(file(), patch_path(), {}, in_place);
			ASSERT_TRUE(resumed) << "cut at " << steps << ": " << resumed.error().detail;
			ASSERT_EQ(read_file(file()), new_data) << "cut at " << steps;
			ASSERT_FALSE(fs::exists(journal())) << "cut at " << steps;
		}
	}

	fs::path folder_;
};

TEST_F(InPlace, RoundTrips)
{
	const Bytes old_data = weld_test::random_bytes(60000, 1, 64);
	for (std::uint32_t seed = 1; seed <= 6; ++seed) {
		const Bytes new_data = weld_test::mutate(old_data, seed, 12);
		round_trip(old_data, new_data, small_chunks(old_data, new_data));
		round_trip(old_data, new_data, *weld::diff(old_data, new_data));
	}
	const Bytes &base = old_data;
	const Bytes moved = swapped(base);
	round_trip(base, moved, small_chunks(base, moved));
	round_trip(moved, base, small_chunks(moved, base));
	round_trip({}, old_data, small_chunks({}, old_data));
	round_trip(old_data, {}, small_chunks(old_data, {}));
	round_trip({}, {}, *weld::diff({}, {}));
}

TEST_F(InPlace, ReportsTheBytesItRebuildsThenWrites)
{
	const Bytes old_data = weld_test::random_bytes(60000, 1, 64);
	const Bytes new_data = swapped(old_data);
	write_file(file(), old_data);
	write_file(patch_path(), small_chunks(old_data, new_data));
	std::vector<weld::Progress> seen;
	const weld::ApplyOptions options{.progress = [&seen](const weld::Progress &p) { seen.push_back(p); }};
	const std::expected<void, weld::Error> applied = weld::apply_in_place(file(), patch_path(), options);
	ASSERT_TRUE(applied) << applied.error().detail;
	EXPECT_EQ(read_file(file()), new_data);
	const auto writes =
		std::ranges::find_if(seen, [](const weld::Progress &p) { return p.phase == weld::Phase::kWrite; });
	ASSERT_NE(writes, seen.begin());
	ASSERT_NE(writes, seen.end());
	EXPECT_TRUE(std::all_of(seen.begin(), writes,
				[](const weld::Progress &p) { return p.phase == weld::Phase::kRebuild; }));
	EXPECT_TRUE(std::all_of(writes, seen.end(),
				[](const weld::Progress &p) { return p.phase == weld::Phase::kWrite; }));
	EXPECT_EQ(std::prev(writes)->done, new_data.size());
	EXPECT_EQ(writes->done, 0U);
	EXPECT_EQ(seen.back().done, new_data.size());
	EXPECT_EQ(seen.back().total, new_data.size());
	EXPECT_TRUE(std::is_sorted(writes, seen.end(),
				   [](const weld::Progress &a, const weld::Progress &b) { return a.done < b.done; }));
}

TEST_F(InPlace, StopsWhenAskedAndGoesOnAfterwards)
{
	const Bytes old_data = weld_test::random_bytes(60000, 1, 64);
	const Bytes new_data = swapped(old_data);
	write_file(file(), old_data);
	write_file(patch_path(), small_chunks(old_data, new_data));
	std::stop_source stop;
	const weld::ApplyOptions stopping{.stop = stop.get_token(), .progress = [&stop](const weld::Progress &p) {
						  if (p.phase == weld::Phase::kWrite && p.done != 0) {
							  stop.request_stop();
						  }
					  }};
	const std::expected<void, weld::Error> first = weld::apply_in_place(file(), patch_path(), stopping);
	ASSERT_FALSE(first);
	EXPECT_EQ(first.error().code, ErrorCode::kCancelled);
	EXPECT_TRUE(fs::exists(journal()));
	const std::expected<void, weld::Error> resumed = weld::apply_in_place(file(), patch_path());
	ASSERT_TRUE(resumed) << resumed.error().detail;
	EXPECT_EQ(read_file(file()), new_data);
	EXPECT_FALSE(fs::exists(journal()));
}

TEST_F(InPlace, ExecutableAwarePatches)
{
	const fs::path exe = fs::path(WELD_TEST_DATA_DIR) / "exe";
	const Bytes old_data = read_file(exe / "pe-base.exe");
	for (const char *edit : {"pe-inserted.exe", "pe-moved.exe"}) {
		const Bytes new_data = read_file(exe / edit);
		const Bytes patch = small_chunks(old_data, new_data, true);
		ASSERT_TRUE(weld::inspect(patch)->executable_aware) << edit;
		round_trip(old_data, new_data, patch);
	}
}

TEST_F(InPlace, GoesOnFromEveryCutPoint)
{
	const Bytes base = weld_test::random_bytes(40000, 2, 64);
	const Bytes moved = swapped(base);
	every_cut_point(base, moved, small_chunks(base, moved), false);
	every_cut_point(moved, base, small_chunks(moved, base), false);
	const Bytes edited = weld_test::mutate(base, 9, 10);
	every_cut_point(base, edited, small_chunks(base, edited), false);
}

TEST_F(InPlace, GoesOnFromEveryCutPointWithFlushes)
{
	const Bytes old_data = weld_test::random_bytes(20000, 3, 64);
	const Bytes new_data = swapped(old_data);
	every_cut_point(old_data, new_data, small_chunks(old_data, new_data), true);
}

TEST_F(InPlace, GoesOnAfterASecondCut)
{
	const Bytes old_data = weld_test::random_bytes(30000, 4, 64);
	const Bytes new_data = swapped(old_data);
	for (const std::uint64_t second : {1U, 3U, 7U}) {
		every_cut_point(old_data, new_data, small_chunks(old_data, new_data), false, second);
	}
}

TEST_F(InPlace, ExecutableAwarePatchGoesOnFromEveryCutPoint)
{
	const fs::path exe = fs::path(WELD_TEST_DATA_DIR) / "exe";
	const Bytes old_data = read_file(exe / "pe-base.exe");
	const Bytes new_data = read_file(exe / "pe-inserted.exe");
	const Bytes patch = small_chunks(old_data, new_data, true);
	ASSERT_TRUE(weld::inspect(patch)->executable_aware);
	every_cut_point(old_data, new_data, patch, false);
}

TEST_F(InPlace, RefusesWithoutTouchingTheFile)
{
	const Bytes old_data = weld_test::random_bytes(30000, 5, 64);
	const Bytes new_data = swapped(old_data);
	const Bytes patch = small_chunks(old_data, new_data);
	write_file(patch_path(), patch);

	write_file(file(), new_data);
	std::expected<void, weld::Error> applied = weld::apply_in_place(file(), patch_path());
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kOldMismatch);
	EXPECT_EQ(read_file(file()), new_data);
	EXPECT_FALSE(fs::exists(journal()));

	write_file(file(), old_data);
	applied = weld::apply_in_place(file(), patch_path(), {}, {.scratch_limit = 1000});
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kLimits);
	EXPECT_EQ(read_file(file()), old_data);
	EXPECT_FALSE(fs::exists(journal()));
	applied = weld::apply_in_place(file(), patch_path(), {.memory_limit = patch.size()});
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kLimits);
	EXPECT_EQ(read_file(file()), old_data);
	EXPECT_FALSE(fs::exists(journal()));

	applied = weld::apply_in_place(file(), file());
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kInvalidArgument);

	applied = weld::apply_in_place(file(), patch_path(), {.threads = -1});
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kInvalidArgument);
	EXPECT_EQ(read_file(file()), old_data);
}

TEST_F(InPlace, RefusesAnotherPatchUntilTheFirstIsDone)
{
	const Bytes old_data = weld_test::random_bytes(30000, 6, 64);
	const Bytes new_data = swapped(old_data);
	const Bytes patch = small_chunks(old_data, new_data);
	write_file(file(), old_data);
	write_file(patch_path(), patch);
	weld::detail::InPlaceFaults faults{.steps = 12};
	ASSERT_FALSE(weld::detail::apply_in_place(file(), patch_path(), {}, {}, &faults));
	ASSERT_TRUE(faults.hit);
	const Bytes stopped = read_file(file());

	const fs::path other = folder_ / "other.weld";
	write_file(other, small_chunks(old_data, weld_test::mutate(old_data, 3)));
	const std::expected<void, weld::Error> refused = weld::apply_in_place(file(), other);
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kExists);
	EXPECT_EQ(read_file(file()), stopped);

	ASSERT_TRUE(weld::apply_in_place(file(), patch_path()));
	EXPECT_EQ(read_file(file()), new_data);
}

TEST_F(InPlace, NeedsLittleScratchForAShiftedFile)
{
	const Bytes old_data = weld_test::random_bytes(400000, 7, 64);
	Bytes new_data = old_data;
	const Bytes inserted = weld_test::random_bytes(100, 8);
	new_data.insert(new_data.begin() + 1000, inserted.begin(), inserted.end());
	const Bytes patch = *weld::detail::diff(old_data, new_data, {.level = 3},
						{.chunk_size = 32768, .check_buffers = std::nullopt});
	// The journal holds about one chunk's own reads; a second copy of the file would not fit.
	round_trip(old_data, new_data, patch, {.scratch_limit = 40000});
}

} // namespace
