#include "core/file_system.hpp"
#include "engine/memory_io.hpp"
#include "format/format.hpp"
#include "test_data.hpp"

#ifdef __linux__
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "test_threads.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <csignal>
#include <future>
#include <span>
#include <string_view>
#endif

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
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
		// ctest runs each test twice, the second time with WELD_TEST_ZSTD_BUILD set, and may run both at once.
		const char *build = std::getenv("WELD_TEST_ZSTD_BUILD");
		folder_ = fs::path(testing::TempDir()) /
			  (std::string("weld-") + info->name() + (build != nullptr ? std::string("-") + build : ""));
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

TEST_F(Files, DiffWithinABudgetBelowItsInputs)
{
	const Bytes old_data = weld_test::random_bytes(3'000'000, 3, 64);
	Bytes new_data = old_data;
	for (std::size_t at = 1000; at < new_data.size(); at += 100'000) {
		new_data[at] = static_cast<std::byte>(std::to_integer<unsigned>(new_data[at]) + 1);
	}
	write_file(folder_ / "big-old.bin", old_data);
	write_file(folder_ / "big-new.bin", new_data);
	for (const int threads : {1, 4}) {
		const auto made = weld::diff_file(folder_ / "big-old.bin", folder_ / "big-new.bin", folder_ / "p.weld",
						  {.threads = threads, .memory_budget = std::uint64_t{1} << 20},
						  {.overwrite = true});
		ASSERT_TRUE(made.has_value()) << made.error().detail;
		const Bytes patch = read_file(folder_ / "p.weld");
		EXPECT_LT(patch.size(), 20'000U);
		const auto rebuilt = weld::apply(old_data, patch);
		ASSERT_TRUE(rebuilt.has_value());
		EXPECT_EQ(*rebuilt, new_data);
		if (threads == 1) {
			write_file(folder_ / "one.weld", patch);
		} else {
			EXPECT_EQ(patch, read_file(folder_ / "one.weld"));
		}
	}
}

TEST_F(Files, DiffWithinABudgetAboveItsInputsWritesThePatchOfNoBudget)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	const Bytes unbounded = read_file(folder_ / "p.weld");
	const auto made = weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld",
					  {.memory_budget = std::uint64_t{1} << 30}, {.overwrite = true});
	ASSERT_TRUE(made.has_value()) << made.error().detail;
	EXPECT_EQ(read_file(folder_ / "p.weld"), unbounded);
}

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

// Linux maps the old file unless asked not to, Windows only for an executable-aware patch, and other systems ignore
// the option; either way the output is the same, and a changed or truncated old file fails the apply and leaves no
// output. The unrelated new file makes a patch large enough to decompress on a second thread.
// A patch of several chunks is rebuilt side by side from files on more than one thread, the same as on one, and a
// changed old file or a patch cut short leaves no output.
TEST_F(Files, ChunksSideBySide)
{
	const Bytes old_data = weld_test::random_bytes(300'000, 5, 64);
	const Bytes new_data = weld_test::mutate(old_data, 6, 30);
	write_file(folder_ / "big.bin", old_data);
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 3},
					      {.chunk_size = 32768, .check_buffers = std::nullopt});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	ASSERT_GT(weld::inspect(*patch)->chunks, 2U);
	write_file(folder_ / "chunks.weld", *patch);
	for (const int threads : {1, 2, 0}) {
		for (const bool flush : {false, true}) {
			const auto applied = weld::apply_file(folder_ / "big.bin", folder_ / "chunks.weld",
							      folder_ / "out.bin", {.threads = threads},
							      {.overwrite = true, .flush = flush});
			ASSERT_TRUE(applied.has_value()) << applied.error().detail;
			EXPECT_EQ(read_file(folder_ / "out.bin"), new_data);
		}
	}
	fs::remove(folder_ / "out.bin");
	EXPECT_EQ(weld::apply_file(folder_ / "big.bin", folder_ / "chunks.weld", folder_ / "out.bin", {.threads = -1})
			  .error()
			  .code,
		  ErrorCode::kInvalidArgument);
	Bytes changed = old_data;
	changed[1000] ^= std::byte{1};
	write_file(folder_ / "big.bin", changed);
	auto applied =
		weld::apply_file(folder_ / "big.bin", folder_ / "chunks.weld", folder_ / "out.bin", {.threads = 4});
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, ErrorCode::kOldMismatch);
	write_file(folder_ / "big.bin", old_data);
	write_file(folder_ / "cut.weld", Bytes(patch->begin(), patch->end() - 1));
	applied = weld::apply_file(folder_ / "big.bin", folder_ / "cut.weld", folder_ / "out.bin", {.threads = 4});
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, ErrorCode::kInvalidPatch);
	EXPECT_FALSE(fs::exists(folder_ / "out.bin"));
	EXPECT_EQ(entries(folder_), 5U);
}

