#include "fixture_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <string_view>

namespace {

TEST(DataPairs, ReadsFrozenVersionOne)
{
	for (const auto &fixture : weld_test::kFixtures) {
		SCOPED_TRACE(fixture.patch);
		const auto patch = weld_test::read_fixture(fixture.patch);
		const auto info = weld::inspect(patch);
		ASSERT_TRUE(info) << info.error().detail;
		EXPECT_EQ(info->version, 1U);
		const std::string_view old_file = fixture.old_file;
		const bool executable = old_file.starts_with("exe/");
		EXPECT_EQ(info->executable_aware, executable);
		EXPECT_EQ(info->executable_rules, executable ? 1U : 0U);
		if (executable) {
			EXPECT_EQ(info->executable_format, old_file.ends_with(".exe") ? weld::ExecutableFormat::kPe
										      : weld::ExecutableFormat::kElf);
			EXPECT_GT(info->changed_fields, 0U);
		}
		const auto rebuilt = weld::apply(weld_test::read_fixture(fixture.old_file), patch);
		ASSERT_TRUE(rebuilt) << rebuilt.error().detail;
		EXPECT_EQ(*rebuilt, weld_test::read_fixture(fixture.new_file));
	}
}

} // namespace
