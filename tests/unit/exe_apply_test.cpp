#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"
#include "format/format.hpp"
#include "engine/memory_io.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <limits>
#include <memory>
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
constexpr std::array<Block, 2> kMap = {
	{{.old_address = 0, .new_address = 0x10}, {.old_address = 0x400000, .new_address = 0x400030}}};

struct Pair {
	Bytes old_data;
	Bytes new_data;
	Bytes patch;
};

// new is old as kMap predicts it with a few edits, so that the patch's copies read the overlay. Zeros after the
// seed's own bytes make old larger without adding references.
Pair make_pair(std::string_view seed, std::uint64_t chunk_size = 0, std::size_t zeros = 0)
{
	Pair pair{read_seed(seed), {}, {}};
	pair.old_data.resize(pair.old_data.size() + zeros);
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

// content as one zstd frame, without its magic number unless asked. A window_log leaves the content's size out of the
// frame header, which then states that window.
Bytes frame_of(const Bytes &content, bool magicless = true, int window_log = 0)
{
	Bytes frame(ZSTD_compressBound(content.size()) + ZSTD_CStreamOutSize());
	ZSTD_CCtx *context = ZSTD_createCCtx();
	if (magicless) {
		ZSTD_CCtx_setParameter(context, ZSTD_c_format, ZSTD_f_zstd1_magicless);
	}
	ZSTD_inBuffer in{content.data(), content.size(), 0};
	ZSTD_outBuffer out{frame.data(), frame.size(), 0};
	if (window_log != 0) {
		ZSTD_CCtx_setParameter(context, ZSTD_c_windowLog, window_log);
		ZSTD_compressStream2(context, &out, &in, ZSTD_e_continue);
	}
	EXPECT_EQ(ZSTD_compressStream2(context, &out, &in, ZSTD_e_end), 0U);
	ZSTD_freeCCtx(context);
	frame.resize(out.pos);
	return frame;
}

// Where the patch's index ends, which is where its map frame starts.
std::size_t index_end(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const Header header = *weld::detail::decode_header(input);
	std::vector<weld::detail::GroupEntry> groups(static_cast<std::size_t>(header.chunk_count()));
	std::vector<weld::detail::ChunkEntry> chunks(groups.size());
	EXPECT_TRUE(weld::detail::decode_index(input, header, groups, chunks).has_value());
	return static_cast<std::size_t>(input.offset());
}

std::size_t map_frame_size(const Bytes &patch)
{
	return static_cast<std::size_t>(header_of(patch).exe.map_frame.size);
}

// The patch with its map frame replaced by frame, a zstd frame whose first map_size bytes the header then states
// hold blocks blocks.
Bytes with_map_frame(const Bytes &patch, const Bytes &frame, std::uint64_t map_size, std::uint64_t blocks)
{
	const std::size_t map_at = index_end(patch);
	const std::size_t chunks = map_at + map_frame_size(patch);
	Header header = header_of(patch);
	header.exe.map_size = map_size;
	header.exe.map_blocks = blocks;
	header.exe.map_frame = {.codec = weld::Codec::kZstd, .size = frame.size()};
	header.flags |= weld::detail::codec_flag(weld::Codec::kZstd);
	Bytes result = weld::detail::encode_header(header);
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(header_size(patch)),
		      patch.begin() + static_cast<std::ptrdiff_t>(map_at));
	result.insert(result.end(), frame.begin(), frame.end());
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(chunks), patch.end());
	return result;
}

