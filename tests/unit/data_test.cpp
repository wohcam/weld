#include "fixture_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <random>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

TEST(DataPairs, ReadsFrozenVersionOne)
{
	for (const auto &fixture : weld_test::kFixtures) {
		SCOPED_TRACE(fixture.patch);
		const auto patch = weld_test::read_fixture(fixture.patch);
		const auto info = weld::inspect(patch);
		ASSERT_TRUE(info) << info.error().detail;
		EXPECT_EQ(info->version, 1U);
		const bool executable = fixture.format != weld::ExecutableFormat::kNone;
		EXPECT_EQ(info->executable_aware, executable);
		EXPECT_EQ(info->executable_rules, executable ? 1U : 0U);
		EXPECT_EQ(info->executable_format, fixture.format);
		EXPECT_EQ(info->instruction_set, fixture.instruction_set);
		if (executable) {
			EXPECT_GT(info->changed_fields, 0U);
			EXPECT_EQ(info->executable_elements > 1, fixture.elements);
		}
		EXPECT_EQ(info->compressed_streams > 0, fixture.streams);
		const auto rebuilt = weld::apply(weld_test::read_fixture(fixture.old_file), patch);
		ASSERT_TRUE(rebuilt) << rebuilt.error().detail;
		EXPECT_EQ(*rebuilt, weld_test::read_fixture(fixture.new_file));
	}
}

TEST(DataPairs, ReadsFrozenTreePatch)
{
	const fs::path data(WELD_TEST_DATA_DIR);
	const fs::path work =
		fs::path(testing::TempDir()) / ("weld-data-tree-" + std::to_string(std::random_device{}()));
	std::error_code ignored;
	fs::remove_all(work, ignored);
	fs::copy(data / "tree" / "old", work, fs::copy_options::recursive);

	const auto info = weld::inspect_tree(data / weld_test::kTreeFixture);
	ASSERT_TRUE(info) << info.error().detail;
	EXPECT_EQ(info->patch.version, 1U);
	EXPECT_GT(info->kept, 0U);
	EXPECT_GT(info->copied, 0U);
	EXPECT_GT(info->rebuilt, 0U);
	EXPECT_GT(info->removed, 0U);
	const auto applied = weld::apply_tree(work, data / weld_test::kTreeFixture);
	ASSERT_TRUE(applied) << applied.error().detail;

	std::size_t files = 0;
	for (const auto &entry : fs::recursive_directory_iterator(work)) {
		const fs::path relative = fs::relative(entry.path(), work);
		SCOPED_TRACE(relative.generic_string());
		ASSERT_TRUE(fs::exists(data / "tree" / "new" / relative));
		if (entry.is_regular_file()) {
			EXPECT_EQ(weld_test::read_fixture(fs::path("tree") / "new" / relative),
				  weld_test::read_fixture(entry.path()));
			++files;
		}
	}
	std::size_t expected = 0;
	for (const auto &entry : fs::recursive_directory_iterator(data / "tree" / "new")) {
		if (entry.is_regular_file()) {
			++expected;
		}
	}
	EXPECT_EQ(files, expected);
	fs::remove_all(work, ignored);
}

} // namespace