// verify_file checks the patch alone, or with an old file rebuilds the new one too, and writes nothing.
TEST_F(Files, Verify)
{
	ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / "new.bin", folder_ / "p.weld").has_value());
	const auto alone = weld::verify_file(folder_ / "p.weld");
	ASSERT_TRUE(alone.has_value()) << alone.error().detail;
	EXPECT_EQ(alone->new_size, new_data_.size());
	for (const int threads : {1, 0}) {
		const auto with_old = weld::verify_file(folder_ / "p.weld", folder_ / "old.bin", {.threads = threads});
		ASSERT_TRUE(with_old.has_value()) << with_old.error().detail;
		EXPECT_EQ(with_old->new_size, new_data_.size());
	}
	EXPECT_EQ(weld::verify_file(folder_ / "p.weld", folder_ / "new.bin").error().code, ErrorCode::kOldMismatch);
	EXPECT_EQ(weld::verify_file(folder_ / "p.weld", folder_ / "missing.bin").error().code, ErrorCode::kIo);
	EXPECT_EQ(weld::verify_file(folder_ / "missing.weld").error().code, ErrorCode::kIo);
	EXPECT_EQ(weld::verify_file(folder_ / "p.weld", {}, {.threads = -1}).error().code, ErrorCode::kInvalidArgument);
	// A changed byte among the literals that end a patch of frames stored as they are leaves a patch that is sound
	// but does not rebuild the new file.
	Bytes appended = old_data_;
	const Bytes tail = weld_test::random_bytes(100, 7);
	appended.insert(appended.end(), tail.begin(), tail.end());
	const auto stored = weld::diff(old_data_, appended, {.codec = weld::Codec::kRaw});
	ASSERT_TRUE(stored.has_value());
	Bytes patch = *stored;
	patch.back() ^= std::byte{1};
	write_file(folder_ / "changed.weld", patch);
	EXPECT_TRUE(weld::verify_file(folder_ / "changed.weld").has_value());
	EXPECT_EQ(weld::verify_file(folder_ / "changed.weld", folder_ / "old.bin").error().code,
		  ErrorCode::kNewMismatch);
	patch.pop_back();
	write_file(folder_ / "cut.weld", patch);
	EXPECT_EQ(weld::verify_file(folder_ / "cut.weld").error().code, ErrorCode::kInvalidPatch);
	EXPECT_EQ(entries(folder_), 5U);
}