Bytes with_map(const Bytes &patch, const Bytes &map, std::uint64_t blocks)
{
	return with_map_frame(patch, frame_of(map), map.size(), blocks);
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
std::optional<ErrorCode>
apply_everywhere(const Bytes &old_data, const Bytes &patch, const Bytes &new_data,
		 const weld::ApplyOptions &options = {},
		 std::span<const weld::detail::ApplyThreads> threadings = weld_test::kEveryThreading)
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
	for (const weld::detail::ApplyThreads &threads : threadings) {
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
	// Side by side, in memory and under a read guard, where the patch has chunks enough.
	for (const weld::detail::ReadGuard guard : {weld::detail::ReadGuard{nullptr}, &run_read}) {
		for (const unsigned threads : {2U, 5U}) {
			Bytes output;
			const weld::detail::OutputTarget target{
				.context = &output,
				.make = [](void *context, std::uint64_t size) noexcept
					-> std::expected<std::span<std::byte>, weld::Error> {
					auto &bytes = *static_cast<Bytes *>(context);
					try {
						bytes.resize(static_cast<std::size_t>(size));
					} catch (const std::exception &) {
						return std::unexpected(weld::Error{.code = ErrorCode::kOutOfMemory,
										   .offset = 0,
										   .detail = {}});
					}
					return std::span(bytes);
				}};
			const auto applied =
				weld::detail::apply_parallel(old_data, guard, patch, target, options, threads);
			if (applied && !*applied) {
				continue;
			}
			check(applied ? std::expected<void, weld::Error>{} : std::unexpected(applied.error()), output);
		}
	}
	return first;
}

TEST(ExeApply, RoundTripsThroughEveryPath)
{
	for (const std::string_view seed : kSeeds) {
		for (const std::uint64_t chunk : {std::uint64_t{0}, std::uint64_t{512}}) {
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

// The finder runs on threads from an old of a MiB or more.
TEST(ExeApply, TheFinderOnThreadsRebuildsNewOnEveryPath)
{
	constexpr std::array<weld::detail::ApplyThreads, 2> kFinderThreads = {
		{{.finder = 2}, {.decompress = true, .write_from = 0, .finder = 8}}};
	for (const std::string_view seed : kSeeds) {
		const Pair pair = make_pair(seed, 0, std::size_t{2} << 20);
		EXPECT_EQ(apply_everywhere(pair.old_data, pair.patch, pair.new_data, {}, kFinderThreads), std::nullopt)
			<< seed;
	}
}

// The applier stages the map in the memory that then holds the finder's taken-bytes bitmap, so it must clear the
// bitmap: the bytes of a map of many blocks cover all of a seed's.
TEST(ExeApply, AMapOfManyBlocksRoundTrips)
{
	constexpr std::uint64_t kBlocks = 512;
	std::vector<Block> map;
	map.reserve(kBlocks + 1);
	for (std::uint64_t i = 0; i < kBlocks; ++i) {
		map.push_back({.old_address = i * 16, .new_address = (i * 16) + (i % 2 == 0 ? 0x10 : 0x20)});
	}
	map.push_back({.old_address = 0x400000, .new_address = 0x400030});
	for (const std::string_view seed : kSeeds) {
		const Bytes old_data = read_seed(seed);
		const auto image = weld::detail::parse_image(old_data);
		ASSERT_TRUE(image) << seed;
		Bytes new_data = old_data;
		weld::detail::apply_overlay(weld::detail::predict(*image, old_data, map), 0, new_data);
		new_data = weld_test::mutate(new_data, 7, 3);
		const auto patch = weld::detail::diff_executable(old_data, new_data, map, {.level = 3});
		ASSERT_TRUE(patch) << seed;
		EXPECT_GT(header_of(*patch).exe.overlay_fields, 0U) << seed;
		EXPECT_EQ(apply_everywhere(old_data, *patch, new_data), std::nullopt) << seed;
	}
}

TEST(ExeApply, AnEmptyMapRoundTrips)
{
	const Bytes old_data = read_seed("pe/tables");
	const Bytes new_data = weld_test::mutate(old_data, 4, 5);
	const auto patch = weld::detail::diff_executable(old_data, new_data, {}, {.level = 3});
	ASSERT_TRUE(patch);
	// Two words of the seed's base relocation table, which is not in the form the rules rebuild it in.
	EXPECT_EQ(header_of(*patch).exe.overlay_fields, 2U);
	EXPECT_EQ(apply_everywhere(old_data, *patch, new_data), std::nullopt);
}

TEST(ExeApply, UnknownRulesFormatsOrFlagsAreUnsupported)
{
	const Pair pair = make_pair("pe/tables");
	Header header = header_of(pair.patch);
	header.exe.rules = 2;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kUnsupported);
	header = header_of(pair.patch);
	header.flags |= std::uint64_t{1} << 30;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
	// Values no format has yet, which a later reader may know; the map size after them is past what this one reads.
	for (const std::uint64_t format : {std::uint64_t{0}, std::uint64_t{13}, std::uint64_t{1} << 40}) {
		header = header_of(pair.patch);
		header.exe.format = format;
		header.exe.map_blocks = header.exe.map_size + 1;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported)
			<< format;
		EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
			  ErrorCode::kUnsupported)
			<< format;
	}
}

// old read as one executable is old as the one element a patch lists.
Header listed(const Header &original, std::vector<weld::detail::ExeElement> elements)
{
	Header header = original;
	header.flags |= weld::detail::kExeElements;
	header.exe.listed = std::make_shared<const std::vector<weld::detail::ExeElement>>(std::move(elements));
	return header;
}

TEST(ExeApply, AnElementCoveringOldAppliesAsOldReadAsOne)
{
	for (const char *seed : {"pe/tables", "elf/pie"}) {
		const Pair pair = make_pair(seed);
		const Header original = header_of(pair.patch);
		const weld::detail::ExeElement whole{.offset = 0,
						     .length = original.old_size,
						     .format = original.exe.format,
						     .map_size = original.exe.map_size,
						     .map_blocks = original.exe.map_blocks,
						     .overlay_fields = original.exe.overlay_fields,
						     .table_entries = original.exe.table_entries};
		const Bytes patch = with_header(pair.patch, listed(original, {whole}));
		const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(patch);
		ASSERT_TRUE(info.has_value()) << seed;
		EXPECT_EQ(info->executable_elements, 1U) << seed;
		EXPECT_EQ(apply_everywhere(pair.old_data, patch, pair.new_data), std::nullopt) << seed;

		weld::detail::ExeElement bad = whole;
		bad.length = original.old_size + 1;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {bad}))).error().code,
			  ErrorCode::kInvalidPatch)
			<< seed;
		bad = whole;
		bad.length = 0;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {bad}))).error().code,
			  ErrorCode::kInvalidPatch)
			<< seed;
		bad = whole;
		bad.offset = 1;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {bad}))).error().code,
			  ErrorCode::kInvalidPatch)
			<< seed;
		bad = whole;
		bad.overlay_fields = whole.length + 1;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {bad}))).error().code,
			  ErrorCode::kInvalidPatch)
			<< seed;
		bad.format = 13;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {bad}))).error().code,
			  ErrorCode::kUnsupported)
			<< seed;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, listed(original, {}))).error().code,
			  ErrorCode::kInvalidPatch)
			<< seed;
		// An element whose bytes are not the format it states.
		bad = whole;
		bad.offset = 1;
		bad.length = whole.length - 1;
		bad.overlay_fields = 0;
		EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, listed(original, {bad})),
					   pair.new_data),
			  ErrorCode::kOldMismatch)
			<< seed;
		Header plain = original;
		plain.flags = (plain.flags & ~weld::detail::kExecutableAware) | weld::detail::kExeElements;
		EXPECT_EQ(weld::inspect(with_header(pair.patch, plain)).error().code, ErrorCode::kInvalidPatch) << seed;
	}
}

