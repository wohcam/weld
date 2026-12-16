#include <lz4frame.h>
#include <zstd.h>

#include "format/encoder.hpp"
#include "format/format.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "match/matcher.hpp"
#include "engine/memory_io.hpp"
#include "core/parallel.hpp"
#include "match/suffix_array.hpp"
#include "test_data.hpp"
#include "test_threads.hpp"

#include <weld/weld.hpp>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

namespace {

using weld::ErrorCode;
using weld_test::Bytes;
using weld_test::random_bytes;

struct Pair {
	Bytes old_data;
	Bytes new_data;
	Bytes patch;
};

Pair make_pair(std::size_t size, std::uint32_t seed, int edits = 6)
{
	Pair pair{random_bytes(size, seed, 64), {}, {}};
	pair.new_data = weld_test::mutate(pair.old_data, seed + 1, edits);
	pair.patch = *weld::diff(pair.old_data, pair.new_data, {.level = 3});
	return pair;
}

// A patch of many chunks, which weld::diff only writes for files larger than its chunk size.
Bytes small_chunk_patch(const Bytes &old_data, const Bytes &new_data)
{
	std::vector<std::uint32_t> sa(old_data.size());
	weld::detail::build_suffix_array<std::uint32_t>(old_data, sa);
	weld::detail::Workers one(1);
	const std::vector<std::uint32_t> ranges = weld::detail::prefix_ranges<std::uint32_t>(old_data, sa, one);
	const std::vector<weld::detail::Copy> copies =
		weld::detail::match<std::uint32_t>(old_data, sa, ranges, new_data);
	return *weld::detail::encode(old_data, new_data, copies, {.level = 3, .chunk_size = std::uint64_t{1} << 16});
}

std::size_t header_size(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	EXPECT_TRUE(weld::detail::decode_header(input).has_value());
	return static_cast<std::size_t>(input.offset());
}

weld::detail::Header header_of(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	return *weld::detail::decode_header(input);
}

Bytes with_header(const Bytes &patch, const weld::detail::Header &header)
{
	Bytes result = weld::detail::encode_header(header);
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(header_size(patch)), patch.end());
	return result;
}

// A patch's index and where its frames start.
struct Index {
	std::vector<weld::detail::GroupEntry> groups;
	std::vector<weld::detail::ChunkEntry> chunks;
	std::size_t end = 0;
};

Index index_of(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const weld::detail::Header header = *weld::detail::decode_header(input);
	const auto count = static_cast<std::size_t>(header.chunk_count());
	Index index{.groups = std::vector<weld::detail::GroupEntry>(count),
		    .chunks = std::vector<weld::detail::ChunkEntry>(count),
		    .end = 0};
	const auto groups = weld::detail::decode_index(input, header, index.groups, index.chunks);
	EXPECT_TRUE(groups.has_value());
	index.groups.resize(groups ? *groups : 0);
	index.end = static_cast<std::size_t>(input.offset());
	return index;
}

// The patch with its index bytes replaced.
Bytes with_index_bytes(const Bytes &patch, const Bytes &index)
{
	Bytes result(patch.begin(), patch.begin() + static_cast<std::ptrdiff_t>(header_size(patch)));
	result.insert(result.end(), index.begin(), index.end());
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(index_of(patch).end), patch.end());
	return result;
}

Bytes with_index(const Bytes &patch, const Index &index)
{
	Bytes bytes;
	weld::detail::encode_index(index.groups, index.chunks, header_of(patch).chunk_hashes(), bytes);
	return with_index_bytes(patch, bytes);
}

// Applies with old in memory and through a reader, which must agree.
std::optional<ErrorCode> apply_error(const Bytes &old_data, const Bytes &patch, const weld::ApplyOptions &options = {})
{
	const auto result = weld::apply(old_data, patch, options);
	weld::detail::SpanOld old_file{old_data};
	weld::detail::SpanSource source{patch};
	Bytes streamed;
	const auto read = weld::apply(
		old_file, source,
		[&](std::span<const std::byte> data) {
			streamed.insert(streamed.end(), data.begin(), data.end());
			return true;
		},
		options);
	EXPECT_EQ(result.has_value(), read.has_value());
	if (result && read) {
		EXPECT_EQ(*result, streamed);
	}
	if (result) {
		return std::nullopt;
	}
	if (!read) {
		EXPECT_EQ(result.error().code, read.error().code);
	}
	return result.error().code;
}

TEST(ApplyErrors, InvalidPatch)
{
	const Pair pair = make_pair(5000, 1);
	Bytes bad_magic = pair.patch;
	bad_magic[0] = std::byte{'X'};
	EXPECT_EQ(apply_error(pair.old_data, bad_magic), ErrorCode::kInvalidPatch);
	EXPECT_EQ(weld::inspect(bad_magic).error().code, ErrorCode::kInvalidPatch);

	Bytes trailing = pair.patch;
	trailing.push_back(std::byte{0});
	EXPECT_EQ(apply_error(pair.old_data, trailing), ErrorCode::kInvalidPatch);

	EXPECT_EQ(apply_error(pair.old_data, Bytes(pair.patch.begin(), pair.patch.end() - 1)),
		  ErrorCode::kInvalidPatch);
	EXPECT_EQ(weld::inspect(Bytes(pair.patch.begin(), pair.patch.begin() + 10)).error().code,
		  ErrorCode::kInvalidPatch);

	weld::detail::Header header = header_of(pair.patch);
	header.window_log = 40;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kInvalidPatch);
	header = header_of(pair.patch);
	header.chunk_size = header.new_size + 1;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kInvalidPatch);
	// More chunks than the index was written for read frame bytes as entries.
	header = header_of(pair.patch);
	header.chunk_size = 1;
	EXPECT_THAT(apply_error(pair.old_data, with_header(pair.patch, header)),
		    testing::AnyOf(testing::Optional(ErrorCode::kInvalidPatch),
				   testing::Optional(ErrorCode::kUnsupported)));
	header = header_of(pair.patch);
	header.control_size = 0;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kInvalidPatch);

	const Bytes unrelated = random_bytes(5000, 2, 4);
	const Bytes literal_patch = *weld::diff(pair.old_data, unrelated);
	ASSERT_EQ(index_of(literal_patch).groups[0].frames[weld::detail::kLiterals].codec, weld::Codec::kZstd);
	header = header_of(literal_patch);
	header.window_log = weld::detail::kMinWindowLog;
	EXPECT_EQ(apply_error(pair.old_data, with_header(literal_patch, header)), ErrorCode::kInvalidPatch);
}

TEST(ApplyErrors, Unsupported)
{
	const Pair pair = make_pair(3000, 2);
	weld::detail::Header header = header_of(pair.patch);
	header.version = 2;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kUnsupported);
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
	header = header_of(pair.patch);
	header.flags |= std::uint64_t{1} << 30;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kUnsupported);
	EXPECT_EQ(weld::inspect(with_header(pair.patch, header)).error().code, ErrorCode::kUnsupported);
	Index index = index_of(pair.patch);
	// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): wire codec 5, which no reader knows.
	index.groups[0].frames[0].codec = static_cast<weld::Codec>(5);
	EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, index)), ErrorCode::kUnsupported);
}

