#include "core/error.hpp"
#include "test_data.hpp"

#include <weld/c.h>
#include <weld/error.hpp>
#include <weld/file.hpp>
#include <weld/patch.hpp>
#include <weld/tree.hpp>
#include <weld/version.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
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

// T as a caller built against a newer header has it: the library's struct and then fields it does not know.
template<class T> struct Newer {
	T known;
	std::array<unsigned char, 16> later;
};

template<class T> Newer<T> zero_newer()
{
	Newer<T> newer{};
	std::memset(static_cast<void *>(&newer), 0, sizeof(newer));
	newer.known.size = sizeof(newer);
	return newer;
}

template<class T> T zero_sized()
{
	T out{};
	std::memset(static_cast<void *>(&out), 0, sizeof(out));
	out.size = sizeof(out);
	return out;
}

// The size rules of an options struct, through call, which makes a call with the options given and returns its
// status: zero-filled with its size set it succeeds, as it does larger with zeros past the library's struct; a byte
// there that is not zero is unsupported; a size below the struct's or above 4096 is an invalid argument.
template<class T, class Call> void expect_options_sizes(const Call &call)
{
	T options = zero_sized<T>();
	EXPECT_EQ(call(&options), WELD_OK);
	Newer<T> newer = zero_newer<T>();
	EXPECT_EQ(call(&newer.known), WELD_OK);
	newer.later.back() = 1;
	EXPECT_EQ(call(&newer.known), WELD_ERROR_UNSUPPORTED);
	options.size = sizeof(T) - 1;
	EXPECT_EQ(call(&options), WELD_ERROR_INVALID_ARGUMENT);
	options.size = 4097;
	EXPECT_EQ(call(&options), WELD_ERROR_INVALID_ARGUMENT);
}

// An init function zeros the size it is given and stores it, leaving the bytes after it alone.
template<class T> void expect_init(void (*init)(T *, std::size_t))
{
	T options{};
	std::memset(static_cast<void *>(&options), 0xA5, sizeof(options));
	const std::size_t part = sizeof(std::size_t) + 4;
	init(&options, part);
	std::array<unsigned char, sizeof(T)> bytes{};
	std::memcpy(bytes.data(), &options, sizeof(T));
	EXPECT_EQ(options.size, part);
	EXPECT_TRUE(std::all_of(bytes.begin() + sizeof(std::size_t), bytes.begin() + part,
				[](unsigned char b) { return b == 0; }));
	EXPECT_TRUE(std::all_of(bytes.begin() + part, bytes.end(), [](unsigned char b) { return b == 0xA5; }));
	init(&options, sizeof(options));
	std::memcpy(bytes.data(), &options, sizeof(T));
	EXPECT_EQ(options.size, sizeof(T));
	EXPECT_TRUE(
		std::all_of(bytes.begin() + sizeof(std::size_t), bytes.end(), [](unsigned char b) { return b == 0; }));
}

// The size rules of a result struct, through call, which makes a call that fills the result given and returns its
// status: a size below the struct's or above 4096 is an invalid argument, and of a larger struct the library writes
// its own, zeroes the rest and says so in size.
template<class T, class Call> void expect_result_sizes(const Call &call)
{
	T info = zero_sized<T>();
	EXPECT_EQ(call(&info), WELD_OK);
	Newer<T> newer = zero_newer<T>();
	newer.later.fill(0x5A);
	EXPECT_EQ(call(&newer.known), WELD_OK);
	EXPECT_EQ(newer.known.size, sizeof(T));
	EXPECT_TRUE(std::ranges::all_of(newer.later, [](unsigned char b) { return b == 0; }));
	info.size = sizeof(T) - 1;
	EXPECT_EQ(call(&info), WELD_ERROR_INVALID_ARGUMENT);
	info.size = 4097;
	EXPECT_EQ(call(&info), WELD_ERROR_INVALID_ARGUMENT);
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
		weld_apply_options_init(&options, sizeof(options));
		options.threads = threads;
		Bytes out(new_data.size());
		ASSERT_EQ(weld_apply(data_of(old_data), old_data.size(), data_of(patch), patch.size(),
				     reinterpret_cast<std::uint8_t *>(out.data()), out.size(), &options, &error),
			  WELD_OK)
			<< static_cast<const char *>(error.detail);
		EXPECT_EQ(out, new_data);
	}

	std::uint64_t size = 1;
	ASSERT_EQ(weld_apply_size(data_of(patch), patch.size(), nullptr, &size, &error), WELD_OK);
	EXPECT_EQ(size, new_data.size());
	weld_apply_options limited{};
	weld_apply_options_init(&limited, sizeof(limited));
	limited.memory_limit = new_data.size() - 1;
	EXPECT_EQ(weld_apply_size(data_of(patch), patch.size(), &limited, &size, &error), WELD_ERROR_LIMITS);
	EXPECT_EQ(size, 0U);
	EXPECT_EQ(weld_apply_size(data_of(patch), patch.size(), nullptr, nullptr, &error), WELD_ERROR_INVALID_ARGUMENT);
}