TEST(ExeApply, HeaderValuesOutOfRangeAreInvalid)
{
	const Pair pair = make_pair("elf/pie");
	const Header original = header_of(pair.patch);
	Header header = original;
	header.exe.map_blocks = (header.exe.map_size / 2) + 1;
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kInvalidPatch);
	header = original;
	header.exe.overlay_fields = header.old_size + 1;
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
	// A block that starts where the one before it does, one that starts past 2^64 - 1, and an overlong value.
	EXPECT_EQ(invalid(map_bytes({5, 0, 0, 1}), 2), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map_bytes({kMax, 0, 1, 0}), 2), ErrorCode::kInvalidPatch);
	EXPECT_EQ(invalid(map_bytes({kMax - 9, 0, 10, 0}), 2), ErrorCode::kInvalidPatch);
	Bytes overlong = map_bytes({0});
	overlong.insert(overlong.end(), {std::byte{0x80}, std::byte{0x00}});
	EXPECT_EQ(invalid(overlong, 1), ErrorCode::kInvalidPatch);
	// The body ends inside the map.
	Header header = header_of(pair.patch);
	header.exe.map_size = 1 << 20;
	EXPECT_EQ(apply_everywhere(pair.old_data, with_header(pair.patch, header), pair.new_data),
		  ErrorCode::kInvalidPatch);
}