constexpr std::array kCodecs{weld::Codec::kRaw, weld::Codec::kZstd, weld::Codec::kLzma2, weld::Codec::kLz4};

// A patch of several groups of chunks in the codec, with new text that every codec shrinks and a stretch of noise
// that none does.
Pair codec_pair(weld::Codec codec, std::uint32_t seed, std::size_t noise_size = 3000,
		std::uint64_t group_content = 6000)
{
	Pair pair{random_bytes(40'000, seed, 64), {}, {}};
	pair.new_data = weld_test::mutate(pair.old_data, seed + 1, 8);
	const Bytes line = random_bytes(400, seed + 2, 8);
	Bytes text;
	for (int i = 0; i < 10; ++i) {
		text.insert(text.end(), line.begin(), line.end());
	}
	const Bytes noise = random_bytes(noise_size, seed + 3);
	pair.new_data.insert(pair.new_data.begin() + 30'000, text.begin(), text.end());
	pair.new_data.insert(pair.new_data.begin() + 1000, noise.begin(), noise.end());
	pair.patch = *weld::detail::diff(
		pair.old_data, pair.new_data, {.level = 3, .codec = codec},
		{.chunk_size = 8192, .check_buffers = std::nullopt, .group_content = group_content});
	return pair;
}

// Where frame f, counted from the first, starts in a patch that is not executable-aware.
std::size_t frame_at(const Bytes &patch, std::size_t f)
{
	const Index index = index_of(patch);
	std::size_t at = index.end;
	for (std::size_t i = 0; i < f; ++i) {
		at += static_cast<std::size_t>(
			index.groups[i / weld::detail::kSections].frames[i % weld::detail::kSections].size);
	}
	return at;
}

// The patch with frame f replaced by a frame of the codec, which the header then states, with a window of
// 2^window_log bytes when that is given.
Bytes with_frame(const Bytes &patch, std::size_t f, weld::Codec codec, const Bytes &frame, std::uint64_t window_log = 0)
{
	Index index = index_of(patch);
	const std::size_t at = frame_at(patch, f);
	weld::detail::Frame &target = index.groups[f / weld::detail::kSections].frames[f % weld::detail::kSections];
	const auto size = static_cast<std::size_t>(target.size);
	target = {.codec = codec, .size = frame.size()};
	weld::detail::Header header = header_of(patch);
	header.flags |= weld::detail::codec_flag(codec);
	header.window_log = window_log != 0 ? window_log : header.window_log;
	Bytes result = weld::detail::encode_header(header);
	weld::detail::encode_index(index.groups, index.chunks, header.chunk_hashes(), result);
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(index.end),
		      patch.begin() + static_cast<std::ptrdiff_t>(at));
	result.insert(result.end(), frame.begin(), frame.end());
	result.insert(result.end(), patch.begin() + static_cast<std::ptrdiff_t>(at + size), patch.end());
	return result;
}

TEST(ApplyCodecs, RoundTrips)
{
	for (const weld::Codec codec : kCodecs) {
		SCOPED_TRACE(static_cast<int>(codec));
		for (const std::uint32_t seed : {1U, 7U}) {
			const Pair pair = codec_pair(codec, seed);
			const Index index = index_of(pair.patch);
			ASSERT_GT(index.groups.size(), 1U);
			bool coded = false;
			bool stored = false;
			for (const weld::detail::GroupEntry &group : index.groups) {
				for (const weld::detail::Frame &frame : group.frames) {
					EXPECT_TRUE(frame.codec == weld::Codec::kRaw || frame.codec == codec);
					coded = coded || (frame.codec == codec && codec != weld::Codec::kRaw);
					stored = stored || (frame.codec == weld::Codec::kRaw && frame.size > 1000);
				}
			}
			EXPECT_EQ(coded, codec != weld::Codec::kRaw);
			EXPECT_TRUE(stored);
			EXPECT_EQ(header_of(pair.patch).flags & weld::detail::kCodecFlags,
				  weld::detail::codec_flag(codec));
			const auto applied = weld::apply(pair.old_data, pair.patch);
			ASSERT_TRUE(applied.has_value()) << applied.error().detail;
			EXPECT_EQ(*applied, pair.new_data);
			EXPECT_EQ(apply_error(pair.old_data, pair.patch), std::nullopt);
			EXPECT_EQ(apply_error(pair.old_data, pair.patch, {.threads = 1}), std::nullopt);
		}
	}
}

TEST(ApplyCodecs, FlagsStateTheCodecs)
{
	for (const weld::Codec codec : {weld::Codec::kZstd, weld::Codec::kLzma2, weld::Codec::kLz4}) {
		SCOPED_TRACE(static_cast<int>(codec));
		const Pair pair = codec_pair(codec, 3);
		weld::detail::Header header = header_of(pair.patch);
		header.flags &= ~weld::detail::codec_flag(codec);
		EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kInvalidPatch);
		// A decoder for a codec that no frame uses costs memory but changes nothing else.
		header = header_of(pair.patch);
		header.flags |= weld::detail::kCodecFlags;
		const Bytes every_decoder = with_header(pair.patch, header);
		EXPECT_EQ(apply_error(pair.old_data, every_decoder), std::nullopt);
		EXPECT_GT(weld::inspect(every_decoder)->memory, weld::inspect(pair.patch)->memory);
	}
}

TEST(ApplyCodecs, DamagedFramesFail)
{
	for (const weld::Codec codec : {weld::Codec::kZstd, weld::Codec::kLzma2, weld::Codec::kLz4}) {
		SCOPED_TRACE(static_cast<int>(codec));
		const Pair pair = codec_pair(codec, 4);
		const std::size_t frames = index_of(pair.patch).end;
		const std::size_t step = std::max<std::size_t>(1, (pair.patch.size() - frames) / 150);
		for (std::size_t at = frames; at < pair.patch.size(); at += step) {
			for (const std::byte flip : {std::byte{0x01}, std::byte{0x80}}) {
				Bytes damaged = pair.patch;
				damaged[at] ^= flip;
				const std::optional<ErrorCode> error =
					apply_error(pair.old_data, damaged, {.threads = 2});
				EXPECT_THAT(error, testing::AnyOf(std::optional<ErrorCode>(),
								  testing::Optional(ErrorCode::kInvalidPatch),
								  testing::Optional(ErrorCode::kNewMismatch)))
					<< at;
				// What apply finds wrong with the patch itself, verify finds without old.
				EXPECT_EQ(!weld::verify(damaged).has_value(), error == ErrorCode::kInvalidPatch) << at;
			}
			EXPECT_EQ(apply_error(pair.old_data,
					      Bytes(pair.patch.begin(),
						    pair.patch.begin() + static_cast<std::ptrdiff_t>(at)),
					      {.threads = 2}),
				  ErrorCode::kInvalidPatch)
				<< at;
		}
	}
}

TEST(Verify, ChecksThePatchWithoutOld)
{
	for (const weld::Codec codec : kCodecs) {
		SCOPED_TRACE(static_cast<int>(codec));
		const Pair pair = codec_pair(codec, 6);
		const auto verified = weld::verify(pair.patch);
		ASSERT_TRUE(verified.has_value()) << verified.error().detail;
		EXPECT_EQ(verified->new_size, pair.new_data.size());
		EXPECT_EQ(verified->memory, weld::inspect(pair.patch)->memory);
		weld::detail::SpanSource source{pair.patch};
		EXPECT_TRUE(weld::verify(source).has_value());
		EXPECT_EQ(weld::verify(pair.patch, {.memory_limit = verified->memory - 1}).error().code,
			  ErrorCode::kLimits);
		std::stop_source stop;
		stop.request_stop();
		EXPECT_EQ(weld::verify(pair.patch, {.stop = stop.get_token()}).error().code, ErrorCode::kCancelled);
		Bytes trailing = pair.patch;
		trailing.push_back(std::byte{0});
		EXPECT_EQ(weld::verify(trailing).error().code, ErrorCode::kInvalidPatch);
		for (std::size_t cut = 1; cut < pair.patch.size(); cut += 97) {
			EXPECT_EQ(weld::verify(Bytes(pair.patch.begin(),
						     pair.patch.begin() + static_cast<std::ptrdiff_t>(cut)))
					  .error()
					  .code,
				  ErrorCode::kInvalidPatch)
				<< cut;
		}
	}
	// A zero byte more at the end of the first group's control stream, which its last chunk then holds.
	const Pair pair = codec_pair(weld::Codec::kRaw, 6);
	Index index = index_of(pair.patch);
	const std::size_t frames = index.end;
	const std::size_t control_end = frame_at(pair.patch, 1);
	index.chunks[index.groups[0].chunks - 1].sizes[weld::detail::kControl] += 1;
	index.groups[0].frames[weld::detail::kControl].size += 1;
	weld::detail::Header header = header_of(pair.patch);
	header.group_size += 1;
	Bytes longer = weld::detail::encode_header(header);
	weld::detail::encode_index(index.groups, index.chunks, header.chunk_hashes(), longer);
	longer.insert(longer.end(), pair.patch.begin() + static_cast<std::ptrdiff_t>(frames),
		      pair.patch.begin() + static_cast<std::ptrdiff_t>(control_end));
	longer.push_back(std::byte{0});
	longer.insert(longer.end(), pair.patch.begin() + static_cast<std::ptrdiff_t>(control_end), pair.patch.end());
	EXPECT_EQ(weld::verify(longer).error().code, ErrorCode::kInvalidPatch);
	EXPECT_EQ(apply_error(pair.old_data, longer), ErrorCode::kInvalidPatch);
}

// The applier takes standard LZ4 frames, but only of 64 KiB blocks, which bound what its decoder holds. The frame
// holds more than 64 KiB, so that LZ4 keeps the larger block size asked for.
TEST(ApplyCodecs, Lz4FramesOf64KiBBlocks)
{
	const Pair pair = codec_pair(weld::Codec::kRaw, 5, 100'000, weld::detail::kGroupContent);
	const std::size_t f = weld::detail::kLiterals;
	const std::size_t at = frame_at(pair.patch, f);
	const std::span<const std::byte> content(
		pair.patch.data() + at, static_cast<std::size_t>(index_of(pair.patch).groups[0].frames[f].size));
	for (const LZ4F_blockSizeID_t block : {LZ4F_max64KB, LZ4F_max256KB}) {
		LZ4F_preferences_t preferences{};
		preferences.frameInfo.blockSizeID = block;
		preferences.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
		Bytes frame(LZ4F_compressFrameBound(content.size(), &preferences));
		frame.resize(
			LZ4F_compressFrame(frame.data(), frame.size(), content.data(), content.size(), &preferences));
		const Bytes patch = with_frame(pair.patch, f, weld::Codec::kLz4, frame);
		EXPECT_EQ(apply_error(pair.old_data, patch),
			  block == LZ4F_max64KB ? std::nullopt : std::optional(ErrorCode::kInvalidPatch));
	}
}

// What a compressed frame may hold where the documents FORMAT.md cites leave it open is what the libraries weld links
// accept: a zstd frame with a dictionary ID other than 0, a wrong checksum or a wrong content size is refused; an LZ4 frame's
// dictionary ID is ignored, while a wrong checksum or content size, or a skippable frame, is refused; an LZMA2 stream
// whose first chunk does not reset the dictionary is refused.
TEST(ApplyCodecs, FramesHoldWhatTheLinkedLibrariesRead)
{
	const Pair pair = codec_pair(weld::Codec::kRaw, 6);
	const std::size_t f = weld::detail::kLiterals;
	const std::size_t at = frame_at(pair.patch, f);
	const Bytes content(pair.patch.begin() + static_cast<std::ptrdiff_t>(at),
			    pair.patch.begin() + static_cast<std::ptrdiff_t>(at) +
				    static_cast<std::ptrdiff_t>(index_of(pair.patch).groups[0].frames[f].size));
	ASSERT_GT(content.size(), 100U);
	const auto error = [&](weld::Codec codec, const Bytes &frame) {
		return apply_error(pair.old_data, with_frame(pair.patch, f, codec, frame, 20));
	};

	ZSTD_CCtx *context = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
	ZSTD_CCtx_setParameter(context, ZSTD_c_contentSizeFlag, 1);
	Bytes zstd(ZSTD_compressBound(content.size()));
	zstd.resize(ZSTD_compress2(context, zstd.data(), zstd.size(), content.data(), content.size()));
	ZSTD_freeCCtx(context);
	ASSERT_FALSE(ZSTD_isError(zstd.size()));
	zstd.erase(zstd.begin(), zstd.begin() + 4);
	EXPECT_EQ(error(weld::Codec::kZstd, zstd), std::nullopt);
	const auto descriptor = std::to_integer<unsigned>(zstd[0]);
	ASSERT_EQ(descriptor & 3U, 0U);
	const std::size_t after_window = (descriptor & 0x20U) != 0 ? 1 : 2;
	Bytes with_dictionary = zstd;
	with_dictionary[0] |= std::byte{1};
	with_dictionary.insert(with_dictionary.begin() + static_cast<std::ptrdiff_t>(after_window), std::byte{7});
	EXPECT_EQ(error(weld::Codec::kZstd, with_dictionary), ErrorCode::kInvalidPatch);
	with_dictionary[after_window] = std::byte{0};
	EXPECT_EQ(error(weld::Codec::kZstd, with_dictionary), std::nullopt);
	Bytes wrong_checksum = zstd;
	wrong_checksum.back() ^= std::byte{1};
	EXPECT_EQ(error(weld::Codec::kZstd, wrong_checksum), ErrorCode::kInvalidPatch);
	Bytes wrong_size = zstd;
	ASSERT_NE(descriptor >> 6U, 0U);
	wrong_size[after_window] = static_cast<std::byte>(std::to_integer<unsigned>(wrong_size[after_window]) ^ 1U);
	EXPECT_EQ(error(weld::Codec::kZstd, wrong_size), ErrorCode::kInvalidPatch);

	const auto lz4 = [&](unsigned dictionary, bool checksum, std::uint64_t stated) {
		LZ4F_preferences_t preferences{};
		preferences.frameInfo.blockSizeID = LZ4F_max64KB;
		preferences.frameInfo.dictID = dictionary;
		preferences.frameInfo.contentSize = stated;
		preferences.frameInfo.contentChecksumFlag = checksum ? LZ4F_contentChecksumEnabled
								     : LZ4F_noContentChecksum;
		LZ4F_cctx *cctx = nullptr;
		LZ4F_createCompressionContext(&cctx, LZ4F_VERSION);
		Bytes frame(LZ4F_compressFrameBound(content.size(), &preferences) + 64);
		std::size_t used = LZ4F_compressBegin(cctx, frame.data(), frame.size(), &preferences);
		used += LZ4F_compressUpdate(cctx, frame.data() + used, frame.size() - used, content.data(),
					    content.size(), nullptr);
		const std::size_t end = LZ4F_compressEnd(cctx, frame.data() + used, frame.size() - used, nullptr);
		LZ4F_freeCompressionContext(cctx);
		if (LZ4F_isError(end) != 0) {
			// LZ4 will not end a frame whose stated size is wrong; its end mark ends it here.
			frame.resize(used);
			frame.insert(frame.end(), 4, std::byte{0});
		} else {
			frame.resize(used + end);
		}
		return frame;
	};
	EXPECT_EQ(error(weld::Codec::kLz4, lz4(0, true, 0)), std::nullopt);
	EXPECT_EQ(error(weld::Codec::kLz4, lz4(7, true, 0)), std::nullopt);
	Bytes lz4_checksum = lz4(0, true, 0);
	lz4_checksum.back() ^= std::byte{1};
	EXPECT_EQ(error(weld::Codec::kLz4, lz4_checksum), ErrorCode::kInvalidPatch);
	EXPECT_EQ(error(weld::Codec::kLz4, lz4(0, false, content.size())), std::nullopt);
	EXPECT_EQ(error(weld::Codec::kLz4, lz4(0, false, content.size() + 1)), ErrorCode::kInvalidPatch);
	Bytes skippable{std::byte{0x50}, std::byte{0x2A}, std::byte{0x4D}, std::byte{0x18},
			std::byte{0},    std::byte{0},    std::byte{0},    std::byte{0}};
	const Bytes plain = lz4(0, true, 0);
	skippable.insert(skippable.end(), plain.begin(), plain.end());
	EXPECT_EQ(error(weld::Codec::kLz4, skippable), ErrorCode::kInvalidPatch);

	const Pair lzma2 = codec_pair(weld::Codec::kLzma2, 6);
	const std::size_t lzma2_at = frame_at(lzma2.patch, f);
	ASSERT_EQ(index_of(lzma2.patch).groups[0].frames[f].codec, weld::Codec::kLzma2);
	const auto control = std::to_integer<unsigned>(lzma2.patch[lzma2_at]);
	ASSERT_TRUE(control == 1 || control >= 0xE0) << control;
	Bytes no_reset = lzma2.patch;
	no_reset[lzma2_at] = control == 1 ? std::byte{2} : static_cast<std::byte>(control - 0x20);
	EXPECT_EQ(apply_error(lzma2.old_data, no_reset), ErrorCode::kInvalidPatch);
}

// A patch of a few small chunks, in groups of about group_content bytes of sections.
Pair small_chunks_pair(std::size_t size, std::uint32_t seed, std::uint64_t chunk_size,
		       std::uint64_t group_content = weld::detail::kGroupContent)
{
	Pair pair{random_bytes(size, seed, 64), {}, {}};
	pair.new_data = weld_test::mutate(pair.old_data, seed + 1, 3);
	pair.patch = *weld::detail::diff(
		pair.old_data, pair.new_data, {.level = 3},
		{.chunk_size = chunk_size, .check_buffers = std::nullopt, .group_content = group_content});
	return pair;
}

// A patch of a few chunks that is too large to be compact, so its index states the chunks' hashes.
Pair hashed_chunks_pair(std::uint64_t group_content)
{
	Pair pair{random_bytes(6000, 21, 64), {}, {}};
	pair.new_data = weld_test::mutate(pair.old_data, 22, 3);
	const Bytes noise = random_bytes(5000, 23);
	pair.new_data.insert(pair.new_data.begin() + 2000, noise.begin(), noise.end());
	pair.patch = *weld::detail::diff(
		pair.old_data, pair.new_data, {.level = 3},
		{.chunk_size = 2500, .check_buffers = std::nullopt, .group_content = group_content});
	return pair;
}

TEST(ApplyErrors, IndexAndFrames)
{
	for (const std::uint64_t group_content : {std::uint64_t{1}, weld::detail::kGroupContent}) {
		SCOPED_TRACE(group_content);
		const Pair pair = hashed_chunks_pair(group_content);
		const Index index = index_of(pair.patch);
		ASSERT_TRUE(header_of(pair.patch).chunk_hashes());
		ASSERT_GT(index.chunks.size(), 2U);
		ASSERT_EQ(index.groups.size(), group_content == 1 ? index.chunks.size() : 1U);
		ASSERT_EQ(apply_error(pair.old_data, pair.patch), std::nullopt);
		// A changed old file fails a chunk's hash first, and is reported as the old file that does not match.
		for (const std::size_t at : {std::size_t{100}, pair.old_data.size() - 1}) {
			Bytes changed_old = pair.old_data;
			changed_old[at] ^= std::byte{1};
			EXPECT_EQ(apply_error(changed_old, pair.patch), ErrorCode::kOldMismatch) << at;
		}
		// A chunk's hash that does not match what it produces.
		for (std::size_t c = 0; c < index.chunks.size(); ++c) {
			Index changed = index;
			changed.chunks[c].hash[c] ^= std::byte{0x10};
			EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, changed)), ErrorCode::kNewMismatch)
				<< c;
			EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, changed), {.verify_old = false}),
				  ErrorCode::kNewMismatch)
				<< c;
		}
		// A frame stated one byte longer or shorter than it is, and a chunk's content one byte larger or smaller.
		for (const bool longer : {true, false}) {
			Index changed = index;
			weld::detail::Frame &frame = changed.groups[0].frames[weld::detail::kControl];
			frame.size = frame.size + (longer ? 1 : 0) - (longer ? 0 : 1);
			EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, changed)), ErrorCode::kInvalidPatch)
				<< longer;
			changed = index;
			std::uint64_t &size = changed.chunks[1].sizes[weld::detail::kControl];
			size = size + (longer ? 1 : 0) - (longer ? 0 : 1);
			EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, changed)), ErrorCode::kInvalidPatch)
				<< longer;
		}
		// Two chunks' entries swapped, and frames that hold more or fewer chunks than there are.
		{
			Index changed = index;
			std::swap(changed.chunks[1], changed.chunks[2]);
			EXPECT_THAT(apply_error(pair.old_data, with_index(pair.patch, changed)),
				    testing::AnyOf(testing::Optional(ErrorCode::kInvalidPatch),
						   testing::Optional(ErrorCode::kNewMismatch)));
			for (const bool more : {true, false}) {
				changed = index;
				changed.groups.back().chunks =
					index.groups.back().chunks + (more ? 1 : 0) - (more ? 0 : 1);
				EXPECT_EQ(apply_error(pair.old_data, with_index(pair.patch, changed)),
					  ErrorCode::kInvalidPatch)
					<< more;
			}
		}
		// An empty zstd frame, a size that overflows 64 bits, and one in more bytes than it needs.
		const auto with_first_size = [&](const Bytes &size, weld::Codec codec) {
			Bytes out;
			weld::detail::put_uleb(out, index.groups.size());
			for (std::size_t g = 0; g < index.groups.size(); ++g) {
				weld::detail::put_uleb(out, index.groups[g].chunks);
				for (std::size_t s = 0; s < weld::detail::kSections; ++s) {
					const weld::detail::Frame &frame = index.groups[g].frames[s];
					const bool first = g == 0 && s == 0;
					weld::detail::put_uleb(out,
							       weld::detail::wire_codec(first ? codec : frame.codec));
					if (first) {
						out.insert(out.end(), size.begin(), size.end());
					} else {
						weld::detail::put_uleb(out, frame.size);
					}
				}
			}
			for (const weld::detail::ChunkEntry &chunk : index.chunks) {
				for (const std::uint64_t part : chunk.sizes) {
					weld::detail::put_uleb(out, part);
				}
				out.insert(out.end(), chunk.hash.begin(), chunk.hash.end());
			}
			EXPECT_TRUE(header_of(pair.patch).chunk_hashes());
			return with_index_bytes(pair.patch, out);
		};
		const weld::Codec codec = index.groups[0].frames[0].codec;
		EXPECT_EQ(apply_error(pair.old_data, with_first_size(Bytes{std::byte{0}}, weld::Codec::kZstd)),
			  ErrorCode::kInvalidPatch);
		Bytes overflow(9, std::byte{0xFF});
		overflow.push_back(std::byte{0x02});
		EXPECT_EQ(apply_error(pair.old_data, with_first_size(overflow, codec)), ErrorCode::kInvalidPatch);
		const std::uint64_t size = index.groups[0].frames[0].size;
		ASSERT_LT(size, std::uint64_t{1} << 21);
		const Bytes padded{static_cast<std::byte>((size & 0x7F) | 0x80),
				   static_cast<std::byte>(((size >> 7) & 0x7F) | 0x80),
				   static_cast<std::byte>((size >> 14) & 0x7F), std::byte{0}};
		EXPECT_EQ(apply_error(pair.old_data, with_first_size(padded, codec)), ErrorCode::kInvalidPatch);
		// Trailing bytes after the last frame, and the last frame cut short.
		Bytes trailing = pair.patch;
		trailing.push_back(std::byte{0});
		EXPECT_EQ(apply_error(pair.old_data, trailing), ErrorCode::kInvalidPatch);
		EXPECT_EQ(apply_error(pair.old_data, Bytes(pair.patch.begin(), pair.patch.end() - 1)),
			  ErrorCode::kInvalidPatch);
	}
}

