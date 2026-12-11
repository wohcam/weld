#include "test_data.hpp"

#include <weld/c.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using weld_test::Bytes;
namespace fs = std::filesystem;

const std::uint8_t *data_of(const Bytes &bytes)
{
	return reinterpret_cast<const std::uint8_t *>(bytes.data());
}

Bytes diff_of(const Bytes &old_data, const Bytes &new_data, const weld_diff_options *options = nullptr)
{
	std::uint8_t *patch = nullptr;
	std::size_t size = 0;
	weld_error error{};
	EXPECT_EQ(weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data), new_data.size(), &patch,
				   &size, options, &error),
		  WELD_OK)
		<< static_cast<const char *>(error.detail);
	Bytes out(size);
	if (size != 0) {
		std::copy_n(reinterpret_cast<const std::byte *>(patch), size, out.begin());
	}
	weld_free(patch);
	return out;
}

void write_file(const fs::path &path, const Bytes &bytes)
{
	fs::create_directories(path.parent_path());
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

std::string utf8(const fs::path &path)
{
	const std::u8string text = path.u8string();
	return {text.begin(), text.end()};
}

TEST(CInterface, DiffsAndAppliesBuffers)
{
	const Bytes old_data = weld_test::random_bytes(3U << 20U, 1, 64);
	const Bytes new_data = weld_test::mutate(old_data, 2, 30);
	const Bytes patch = diff_of(old_data, new_data);
	weld_patch_info info{};
	info.size = sizeof(info);
	weld_error error{};
	ASSERT_EQ(weld_inspect(data_of(patch), patch.size(), &info, &error), WELD_OK);
	EXPECT_EQ(info.new_size, new_data.size());
	EXPECT_GT(info.chunks, 1U);
	for (const int threads : {1, 4}) {
		weld_apply_options options{};
		weld_apply_options_init(&options);
		options.threads = threads;
		Bytes out(new_data.size());
		ASSERT_EQ(weld_apply(data_of(old_data), old_data.size(), data_of(patch), patch.size(),
				     reinterpret_cast<std::uint8_t *>(out.data()), out.size(), &options, &error),
			  WELD_OK)
			<< static_cast<const char *>(error.detail);
		EXPECT_EQ(out, new_data);
	}
}

TEST(CInterface, FillsOnlyWhatAShorterInfoHolds)
{
	const Bytes old_data = weld_test::random_bytes(5000, 3, 64);
	const Bytes patch = diff_of(old_data, weld_test::mutate(old_data, 4));
	weld_patch_info info{};
	info.size = offsetof(weld_patch_info, new_size);
	info.new_size = 77;
	ASSERT_EQ(weld_inspect(data_of(patch), patch.size(), &info, nullptr), WELD_OK);
	EXPECT_EQ(info.old_size, old_data.size());
	EXPECT_EQ(info.new_size, 77U);
	EXPECT_EQ(info.size, offsetof(weld_patch_info, new_size));
}

TEST(CInterface, ReportsErrors)
{
	weld_error error{};
	const Bytes junk = weld_test::random_bytes(100, 5);
	EXPECT_EQ(weld_inspect(data_of(junk), junk.size(), nullptr, &error), WELD_ERROR_INVALID_PATCH);
	EXPECT_EQ(error.code, WELD_ERROR_INVALID_PATCH);
	EXPECT_NE(std::string(static_cast<const char *>(error.detail)), "");
	EXPECT_EQ(weld_inspect(nullptr, 10, nullptr, &error), WELD_ERROR_INVALID_ARGUMENT);
	EXPECT_EQ(weld_diff(nullptr, 0, nullptr, 0, nullptr, nullptr, nullptr, &error), WELD_ERROR_INVALID_ARGUMENT);
	EXPECT_EQ(weld_apply_file(nullptr, "patch", "new", nullptr, nullptr, &error), WELD_ERROR_INVALID_ARGUMENT);
	EXPECT_EQ(weld_inspect_file("no such patch.weld", nullptr, &error), WELD_ERROR_IO);
	EXPECT_STREQ(weld_error_name(WELD_ERROR_OLD_MISMATCH), "old file mismatch");
	EXPECT_STREQ(weld_error_name(99), "unknown error");
	// Linked statically, weld uses the program's operator new.
	EXPECT_EQ(weld_set_allocator(nullptr), WELD_ERROR_UNSUPPORTED);
}

TEST(CInterface, ProgressAndCancelStopACall)
{
	const Bytes old_data = weld_test::random_bytes(2U << 20U, 6, 64);
	const Bytes new_data = weld_test::mutate(old_data, 7, 20);
	weld_diff_options options{};
	weld_diff_options_init(&options);
	std::vector<weld_progress> seen;
	options.progress = [](void *context, const weld_progress *progress) {
		static_cast<std::vector<weld_progress> *>(context)->push_back(*progress);
		return 0;
	};
	options.progress_context = &seen;
	const Bytes patch = diff_of(old_data, new_data, &options);
	ASSERT_FALSE(seen.empty());
	EXPECT_EQ(seen.front().phase, WELD_PHASE_SEARCH);
	EXPECT_EQ(seen.back().phase, WELD_PHASE_CHECK);
	EXPECT_EQ(seen.back().done, new_data.size());

	options.progress = [](void *, const weld_progress *) {
		return 1;
	};
	std::uint8_t *out = nullptr;
	std::size_t size = 0;
	weld_error error{};
	EXPECT_EQ(weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data), new_data.size(), &out, &size,
				   &options, &error),
		  WELD_ERROR_CANCELLED);
	EXPECT_EQ(out, nullptr);

	// A cancel asked for from another thread while the call runs; the diff checks for it as its search ends.
	weld_cancel *cancel = weld_cancel_create();
	ASSERT_NE(cancel, nullptr);
	weld_diff_options_init(&options);
	options.cancel = cancel;
	options.progress = [](void *context, const weld_progress *) {
		std::thread([cancel = static_cast<weld_cancel *>(context)] { weld_cancel_request(cancel); }).join();
		return 0;
	};
	options.progress_context = cancel;
	EXPECT_EQ(weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data), new_data.size(), &out, &size,
				   &options, &error),
		  WELD_ERROR_CANCELLED);
	weld_apply_options apply{};
	weld_apply_options_init(&apply);
	apply.cancel = cancel;
	Bytes rebuilt(new_data.size());
	EXPECT_EQ(weld_apply(data_of(old_data), old_data.size(), data_of(patch), patch.size(),
			     reinterpret_cast<std::uint8_t *>(rebuilt.data()), rebuilt.size(), &apply, &error),
		  WELD_ERROR_CANCELLED);
	weld_cancel_destroy(cancel);
}

