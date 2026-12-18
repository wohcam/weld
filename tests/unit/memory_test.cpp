#include "core/memory.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_predict.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"
#include "transform/deflate.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <new>
#include <optional>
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

// Bytes allocated and not yet freed, and the most of them at once since peak was last set.
std::atomic<std::uint64_t> &live() noexcept
{
	static std::atomic<std::uint64_t> bytes{0};
	return bytes;
}

std::atomic<std::uint64_t> &peak() noexcept
{
	static std::atomic<std::uint64_t> bytes{0};
	return bytes;
}

// Each block starts with its size, as far ahead as malloc aligns.
constexpr std::size_t kPrefix = alignof(std::max_align_t);

void *allocate(std::size_t size) noexcept
{
	if (counting()) {
		allocated() += size;
	}
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): a replaced operator new cannot allocate with new.
	auto *block = static_cast<std::byte *>(std::malloc(kPrefix + size));
	if (block == nullptr) {
		return nullptr;
	}
	std::memcpy(block, &size, sizeof size);
	const std::uint64_t now = live() += size;
	std::uint64_t most = peak().load();
	while (now > most && !peak().compare_exchange_weak(most, now)) {
	}
	return block + kPrefix;
}

// Inlined into the replaced operator delete, GCC takes the size prefix for bytes before the block operator new returned,
// and the free for one that does not match it.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void release(void *memory) noexcept
{
	if (memory == nullptr) {
		return;
	}
	auto *block = static_cast<std::byte *>(memory) - kPrefix;
	std::size_t size = 0;
	std::memcpy(&size, block, sizeof size);
	live() -= size;
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): frees what allocate took from malloc.
	std::free(block);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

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