TEST(ApplyErrors, NegativeThreads)
{
	const Pair pair = make_pair(3000, 31);
	EXPECT_EQ(weld::apply(pair.old_data, pair.patch, {.threads = -1}).error().code, ErrorCode::kInvalidArgument);
}

// Side by side, a patch of several chunks takes the same result and the same errors for any thread count, and
// falls back to reading the patch front to back where its own buffers would pass the memory limit.
TEST(ApplySideBySide, AnyThreadsAndLimits)
{
	Pair pair{random_bytes(1'500'000, 32, 64), {}, {}};
	pair.new_data = weld_test::mutate(pair.old_data, 33, 40);
	pair.patch = small_chunk_patch(pair.old_data, pair.new_data);
	ASSERT_GT(weld::inspect(pair.patch)->chunks, 10U);
	for (const int threads : {0, 1, 2, 3, 8, 64}) {
		const auto applied = weld::apply(pair.old_data, pair.patch, {.threads = threads});
		ASSERT_TRUE(applied.has_value()) << threads;
		EXPECT_EQ(*applied, pair.new_data) << threads;
	}
	const std::uint64_t memory = weld::inspect(pair.patch)->memory;
	const auto limited = weld::apply(pair.old_data, pair.patch, {.memory_limit = memory});
	ASSERT_TRUE(limited.has_value());
	EXPECT_EQ(*limited, pair.new_data);
	Bytes changed = pair.old_data;
	changed[777] ^= std::byte{1};
	EXPECT_EQ(apply_error(changed, pair.patch), ErrorCode::kOldMismatch);
	EXPECT_EQ(weld::apply(changed, pair.patch, {.verify_old = false}).error().code, ErrorCode::kNewMismatch);
}

