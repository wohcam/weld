#include <weld/weld.hpp>

#include <gtest/gtest.h>

TEST(Version, MatchesProjectVersion)
{
	EXPECT_EQ(weld::version(), WELD_TEST_VERSION);
}
