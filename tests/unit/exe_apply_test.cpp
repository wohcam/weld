#include "exe_image.hpp"
#include "exe_predict.hpp"
#include "format.hpp"
#include "memory_io.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <zstd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using weld::ErrorCode;
using weld::detail::Block;
using weld::detail::Header;
using weld_test::Bytes;

constexpr std::array<std::string_view, 4> kSeeds = {"pe/tables", "elf/pie", "elf/exec", "elf/nobits"};
constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();

Bytes read_seed(std::string_view name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_EXE_DIR) / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

// Addresses up to 0x2000 move by 0x10 and those above by 0x30, which changes every kind of field in the seeds.
constexpr std::array<Block, 2> kMap = {{{.old_address = 0, .new_address = 0x10, .size = 0x2000},
					{.old_address = 0x400000, .new_address = 0x400030, .size = 0x10000}}};

struct Pair {
	Bytes old_data;
	Bytes new_data;
	Bytes patch;
};

// new is old as kMap predicts it with a few edits, so that the patch's copies read the overlay.
Pair make_pair(std::string_view seed, std::uint64_t chunk_size = weld::detail::kChunkSize)
{
	Pair pair{read_seed(seed), {}, {}};
	const auto image = weld::detail::parse_image(pair.old_data);
	EXPECT_TRUE(image) << seed;
	pair.new_data = pair.old_data;
	weld::detail::apply_overlay(weld::detail::predict(*image, pair.old_data, kMap), 0, pair.new_data);
	pair.new_data = weld_test::mutate(pair.new_data, static_cast<std::uint32_t>(seed.size()), 3);
	const auto patch = weld::detail::diff_executable(pair.old_data, pair.new_data, kMap, {.level = 3},
							 {.chunk_size = chunk_size, .check_buffers = std::nullopt});
	EXPECT_TRUE(patch) << seed;
	pair.patch = *patch;
	return pair;
}

std::size_t header_size(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	EXPECT_TRUE(weld::detail::decode_header(input).has_value());
	return static_cast<std::size_t>(input.offset());
}

Header header_of(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	return *weld::detail::decode_header(input);
}

Bytes with_header(const Bytes &patch, const Header &header)
{
	Bytes result = weld::detail::encode_header(header);
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(header_size(patch)), patch.end());
	return result;
}

// The patch with its map replaced by map, which the header then states holds blocks blocks.
Bytes with_map(const Bytes &patch, const Bytes &map, std::uint64_t blocks)
{
	const std::size_t at = header_size(patch);
	const std::span<const std::byte> frame = std::span(patch).subspan(at);
	Bytes content(static_cast<std::size_t>(ZSTD_getFrameContentSize(frame.data(), frame.size())));
	EXPECT_EQ(ZSTD_decompress(content.data(), content.size(), frame.data(), frame.size()), content.size());
	Header header = header_of(patch);
	content.erase(content.begin(), content.begin() + static_cast<std::ptrdiff_t>(header.exe.map_size));
	content.insert(content.begin(), map.begin(), map.end());
	Bytes compressed(ZSTD_compressBound(content.size()));
	ZSTD_CCtx *context = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
	compressed.resize(
		ZSTD_compress2(context, compressed.data(), compressed.size(), content.data(), content.size()));
	ZSTD_freeCCtx(context);
	header.exe.map_size = map.size();
	header.exe.map_blocks = blocks;
	header.window_log = std::max(header.window_log, static_cast<std::uint64_t>(std::bit_width(content.size())));
	Bytes result = weld::detail::encode_header(header);
	result.insert(result.end(), compressed.begin(), compressed.end());
	return result;
}

Bytes map_bytes(std::initializer_list<std::uint64_t> values)
{
	Bytes out;
	for (const std::uint64_t value : values) {
		weld::detail::put_uleb(out, value);
	}
	return out;
}

// Runs a read of a mapped file as the guard of a file that can be read.
bool run_read(std::span<const std::byte> /*mapped*/, void (*read)(void *context), void *context) noexcept
{
	read(context);
	return true;
}