TEST(ApplyErrors, Limits)
{
	const Pair pair = make_pair(3000, 3);
	const std::uint64_t memory = weld::inspect(pair.patch)->memory;
	EXPECT_GE(weld::detail::default_apply_memory_limit(), std::uint64_t{64} << 20);
	EXPECT_EQ(apply_error(pair.old_data, pair.patch, {.memory_limit = memory - 1}), ErrorCode::kLimits);
	EXPECT_TRUE(weld::apply(pair.old_data, pair.patch, {.memory_limit = memory}).has_value());
	EXPECT_TRUE(weld::apply(pair.old_data, pair.patch, {.memory_limit = std::uint64_t{64} << 20}).has_value());

	weld::detail::Header large_window = header_of(pair.patch);
	large_window.window_log = 26;
	large_window.flags |= weld::detail::codec_flag(weld::Codec::kZstd);
	const Bytes over_64m = with_header(pair.patch, large_window);
	EXPECT_GT(weld::inspect(over_64m)->memory, std::uint64_t{64} << 20);
	EXPECT_EQ(apply_error(pair.old_data, over_64m, {.memory_limit = std::uint64_t{64} << 20}), ErrorCode::kLimits);
	if (weld::detail::default_apply_memory_limit() >= weld::inspect(over_64m)->memory) {
		EXPECT_TRUE(weld::apply(pair.old_data, over_64m).has_value());
	}

	weld::detail::Header header = header_of(pair.patch);
	header.new_size = std::uint64_t{1} << 62;
	header.chunk_size = header.new_size;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kLimits);
}