// With resume, a failed apply keeps what it wrote beside the new file, and on Linux and Windows, where chunks are
// rebuilt side by side, the next one keeps the chunks of it that match their hashes: here chunk 0, which the damaged
// old file can no longer rebuild, while it rebuilds the garbled chunk 2. A partial file longer than the new one is cut
// to size, also when the patch is read front to back.
TEST_F(Files, ResumesFromAPartialOutput)
{
	constexpr std::size_t kChunk = 32768;
	const Bytes old_data = weld_test::random_bytes(300'000, 8, 64);
	Bytes new_data = weld_test::mutate(old_data, 9, 30);
	const Bytes noise = weld_test::random_bytes(6000, 10);
	new_data.insert(new_data.begin() + 150'000, noise.begin(), noise.end());
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 3},
					      {.chunk_size = kChunk, .check_buffers = std::nullopt});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	ASSERT_EQ(weld::inspect(*patch)->hash_size, 32U);
	write_file(folder_ / "chunks.weld", *patch);
	write_file(folder_ / "big.bin", old_data);
	Bytes damaged = old_data;
	damaged[100] ^= std::byte{1};
	write_file(folder_ / "damaged.bin", damaged);
	const fs::path out = folder_ / "out.bin";
	const fs::path partial = folder_ / "out.bin.weld-partial";

	auto applied = weld::apply_file(folder_ / "damaged.bin", folder_ / "chunks.weld", out, {.threads = 4},
					{.resume = true});
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, ErrorCode::kOldMismatch);
	EXPECT_TRUE(fs::exists(partial));
	EXPECT_FALSE(fs::exists(out));
	applied = weld::apply_file(folder_ / "big.bin", folder_ / "chunks.weld", out, {.threads = 4}, {.resume = true});
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(read_file(out), new_data);
	EXPECT_FALSE(fs::exists(partial));
	fs::remove(out);

	ASSERT_EQ(weld::apply_file(folder_ / "damaged.bin", folder_ / "chunks.weld", out,
				   {.verify_old = false, .threads = 4})
			  .error()
			  .code,
		  ErrorCode::kNewMismatch);
	Bytes stale = new_data;
	for (std::size_t i = 2 * kChunk; i < 3 * kChunk; ++i) {
		stale[i] ^= std::byte{0x5A};
	}
	stale.resize(stale.size() + 1000);
	write_file(partial, stale);
	applied = weld::apply_file(folder_ / "damaged.bin", folder_ / "chunks.weld", out,
				   {.verify_old = false, .threads = 4}, {.resume = true});
#if defined(__linux__) || defined(_WIN32)
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(read_file(out), new_data);
	fs::remove(out);
#else
	ASSERT_FALSE(applied.has_value());
	EXPECT_EQ(applied.error().code, ErrorCode::kNewMismatch);
#endif
	write_file(partial, stale);
	applied = weld::apply_file(folder_ / "big.bin", folder_ / "chunks.weld", out, {.threads = 1}, {.resume = true});
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_EQ(read_file(out), new_data);
	EXPECT_FALSE(fs::exists(partial));
}

