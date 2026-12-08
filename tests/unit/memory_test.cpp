#include "core/memory.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_predict.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

std::atomic<bool> &counting() noexcept
{
	static std::atomic<bool> flag{false};
	return flag;
}

std::atomic<std::uint64_t> &allocated() noexcept
{
	static std::atomic<std::uint64_t> total{0};
	return total;
}

void *allocate(std::size_t size) noexcept
{
	if (counting()) {
		allocated() += size;
	}
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): a replaced operator new cannot allocate with new.
	return std::malloc(size == 0 ? 1 : size);
}

void release(void *block) noexcept
{
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): frees what allocate took from malloc.
	std::free(block);
}

} // namespace

void *operator new(std::size_t size)
{
	void *memory = allocate(size);
	if (memory == nullptr) {
		throw std::bad_alloc();
	}
	return memory;
}

void *operator new[](std::size_t size)
{
	return operator new(size);
}

void *operator new(std::size_t size, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	return allocate(size);
}

void *operator new[](std::size_t size, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	return allocate(size);
}

void operator delete(void *block) noexcept
{
	release(block);
}

void operator delete[](void *block) noexcept
{
	release(block);
}

void operator delete(void *block, [[maybe_unused]] std::size_t size) noexcept
{
	release(block);
}

void operator delete[](void *block, [[maybe_unused]] std::size_t size) noexcept
{
	release(block);
}

void operator delete(void *block, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	release(block);
}

void operator delete[](void *block, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	release(block);
}