// apply on spans holds the whole new file, so it refuses one larger than memory_limit, also when it reads the patch
// front to back; apply into a callable holds none of it.
TEST(ApplyErrors, NewFileOverTheLimit)
{
	const Pair pair = make_pair(std::size_t{8} << 20, 5);
	const weld::PatchInfo info = *weld::inspect(pair.patch);
	ASSERT_LT(info.memory, info.new_size);
	for (const int threads : {1, 4}) {
		const auto over =
			weld::apply(pair.old_data, pair.patch, {.memory_limit = info.new_size - 1, .threads = threads});
		ASSERT_FALSE(over.has_value()) << threads;
		EXPECT_EQ(over.error().code, ErrorCode::kLimits) << threads;
		EXPECT_TRUE(weld::apply(pair.old_data, pair.patch, {.memory_limit = info.new_size, .threads = threads})
				    .has_value())
			<< threads;
	}
	weld::detail::SpanOld old_file{pair.old_data};
	weld::detail::SpanSource source{pair.patch};
	EXPECT_TRUE(weld::apply(old_file, source, [](std::span<const std::byte>) { return true; },
				{.memory_limit = info.new_size - 1, .threads = 1})
			    .has_value());
}

TEST(ApplyErrors, OldMismatch)
{
	const Pair pair = make_pair(3000, 4);
	Bytes shorter = pair.old_data;
	shorter.pop_back();
	EXPECT_EQ(apply_error(shorter, pair.patch), ErrorCode::kOldMismatch);
	Bytes changed = pair.old_data;
	changed[1234] ^= std::byte{1};
	EXPECT_EQ(apply_error(changed, pair.patch), ErrorCode::kOldMismatch);
}

