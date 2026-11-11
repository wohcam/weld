#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <vector>

namespace {

using weld::ErrorCode;
using weld_test::Bytes;
namespace fs = std::filesystem;

void write_file(const fs::path &path, const Bytes &bytes)
{
	std::ofstream file(path, std::ios::binary);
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

// On Windows, a path with the \\?\ prefix lets the test itself create files past MAX_PATH.
fs::path extended(const fs::path &path)
{
#ifdef _WIN32
	return LR"(\\?\)" + fs::absolute(path).wstring();
#else
	return path;
#endif
}

std::size_t entries(const fs::path &folder)
{
	return static_cast<std::size_t>(std::distance(fs::directory_iterator(folder), fs::directory_iterator()));
}

class Files : public testing::Test {
protected:
	void SetUp() override
	{
		const testing::TestInfo *info = testing::UnitTest::GetInstance()->current_test_info();
		folder_ = fs::path(testing::TempDir()) / (std::string("weld-") + info->name());
		fs::remove_all(folder_);
		fs::create_directories(folder_);
		old_data_ = weld_test::random_bytes(40000, 1, 64);
		new_data_ = weld_test::mutate(old_data_, 2);
		write_file(folder_ / "old.bin", old_data_);
		write_file(folder_ / "new.bin", new_data_);
	}

	void TearDown() override { fs::remove_all(extended(folder_)); }

	fs::path folder_;
	Bytes old_data_;
	Bytes new_data_;
};

TEST_F(Files, RoundTrip)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	const auto info = weld::inspect_file(folder_ / "p.weld");
	ASSERT_TRUE(info.has_value());
	EXPECT_EQ(info->new_size, new_data_.size());
	const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "out.bin");
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(read_file(folder_ / "out.bin"), new_data_);
	EXPECT_EQ(entries(folder_), 4U);
}

TEST_F(Files, EmptyFiles)
{
	write_file(folder_ / "empty.bin", {});
	ASSERT_TRUE(weld::diff_file(folder_ / "empty.bin", folder_ / "empty.bin", folder_ / "p.weld").has_value());
	ASSERT_TRUE(weld::apply_file(folder_ / "empty.bin", folder_ / "p.weld", folder_ / "out.bin").has_value());
	EXPECT_TRUE(read_file(folder_ / "out.bin").empty());
}

TEST_F(Files, RefusesAnExistingOutputUnlessAsked)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	write_file(folder_ / "out.bin", {std::byte{1}});
	const auto refused = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "out.bin");
	ASSERT_FALSE(refused.has_value());
	EXPECT_EQ(refused.error().code, ErrorCode::kExists);
	EXPECT_EQ(read_file(folder_ / "out.bin"), Bytes{std::byte{1}});
	EXPECT_EQ(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").error().code,
		  ErrorCode::kExists);

	ASSERT_TRUE(
		weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "out.bin", {}, {.overwrite = true})
			.has_value());
	EXPECT_EQ(read_file(folder_ / "out.bin"), new_data_);
	EXPECT_TRUE(
		weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld", {}, {.overwrite = true})
			.has_value());
}

TEST_F(Files, OutputCannotBeAnInput)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	EXPECT_EQ(weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "old.bin", {},
				   {.overwrite = true})
			  .error()
			  .code,
		  ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "p.weld", {}, {.overwrite = true})
			  .error()
			  .code,
		  ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "new.bin", {},
				  {.overwrite = true})
			  .error()
			  .code,
		  ErrorCode::kInvalidArgument);
	EXPECT_EQ(read_file(folder_ / "old.bin"), old_data_);
}

TEST_F(Files, FailureLeavesNoFile)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	Bytes patch = read_file(folder_ / "p.weld");
	patch.resize(patch.size() - 6);
	write_file(folder_ / "short.weld", patch);
	const std::size_t before = entries(folder_);
	const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "short.weld", folder_ / "out.bin");
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, ErrorCode::kInvalidPatch);
	EXPECT_EQ(entries(folder_), before);
	EXPECT_FALSE(fs::exists(folder_ / "out.bin"));
}

TEST_F(Files, MissingInputs)
{
	const auto missing = weld::apply_file(folder_ / "none.bin", folder_ / "p.weld", folder_ / "out.bin");
	ASSERT_FALSE(missing.has_value());
	EXPECT_EQ(missing.error().code, ErrorCode::kIo);
	EXPECT_NE(missing.error().detail.find("none.bin"), std::string::npos) << missing.error().detail;
	EXPECT_EQ(weld::inspect_file(folder_ / "none.weld").error().code, ErrorCode::kIo);
	EXPECT_EQ(weld::diff_file(folder_ / "none.bin", folder_ / "new.bin", folder_ / "p.weld").error().code,
		  ErrorCode::kIo);
	EXPECT_EQ(entries(folder_), 2U);
}

TEST_F(Files, LongPaths)
{
	fs::path deep = fs::absolute(folder_);
	for (int i = 0; i < 6; ++i) {
		deep /= std::string(50, static_cast<char>('a' + i));
	}
	ASSERT_GT(deep.native().size(), 300U);
	fs::create_directories(extended(deep));
	write_file(extended(deep / "old.bin"), old_data_);
	write_file(extended(deep / "new.bin"), new_data_);
	const auto made = weld::diff_file(deep / "old.bin", deep / "new.bin", deep / "p.weld");
	ASSERT_TRUE(made.has_value()) << made.error().detail;
	const auto info = weld::inspect_file(deep / "p.weld");
	ASSERT_TRUE(info.has_value()) << info.error().detail;
	const auto applied = weld::apply_file(deep / "old.bin", deep / "p.weld", deep / "out.bin");
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(read_file(extended(deep / "out.bin")), new_data_);
}

} // namespace