TEST(ExeApply, TheMapHasAFrameOfItsOwn)
{
	const Pair pair = make_pair("elf/exec");
	const Header header = header_of(pair.patch);
	Bytes map;
	weld::detail::encode_map(kMap, map);
	const auto result = [&](const Bytes &patch) {
		return apply_everywhere(pair.old_data, patch, pair.new_data);
	};
	const auto with_frame = [&](const Bytes &frame) {
		return with_map_frame(pair.patch, frame, map.size(), kMap.size());
	};
	EXPECT_EQ(result(with_frame(frame_of(map))), std::nullopt);
	// The frame holds more than the map, or less.
	Bytes longer = map;
	longer.push_back(std::byte{0});
	EXPECT_EQ(result(with_frame(frame_of(longer))), ErrorCode::kInvalidPatch);
	EXPECT_EQ(result(with_frame(frame_of(Bytes(map.begin(), map.end() - 1)))), ErrorCode::kInvalidPatch);
	// A frame with zstd's magic number, and one with a larger window than the header states.
	EXPECT_EQ(result(with_frame(frame_of(map, false))), ErrorCode::kInvalidPatch);
	EXPECT_EQ(result(with_frame(frame_of(map, true, static_cast<int>(header.window_log) + 1))),
		  ErrorCode::kInvalidPatch);
	// The chunks' frames are missing, or the map's frame is stated to run into them.
	const std::size_t chunks = index_end(pair.patch) + map_frame_size(pair.patch);
	EXPECT_EQ(result(Bytes(pair.patch.begin(), pair.patch.begin() + static_cast<std::ptrdiff_t>(chunks))),
		  ErrorCode::kInvalidPatch);
	Header longer_frame = header;
	++longer_frame.exe.map_frame.size;
	EXPECT_EQ(result(with_header(pair.patch, longer_frame)), ErrorCode::kInvalidPatch);
}