TEST(ApplyErrors, NewMismatch)
{
	const Pair pair = make_pair(3000, 5);
	weld::detail::Header header = header_of(pair.patch);
	header.new_hash[0] ^= std::byte{1};
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header)), ErrorCode::kNewMismatch);

	Bytes changed = pair.old_data;
	changed[0] ^= std::byte{1};
	const auto result = weld::apply(changed, pair.patch, {.verify_old = false});
	if (!result) {
		EXPECT_EQ(result.error().code, ErrorCode::kNewMismatch);
	} else {
		EXPECT_EQ(*result, pair.new_data);
	}
}

// AddressSanitizer on Windows aborts on a 4 EiB request even with allocator_may_return_null.
constexpr bool kAddressSanitizer =
#ifdef __SANITIZE_ADDRESS__
	true;
#else
	false;
#endif

TEST(ApplyErrors, OutOfMemory)
{
	if (kAddressSanitizer) {
		GTEST_SKIP() << "AddressSanitizer does not return null for impossible allocations on every system";
	}
	const Pair pair = make_pair(3000, 6);
	weld::detail::Header header = header_of(pair.patch);
	header.group_size = std::uint64_t{1} << 62;
	EXPECT_EQ(apply_error(pair.old_data, with_header(pair.patch, header), {.memory_limit = ~std::uint64_t{0}}),
		  ErrorCode::kOutOfMemory);
}

TEST(ApplyErrors, Cancelled)
{
	Pair pair = make_pair(1'000'000, 7, 20);
	pair.patch = small_chunk_patch(pair.old_data, pair.new_data);
	std::stop_source stop;
	stop.request_stop();
	EXPECT_EQ(apply_error(pair.old_data, pair.patch, {.stop = stop.get_token()}), ErrorCode::kCancelled);
	EXPECT_EQ(apply_error(pair.old_data, pair.patch, {.verify_old = false, .stop = stop.get_token()}),
		  ErrorCode::kCancelled);
	EXPECT_EQ(weld::diff(pair.old_data, pair.new_data, {.stop = stop.get_token()}).error().code,
		  ErrorCode::kCancelled);

	std::stop_source later;
	std::uint64_t written = 0;
	weld::detail::SpanOld old_file{pair.old_data};
	weld::detail::SpanSource source{pair.patch};
	const auto result = weld::apply(old_file, source,
					[&](std::span<const std::byte> data) {
						written += data.size();
						later.request_stop();
						return true;
					},
					{.stop = later.get_token()});
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, ErrorCode::kCancelled);
	EXPECT_LT(written, pair.new_data.size());
}

class MockOld {
public:
	MOCK_METHOD(std::uint64_t, size, (), (const));
	MOCK_METHOD(bool, read, (std::uint64_t offset, std::span<std::byte> buffer));
};

TEST(ApplyErrors, OldReadFailure)
{
	const Pair pair = make_pair(3000, 8);
	for (const bool verify : {true, false}) {
		testing::NiceMock<MockOld> old_file;
		ON_CALL(old_file, size).WillByDefault(testing::Return(pair.old_data.size()));
		EXPECT_CALL(old_file, read).WillRepeatedly(testing::Return(false));
		weld::detail::SpanSource source{pair.patch};
		const auto result = weld::apply(old_file, source, [](std::span<const std::byte>) { return true; },
						{.verify_old = verify});
		ASSERT_FALSE(result.has_value());
		EXPECT_EQ(result.error().code, ErrorCode::kIo);
	}
}

TEST(ApplyErrors, PatchReadFailure)
{
	const Pair pair = make_pair(3000, 9);
	for (const int good_reads : {0, 1, 2}) {
		testing::MockFunction<std::optional<std::size_t>(std::span<std::byte>)> read;
		weld::detail::SpanSource real{pair.patch};
		int calls = 0;
		EXPECT_CALL(read, Call)
			.Times(testing::AtLeast(1))
			.WillRepeatedly([&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
				if (calls++ < good_reads) {
					return real(buffer.first(std::min<std::size_t>(buffer.size(), 40)));
				}
				return std::nullopt;
			});
		weld::detail::SpanOld old_file{pair.old_data};
		const auto result =
			weld::apply(old_file, read.AsStdFunction(), [](std::span<const std::byte>) { return true; });
		ASSERT_FALSE(result.has_value());
		EXPECT_EQ(result.error().code, ErrorCode::kIo) << good_reads;
	}
}

TEST(ApplyErrors, WriteFailure)
{
	Pair pair = make_pair(300'000, 10);
	pair.patch = small_chunk_patch(pair.old_data, pair.new_data);
	testing::MockFunction<bool(std::span<const std::byte>)> write;
	EXPECT_CALL(write, Call).WillOnce(testing::Return(true)).WillOnce(testing::Return(false));
	weld::detail::SpanOld old_file{pair.old_data};
	weld::detail::SpanSource source{pair.patch};
	const auto result = weld::apply(old_file, source, write.AsStdFunction());
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, ErrorCode::kIo);

	const auto diffed = weld::diff(pair.old_data, pair.new_data, [](std::span<const std::byte>) { return false; });
	EXPECT_EQ(diffed.error().code, ErrorCode::kIo);
}