namespace {

using weld_test::Bytes;

// Every allocation apply makes is counted, freed or not, so the total bounds the peak. Buffers mapped on their own
// would bypass operator new, so none is; they are the same sizes.
TEST(ApplyMemory, AllocationsStayWithinTheHeader)
{
	for (const auto &[size, codec] :
	     {std::pair{0U, weld::Codec::kZstd}, std::pair{1U, weld::Codec::kZstd},
	      std::pair{5000U, weld::Codec::kZstd}, std::pair{300'000U, weld::Codec::kZstd},
	      std::pair{3'000'000U, weld::Codec::kZstd}, std::pair{300'000U, weld::Codec::kLzma2},
	      std::pair{3'000'000U, weld::Codec::kLzma2}, std::pair{300'000U, weld::Codec::kLz4},
	      std::pair{3'000'000U, weld::Codec::kLz4}}) {
		SCOPED_TRACE(static_cast<int>(codec));
		const Bytes old_data = weld_test::random_bytes(size, static_cast<std::uint32_t>(size), 32);
		const Bytes new_data = weld_test::mutate(old_data, 7, 10);
		const auto patch = weld::diff(old_data, new_data, {.level = 3, .codec = codec});
		ASSERT_TRUE(patch.has_value());
		const auto info = weld::inspect(*patch);
		ASSERT_TRUE(info.has_value());

		for (const std::uint64_t limit : {std::uint64_t{0}, std::uint64_t{64} << 20}) {
			for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
				weld::detail::SpanOld old_file{old_data};
				weld::detail::SpanSource source{*patch};
				std::uint64_t written = 0;
				auto sink = [&](std::span<const std::byte> data) {
					written += data.size();
					return true;
				};
				allocated() = 0;
				counting() = true;
				const auto result = weld::detail::apply_buffered(
					weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
					weld::detail::writer(sink), {.memory_limit = limit}, threads,
					{.map_from = std::numeric_limits<std::size_t>::max()});
				counting() = false;
				ASSERT_TRUE(result.has_value()) << result.error().detail;
				EXPECT_EQ(written, new_data.size());
				EXPECT_LE(allocated().load(), info->memory)
					<< size << (threads.decompress ? " decompressing ahead" : "")
					<< (threads.write_from ? " writing behind" : "");
			}
		}
		EXPECT_LE(info->memory, std::uint64_t{64} << 20) << size;
	}
}

Bytes read_seed(const char *name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_EXE_DIR) / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

// The finder's tables, the map and the overlay are allocated within the figure too, with old read through a window
// or in memory, and so are the finder's threads, which start from an old of a MiB or more.
TEST(ApplyMemory, ExecutableAwareAllocationsStayWithinTheHeader)
{
	const std::vector<weld::detail::Block> map = {{.old_address = 0, .new_address = 0x10},
						      {.old_address = 0x400000, .new_address = 0x400030}};
	std::vector<weld::detail::ApplyThreads> threadings(weld_test::kEveryThreading.begin(),
							   weld_test::kEveryThreading.end());
	threadings.push_back({.decompress = true, .write_from = 0, .finder = 8});
	for (const std::size_t zeros : {std::size_t{0}, std::size_t{2} << 20}) {
		for (const auto &[seed, codec] :
		     {std::pair{"pe/tables", weld::Codec::kZstd}, std::pair{"elf/pie", weld::Codec::kLzma2},
		      std::pair{"elf/exec", weld::Codec::kLz4}, std::pair{"elf/nobits", weld::Codec::kZstd}}) {
			Bytes old_data = read_seed(seed);
			old_data.resize(old_data.size() + zeros);
			const Bytes new_data = weld_test::mutate(old_data, 3, 4);
			const auto patch =
				weld::detail::diff_executable(old_data, new_data, map, {.level = 3, .codec = codec});
			ASSERT_TRUE(patch.has_value()) << seed;
			const auto info = weld::inspect(*patch);
			ASSERT_TRUE(info.has_value() && info->executable_aware) << seed;
			for (const bool in_memory : {false, true}) {
				for (const weld::detail::ApplyThreads &threads : threadings) {
					weld::detail::SpanOld old_file{old_data};
					weld::detail::SpanSource source{*patch};
					auto sink = [](std::span<const std::byte>) {
						return true;
					};
					const weld::detail::BufferSizes sizes{
						.map_from = std::numeric_limits<std::size_t>::max()};
					allocated() = 0;
					counting() = true;
					const auto result =
						in_memory ? weld::detail::apply_in_memory(
								    old_data, weld::detail::patch_reader(source),
								    weld::detail::writer(sink), {}, threads, nullptr,
								    sizes)
							  : weld::detail::apply_buffered(
								    weld::detail::old_reader(old_file),
								    weld::detail::patch_reader(source),
								    weld::detail::writer(sink), {}, threads, sizes);
					counting() = false;
					ASSERT_TRUE(result.has_value())
						<< seed << " " << zeros << " " << result.error().detail;
					EXPECT_LE(allocated().load(), info->memory)
						<< seed << (in_memory ? " in memory" : "");
				}
			}
		}
	}
}

void write_text_file(const std::filesystem::path &path, std::string_view content)
{
	std::filesystem::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

TEST(ApplyMemory, PhysicalAndCgroupLimits)
{
	allocated() = 0;
	counting() = true;
	const std::uint64_t phys = weld::detail::physical_memory_bytes();
	const std::uint64_t def_limit = weld::detail::default_apply_memory_limit();
	counting() = false;
	EXPECT_EQ(allocated().load(), 0U);
	EXPECT_GT(phys, 0U);
	EXPECT_GE(def_limit, std::uint64_t{64} << 20);

	const std::filesystem::path sandbox = std::filesystem::temp_directory_path() / "weld_cgroup_memory_test";
	std::filesystem::remove_all(sandbox);
	const std::filesystem::path root = sandbox / "cgroup";
	const std::string root_str = root.string();

	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, "0::/user.slice\n"), 0U);

	write_text_file(root / "memory.max", "max\n");
	write_text_file(root / "user.slice" / "memory.max", "268435456\n");
	write_text_file(root / "user.slice" / "app.slice" / "memory.max", "max\n");
	allocated() = 0;
	counting() = true;
	const std::uint64_t v2_parent = weld::detail::cgroup_memory_limit(root_str, "0::/user.slice/app.slice\n");
	counting() = false;
	EXPECT_EQ(allocated().load(), 0U);
	EXPECT_EQ(v2_parent, 268'435'456U);

	write_text_file(root / "user.slice" / "app.slice" / "memory.max", "134217728 \r\n");
	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, "0::/user.slice/app.slice\n"), 134'217'728U);

	write_text_file(root / "memory" / "memory.limit_in_bytes", "9223372036854771712\n");
	write_text_file(root / "memory" / "pods" / "p1" / "memory.limit_in_bytes", "67108864\n");
	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, "7:cpu,memory:/pods/p1\r\n0::/user.slice/app.slice\n"),
		  67'108'864U);

	write_text_file(sandbox / "memory.max", "33554432\n");
	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, "0::/../\n"), 0U);
	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, "0::/./user.slice\n"), 0U);

	write_text_file(root / "memory.max", "100663296\n");
	EXPECT_EQ(weld::detail::cgroup_memory_limit(root_str, ""), 100'663'296U);

	std::filesystem::remove_all(sandbox);
}

} // namespace