TEST_F(Files, MapOldFile)
{
	write_file(folder_ / "unrelated.bin", weld_test::random_bytes(300'000, 3));
	for (const char *name : {"new.bin", "unrelated.bin"}) {
		ASSERT_TRUE(weld::diff_file(folder_ / "old.bin", folder_ / name, folder_ / "p.weld", {},
					    {.overwrite = true})
				    .has_value());
		for (const bool map_old : {true, false}) {
			for (const bool verify_old : {true, false}) {
				const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld",
								      folder_ / "out.bin", {.verify_old = verify_old},
								      {.overwrite = true, .map_old = map_old});
				ASSERT_TRUE(applied.has_value()) << applied.error().detail;
				EXPECT_EQ(read_file(folder_ / "out.bin"), read_file(folder_ / name));
			}
		}
	}
	const fs::path exe = fs::path(WELD_TEST_DATA_DIR) / "exe";
	const auto info = weld::inspect_file(exe / "pe-shifted.weld");
	ASSERT_TRUE(info.has_value() && info->executable_aware);
	for (const bool map_old : {true, false}) {
		const auto applied = weld::apply_file(exe / "pe-base.exe", exe / "pe-shifted.weld", folder_ / "out.bin",
						      {}, {.overwrite = true, .map_old = map_old});
		ASSERT_TRUE(applied.has_value()) << applied.error().detail;
		EXPECT_EQ(read_file(folder_ / "out.bin"), read_file(exe / "pe-shifted.exe"));
	}
	fs::remove(folder_ / "out.bin");
	Bytes changed = old_data_;
	changed[123] ^= std::byte{1};
	const Bytes truncated(old_data_.begin(), old_data_.end() - 1000);
	for (const Bytes &old : {changed, truncated}) {
		write_file(folder_ / "old.bin", old);
		const auto applied = weld::apply_file(folder_ / "old.bin", folder_ / "p.weld", folder_ / "out.bin");
		ASSERT_FALSE(applied.has_value());
		EXPECT_EQ(applied.error().code, ErrorCode::kOldMismatch);
		EXPECT_EQ(entries(folder_), 4U);
	}
}

#if defined(__linux__) || defined(_WIN32)
// A chunk kept from an earlier apply is still checked as the patch codes it, so resuming refuses what a fresh apply
// refuses: here the last control byte of chunk 0 is changed, which leaves its entries short of the chunk.
TEST_F(Files, ResumeChecksTheChunksItKeeps)
{
	const Bytes old_data = weld_test::random_bytes(300'000, 8, 64);
	const Bytes new_data = weld_test::mutate(old_data, 9, 30);
	std::expected<Bytes, weld::Error> patch =
		weld::detail::diff(old_data, new_data, {.level = 3, .codec = weld::Codec::kRaw},
				   {.chunk_size = 32768, .check_buffers = std::nullopt});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	const auto decoded = weld::detail::decode_patch(old_data, nullptr, *patch, {}, 1, false);
	ASSERT_TRUE(decoded.has_value()) << decoded.error().detail;
	ASSERT_GE(decoded->sections.size(), 2U);
	const std::span<const std::byte> control = decoded->sections[0][weld::detail::kControl];
	ASSERT_FALSE(control.empty());
	const auto at = static_cast<std::size_t>(control.data() + control.size() - 1 - patch->data());
	(*patch)[at] = static_cast<std::byte>(std::to_integer<unsigned>((*patch)[at]) + 1U);
	ASSERT_FALSE(weld::apply(old_data, *patch).has_value());
	write_file(folder_ / "old.bin", old_data);
	write_file(folder_ / "bad.weld", *patch);
	write_file(folder_ / "out.bin.weld-partial", new_data);
	const auto resumed = weld::apply_file(folder_ / "old.bin", folder_ / "bad.weld", folder_ / "out.bin",
					      {.threads = 4}, {.resume = true});
	ASSERT_FALSE(resumed.has_value());
	EXPECT_EQ(resumed.error().code, ErrorCode::kInvalidPatch);
}
#endif

#ifdef __linux__
// Reading a page of a mapped file past its end raises SIGBUS, which the guard turns into an apply error.
TEST_F(Files, TruncatedMappedOldFile)
{
	using namespace weld::detail;
	const Bytes old_data = weld_test::random_bytes(1'000'000, 7, 16);
	const auto patch = weld::diff(old_data, weld_test::mutate(old_data, 3));
	ASSERT_TRUE(patch.has_value());
	write_file(folder_ / "big.bin", old_data);
	std::expected<InputFile, weld::Error> input = InputFile::open(folder_ / "big.bin");
	ASSERT_TRUE(input.has_value());
	ASSERT_TRUE(install_read_guard());
	const std::expected<MappedFile, weld::Error> mapped = MappedFile::open(*input);
	ASSERT_TRUE(mapped.has_value());
	fs::resize_file(folder_ / "big.bin", 1000);
	for (const bool verify_old : {true, false}) {
		for (const ApplyThreads &threads : weld_test::kEveryThreading) {
			SpanSource source{*patch};
			auto discard = [](std::span<const std::byte>) noexcept {
				return true;
			};
			const std::expected<void, weld::Error> applied =
				apply_in_memory(mapped->bytes(), patch_reader(source), writer(discard),
						{.verify_old = verify_old}, threads, guard_mapped_read);
			ASSERT_FALSE(applied.has_value());
			EXPECT_EQ(applied.error().code, ErrorCode::kIo);
		}
	}
}

// Truncating a mapped executable mid-apply triggers SIGBUS inside the parallel finder or guarded copy loop, and the
// guard converts it into an I/O error without crashing.
TEST_F(Files, TruncatedMappedOldExeFile)
{
	using namespace weld::detail;
	constexpr std::array<Block, 2> kMap = {
		{{.old_address = 0, .new_address = 0x10}, {.old_address = 0x400000, .new_address = 0x400030}}};
	constexpr std::array<ApplyThreads, 3> kExeThreadings = {
		{{}, {.finder = 4}, {.decompress = true, .write_from = 0, .finder = 8}}};
	for (const std::string_view seed : {"pe/tables", "elf/pie"}) {
		Bytes old_data = read_file(fs::path(WELD_TEST_EXE_DIR) / seed);
		// Stretch the last section's file size or pad so the mapped file spans many pages and exercises the
		// threaded finder and guarded slot copy paths.
		old_data.resize(std::size_t{2} << 20);
		const auto image = parse_image(old_data);
		ASSERT_TRUE(image.has_value()) << seed;
		Bytes new_data = old_data;
		apply_overlay(predict(*image, old_data, kMap), 0, new_data);
		new_data = weld_test::mutate(new_data, 17, 5);
		const auto patch = diff_executable(old_data, new_data, kMap, {.level = 3});
		ASSERT_TRUE(patch.has_value()) << seed;
		const fs::path exe_path = folder_ / (seed == "pe/tables" ? "old.pe" : "old.elf");
		write_file(exe_path, old_data);
		std::expected<InputFile, weld::Error> input = InputFile::open(exe_path);
		ASSERT_TRUE(input.has_value());
		ASSERT_TRUE(install_read_guard());
		const std::expected<MappedFile, weld::Error> mapped = MappedFile::open(*input);
		ASSERT_TRUE(mapped.has_value());
		// Keep headers intact (4 KiB) so parse_image succeeds and the fault hits inside Finder or Decoder.
		fs::resize_file(exe_path, 4096);
		for (const bool verify_old : {true, false}) {
			for (const ApplyThreads &threads : kExeThreadings) {
				SpanSource source{*patch};
				auto discard = [](std::span<const std::byte>) noexcept {
					return true;
				};
				const std::expected<void, weld::Error> applied =
					apply_in_memory(mapped->bytes(), patch_reader(source), writer(discard),
							{.verify_old = verify_old}, threads, guard_mapped_read);
				ASSERT_FALSE(applied.has_value()) << seed;
				EXPECT_EQ(applied.error().code, ErrorCode::kIo) << seed;
			}
		}
	}
}

// The guard's handler hands a SIGBUS from outside a guarded read to the handler that was in place before it.
TEST(MappedOldFileGuard, PassesOtherSignalsOn)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			struct sigaction action{};
			action.sa_handler = [](int) {
				_exit(42);
			};
			sigaction(SIGBUS, &action, nullptr);
			if (weld::detail::install_read_guard()) {
				std::raise(SIGBUS);
			}
			_exit(1);
		},
		testing::ExitedWithCode(42), "");
}