TEST(ApplyErrors, ThrowingCallbacksAreReadFailures)
{
	const Pair pair = make_pair(3000, 11);
	weld::detail::SpanOld old_file{pair.old_data};
	weld::detail::SpanSource source{pair.patch};
	const auto result = weld::apply(old_file, source, [](std::span<const std::byte>) -> bool { throw 1; });
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, ErrorCode::kIo);
}

// Old that cannot be read from a position on, failing after a pause.
struct FailingOld {
	const Bytes *data = nullptr;
	std::uint64_t from = 0;
	std::chrono::milliseconds pause{0};

	std::uint64_t size() const noexcept { return data->size(); }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const
	{
		if (offset + buffer.size() > from) {
			std::this_thread::sleep_for(pause);
			return false;
		}
		std::memcpy(buffer.data(), data->data() + offset, buffer.size());
		return true;
	}
};

// Pipelined, the decompressing thread reads ahead of the copies, so an error found while copying must not take its
// offset from how far the thread has got. Old fails from 1 MiB on, which the second chunk's copies reach; a slow
// failure gives the thread time to finish the chunk.
TEST(ApplyErrors, PipelinedErrorOffsetIsFixed)
{
	constexpr std::size_t kMiB = std::size_t{1} << 20;
	const Bytes old_data = random_bytes(2 * kMiB, 81);
	Bytes new_data = random_bytes(3 * kMiB, 82);
	const auto shared = static_cast<std::ptrdiff_t>(kMiB + (kMiB / 2));
	std::copy_n(old_data.begin() + shared, 200'000, new_data.begin() + shared);
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 1},
					      {.chunk_size = kMiB, .check_buffers = std::nullopt});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	const auto offset = [&](bool pipelined, int pause) -> std::uint64_t {
		FailingOld old_file{&old_data, kMiB, std::chrono::milliseconds(pause)};
		weld::detail::SpanSource source{*patch};
		auto discard = [](std::span<const std::byte>) noexcept {
			return true;
		};
		const auto applied = weld::detail::apply_buffered(
			weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
			weld::detail::writer(discard), {.verify_old = false},
			{.decompress = pipelined, .write_from = std::nullopt});
		if (applied) {
			ADD_FAILURE() << "applied";
			return 0;
		}
		EXPECT_EQ(applied.error().code, ErrorCode::kIo);
		return applied.error().offset;
	};
	const std::uint64_t first = offset(true, 0);
	for (const int pause : {50, 0, 50, 0}) {
		EXPECT_EQ(offset(true, pause), first) << pause;
	}
	EXPECT_LE(first, offset(false, 0));
}

// A new file that cannot be written from a position on, failing after a pause.
struct FailingNew {
	std::uint64_t from = 0;
	std::chrono::milliseconds pause{0};
	std::uint64_t written = 0;

	bool operator()(std::span<const std::byte> data)
	{
		if (written + data.size() > from) {
			std::this_thread::sleep_for(pause);
			return false;
		}
		written += data.size();
		return true;
	}
};

// Written on another thread, the last write of the first chunk fails while the decoder goes on into the second
// chunk's copy from old, which cannot be read. The write is reported, as on one thread, at an offset that does not
// depend on how far the decoder got.
TEST(ApplyErrors, FailedWriteComesFirst)
{
	constexpr std::size_t kMiB = std::size_t{1} << 20;
	const Bytes old_data = random_bytes(2 * kMiB, 83);
	Bytes new_data = random_bytes(3 * kMiB, 84);
	std::copy_n(old_data.begin(), kMiB + 200'000, new_data.begin());
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 1},
					      {.chunk_size = kMiB, .check_buffers = std::nullopt});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	for (const weld::detail::ApplyThreads &threads : weld_test::kEveryThreading) {
		std::optional<std::uint64_t> first;
		for (const int pause : {0, 50, 0}) {
			FailingOld old_file{&old_data, kMiB + 100'000, std::chrono::milliseconds(0)};
			weld::detail::SpanSource source{*patch};
			FailingNew sink{kMiB - 1, std::chrono::milliseconds(pause)};
			const auto applied = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
									  weld::detail::patch_reader(source),
									  weld::detail::writer(sink),
									  {.verify_old = false}, threads);
			ASSERT_FALSE(applied.has_value());
			EXPECT_EQ(applied.error().code, ErrorCode::kIo);
			EXPECT_EQ(applied.error().detail, "writing the new file failed");
			if (!first) {
				first = applied.error().offset;
			}
			EXPECT_EQ(applied.error().offset, *first) << pause;
		}
	}
}

// A writer slower than the decoder makes the decoder wait for slots and for room to queue, many times over.
TEST(ApplyWriteBehind, SlowWriterRebuildsTheFile)
{
	const Bytes old_data = random_bytes(200'000, 85, 16);
	const Bytes new_data = weld_test::mutate(old_data, 9, 40);
	const auto patch = weld::detail::diff(old_data, new_data, {.level = 1},
					      {.chunk_size = 8192, .check_buffers = weld::detail::kSmallBuffers});
	ASSERT_TRUE(patch.has_value()) << patch.error().detail;
	for (const bool decompress : {false, true}) {
		weld::detail::SpanOld old_file{old_data};
		weld::detail::SpanSource source{*patch};
		Bytes output;
		std::size_t calls = 0;
		auto sink = [&](std::span<const std::byte> data) {
			if (++calls % 64 == 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			output.insert(output.end(), data.begin(), data.end());
			return true;
		};
		const auto applied = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
								  weld::detail::patch_reader(source),
								  weld::detail::writer(sink), {},
								  {.decompress = decompress, .write_from = 0},
								  weld::detail::kSmallBuffers);
		ASSERT_TRUE(applied.has_value()) << applied.error().detail;
		EXPECT_EQ(output, new_data);
		EXPECT_GT(calls, 64U);
	}
}

struct Outcome {
	bool ok = false;
	Bytes output;
};

enum class Path : std::uint8_t { kReader, kInMemory, kPipelined, kWriteBehind, kStreamed, kSideBySide };

// Applies through a reader, with old in memory, through a reader with decompression on a second thread, through a
// reader and small buffers with the writes on a further thread, through a reader and small buffers that stream the
// copies, and on spans with chunks rebuilt side by side, which must agree.
Outcome try_apply(const Bytes &old_data, const Bytes &patch, bool verify_old)
{
	const std::uint64_t new_size = weld::inspect(patch) ? weld::inspect(patch)->new_size : 0;
	const auto run = [&](Path path) {
		Outcome outcome;
		weld::detail::SpanOld old_file{old_data};
		weld::detail::SpanSource source{patch};
		auto write = [&](std::span<const std::byte> data) {
			EXPECT_LE(outcome.output.size() + data.size(), new_size);
			outcome.output.insert(outcome.output.end(), data.begin(), data.end());
			return true;
		};
		const weld::ApplyOptions options{.verify_old = verify_old};
		if (path == Path::kSideBySide) {
			const auto result = weld::apply(old_data, patch, {.verify_old = verify_old, .threads = 3});
			outcome.ok = result.has_value();
			if (result) {
				outcome.output = *result;
			}
		} else if (path == Path::kInMemory) {
			outcome.ok = weld::detail::apply_in_memory(old_data, weld::detail::patch_reader(source),
								   weld::detail::writer(write), options,
								   {.decompress = true, .write_from = 0})
					     .has_value();
		} else if (path == Path::kPipelined) {
			outcome.ok = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
								  weld::detail::patch_reader(source),
								  weld::detail::writer(write), options,
								  {.decompress = true, .write_from = std::nullopt})
					     .has_value();
		} else if (path == Path::kWriteBehind || path == Path::kStreamed) {
			outcome.ok = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
								  weld::detail::patch_reader(source),
								  weld::detail::writer(write), options,
								  {.decompress = true, .write_from = 0},
								  path == Path::kStreamed ? weld::detail::kSmallStreamed
											  : weld::detail::kSmallBuffers)
					     .has_value();
		} else {
			outcome.ok = weld::apply(old_file, source, write, options).has_value();
		}
		return outcome;
	};
	const Outcome read = run(Path::kReader);
	for (const Path path :
	     {Path::kInMemory, Path::kPipelined, Path::kWriteBehind, Path::kStreamed, Path::kSideBySide}) {
		const Outcome other = run(path);
		EXPECT_EQ(read.ok, other.ok);
		if (read.ok && other.ok) {
			EXPECT_EQ(read.output, other.output);
		}
	}
	return read;
}