TEST(CInterface, InitFunctionsZeroTheSizeTheyAreGiven)
{
	expect_init(weld_diff_options_init);
	expect_init(weld_apply_options_init);
	expect_init(weld_file_options_init);
	expect_init(weld_in_place_options_init);
	expect_init(weld_tree_options_init);
}

TEST(CInterface, ZeroedOptionsAreTheDefaultsAndTheirSizesAreChecked)
{
	const Bytes old_data = weld_test::random_bytes(20000, 3, 64);
	const Bytes new_data = weld_test::mutate(old_data, 4);
	const Bytes patch = diff_of(old_data, new_data);
	EXPECT_EQ(patch, weld::diff(old_data, new_data).value_or(Bytes{}));
	auto reserved = zero_sized<weld_diff_options>();
	reserved.reserved = 1;
	std::uint8_t *unused = nullptr;
	std::size_t unused_size = 0;
	EXPECT_EQ(weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data), new_data.size(), &unused,
				   &unused_size, &reserved, nullptr),
		  WELD_ERROR_UNSUPPORTED);
	// Values past the C++ enums' range do not wrap into known ones, and the others are unknown too.
	for (const auto &[profile, codec] : {std::pair{3, 0}, std::pair{257, 0}, std::pair{-1, 0}, std::pair{0, 5},
					     std::pair{0, 258}, std::pair{0, -1}}) {
		auto unknown = zero_sized<weld_diff_options>();
		unknown.profile = profile;
		unknown.codec = codec;
		EXPECT_EQ(weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data), new_data.size(),
					   &unused, &unused_size, &unknown, nullptr),
			  WELD_ERROR_UNSUPPORTED)
			<< profile << " " << codec;
	}
	expect_options_sizes<weld_diff_options>([&](const weld_diff_options *options) {
		std::uint8_t *out = nullptr;
		std::size_t size = 0;
		const int status = weld_diff_buffer(data_of(old_data), old_data.size(), data_of(new_data),
						    new_data.size(), &out, &size, options, nullptr);
		EXPECT_TRUE(status != WELD_OK || Bytes(reinterpret_cast<const std::byte *>(out),
						       reinterpret_cast<const std::byte *>(out) + size) == patch);
		weld_free(out);
		return status;
	});
	Bytes wrong_old = old_data;
	wrong_old[5] ^= std::byte{1};
	expect_options_sizes<weld_apply_options>([&](const weld_apply_options *options) {
		Bytes out(new_data.size());
		const int status = weld_apply(data_of(old_data), old_data.size(), data_of(patch), patch.size(),
					      reinterpret_cast<std::uint8_t *>(out.data()), out.size(), options,
					      nullptr);
		EXPECT_TRUE(status != WELD_OK || out == new_data);
		// The old file's hash is checked by default.
		const int wrong = weld_apply(data_of(wrong_old), wrong_old.size(), data_of(patch), patch.size(),
					     reinterpret_cast<std::uint8_t *>(out.data()), out.size(), options,
					     nullptr);
		return status == WELD_OK && wrong != WELD_ERROR_OLD_MISMATCH ? -1 : status;
	});
}