// Any well-formed map is a valid map: it only gives the copies another old to read, which the new hash catches.
TEST(ExeApply, AnotherValidMapFailsTheNewHash)
{
	const Pair pair = make_pair("pe/tables");
	Header header = header_of(pair.patch);
	header.exe.overlay_fields = header.old_size;
	const Bytes roomy = with_header(pair.patch, header);
	const std::array<std::pair<Bytes, std::uint64_t>, 4> maps = {{{map_bytes({0, 2}), 1},
								      {map_bytes({kMax, 77}), 1},
								      {map_bytes({kMax - 9, 0, 9, 1}), 2},
								      {map_bytes({0x1000, 1, 3, 9}), 2}}};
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
	header.flags &= ~weld::detail::kExecutableAware;
	EXPECT_EQ(memory, weld::detail::memory_needed(header) + (header.exe.map_blocks * 16) +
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

// Uneven shifts cost the general patch more than kMap's, enough for the differ to keep an executable-aware patch
// of pe/tables although the map's frame costs about 13 bytes.
constexpr std::array<Block, 3> kUnevenMap = {{{.old_address = 0, .new_address = 0x10},
					      {.old_address = 0x1800, .new_address = 0x1923},
					      {.old_address = 0x400000, .new_address = 0x403456}}};

// old as kUnevenMap predicts it, with a few edits.
Bytes predicted_new(const Bytes &old_data, std::uint32_t seed)
{
	const auto image = weld::detail::parse_image(old_data);
	EXPECT_TRUE(image);
	Bytes new_data = old_data;
	weld::detail::apply_overlay(weld::detail::predict(*image, old_data, kUnevenMap), 0, new_data);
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

TEST(ExeDiff, TheMaxProfileIsNoLarger)
{
	for (const std::string_view seed : kSeeds) {
		const Bytes old_data = read_seed(seed);
		const Bytes new_data = predicted_new(old_data, 7);
		const auto balanced = weld::diff(old_data, new_data, {.level = 3});
		const auto max = weld::diff(old_data, new_data,
					    {.profile = weld::Profile::kMax, .level = 3, .codec = weld::Codec::kZstd});
		ASSERT_TRUE(balanced && max) << seed;
		EXPECT_LE(max->size(), balanced->size()) << seed;
		EXPECT_EQ(weld::apply(old_data, *max), new_data) << seed;
		const auto one = weld::diff(
			old_data, new_data,
			{.profile = weld::Profile::kMax, .level = 3, .codec = weld::Codec::kZstd, .threads = 1});
		ASSERT_TRUE(one) << seed;
		EXPECT_EQ(*one, *max) << seed;
	}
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

// Two 2-byte branches side by side, written over the first 4-byte branch of a real program, whose targets after them
// move while they stay: the map changes both, and diff and apply rebuild new.
TEST(ExeDiff, AdjacentNarrowBranchesThatBothChangeRoundTrip)
{
	using weld::detail::Kind;
	for (const bool riscv : {false, true}) {
		std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" /
					   (riscv ? "riscv64-elf-exec-base.elf" : "arm-elf-exec-base.elf"),
				   std::ios::binary);
		const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
		Bytes old_data(chars.size());
		std::ranges::transform(chars, old_data.begin(), [](char c) { return static_cast<std::byte>(c); });
		const auto image = weld::detail::parse_image(old_data);
		ASSERT_TRUE(image) << riscv;
		const Kind wide = riscv ? Kind::kRvJal : Kind::kThumb24;
		std::optional<std::uint64_t> at;
		std::uint64_t address = 0;
		for (const weld::detail::Reference &r : weld::detail::find_references(*image, old_data)) {
			for (const weld::detail::Section &s : image->sections) {
				if (!at && r.kind == wide && s.code && r.location >= s.offset &&
				    r.location + 0x100 <= s.offset + s.size) {
					at = r.location;
					address = s.address + (r.location - s.offset);
				}
			}
		}
		ASSERT_TRUE(at.has_value()) << riscv;
		const auto first = static_cast<std::size_t>(at.value_or(0));
		const Kind kinds[] = {riscv ? Kind::kRvJump11 : Kind::kThumb11,
				      riscv ? Kind::kRvBranch8 : Kind::kThumb8};
		const std::uint32_t bases[] = {riscv ? 0xA001U : 0xE000U, riscv ? 0xC001U : 0xD000U};
		const auto recode = [&](std::size_t i, std::uint32_t word, std::uint64_t from, std::uint64_t to) {
			return riscv ? weld::detail::riscv::recode(kinds[i], word, from, to)
				     : weld::detail::thumb::recode(kinds[i], word, from, to);
		};
		for (std::size_t i = 0; i < 2; ++i) {
			const std::uint64_t from = address + (2 * i);
			const std::optional<std::uint32_t> word = recode(i, bases[i], from, from + 0x40);
			ASSERT_TRUE(word.has_value()) << riscv;
			old_data[first + (2 * i)] = static_cast<std::byte>(word.value_or(0) & 0xFFU);
			old_data[first + (2 * i) + 1] = static_cast<std::byte>((word.value_or(0) >> 8U) & 0xFFU);
		}
		const std::array<Block, 2> map = {{{.old_address = 0, .new_address = 0},
						   {.old_address = address + 4, .new_address = address + 4 + 0x10}}};
		Bytes new_data = old_data;
		weld::detail::apply_overlay(weld::detail::predict(*image, old_data, map), 0, new_data);
		for (std::size_t i = 0; i < 2; ++i) {
			const std::size_t half = first + (2 * i);
			const auto word = static_cast<std::uint32_t>(weld::detail::load_le(new_data, half, 4));
			const std::uint64_t from = address + (2 * i);
			EXPECT_EQ(riscv ? weld::detail::riscv::target_of(kinds[i], word, from)
					: weld::detail::thumb::target_of(kinds[i], word, from),
				  from + 0x50)
				<< riscv << " " << i;
		}
		const auto patch = weld::detail::diff_executable(old_data, new_data, map, {.level = 3});
		ASSERT_TRUE(patch) << riscv;
		EXPECT_EQ(weld::apply(old_data, *patch), new_data) << riscv;
	}
}

} // namespace