// A SIGBUS sent during a guarded read is not a fault of the mapping, so it goes to the previous handler too.
TEST(MappedOldFileGuard, PassesOnSentSignalsDuringARead)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	const std::array<std::byte, 64> mapped{};
	EXPECT_EXIT(
		{
			struct sigaction action{};
			action.sa_handler = [](int) {
				_exit(42);
			};
			sigaction(SIGBUS, &action, nullptr);
			if (weld::detail::install_read_guard()) {
				weld::detail::guard_mapped_read(mapped, [](void *) { std::raise(SIGBUS); }, nullptr);
			}
			_exit(1);
		},
		testing::ExitedWithCode(42), "");
}

// The previous handler runs with its own signal mask, as the system would have run it.
TEST(MappedOldFileGuard, PreviousHandlerKeepsItsMask)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			struct sigaction action{};
			action.sa_handler = [](int) {
				sigset_t now{};
				pthread_sigmask(SIG_BLOCK, nullptr, &now);
				_exit(sigismember(&now, SIGUSR1) == 1 ? 42 : 1);
			};
			sigemptyset(&action.sa_mask);
			sigaddset(&action.sa_mask, SIGUSR1);
			sigaction(SIGBUS, &action, nullptr);
			if (weld::detail::install_read_guard()) {
				std::raise(SIGBUS);
			}
			_exit(2);
		},
		testing::ExitedWithCode(42), "");
}