TEST(CInterface, ResultSizesAreCheckedAndWrittenBack)
{
	const Bytes old_data = weld_test::random_bytes(5000, 3, 64);
	const Bytes patch = diff_of(old_data, weld_test::mutate(old_data, 4));
	expect_result_sizes<weld_patch_info>([&](weld_patch_info *info) {
		const int status = weld_inspect(data_of(patch), patch.size(), info, nullptr);
		EXPECT_TRUE(status != WELD_OK || info->old_size == old_data.size());
		return status;
	});
}

TEST(CInterface, VersionsAgreeAtRunAndCompileTime)
{
	EXPECT_EQ(weld_version_number(), WELD_VERSION_NUMBER);
	EXPECT_EQ(weld_format_version(), WELD_FORMAT_VERSION);
	EXPECT_EQ(weld::kVersionNumber, weld_version_number());
	EXPECT_EQ(weld::kFormatVersion, weld_format_version());
	EXPECT_EQ(weld::kVersionNumber,
		  (weld::kVersionMajor * 10000) + (weld::kVersionMinor * 100) + weld::kVersionPatch);
	EXPECT_EQ(weld::version(), std::to_string(weld::kVersionMajor) + "." + std::to_string(weld::kVersionMinor) +
					   "." + std::to_string(weld::kVersionPatch));
	EXPECT_EQ(std::string(weld_version()), weld::version());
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
	EXPECT_STREQ(weld_error_name(WELD_ERROR_BUSY), "busy");
	EXPECT_STREQ(weld_error_name(WELD_ERROR_INTERNAL), "internal error");
	EXPECT_STREQ(weld_error_name(99), "unknown error");
	EXPECT_STREQ(weld_error_name(-1), "unknown error");
	for (int code = WELD_ERROR_INVALID_PATCH; code <= WELD_ERROR_INTERNAL; ++code) {
		EXPECT_EQ(weld::error_name(static_cast<weld::ErrorCode>(code)), weld_error_name(code));
	}
	// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a code that weld does not know.
	EXPECT_EQ(weld::error_name(static_cast<weld::ErrorCode>(99)), "unknown error");
	// Linked statically, weld uses the program's operator new.
	EXPECT_EQ(weld_set_allocator(nullptr), WELD_ERROR_UNSUPPORTED);
}

// clang-cl's AddressSanitizer with -fsanitize=fuzzer-no-link stops the process at a breakpoint when an exception is
// thrown, even one the program catches.
constexpr bool kThrowingStopsTheProcess =
#if defined(_WIN32) && defined(__clang__) && defined(__SANITIZE_ADDRESS__)
	__has_feature(coverage_sanitizer);
#else
	false;
#endif

template<class Throw> weld::Error caught(const Throw &thrower)
{
	try {
		thrower();
	} catch (...) {
		return weld::detail::caught_error();
	}
	return {};
}

TEST(Errors, EachExceptionMapsToOneCode)
{
	if (kThrowingStopsTheProcess) {
		GTEST_SKIP() << "an exception stops the process in this build";
	}
	using weld::ErrorCode;
	EXPECT_EQ(caught([] { throw std::bad_alloc(); }).code, ErrorCode::kOutOfMemory);
	EXPECT_EQ(caught([] { throw std::bad_array_new_length(); }).code, ErrorCode::kOutOfMemory);
	EXPECT_EQ(caught([] { throw std::length_error("too long"); }).code, ErrorCode::kOutOfMemory);
	const weld::Error io = caught(
		[] { throw std::filesystem::filesystem_error("cannot", std::error_code(2, std::system_category())); });
	EXPECT_EQ(io.code, ErrorCode::kIo);
	EXPECT_EQ(io.system_error, 2U);
	EXPECT_EQ(caught([] { throw std::system_error(std::error_code(5, std::system_category())); }).code,
		  ErrorCode::kIo);
	EXPECT_EQ(caught([] { throw std::runtime_error("unexpected"); }).code, ErrorCode::kInternal);
	EXPECT_EQ(caught([] { throw 42; }).code, ErrorCode::kInternal);
	EXPECT_EQ(weld::Error{}.code, ErrorCode::kInternal);
}