// Applies with old in memory, in memory under a read guard, and through a reader with every threading and buffer
// size, which must agree. Returns the error code, or no value when every path rebuilt new.
std::optional<ErrorCode> apply_everywhere(const Bytes &old_data, const Bytes &patch, const Bytes &new_data,
					  const weld::ApplyOptions &options = {})
{
	std::optional<ErrorCode> first;
	bool seen = false;
	const auto check = [&](const std::expected<void, weld::Error> &result, const Bytes &output) {
		const std::optional<ErrorCode> code = result ? std::nullopt
							     : std::optional<ErrorCode>(result.error().code);
		if (result) {
			EXPECT_EQ(output, new_data);
		}
		if (seen) {
			EXPECT_EQ(code, first);
		}
		first = code;
		seen = true;
	};
	for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
		for (const weld::detail::BufferSizes &sizes :
		     {weld::detail::BufferSizes{}, weld::detail::kSmallBuffers, weld::detail::kSmallGathered,
		      weld::detail::kSmallStreamed}) {
			for (const int path : {0, 1, 2}) {
				Bytes output;
				auto write = [&](std::span<const std::byte> data) {
					output.insert(output.end(), data.begin(), data.end());
					return true;
				};
				weld::detail::SpanOld old_file{old_data};
				weld::detail::SpanSource source{patch};
				const auto result =
					path == 0 ? weld::detail::apply_buffered(weld::detail::old_reader(old_file),
										 weld::detail::patch_reader(source),
										 weld::detail::writer(write), options,
										 threads, sizes)
						  : weld::detail::apply_in_memory(
							    old_data, weld::detail::patch_reader(source),
							    weld::detail::writer(write), options, threads,
							    path == 2 ? run_read : nullptr, sizes);
				check(result, output);
			}
		}
	}
	return first;
}

TEST(ExeApply, RoundTripsThroughEveryPath)
{
	for (const std::string_view seed : kSeeds) {
		for (const std::uint64_t chunk : {weld::detail::kChunkSize, std::uint64_t{512}}) {
			const Pair pair = make_pair(seed, chunk);
			const Header header = header_of(pair.patch);
			EXPECT_TRUE(header.executable_aware()) << seed;
			EXPECT_GT(header.exe.overlay_fields, 0U) << seed;
			EXPECT_EQ(header.exe.map_blocks, kMap.size()) << seed;
			EXPECT_TRUE(weld::inspect(pair.patch)->executable_aware) << seed;
			EXPECT_EQ(apply_everywhere(pair.old_data, pair.patch, pair.new_data), std::nullopt) << seed;
			EXPECT_EQ(weld::apply(pair.old_data, pair.patch), pair.new_data) << seed;
		}
	}
}

TEST(ExeApply, AnEmptyMapRoundTrips)
{
	const Bytes old_data = read_seed("pe/tables");
	const Bytes new_data = weld_test::mutate(old_data, 4, 5);
	const auto patch = weld::detail::diff_executable(old_data, new_data, {}, {.level = 3});
	ASSERT_TRUE(patch);
	EXPECT_EQ(header_of(*patch).exe.overlay_fields, 0U);
	EXPECT_EQ(apply_everywhere(old_data, *patch, new_data), std::nullopt);
}

TEST(ExeApply, UnknownRulesOrFlagsAreUnsupported)
{
	const Pair pair = make_pair("pe/tables");
	Header header = header_of(pair.patch);
	header.exe.rules = 2;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kUnsupported);
	header = header_of(pair.patch);
	header.flags |= 2;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
}

TEST(ExeApply, HeaderValuesOutOfRangeAreInvalid)
{
	const Pair pair = make_pair("elf/pie");
	const Header original = header_of(pair.patch);
	Header header = original;
	header.exe.format = 3;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kInvalidPatch);
	header = original;
	header.exe.map_blocks = (header.exe.map_size / 3) + 1;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kInvalidPatch);
	header = original;
	header.exe.overlay_fields = (header.old_size / 4) + 1;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kInvalidPatch);
	const Bytes encoded = weld::detail::encode_header(original);
	for (std::size_t size = header_size(pair.patch) - 6; size < encoded.size(); ++size) {
		EXPECT_EQ(weld::inspect(Bytes(encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(size)))
				  .error()
				  .code,
			  ErrorCode::kInvalidPatch)
			<< size;
	}
}