// With the default action before it, a sent SIGBUS still ends the process.
TEST(MappedOldFileGuard, SentSignalKeepsTheDefaultAction)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			std::signal(SIGBUS, SIG_DFL);
			if (weld::detail::install_read_guard()) {
				std::raise(SIGBUS);
			}
			_exit(1);
		},
		testing::KilledBySignal(SIGBUS), "");
}

// An ignored SIGBUS stays ignored when sent, and the guard stays in place.
TEST(MappedOldFileGuard, SentSignalStaysIgnored)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			std::signal(SIGBUS, SIG_IGN);
			if (!weld::detail::install_read_guard()) {
				_exit(1);
			}
			std::raise(SIGBUS);
			std::raise(SIGBUS);
			struct sigaction now{};
			sigaction(SIGBUS, nullptr, &now);
			_exit((now.sa_flags & SA_SIGINFO) != 0 && (now.sa_flags & SA_ONSTACK) != 0 ? 42 : 2);
		},
		testing::ExitedWithCode(42), "");
}

// Opening a FIFO must not wait for a writer.
TEST_F(Files, RefusesAFifo)
{
	const fs::path fifo = folder_ / "fifo";
	ASSERT_EQ(mkfifo(fifo.c_str(), 0600), 0);
	auto inspected = std::async(std::launch::async, [&] { return weld::inspect_file(fifo); });
	if (inspected.wait_for(std::chrono::seconds(10)) == std::future_status::timeout) {
		const int writer = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
		close(writer);
		FAIL() << "opening a FIFO waited for a writer";
	}
	const auto info = inspected.get();
	ASSERT_FALSE(info.has_value());
	EXPECT_EQ(info.error().code, ErrorCode::kIo);
}
#endif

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

TEST_F(Files, CommitKeepsAnOutputThatAppearedUnlessAsked)
{
	for (const bool overwrite : {false, true}) {
		auto output = weld::detail::OutputFile::create(folder_ / "out.bin", overwrite, false);
		ASSERT_TRUE(output.has_value()) << output.error().detail;
		ASSERT_TRUE(output->write(new_data_));
		write_file(folder_ / "out.bin", {std::byte{1}});
		const auto committed = output->commit();
		if (overwrite) {
			ASSERT_TRUE(committed.has_value()) << committed.error().detail;
			EXPECT_EQ(read_file(folder_ / "out.bin"), new_data_);
		} else {
			ASSERT_FALSE(committed.has_value());
			EXPECT_EQ(committed.error().code, ErrorCode::kExists);
			EXPECT_EQ(read_file(folder_ / "out.bin"), Bytes{std::byte{1}});
		}
	}
	EXPECT_EQ(entries(folder_), 3U);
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

TEST_F(Files, StageFourPatchIsUnsupportedAndPreservesDestination)
{
	const fs::path data = WELD_TEST_DATA_DIR;
	const fs::path patch = data / "v0/text.weld";
	const auto info = weld::inspect_file(patch);
	ASSERT_FALSE(info);
	EXPECT_EQ(info.error().code, ErrorCode::kUnsupported);
	const auto applied = weld::apply_file(data / "text.old", patch, folder_ / "new.bin", {}, {.overwrite = true});
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kUnsupported);
	EXPECT_EQ(read_file(folder_ / "new.bin"), new_data_);
	EXPECT_EQ(entries(folder_), 2U);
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