// gzip members of each text, deflated as zlib's level 6 would.
Bytes gzip_members(const std::vector<Bytes> &texts)
{
	const Bytes level6{std::byte{6}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
	Bytes out;
	for (const Bytes &text : texts) {
		const Bytes head{std::byte{0x1F}, std::byte{0x8B}, std::byte{8}, std::byte{0}, std::byte{0},
				 std::byte{0},    std::byte{0},    std::byte{0}, std::byte{0}, std::byte{0xFF}};
		out.insert(out.end(), head.begin(), head.end());
		const std::optional<Bytes> stream = weld::detail::deflate::rebuild(text, level6);
		if (!stream) {
			return {};
		}
		out.insert(out.end(), stream->begin(), stream->end());
		out.insert(out.end(), 8, std::byte{0});
	}
	return out;
}

// A transformed patch holds old's streams inflated, the inner patch's needs while it runs, and new's streams that wait
// to be rebuilt in pieces on threads with the bytes after them; the most held at once stays within the figure.
TEST(ApplyMemory, TransformedAllocationsPeakWithinTheFigure)
{
	std::vector<Bytes> texts;
	for (const std::size_t size : {std::size_t{2'500'000}, std::size_t{100'000}, std::size_t{3000}}) {
		texts.push_back(weld_test::random_bytes(size, static_cast<std::uint32_t>(size), 12));
	}
	std::vector<Bytes> edited = texts;
	for (Bytes &text : edited) {
		text = weld_test::mutate(text, 3, 5);
	}
	const Bytes old_data = gzip_members(texts);
	const Bytes new_data = gzip_members(edited);
	ASSERT_FALSE(old_data.empty() || new_data.empty());
	const auto patch = weld::diff(old_data, new_data, {.level = 3});
	ASSERT_TRUE(patch.has_value());
	const auto info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value());
	ASSERT_EQ(info->compressed_streams, texts.size());
	for (const bool in_memory : {false, true}) {
		for (const weld::detail::ApplyThreads &threads :
		     {weld::detail::ApplyThreads{}, weld::detail::ApplyThreads{.finder = 4}}) {
			weld::detail::SpanOld old_file{old_data};
			weld::detail::SpanSource source{*patch};
			std::uint64_t written = 0;
			auto sink = [&](std::span<const std::byte> data) {
				written += data.size();
				return true;
			};
			const weld::detail::BufferSizes sizes{.map_from = std::numeric_limits<std::size_t>::max()};
			const std::uint64_t before = live().load();
			peak() = before;
			const auto result =
				in_memory
					? weld::detail::apply_in_memory(old_data, weld::detail::patch_reader(source),
									weld::detail::writer(sink), {}, threads,
									nullptr, sizes)
					: weld::detail::apply_buffered(weld::detail::old_reader(old_file),
								       weld::detail::patch_reader(source),
								       weld::detail::writer(sink), {}, threads, sizes);
			ASSERT_TRUE(result.has_value()) << result.error().detail;
			EXPECT_EQ(written, new_data.size());
			EXPECT_LE(peak().load() - before, info->memory)
				<< (in_memory ? "in memory " : "") << threads.finder;
		}
	}
}

// Of a large file with a small stream, a transformed patch holds the stream rather than the files.
TEST(ApplyMemory, ATransformedPatchHoldsTheStreamsRatherThanTheFiles)
{
	const Bytes noise = weld_test::random_bytes(std::size_t{16} << 20, 51);
	const Bytes text = weld_test::random_bytes(200'000, 52, 12);
	Bytes old_data = noise;
	const Bytes old_member = gzip_members({text});
	old_data.insert(old_data.end(), old_member.begin(), old_member.end());
	Bytes new_data = weld_test::mutate(noise, 53, 3);
	const Bytes new_member = gzip_members({weld_test::mutate(text, 54, 5)});
	new_data.insert(new_data.end(), new_member.begin(), new_member.end());
	const auto patch = weld::diff(old_data, new_data, {.level = 3, .window_log = 20});
	ASSERT_TRUE(patch.has_value());
	const auto info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value());
	ASSERT_EQ(info->compressed_streams, 1U);
	EXPECT_LT(info->memory, old_data.size() + new_data.size());
	weld::detail::SpanOld old_file{old_data};
	weld::detail::SpanSource source{*patch};
	Bytes rebuilt;
	auto sink = [&](std::span<const std::byte> data) {
		rebuilt.insert(rebuilt.end(), data.begin(), data.end());
		return true;
	};
	rebuilt.reserve(new_data.size());
	const std::uint64_t before = live().load();
	peak() = before;
	const auto result = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
							 weld::detail::patch_reader(source), weld::detail::writer(sink),
							 {}, {}, {.map_from = std::numeric_limits<std::size_t>::max()});
	ASSERT_TRUE(result.has_value()) << result.error().detail;
	EXPECT_EQ(rebuilt, new_data);
	EXPECT_LE(peak().load() - before, info->memory);
}

void write_text_file(const std::filesystem::path &path, std::string_view content)
{
	std::filesystem::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// apply_file holds a patch it rebuilds side by side whole, so it reads one larger than memory_limit leaves for that
// front to back instead.
TEST(ApplyMemory, ApplyFileKeepsALargePatchWithinTheLimit)
{
	// New shares nothing with old and does not compress, so the patch outgrows what apply needs to read it.
	const Bytes old_data = weld_test::random_bytes(std::size_t{64} << 10, 41);
	const Bytes new_data = weld_test::random_bytes(std::size_t{64} << 20, 42);
	const auto patch = weld::diff(old_data, new_data, {.level = 1});
	ASSERT_TRUE(patch.has_value());
	const auto info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value());
	ASSERT_GE(info->chunks, 2U);
	ASSERT_LT(info->memory, patch->size());
	const std::uint64_t limit = info->memory + ((patch->size() - info->memory) / 2);
	const std::filesystem::path folder = std::filesystem::path(testing::TempDir()) / "weld-memory-apply-file";
	std::filesystem::remove_all(folder);
	const auto text = [](const Bytes &bytes) {
		return std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
	};
	write_text_file(folder / "old.bin", text(old_data));
	write_text_file(folder / "patch.weld", text(*patch));
	const std::uint64_t before = live().load();
	peak() = before;
	const auto applied = weld::apply_file(folder / "old.bin", folder / "patch.weld", folder / "new.bin",
					      {.memory_limit = limit, .threads = 4});
	const std::uint64_t most = peak().load() - before;
	ASSERT_TRUE(applied.has_value()) << applied.error().detail;
	EXPECT_LE(most, limit);
	std::filesystem::remove_all(folder);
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
