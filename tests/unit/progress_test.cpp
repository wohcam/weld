#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <stdexcept>
#include <vector>

namespace {

using weld::Phase;
using weld_test::Bytes;

struct Recorder {
	weld::ProgressCallback callback()
	{
		return [this](const weld::Progress &progress) {
			seen.push_back(progress);
		};
	}

	bool has(Phase phase, std::uint64_t done, std::uint64_t total) const
	{
		return std::ranges::any_of(seen, [&](const weld::Progress &p) {
			return p.phase == phase && p.done == done && p.total == total;
		});
	}

	// Within each run of reports of one phase, done never falls and never passes total.
	void expect_rising() const
	{
		for (std::size_t i = 0; i < seen.size(); ++i) {
			EXPECT_LE(seen[i].done, seen[i].total) << i;
			if (i > 0 && seen[i - 1].phase == seen[i].phase && seen[i].done != 0) {
				EXPECT_GE(seen[i].done, seen[i - 1].done) << i;
			}
		}
	}

	std::vector<weld::Progress> seen;
};

TEST(Progress, DiffReportsItsSearchEncodingAndCheck)
{
	const Bytes old_data = weld_test::random_bytes(3U << 20U, 1, 64);
	const Bytes new_data = weld_test::mutate(old_data, 2, 40);
	Recorder recorder;
	const std::expected<Bytes, weld::Error> patch =
		weld::diff(old_data, new_data, {.threads = 4, .progress = recorder.callback()});
	ASSERT_TRUE(patch);
	EXPECT_EQ(*patch, *weld::diff(old_data, new_data, {.threads = 4}));
	ASSERT_FALSE(recorder.seen.empty());
	recorder.expect_rising();
	const std::uint64_t size = new_data.size();
	EXPECT_EQ(recorder.seen.front().phase, Phase::kSearch);
	EXPECT_EQ(recorder.seen.front().done, 0U);
	EXPECT_TRUE(recorder.has(Phase::kSearch, size, size));
	EXPECT_TRUE(recorder.has(Phase::kEncode, size, size));
	EXPECT_EQ(recorder.seen.back().phase, Phase::kCheck);
	EXPECT_EQ(recorder.seen.back().done, size);
	EXPECT_EQ(recorder.seen.back().total, size);
}

TEST(Progress, ApplyReportsTheBytesItRebuilds)
{
	const Bytes old_data = weld_test::random_bytes(6U << 20U, 3, 64);
	const Bytes new_data = weld_test::mutate(old_data, 4, 40);
	const Bytes patch = *weld::diff(old_data, new_data, {.level = 3});
	ASSERT_GT(weld::inspect(patch)->chunks, 2U);
	for (const int threads : {1, 4}) {
		Recorder recorder;
		const std::expected<Bytes, weld::Error> applied =
			weld::apply(old_data, patch, {.threads = threads, .progress = recorder.callback()});
		ASSERT_TRUE(applied) << threads;
		EXPECT_EQ(*applied, new_data);
		ASSERT_GE(recorder.seen.size(), 3U) << threads;
		recorder.expect_rising();
		EXPECT_TRUE(std::ranges::all_of(recorder.seen,
						[](const weld::Progress &p) { return p.phase == Phase::kRebuild; }));
		EXPECT_EQ(recorder.seen.front().done, 0U);
		EXPECT_EQ(recorder.seen.back().done, new_data.size());
		EXPECT_EQ(recorder.seen.back().total, new_data.size());
	}
}

TEST(Progress, ExceptionsFromTheCallbackAreIgnored)
{
	const Bytes old_data = weld_test::random_bytes(200000, 5, 64);
	const Bytes new_data = weld_test::mutate(old_data, 6);
	int calls = 0;
	const weld::ProgressCallback throws = [&calls](const weld::Progress &) {
		++calls;
		throw std::runtime_error("from the callback");
	};
	const std::expected<Bytes, weld::Error> patch = weld::diff(old_data, new_data, {.progress = throws});
	ASSERT_TRUE(patch);
	EXPECT_EQ(*patch, *weld::diff(old_data, new_data));
	const std::expected<Bytes, weld::Error> applied = weld::apply(old_data, *patch, {.progress = throws});
	ASSERT_TRUE(applied);
	EXPECT_EQ(*applied, new_data);
	EXPECT_GT(calls, 4);
}

} // namespace
