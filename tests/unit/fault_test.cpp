#include "test_data.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

// NOLINTBEGIN(*-avoid-non-const-global-variables)
bool fail_close = false;
bool fail_fstat = false;
fs::path destination;
bool folder_flushed_after_rename = false;
fs::path shrink_after_mapping;
// NOLINTEND(*-avoid-non-const-global-variables)

} // namespace

// The test links with --wrap for these, so the library's calls come to the __wrap_ functions below.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)
extern "C" int __real_close(int handle);
extern "C" int __real_fsync(int handle);
extern "C" int __real_fstat(int handle, struct stat *status);
extern "C" void *__real_mmap(void *address, std::size_t length, int protection, int flags, int handle, off_t offset);

// Fails the close of a file open for writing, as a network file system does with a deferred write error.
extern "C" int __wrap_close(int handle)
{
	if (fail_close && (fcntl(handle, F_GETFL) & O_ACCMODE) == O_WRONLY) {
		__real_close(handle);
		errno = EIO;
		return -1;
	}
	return __real_close(handle);
}

// Notes a flush of the destination's folder once the destination is in place.
extern "C" int __wrap_fsync(int handle)
{
	struct stat flushed{};
	struct stat folder{};
	if (!destination.empty() && fstat(handle, &flushed) == 0 && S_ISDIR(flushed.st_mode) &&
	    stat(destination.parent_path().c_str(), &folder) == 0 && flushed.st_dev == folder.st_dev &&
	    flushed.st_ino == folder.st_ino && fs::exists(destination)) {
		folder_flushed_after_rename = true;
	}
	return __real_fsync(handle);
}

extern "C" int __wrap_fstat(int handle, struct stat *status)
{
	if (fail_fstat) {
		errno = EIO;
		return -1;
	}
	return __real_fstat(handle, status);
}

// Truncates the file once a file is mapped, so that reading the mapping faults.
extern "C" void *__wrap_mmap(void *address, std::size_t length, int protection, int flags, int handle, off_t offset)
{
	void *view = __real_mmap(address, length, protection, flags, handle, offset);
	if (!shrink_after_mapping.empty() && handle >= 0) {
		fs::resize_file(shrink_after_mapping, 100);
	}
	return view;
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,readability-identifier-naming)

namespace {

void write_file(const fs::path &path, const weld_test::Bytes &bytes)
{
	std::ofstream file(path, std::ios::binary);
	file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

class Faults : public testing::Test {
protected:
	void SetUp() override
	{
		folder_ = fs::path(testing::TempDir()) /
			  (std::string("weld-faults-") + testing::UnitTest::GetInstance()->current_test_info()->name());
		fs::remove_all(folder_);
		fs::create_directories(folder_);
		const weld_test::Bytes old_data = weld_test::random_bytes(40000, 1, 64);
		write_file(folder_ / "old.bin", old_data);
		write_file(folder_ / "new.bin", weld_test::mutate(old_data, 2));
		ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	}

	void TearDown() override
	{
		fail_close = false;
		fail_fstat = false;
		destination.clear();
		shrink_after_mapping.clear();
		fs::remove_all(folder_);
	}

	fs::path folder_;
};

TEST_F(Faults, FailedCloseFailsTheApply)
{
	fail_close = true;
	const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "out.bin");
	fail_close = false;
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, weld::ErrorCode::kIo);
	EXPECT_NE(applied.error().detail.find("cannot write"), std::string::npos) << applied.error().detail;
	EXPECT_FALSE(fs::exists(folder_ / "out.bin"));
	EXPECT_EQ(std::distance(fs::directory_iterator(folder_), fs::directory_iterator()), 3);
}

TEST_F(Faults, FlushMakesTheRenameDurable)
{
	for (const bool flush : {false, true}) {
		destination = folder_ / "out.bin";
		folder_flushed_after_rename = false;
		const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", destination, {},
						      {.overwrite = true, .flush = flush});
		ASSERT_TRUE(applied.has_value()) << applied.error().detail;
		EXPECT_EQ(folder_flushed_after_rename, flush);
	}
}

// A failed fstat is reported with its own error, not as a file of the wrong type.
TEST_F(Faults, FailedFstatKeepsItsError)
{
	fail_fstat = true;
	const auto info = weld::inspect_file(folder_ / "p.weld");
	fail_fstat = false;
	ASSERT_FALSE(info.has_value());
	EXPECT_EQ(info.error().code, weld::ErrorCode::kIo);
	EXPECT_NE(info.error().detail.find(std::make_error_code(std::errc::io_error).message()), std::string::npos)
		<< info.error().detail;
}

// An old file that shrinks under the mapping apply_file makes by default fails the apply with the old file's path
// and a system message, and leaves no output.
TEST_F(Faults, ShrunkMappedOldFileNamesTheFile)
{
	const weld_test::Bytes old_data = weld_test::random_bytes(1'000'000, 7, 16);
	write_file(folder_ / "big.bin", old_data);
	write_file(folder_ / "big-new.bin", weld_test::mutate(old_data, 3));
	ASSERT_TRUE(weld::diff_file(folder_ / "big.bin", folder_ / "big-new.bin", folder_ / "big.weld").has_value());
	shrink_after_mapping = folder_ / "big.bin";
	const auto applied = weld::apply_file(folder_ / "big.bin", folder_ / "big.weld", folder_ / "out.bin");
	shrink_after_mapping.clear();
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, weld::ErrorCode::kIo);
	EXPECT_NE(applied.error().detail.find((folder_ / "big.bin").string()), std::string::npos)
		<< applied.error().detail;
	EXPECT_NE(applied.error().detail.find(std::make_error_code(std::errc::io_error).message()), std::string::npos)
		<< applied.error().detail;
	EXPECT_EQ(std::distance(fs::directory_iterator(folder_), fs::directory_iterator()), 6);
}

// An old file larger than the memory limit is mapped too: shrinking it under the mapping fails the apply.
TEST_F(Faults, MapsAnOldFileLargerThanTheMemoryLimit)
{
	const weld_test::Bytes old_data = weld_test::random_bytes(4'000'000, 7, 16);
	write_file(folder_ / "big.bin", old_data);
	write_file(folder_ / "small-new.bin",
		   weld_test::mutate(weld_test::Bytes(old_data.begin(), old_data.begin() + 4000), 3));
	ASSERT_TRUE(
		weld::diff_file(folder_ / "big.bin", folder_ / "small-new.bin", folder_ / "small.weld").has_value());
	const auto info = weld::inspect_file(folder_ / "small.weld");
	ASSERT_TRUE(info.has_value());
	ASSERT_LT(info->memory, old_data.size());
	const weld::ApplyOptions options{.memory_limit = info->memory};
	ASSERT_TRUE(
		weld::apply_file(folder_ / "big.bin", folder_ / "small.weld", folder_ / "out.bin", options).has_value());
	shrink_after_mapping = folder_ / "big.bin";
	const auto applied = weld::apply_file(folder_ / "big.bin", folder_ / "small.weld", folder_ / "out.bin", options,
					      {.overwrite = true});
	shrink_after_mapping.clear();
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, weld::ErrorCode::kIo);
}

} // namespace