TEST(ExeApply, MalformedMapsAreInvalid)
{
	const Pair pair = make_pair("elf/exec");
	const auto invalid = [&](const Bytes &map, std::uint64_t blocks) {
		return apply_everywhere(pair.old_data, with_map(pair.patch, map, blocks), pair.new_data,
					{.verify_old = false});
	};
	Bytes map;
	weld::detail::encode_map(kMap, map);
	EXPECT_EQ(invalid(map, kMap.size()), std::nullopt);
	// A block more than the bytes hold, and bytes left over after the blocks.
	EXPECT_EQ(invalid(map, kMap.size() + 1), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map, kMap.size() - 1), ErrorCode::kInvalidPatch);
	// A block of size 0, one that ends past 2^64, one that starts past it, and an overlong value.
	EXPECT_EQ(invalid(map_bytes({0, 0, 0}), 1), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map_bytes({kMax - 1, 3, 0}), 1), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map_bytes({kMax - 9, 5, 0, 10, 1, 0}), 2), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map_bytes({kMax - 1, 2, 0, 0, 1, 0}), 2), ErrorCode::kInvalidPatch);
	Bytes overlong = map_bytes({0, 1});
	overlong.insert(overlong.end(), {std::byte{0x80}, std::byte{0x00}});
	EXPECT_EQ(invalid(overlong, 1), ErrorCode::kInvalidPatch);
	// The body ends inside the map.
	Header header = header_of(pair.patch);
	header.exe.map_size = 1 << 20;
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kInvalidPatch);
}

// Any well-formed map is a valid map: it only gives the copies another old to read, which the new hash catches.
TEST(ExeApply, AnotherValidMapFailsTheNewHash)
{
	const Pair pair = make_pair("pe/tables");
	Header header = header_of(pair.patch);
	header.exe.overlay_fields = header.old_size / 4;
	const Bytes roomy = with_header(pair.patch, header);
	const std::array<std::pair<Bytes, std::uint64_t>, 3> maps = {{{map_bytes({0, 1, 2}), 1},
								      {map_bytes({kMax - 9, 10, 77}), 1},
								      {map_bytes({0x1000, 5, 1, 3, 1, 9}), 2}}};
	for (const auto &[map, blocks] : maps) {
		EXPECT_EQ(apply_everywhere(pair.old_data, with_map(roomy, map, blocks), pair.new_data),
			  ErrorCode::kNewMismatch);
	}
}

TEST(ExeApply, CountsAboveTheHeadersStop)
{
	const Pair pair = make_pair("pe/tables");
	const Header original = header_of(pair.patch);
	Header header = original;
	--header.exe.overlay_fields;
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kOldMismatch);
	header = original;
	--header.exe.table_entries;
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kOldMismatch);
	header = original;
	header.exe.table_entries = 0;
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kOldMismatch);
}

TEST(ExeApply, AnOldOfAnotherFormatStopsBeforeWriting)
{
	const Pair elf = make_pair("elf/pie");
	Bytes pe = read_seed("pe/tables");
	pe.resize(elf.old_data.size());
	for (const Bytes &other : {pe, weld_test::random_bytes(elf.old_data.size(), 7)}) {
		for (const bool verify : {true, false}) {
			const auto result = weld::apply(other, elf.patch, {.verify_old = verify});
			ASSERT_FALSE(result.has_value());
			EXPECT_EQ(result.error().code, ErrorCode::kOldMismatch);
			EXPECT_EQ(apply_everywhere(other, elf.patch, elf.new_data, {.verify_old = verify}),
				  ErrorCode::kOldMismatch);
		}
	}
}

TEST(ExeApply, TheMemoryFigureHoldsTheFinder)
{
	const Pair pair = make_pair("elf/exec");
	Header header = header_of(pair.patch);
	const std::uint64_t memory = weld::inspect(pair.patch)->memory;
	header.flags = 0;
	EXPECT_EQ(memory, weld::detail::memory_needed(header) + (header.exe.map_blocks * 24) +
				  (header.exe.overlay_fields * 16) + (header.exe.table_entries * 8) +
				  weld::detail::finder_extra(header));
	EXPECT_EQ(apply_everywhere(pair.old_data, pair.patch, pair.new_data, {.memory_limit = memory - 1}),
		  ErrorCode::kLimits);
	EXPECT_EQ(apply_everywhere(pair.old_data, pair.patch, pair.new_data, {.memory_limit = memory}), std::nullopt);
}

TEST(ExeApply, AFailedReadOfOldIsAnIoError)
{
	const Pair pair = make_pair("elf/pie");
	struct FailingOld {
		const Bytes *data;
		std::uint64_t size() const { return data->size(); }
		static bool read(std::uint64_t /*offset*/, std::span<std::byte> /*buffer*/) { return false; }
	} old_file{&pair.old_data};
	weld::detail::SpanSource source{pair.patch};
	const auto result = weld::apply(old_file, source, [](std::span<const std::byte>) { return true; });
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, ErrorCode::kIo);
}