class CInterfaceFiles : public testing::Test {
protected:
	void SetUp() override
	{
		const testing::TestInfo *info = testing::UnitTest::GetInstance()->current_test_info();
		folder_ = fs::path(testing::TempDir()) /
			  (std::string("weld-c-") + info->name() + "-" + std::to_string(std::random_device{}()));
		fs::remove_all(folder_);
		fs::create_directories(folder_);
	}

	void TearDown() override { fs::remove_all(folder_); }

	std::string at(const char *name) const { return utf8(folder_ / name); }

	fs::path folder_;
};

TEST_F(CInterfaceFiles, DiffsAppliesAndVerifiesFiles)
{
	const Bytes old_data = weld_test::random_bytes(200000, 8, 64);
	const Bytes new_data = weld_test::mutate(old_data, 9);
	write_file(folder_ / "old", old_data);
	write_file(folder_ / "new", new_data);
	weld_error error{};
	ASSERT_EQ(weld_diff_file(at("old").c_str(), at("new").c_str(), at("patch").c_str(), nullptr, nullptr, &error),
		  WELD_OK)
		<< static_cast<const char *>(error.detail);
	EXPECT_EQ(weld_diff_file(at("old").c_str(), at("new").c_str(), at("patch").c_str(), nullptr, nullptr, &error),
		  WELD_ERROR_EXISTS);
	weld_file_options overwrite{};
	weld_file_options_init(&overwrite);
	overwrite.overwrite = 1;
	EXPECT_EQ(weld_diff_file(at("old").c_str(), at("new").c_str(), at("patch").c_str(), nullptr, &overwrite,
				 &error),
		  WELD_OK);
	weld_patch_info info{};
	info.size = sizeof(info);
	ASSERT_EQ(weld_verify_file(at("patch").c_str(), at("old").c_str(), nullptr, &info, &error), WELD_OK);
	EXPECT_EQ(info.new_size, new_data.size());
	ASSERT_EQ(weld_apply_file(at("old").c_str(), at("patch").c_str(), at("rebuilt").c_str(), nullptr, nullptr,
				  &error),
		  WELD_OK);
	EXPECT_EQ(read_file(folder_ / "rebuilt"), new_data);
	ASSERT_EQ(weld_apply_in_place(at("old").c_str(), at("patch").c_str(), nullptr, nullptr, &error), WELD_OK)
		<< static_cast<const char *>(error.detail);
	EXPECT_EQ(read_file(folder_ / "old"), new_data);
}

TEST_F(CInterfaceFiles, DiffsAndAppliesTrees)
{
	const Bytes a = weld_test::random_bytes(40000, 10, 64);
	const Bytes b = weld_test::random_bytes(30000, 11, 64);
	write_file(folder_ / "old" / "a.bin", a);
	write_file(folder_ / "old" / "sub" / "b.bin", b);
	const Bytes edited = weld_test::mutate(a, 12);
	write_file(folder_ / "new" / "a.bin", edited);
	write_file(folder_ / "new" / "moved" / "b.bin", b);
	write_file(folder_ / "work" / "a.bin", a);
	write_file(folder_ / "work" / "sub" / "b.bin", b);
	weld_error error{};
	ASSERT_EQ(weld_diff_tree(at("old").c_str(), at("new").c_str(), at("tree.weld").c_str(), nullptr, nullptr,
				 &error),
		  WELD_OK)
		<< static_cast<const char *>(error.detail);
	weld_tree_info info{};
	info.size = sizeof(info);
	ASSERT_EQ(weld_inspect_tree(at("tree.weld").c_str(), &info, &error), WELD_OK);
	EXPECT_EQ(info.files, 2U);
	EXPECT_EQ(info.copied, 1U);
	EXPECT_EQ(info.patch.new_size, edited.size());
	ASSERT_EQ(weld_verify_tree(at("tree.weld").c_str(), at("work").c_str(), nullptr, &info, &error), WELD_OK);
	weld_tree_options backup{};
	weld_tree_options_init(&backup);
	backup.backup = 1;
	ASSERT_EQ(weld_apply_tree(at("work").c_str(), at("tree.weld").c_str(), nullptr, &backup, &error), WELD_OK)
		<< static_cast<const char *>(error.detail);
	EXPECT_EQ(read_file(folder_ / "work" / "moved" / "b.bin"), b);
	EXPECT_FALSE(fs::exists(folder_ / "work" / "sub" / "b.bin"));
	ASSERT_EQ(weld_rollback_tree(at("work").c_str(), nullptr, &error), WELD_OK);
	EXPECT_EQ(read_file(folder_ / "work" / "sub" / "b.bin"), b);
	EXPECT_EQ(read_file(folder_ / "work" / "a.bin"), a);
}

} // namespace