TEST(CInterface, WritesTheWholeErrorWithTheSystemCode)
{
	const auto blank = [](weld_error &error) {
		std::memset(static_cast<void *>(&error), 0xA5, sizeof(error));
	};
	const auto reserved_zero = [](const weld_error &error) {
		return std::ranges::all_of(error.reserved, [](std::uint64_t word) { return word == 0; });
	};
	weld_error error{};
	blank(error);
	EXPECT_EQ(weld_inspect_file("no such patch.weld", nullptr, &error), WELD_ERROR_IO);
	EXPECT_NE(error.system_error, 0U);
	EXPECT_EQ(weld::inspect_file("no such patch.weld").error().system_error, error.system_error);
	EXPECT_TRUE(reserved_zero(error));
	const Bytes junk = weld_test::random_bytes(100, 5);
	blank(error);
	EXPECT_EQ(weld_inspect(data_of(junk), junk.size(), nullptr, &error), WELD_ERROR_INVALID_PATCH);
	EXPECT_EQ(error.system_error, 0U);
	EXPECT_TRUE(reserved_zero(error));
	const Bytes old_data = weld_test::random_bytes(5000, 6, 64);
	const Bytes patch = diff_of(old_data, weld_test::mutate(old_data, 7));
	blank(error);
	EXPECT_EQ(weld_inspect(data_of(patch), patch.size(), nullptr, &error), WELD_OK);
	EXPECT_EQ(error.code, WELD_OK);
	EXPECT_EQ(error.system_error, 0U);
	EXPECT_EQ(error.offset, 0U);
	EXPECT_TRUE(reserved_zero(error));
	EXPECT_EQ(error.detail[0], '\0');
}