TEST(ApplyHardening, EveryTruncationFails)
{
	for (const Pair &pair :
	     {make_pair(600, 12, 3), small_chunks_pair(600, 16, 200), small_chunks_pair(600, 18, 200, 1)}) {
		for (std::size_t length = 0; length < pair.patch.size(); ++length) {
			const Bytes truncated(pair.patch.begin(),
					      pair.patch.begin() + static_cast<std::ptrdiff_t>(length));
			EXPECT_FALSE(try_apply(pair.old_data, truncated, true).ok) << length;
		}
	}
}

TEST(ApplyHardening, EveryBitFlipFailsOrRebuilds)
{
	for (const Pair &pair : {make_pair(400, 13, 3), small_chunks_pair(400, 17, 150, 1)}) {
		for (const bool verify : {true, false}) {
			for (std::size_t bit = 0; bit < pair.patch.size() * 8; ++bit) {
				Bytes flipped = pair.patch;
				flipped[bit / 8] ^= static_cast<std::byte>(1U << (bit % 8));
				const Outcome outcome = try_apply(pair.old_data, flipped, verify);
				if (outcome.ok) {
					EXPECT_EQ(outcome.output, pair.new_data) << bit;
				}
			}
		}
	}
}

TEST(ApplyHardening, OverLongPatchStopsAtTheNewSize)
{
	const Pair pair = make_pair(3000, 14);
	weld::detail::Header header = header_of(pair.patch);
	header.new_size -= 10;
	header.chunk_size = std::min(header.chunk_size, header.new_size);
	const Outcome outcome = try_apply(pair.old_data, with_header(pair.patch, header), true);
	EXPECT_FALSE(outcome.ok);
	EXPECT_LE(outcome.output.size(), header.new_size);
}

// A procedural old file larger than 4 GiB, so copies use offsets that do not fit in 32 bits.
struct HugeOld {
	static constexpr std::uint64_t kSize = (std::uint64_t{5} << 30) + 12345;

	static std::byte at(std::uint64_t offset) { return static_cast<std::byte>((offset * 2654435761U) >> 13); }
	static std::uint64_t size() { return kSize; }
	static bool read(std::uint64_t offset, std::span<std::byte> buffer)
	{
		for (std::size_t i = 0; i < buffer.size(); ++i) {
			buffer[i] = at(offset + i);
		}
		return offset + buffer.size() <= kSize;
	}
};

TEST(ApplyHardening, OffsetsAboveFourGiB)
{
	using weld::detail::put_uleb;
	using weld::detail::zigzag;
	const std::uint64_t far = (std::uint64_t{4} << 30) + 777;
	const std::uint64_t near = 100;
	const Bytes literal = random_bytes(50, 15);
	Bytes new_data;
	for (std::uint64_t i = 0; i < 300; ++i) {
		new_data.push_back(HugeOld::at(far + i));
	}
	new_data.insert(new_data.end(), literal.begin(), literal.end());
	for (std::uint64_t i = 0; i < 200; ++i) {
		new_data.push_back(static_cast<std::byte>(static_cast<unsigned>(HugeOld::at(near + i)) + 1));
	}

	Bytes control;
	put_uleb(control, zigzag(static_cast<std::int64_t>(far)));
	put_uleb(control, 300);
	put_uleb(control, literal.size());
	put_uleb(control, zigzag(static_cast<std::int64_t>(near) - static_cast<std::int64_t>(far + 300)));
	put_uleb(control, 200);
	put_uleb(control, 0);
	Bytes runs;
	put_uleb(runs, 300);
	put_uleb(runs, 200);
	const Bytes others(200, std::byte{1});

	weld::detail::Header header;
	header.old_size = HugeOld::kSize;
	header.new_size = new_data.size();
	header.new_hash = weld::detail::hash_of(new_data);
	header.window_log = 20;
	header.chunk_size = new_data.size();
	header.control_size = control.size();
	header.group_size = control.size() + runs.size() + others.size() + literal.size();
	Bytes patch = weld::detail::encode_header(header);
	const weld::detail::Sections sizes{control.size(), runs.size(), others.size(), literal.size()};
	weld::detail::GroupEntry group{.chunks = 1, .frames = {}};
	for (std::size_t s = 0; s < weld::detail::kSections; ++s) {
		group.frames[s] = {.codec = weld::Codec::kRaw, .size = sizes[s]};
	}
	const std::array<weld::detail::ChunkEntry, 1> chunks{{{.sizes = sizes, .hash = {}}}};
	weld::detail::encode_index(std::span(&group, 1), chunks, false, patch);
	for (const Bytes *section :
	     std::array<const Bytes *, weld::detail::kSections>{&control, &runs, &others, &literal}) {
		patch.insert(patch.end(), section->begin(), section->end());
	}

	HugeOld old_file;
	weld::detail::SpanSource source{patch};
	Bytes output;
	const auto result = weld::apply(old_file, source,
					[&](std::span<const std::byte> data) {
						output.insert(output.end(), data.begin(), data.end());
						return true;
					},
					{.verify_old = false});
	ASSERT_TRUE(result.has_value()) << result.error().detail;
	EXPECT_EQ(output, new_data);
}

} // namespace