TEST(ExeApply, EveryTruncationAndBitFlipFailsOrRebuilds)
{
	const Pair pair = make_pair("elf/nobits", 512);
	for (std::size_t length = 0; length < pair.patch.size(); ++length) {
		const Bytes truncated(pair.patch.begin(), pair.patch.begin() + static_cast<std::ptrdiff_t>(length));
		EXPECT_FALSE(weld::apply(pair.old_data, truncated).has_value()) << length;
	}
	for (const bool verify : {true, false}) {
		for (std::size_t bit = 0; bit < pair.patch.size() * 8; ++bit) {
			Bytes flipped = pair.patch;
			flipped[bit / 8] ^= static_cast<std::byte>(1U << (bit % 8));
			const auto result = weld::apply(pair.old_data, flipped, {.verify_old = verify});
			if (result) {
				EXPECT_EQ(*result, pair.new_data) << bit;
			}
		}
	}
}

// old as kMap predicts it, with a few edits.
Bytes predicted_new(const Bytes &old_data, std::uint32_t seed)
{
	const auto image = weld::detail::parse_image(old_data);
	EXPECT_TRUE(image);
	Bytes new_data = old_data;
	weld::detail::apply_overlay(weld::detail::predict(*image, old_data, kMap), 0, new_data);
	return weld_test::mutate(new_data, seed, 3);
}

TEST(ExeDiff, KeepsTheSmallerPatch)
{
	bool executable_aware = false;
	for (const std::string_view seed : kSeeds) {
		const Bytes old_data = read_seed(seed);
		const Bytes new_data = predicted_new(old_data, 5);
		const auto patch = weld::diff(old_data, new_data, {.level = 3});
		const auto general = weld::diff(old_data, new_data, {.level = 3, .executable_aware = false});
		ASSERT_TRUE(patch && general) << seed;
		EXPECT_FALSE(weld::inspect(*general)->executable_aware) << seed;
		EXPECT_LE(patch->size(), general->size()) << seed;
		EXPECT_EQ(weld::inspect(*patch)->executable_aware, patch->size() < general->size()) << seed;
		executable_aware = executable_aware || weld::inspect(*patch)->executable_aware;
		EXPECT_EQ(weld::apply(old_data, *patch), new_data) << seed;
	}
	EXPECT_TRUE(executable_aware);
}

TEST(ExeDiff, SamePatchForAnyThreadCount)
{
	for (const std::string_view seed : kSeeds) {
		const Bytes old_data = read_seed(seed);
		const Bytes new_data = predicted_new(old_data, 6);
		const auto one = weld::diff(old_data, new_data, {.level = 3, .threads = 1});
		ASSERT_TRUE(one) << seed;
		for (const int threads : {2, 32}) {
			const auto other = weld::diff(old_data, new_data, {.level = 3, .threads = threads});
			ASSERT_TRUE(other) << seed;
			EXPECT_EQ(*other, *one) << seed << " " << threads;
		}
	}
}

TEST(ExeDiff, OtherFilesGetTheGeneralPatch)
{
	const Bytes data = weld_test::random_bytes(20000, 8);
	const Bytes edited = weld_test::mutate(data, 9, 10);
	const Bytes elf = read_seed("elf/pie");
	const Bytes pe = read_seed("pe/tables");
	for (const auto &[old_data, new_data] : std::array<std::pair<Bytes, Bytes>, 3>{
		     {{data, edited}, {pe, weld_test::mutate(data, 10, 3)}, {elf, predicted_new(pe, 11)}}}) {
		const auto chosen = weld::diff(old_data, new_data, {.level = 3});
		const auto general = weld::diff(old_data, new_data, {.level = 3, .executable_aware = false});
		ASSERT_TRUE(chosen && general);
		EXPECT_EQ(*chosen, *general);
	}
}

// Under a thousandth of new, the general patch is kept without an executable-aware attempt.
TEST(ExeDiff, ASmallGeneralPatchIsKept)
{
	Bytes old_data = read_seed("pe/tables");
	old_data.resize(std::size_t{1} << 20);
	const auto image = weld::detail::parse_image(old_data);
	ASSERT_TRUE(image);
	Bytes new_data = old_data;
	weld::detail::apply_overlay(weld::detail::predict(*image, old_data, kMap), 0, new_data);
	new_data.back() ^= std::byte{1};
	const auto general = weld::diff(old_data, new_data, {.level = 3, .executable_aware = false});
	ASSERT_TRUE(general);
	ASSERT_LT(general->size() * 1000, new_data.size());
	const auto aware = weld::detail::diff_executable(old_data, new_data, kMap, {.level = 3});
	ASSERT_TRUE(aware);
	EXPECT_LT(aware->size(), general->size());
	const auto chosen = weld::diff(old_data, new_data, {.level = 3});
	ASSERT_TRUE(chosen);
	EXPECT_EQ(*chosen, *general);
}

} // namespace