TEST(CInterface, ProgressAndCancelStopACall)
{
	const Bytes old_data = weld_test::random_bytes(2U << 20U, 6, 64);
	const Bytes new_data = weld_test::mutate(old_data, 7, 20);
	weld_diff_options options{};
	weld_diff_options_init(&options, sizeof(options));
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
	weld_diff_options_init(&options, sizeof(options));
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
	weld_apply_options_init(&apply, sizeof(apply));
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
	weld_file_options_init(&overwrite, sizeof(overwrite));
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

// Whether text is whole UTF-8 sequences.
bool whole_utf8(std::string_view text)
{
	std::size_t at = 0;
	while (at < text.size()) {
		const auto lead = static_cast<unsigned char>(text[at]);
		std::size_t length = 1;
		if (lead >= 0xF0U) {
			length = 4;
		} else if (lead >= 0xE0U) {
			length = 3;
		} else if (lead >= 0xC0U) {
			length = 2;
		} else if (lead >= 0x80U) {
			return false;
		}
		if (text.size() - at < length) {
			return false;
		}
		for (std::size_t i = 1; i < length; ++i) {
			if ((static_cast<unsigned char>(text[at + i]) & 0xC0U) != 0x80U) {
				return false;
			}
		}
		at += length;
	}
	return true;
}

TEST_F(CInterfaceFiles, ErrorDetailsAreUtf8CutAtACharacter)
{
	std::u8string part;
	for (int i = 0; i < 150; ++i) {
		part += u8"é";
	}
	const fs::path missing = folder_ / part / part / "patch.weld";
	weld_error error{};
	ASSERT_EQ(weld_inspect_file(utf8(missing).c_str(), nullptr, &error), WELD_ERROR_IO);
	const std::string detail(static_cast<const char *>(error.detail));
	EXPECT_GT(detail.size(), 500U);
	EXPECT_TRUE(whole_utf8(detail)) << detail;
	EXPECT_NE(detail.find(reinterpret_cast<const char *>(u8"éé")), std::string::npos);
}

TEST_F(CInterfaceFiles, ZeroedFileOptionsAreTheDefaultsAndTheirSizesAreChecked)
{
	const Bytes old_data = weld_test::random_bytes(20000, 13, 64);
	write_file(folder_ / "old", old_data);
	write_file(folder_ / "new", weld_test::mutate(old_data, 14));
	ASSERT_EQ(weld_diff_file(at("old").c_str(), at("new").c_str(), at("patch").c_str(), nullptr, nullptr, nullptr),
		  WELD_OK);
	int made = 0;
	// An existing output is refused by default.
	expect_options_sizes<weld_file_options>([&](const weld_file_options *options) {
		const std::string patch = at(("patch-" + std::to_string(++made)).c_str());
		const int status =
			weld_diff_file(at("old").c_str(), at("new").c_str(), patch.c_str(), nullptr, options, nullptr);
		const int again =
			weld_diff_file(at("old").c_str(), at("new").c_str(), patch.c_str(), nullptr, options, nullptr);
		return status == WELD_OK && again != WELD_ERROR_EXISTS ? -1 : status;
	});
	auto reserved = zero_sized<weld_in_place_options>();
	reserved.reserved = 1;
	EXPECT_EQ(weld_apply_in_place(at("file").c_str(), at("patch").c_str(), nullptr, &reserved, nullptr),
		  WELD_ERROR_UNSUPPORTED);
	expect_options_sizes<weld_in_place_options>([&](const weld_in_place_options *options) {
		write_file(folder_ / "file", old_data);
		const int status =
			weld_apply_in_place(at("file").c_str(), at("patch").c_str(), nullptr, options, nullptr);
		EXPECT_FALSE(fs::exists(folder_ / "file.weld-journal"));
		return status;
	});
}

TEST_F(CInterfaceFiles, ZeroedTreeOptionsAreTheDefaultsAndTheirSizesAreChecked)
{
	write_file(folder_ / "old" / "a.bin", weld_test::random_bytes(20000, 15, 64));
	write_file(folder_ / "new" / "a.bin", weld_test::random_bytes(20000, 16, 64));
	ASSERT_TRUE(weld::diff_tree(folder_ / "old", folder_ / "new", folder_ / "cpp.weld"));
	const Bytes expected = read_file(folder_ / "cpp.weld");
	int made = 0;
	expect_options_sizes<weld_tree_options>([&](const weld_tree_options *options) {
		const fs::path patch = folder_ / ("tree-" + std::to_string(++made) + ".weld");
		const int status = weld_diff_tree(at("old").c_str(), at("new").c_str(), utf8(patch).c_str(), nullptr,
						  options, nullptr);
		EXPECT_TRUE(status != WELD_OK || read_file(patch) == expected);
		return status;
	});
	expect_result_sizes<weld_tree_info>([&](weld_tree_info *info) {
		const int status = weld_inspect_tree(at("cpp.weld").c_str(), info, nullptr, nullptr);
		EXPECT_TRUE(status != WELD_OK || info->files == 1);
		return status;
	});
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
	weld_patch_info patch_info{};
	patch_info.size = sizeof(patch_info);
	ASSERT_EQ(weld_inspect_tree(at("tree.weld").c_str(), &info, &patch_info, &error), WELD_OK);
	EXPECT_EQ(info.files, 2U);
	EXPECT_EQ(info.copied, 1U);
	EXPECT_EQ(patch_info.new_size, edited.size());
	patch_info.new_size = 0;
	ASSERT_EQ(weld_verify_tree(at("tree.weld").c_str(), at("work").c_str(), nullptr, nullptr, &patch_info, &error),
		  WELD_OK);
	EXPECT_EQ(patch_info.new_size, edited.size());
	patch_info.size = sizeof(patch_info) - 1;
	EXPECT_EQ(weld_inspect_tree(at("tree.weld").c_str(), &info, &patch_info, &error), WELD_ERROR_INVALID_ARGUMENT);
	weld_tree_options backup{};
	weld_tree_options_init(&backup, sizeof(backup));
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
