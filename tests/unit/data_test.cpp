#include "fixture_data.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

// How many token fixes, block fixes and checkpoints a recipe of stream rules 1 holds.
struct RecipeShape {
	std::uint64_t token_fixes = 0;
	std::uint64_t block_fixes = 0;
	std::uint64_t checkpoints = 0;
};

RecipeShape shape_of(std::span<const std::byte> recipe)
{
	std::size_t at = 1;
	const auto byte = [&] {
		return std::to_integer<unsigned>(recipe[at++]);
	};
	const auto uleb = [&] {
		std::uint64_t value = 0;
		for (unsigned shift = 0;; shift += 7) {
			const unsigned b = byte();
			value |= std::uint64_t{b & 0x7FU} << shift;
			if ((b & 0x80U) == 0) {
				return value;
			}
		}
	};
	RecipeShape shape;
	shape.token_fixes = uleb();
	for (std::uint64_t i = 0; i < shape.token_fixes; ++i) {
		uleb();
		if (uleb() != 0) {
			uleb();
		}
	}
	shape.block_fixes = uleb();
	for (std::uint64_t i = 0; i < shape.block_fixes; ++i) {
		uleb();
		const unsigned kind = byte();
		if ((kind & 3U) == 1 || (kind & 3U) == 2) {
			uleb();
		}
		if (((kind >> 2U) & 3U) == 2) {
			at += static_cast<std::size_t>(uleb());
		}
	}
	byte();
	shape.checkpoints = uleb();
	return shape;
}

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

// The recipes pair's patch codes its streams with recipes that hold every kind of record, as the differ makes them.
TEST(DataPairs, FrozenRecipesHoldFixesAndCheckpoints)
{
	const std::vector<std::byte> new_data = weld_test::read_fixture("recipes.new");
	const std::vector<weld::detail::FoundStream> streams =
		weld::detail::find_streams(new_data, std::uint64_t{1} << 30);
	ASSERT_EQ(streams.size(), 2U);
	RecipeShape total;
	for (const weld::detail::FoundStream &found : streams) {
		namespace deflate = weld::detail::deflate;
		const std::vector<std::byte> recipe =
			deflate::best_recipe(found.stream).value_or(std::vector<std::byte>{});
		ASSERT_FALSE(recipe.empty());
		const RecipeShape shape = shape_of(recipe);
		total.token_fixes += shape.token_fixes;
		total.block_fixes += shape.block_fixes;
		total.checkpoints += shape.checkpoints;
	}
	EXPECT_GT(total.token_fixes, 0U);
	EXPECT_GT(total.block_fixes, 0U);
	EXPECT_GT(total.checkpoints, 0U);
	EXPECT_EQ(weld::inspect(weld_test::read_fixture("recipes.weld"))->compressed_streams, 2U);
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
