#include "core/parallel.hpp"
#include "engine/memory_io.hpp"
#include "format/format.hpp"
#include "test_data.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using weld_test::Bytes;

Bytes read_case(const std::string &name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

Bytes raw_deflate(const Bytes &data, int level)
{
	z_stream s{};
	EXPECT_EQ(deflateInit2(&s, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
	Bytes out(deflateBound(&s, static_cast<uLong>(data.size())) + 64);
	s.next_in = reinterpret_cast<const Bytef *>(data.data());
	s.avail_in = static_cast<uInt>(data.size());
	s.next_out = reinterpret_cast<Bytef *>(out.data());
	s.avail_out = static_cast<uInt>(out.size());
	EXPECT_EQ(deflate(&s, Z_FINISH), Z_STREAM_END);
	out.resize(s.total_out);
	deflateEnd(&s);
	return out;
}

void put(Bytes &out, std::uint64_t value, unsigned width)
{
	for (unsigned i = 0; i < width; ++i) {
		out.push_back(static_cast<std::byte>(value >> (8 * i)));
	}
}

// A zip of the members, each deflated at level, with the local headers weld reads and a central directory.
Bytes zip_of(const std::vector<std::pair<std::string, Bytes>> &members, int level)
{
	Bytes out;
	Bytes central;
	for (const auto &[name, data] : members) {
		const Bytes body = raw_deflate(data, level);
		const auto crc = static_cast<std::uint32_t>(
			crc32(0, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())));
		const std::uint64_t at = out.size();
		for (Bytes *h : {&out, &central}) {
			put(*h, h == &out ? 0x04034B50 : 0x02014B50, 4);
			if (h == &central) {
				put(*h, 20, 2);
			}
			put(*h, 20, 2);
			put(*h, 0, 2);
			put(*h, 8, 2);
			put(*h, 0, 4);
			put(*h, crc, 4);
			put(*h, body.size(), 4);
			put(*h, data.size(), 4);
			put(*h, name.size(), 2);
			put(*h, 0, 2);
			if (h == &central) {
				put(*h, 0, 8);
				put(*h, 0, 4);
				put(*h, at, 4);
			}
			for (const char c : name) {
				h->push_back(static_cast<std::byte>(c));
			}
		}
		out.insert(out.end(), body.begin(), body.end());
	}
	const std::uint64_t directory = out.size();
	out.insert(out.end(), central.begin(), central.end());
	put(out, 0x06054B50, 4);
	put(out, 0, 4);
	put(out, members.size(), 2);
	put(out, members.size(), 2);
	put(out, central.size(), 4);
	put(out, directory, 4);
	put(out, 0, 2);
	return out;
}

Bytes gzip_of(const Bytes &data, int level)
{
	Bytes out{std::byte{0x1F}, std::byte{0x8B}, std::byte{8}, std::byte{8}, std::byte{0},
		  std::byte{0},    std::byte{0},    std::byte{0}, std::byte{0}, std::byte{3}};
	for (const char c : std::string("data.bin")) {
		out.push_back(static_cast<std::byte>(c));
	}
	out.push_back(std::byte{0});
	const Bytes body = raw_deflate(data, level);
	out.insert(out.end(), body.begin(), body.end());
	put(out, crc32(0, reinterpret_cast<const Bytef *>(data.data()), static_cast<uInt>(data.size())), 4);
	put(out, data.size(), 4);
	return out;
}

Bytes text(std::size_t size, std::uint32_t seed)
{
	return weld_test::random_bytes(size, seed, 16);
}

struct Pair {
	Bytes old_data;
	Bytes new_data;
};

Pair zip_pair()
{
	const Bytes notes = text(150'000, 1);
	Bytes edited = notes;
	edited[75'000] = std::byte{'!'};
	edited.insert(edited.begin() + 1000, std::byte{'+'});
	const Bytes same = text(20'000, 2);
	return {zip_of({{"notes.txt", notes}, {"app.exe", read_case("pe-base.exe")}, {"same.bin", same}}, 6),
		zip_of({{"notes.txt", edited}, {"app.exe", read_case("pe-edited.exe")}, {"same.bin", same}}, 6)};
}

std::expected<Bytes, weld::Error> apply_buffered(const Bytes &old_data, const Bytes &patch)
{
	weld::detail::SpanOld old_file{old_data};
	weld::detail::SpanSource source{patch};
	Bytes rebuilt;
	auto write = [&](std::span<const std::byte> data) {
		rebuilt.insert(rebuilt.end(), data.begin(), data.end());
		return true;
	};
	std::expected<void, weld::Error> applied =
		weld::detail::apply_buffered(weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
					     weld::detail::writer(write), {}, {}, weld::detail::kSmallBuffers);
	if (!applied) {
		return std::unexpected(std::move(applied.error()));
	}
	return rebuilt;
}

TEST(Transform, ZipMembersAreCodedInflatedAndRebuiltExactly)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {.threads = 1});
	ASSERT_TRUE(patch.has_value());
	const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value());
	EXPECT_EQ(info->compressed_streams, 2U);
	EXPECT_EQ(info->old_size, pair.old_data.size());
	EXPECT_EQ(info->new_size, pair.new_data.size());
	EXPECT_TRUE(weld::verify(*patch).has_value());

	weld::DiffOptions plain{.threads = 1};
	plain.transform_streams = false;
	const std::expected<Bytes, weld::Error> raw = weld::diff(pair.old_data, pair.new_data, plain);
	ASSERT_TRUE(raw.has_value());
	EXPECT_LT(patch->size() * 4, raw->size());
	EXPECT_EQ(weld::inspect(*raw)->compressed_streams, 0U);

	for (const int threads : {4, 20}) {
		const std::expected<Bytes, weld::Error> again =
			weld::diff(pair.old_data, pair.new_data, {.threads = threads});
		ASSERT_TRUE(again.has_value());
		EXPECT_EQ(*again, *patch) << threads;
	}
	for (const int threads : {1, 4}) {
		const std::expected<Bytes, weld::Error> rebuilt =
			weld::apply(pair.old_data, *patch, {.threads = threads});
		ASSERT_TRUE(rebuilt.has_value()) << threads;
		EXPECT_EQ(*rebuilt, pair.new_data) << threads;
	}
	const std::expected<Bytes, weld::Error> buffered = apply_buffered(pair.old_data, *patch);
	ASSERT_TRUE(buffered.has_value());
	EXPECT_EQ(*buffered, pair.new_data);
}

TEST(Transform, GzipMembersAreRebuiltToo)
{
	const Bytes data = text(300'000, 5);
	Bytes edited = data;
	edited[123'456] = std::byte{'#'};
	const Bytes old_data = gzip_of(data, 9);
	const Bytes new_data = gzip_of(edited, 9);
	const std::expected<Bytes, weld::Error> patch = weld::diff(old_data, new_data, {});
	ASSERT_TRUE(patch.has_value());
	EXPECT_EQ(weld::inspect(*patch)->compressed_streams, 1U);
	EXPECT_LT(patch->size(), 2000U);
	const std::expected<Bytes, weld::Error> rebuilt = weld::apply(old_data, *patch);
	ASSERT_TRUE(rebuilt.has_value());
	EXPECT_EQ(*rebuilt, new_data);
}

// Each new member differs from the old one in all of its compressed bytes after the first few. The first holds the same
// text but for a byte, and the second holds other bytes altogether, which take as many bytes inflated.
TEST(Transform, OnlyStreamsThatSaveBytesAreCodedInflated)
{
	const Bytes data = text(20'000, 6);
	Bytes edited = data;
	edited[10'000] = std::byte{'#'};
	const std::array old_members{gzip_of(data, 9), gzip_of(weld_test::random_bytes(20'000, 7), 9)};
	const std::array new_members{gzip_of(edited, 9), gzip_of(weld_test::random_bytes(20'000, 8), 9)};
	for (const auto &[first, last, streams] :
	     {std::tuple<std::size_t, std::size_t, std::uint64_t>{0, 1, 1}, {0, 2, 1}, {1, 2, 0}}) {
		Bytes old_data = weld_test::random_bytes(100'000, 9);
		Bytes new_data = weld_test::random_bytes(100'000, 10);
		for (std::size_t i = first; i < last; ++i) {
			old_data.insert(old_data.end(), old_members[i].begin(), old_members[i].end());
			new_data.insert(new_data.end(), new_members[i].begin(), new_members[i].end());
		}
		const std::expected<Bytes, weld::Error> patch = weld::diff(old_data, new_data, {});
		ASSERT_TRUE(patch.has_value()) << first << last;
		EXPECT_EQ(weld::inspect(*patch)->compressed_streams, streams) << first << last;
		EXPECT_EQ(weld::apply(old_data, *patch), new_data) << first << last;
	}
}

// Old holds the member that new repeats, at another place and with another copy of it changed.
TEST(Transform, AStreamThatOldHoldsAnywhereStaysAsItIs)
{
	const Bytes data = text(30'000, 6);
	Bytes edited = data;
	edited[10'000] = std::byte{'#'};
	const Bytes same = gzip_of(data, 9);
	const Bytes changed = gzip_of(edited, 9);
	const Bytes other = gzip_of(text(500, 7), 9);
	Bytes old_data = weld_test::random_bytes(10'000, 11);
	Bytes new_data = weld_test::random_bytes(20'000, 12);
	for (const Bytes &member : {other, same}) {
		old_data.insert(old_data.end(), member.begin(), member.end());
	}
	for (const Bytes &member : {same, changed, other}) {
		new_data.insert(new_data.end(), member.begin(), member.end());
	}
	const std::expected<Bytes, weld::Error> patch = weld::diff(old_data, new_data, {});
	ASSERT_TRUE(patch.has_value());
	EXPECT_LE(weld::inspect(*patch)->compressed_streams, 1U);
	EXPECT_EQ(weld::apply(old_data, *patch), new_data);
}

TEST(Transform, FoundStreamsStateTheirBytesAndWhatTheyInflateTo)
{
	const Bytes notes = text(150'000, 1);
	const Bytes same = text(20'000, 2);
	const Bytes archive = zip_of({{"notes.txt", notes}, {"same.bin", same}}, 6);
	const std::vector<weld::detail::FoundStream> found =
		weld::detail::find_streams(archive, std::uint64_t{1} << 30);
	ASSERT_EQ(found.size(), 2U);
	EXPECT_LE(found[0].offset + found[0].size, found[1].offset);
	for (std::size_t i = 0; i < found.size(); ++i) {
		const std::optional<weld::detail::deflate::Stream> stream =
			weld::detail::deflate::parse(std::span(archive).subspan(found[i].offset), found[i].plain);
		ASSERT_TRUE(stream.has_value());
		if (!stream) {
			return;
		}
		EXPECT_EQ(stream->size, found[i].size) << i;
		EXPECT_EQ(stream->plain, i == 0 ? notes : same) << i;
	}
}

// Skipping a stretch leaves out the streams whole inside it but the last, and never the one that goes on after it, even
// when bytes of that one inside the stretch look like the start of another.
TEST(Transform, StreamsInsideSkippedStretchesAreLeftOut)
{
	Bytes stored = weld_test::random_bytes(3000, 13);
	const Bytes header = gzip_of({}, 6);
	std::ranges::copy(std::span(header).first(18), stored.begin() + 500);
	Bytes archive;
	std::vector<std::uint64_t> ends;
	for (const Bytes &member : {gzip_of(text(2000, 1), 6), gzip_of(text(2000, 2), 6), gzip_of(stored, 6)}) {
		archive.insert(archive.end(), member.begin(), member.end());
		ends.push_back(archive.size());
	}
	const std::vector<std::uint64_t> starts = weld::detail::stream_starts(archive);
	ASSERT_EQ(starts.size(), 4U);
	const auto found = [&](std::uint64_t begin, std::uint64_t end) {
		weld::detail::StreamSearch search(archive, starts, {{.begin = begin, .end = end}}, 1U << 20U, true);
		for (std::size_t i = 0; i < search.jobs(); ++i) {
			search.run(i, {});
		}
		std::vector<std::uint64_t> offsets;
		for (const weld::detail::FoundStream &s : search.finish()) {
			EXPECT_EQ(s.content.size, s.size);
			EXPECT_EQ(s.content.plain.size(), s.plain);
			offsets.push_back(s.offset);
		}
		return offsets;
	};
	const std::vector<std::uint64_t> all = found(0, 0);
	ASSERT_EQ(all.size(), 3U);
	EXPECT_EQ(found(0, ends[2] - 100), std::vector<std::uint64_t>{all[2]});
	EXPECT_EQ(found(0, ends[1]), (std::vector<std::uint64_t>{all[1], all[2]}));
	EXPECT_EQ(found(all[0] + 1, ends[1]), all);
}

TEST(Transform, HeadersAreFoundAtEveryOffsetAndAcrossScanPieces)
{
	// Filler without 0x50 or 0x1F holds no header. Three pieces of 1 MiB end where the block scan leaves a tail.
	Bytes data(3 << 20);
	std::uint32_t state = 7;
	for (std::byte &b : data) {
		state = (state * 1103515245U) + 12345U;
		b = static_cast<std::byte>(0x20 + ((state >> 16) % 0x30));
	}
	std::vector<std::uint64_t> expected;
	const auto gzip = [&](std::size_t at) {
		const std::array<std::uint8_t, 10> header{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
		std::ranges::transform(header, data.begin() + static_cast<std::ptrdiff_t>(at),
				       [](std::uint8_t v) { return static_cast<std::byte>(v); });
		expected.push_back(at + header.size());
	};
	const auto zip = [&](std::size_t at) {
		Bytes header(30);
		std::ranges::transform(std::array<std::uint8_t, 4>{0x50, 0x4B, 3, 4}, header.begin(),
				       [](std::uint8_t v) { return static_cast<std::byte>(v); });
		header[8] = std::byte{8};
		header[26] = std::byte{2};
		std::ranges::copy(header, data.begin() + static_cast<std::ptrdiff_t>(at));
		expected.push_back(at + header.size() + 2);
	};
	for (std::size_t at = 100; at < 100 + (16 * 21); at += 21) {
		gzip(at);
	}
	for (std::size_t at = 1000; at < 1000 + (16 * 37); at += 37) {
		zip(at);
	}
	for (const std::size_t end : {std::size_t{1} << 20, std::size_t{2} << 20}) {
		gzip(end - 40);
		zip(end - 15);
		gzip(end - 1);
	}
	std::ranges::sort(expected);
	EXPECT_EQ(weld::detail::stream_starts(data), expected);
	weld::detail::Workers workers(4);
	EXPECT_EQ(weld::detail::stream_starts(data, &workers), expected);
}

TEST(Transform, StopsWhenAskedWhileStreamsAreInflatedOrRebuilt)
{
	const Pair pair = zip_pair();
	// The diff checks its plain patch before it looks for streams, so a stop asked for then meets the streams.
	std::stop_source diff_stop;
	const std::expected<Bytes, weld::Error> stopped =
		weld::diff(pair.old_data, pair.new_data,
			   {.threads = 1, .stop = diff_stop.get_token(), .progress = [&](const weld::Progress &p) {
				    if (p.phase == weld::Phase::kCheck && p.done == p.total) {
					    diff_stop.request_stop();
				    }
			    }});
	ASSERT_FALSE(stopped.has_value());
	EXPECT_EQ(stopped.error().code, weld::ErrorCode::kCancelled);

	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {.threads = 1});
	ASSERT_TRUE(patch.has_value());
	for (const int threads : {1, 4}) {
		std::stop_source apply_stop;
		const std::expected<Bytes, weld::Error> applied = weld::apply(
			pair.old_data, *patch,
			{.threads = threads, .stop = apply_stop.get_token(), .progress = [&](const weld::Progress &p) {
				 if (p.done == p.total) {
					 apply_stop.request_stop();
				 }
			 }});
		ASSERT_FALSE(applied.has_value()) << threads;
		EXPECT_EQ(applied.error().code, weld::ErrorCode::kCancelled) << threads;
	}
}

TEST(Transform, AnOldStreamThatDoesNotInflateIsRefused)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	ASSERT_GT(weld::inspect(*patch)->compressed_streams, 0U);
	// The first member's stream follows its 30-byte local header and its name, notes.txt; a block type of 3 is
	// reserved, so it no longer inflates.
	Bytes broken = pair.old_data;
	broken[30 + 9] |= std::byte{0x06};
	const std::expected<Bytes, weld::Error> rebuilt = weld::apply(broken, *patch, {.verify_old = false});
	ASSERT_FALSE(rebuilt.has_value());
	EXPECT_EQ(rebuilt.error().code, weld::ErrorCode::kOldMismatch);
	EXPECT_EQ(weld::apply(broken, *patch).error().code, weld::ErrorCode::kOldMismatch);
}

// The patch with its plan changed by change, which gets the decoded plan.
template<class Change> Bytes with_plan(const Bytes &patch, const Change &change)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	EXPECT_TRUE(header.has_value());
	std::expected<weld::detail::TransformPlan, weld::Error> plan = weld::detail::decode_plan(input, *header);
	EXPECT_TRUE(plan.has_value());
	const auto rest = static_cast<std::ptrdiff_t>(input.offset());
	change(*plan);
	Bytes out = weld::detail::encode_header(*header);
	weld::detail::encode_plan(*plan, out);
	out.insert(out.end(), patch.begin() + rest, patch.end());
	return out;
}

TEST(Transform, PlansOutOfRangeAreRefusedBeforeTheyAllocate)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	const Bytes same = with_plan(*patch, [](weld::detail::TransformPlan &) {});
	EXPECT_EQ(same, *patch);
	// A stream that inflates to a terabyte.
	const Bytes bomb = with_plan(*patch, [](weld::detail::TransformPlan &plan) {
		plan.olds.front().plain = std::uint64_t{1} << 40;
	});
	EXPECT_EQ(weld::apply(pair.old_data, bomb).error().code, weld::ErrorCode::kLimits);
	EXPECT_EQ(weld::verify(bomb).error().code, weld::ErrorCode::kLimits);
	const Bytes outside = with_plan(*patch, [&](weld::detail::TransformPlan &plan) {
		plan.olds.back().compressed = pair.old_data.size();
	});
	EXPECT_EQ(weld::inspect(outside).error().code, weld::ErrorCode::kInvalidPatch);
	const Bytes rules = with_plan(*patch, [](weld::detail::TransformPlan &plan) { plan.rules = 2; });
	EXPECT_EQ(weld::inspect(rules).error().code, weld::ErrorCode::kUnsupported);
	const Bytes wrong_size =
		with_plan(*patch, [](weld::detail::TransformPlan &plan) { ++plan.olds.front().plain; });
	EXPECT_FALSE(weld::apply(pair.old_data, wrong_size).has_value());
	for (std::size_t cut = 0; cut < patch->size(); cut += 97) {
		EXPECT_FALSE(weld::apply(pair.old_data, std::span(*patch).first(cut)).has_value()) << cut;
	}
}

weld::detail::TransformPlan plan_of(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	EXPECT_TRUE(header.has_value());
	std::expected<weld::detail::TransformPlan, weld::Error> plan = weld::detail::decode_plan(input, *header);
	EXPECT_TRUE(plan.has_value());
	return plan.value_or(weld::detail::TransformPlan{});
}

// The patch with its recipes' frame replaced by recipes in a raw frame.
Bytes with_recipes(const Bytes &patch, const Bytes &recipes)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	EXPECT_TRUE(header.has_value());
	std::expected<weld::detail::TransformPlan, weld::Error> plan = weld::detail::decode_plan(input, *header);
	EXPECT_TRUE(plan.has_value());
	const auto inner = static_cast<std::ptrdiff_t>(input.offset() + plan->recipe_frame.size);
	plan->recipe_frame = {.codec = weld::Codec::kRaw, .size = recipes.size()};
	Bytes out = weld::detail::encode_header(*header);
	weld::detail::encode_plan(*plan, out);
	out.insert(out.end(), recipes.begin(), recipes.end());
	out.insert(out.end(), patch.begin() + inner, patch.end());
	return out;
}

// Apply and verify read every recipe before the inner patch runs, and a recipe's first byte before any limit of
// baselines 1 to 9: one that names a later baseline makes the patch unsupported, also against another old file, and a
// malformed one before it makes the patch invalid.
TEST(Transform, RecipesAreReadBeforeTheInnerPatch)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	const std::vector<weld::detail::FoundStream> found =
		weld::detail::find_streams(pair.new_data, std::uint64_t{1} << 30);
	Bytes recipes;
	std::vector<std::size_t> starts;
	const weld::detail::TransformPlan plan = plan_of(*patch);
	for (const weld::detail::NewStream &s : plan.news) {
		const auto at = std::ranges::find(found, s.offset, &weld::detail::FoundStream::offset);
		ASSERT_NE(at, found.end());
		const std::optional<weld::detail::deflate::Stream> stream =
			weld::detail::deflate::parse(std::span(pair.new_data).subspan(at->offset), at->plain);
		ASSERT_TRUE(stream.has_value());
		if (!stream) {
			return;
		}
		const Bytes recipe = weld::detail::deflate::best_recipe(*stream).value_or(Bytes{});
		ASSERT_EQ(recipe.size(), s.recipe);
		starts.push_back(recipes.size());
		recipes.insert(recipes.end(), recipe.begin(), recipe.end());
	}
	ASSERT_EQ(starts.size(), 2U);
	EXPECT_EQ(weld::apply(pair.old_data, with_recipes(*patch, recipes)), pair.new_data);

	Bytes other = pair.old_data;
	other[100] ^= std::byte{0x55};
	Bytes reserved = recipes;
	reserved[starts[1]] = std::byte{10};
	const Bytes unsupported = with_recipes(*patch, reserved);
	EXPECT_EQ(weld::verify(unsupported).error().code, weld::ErrorCode::kUnsupported);
	EXPECT_EQ(weld::apply(other, unsupported).error().code, weld::ErrorCode::kUnsupported);
	reserved[starts[0]] = std::byte{0};
	const Bytes invalid = with_recipes(*patch, reserved);
	EXPECT_EQ(weld::verify(invalid).error().code, weld::ErrorCode::kInvalidPatch);
	EXPECT_EQ(weld::apply(other, invalid).error().code, weld::ErrorCode::kInvalidPatch);
}

// Where the inner patch starts in a transformed patch: after the header, the plan and the recipes' frame.
std::size_t inner_start(const Bytes &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	EXPECT_TRUE(header.has_value());
	const std::expected<weld::detail::TransformPlan, weld::Error> plan =
		header ? weld::detail::decode_plan(input, *header) : std::unexpected(header.error());
	EXPECT_TRUE(plan.has_value());
	return plan ? static_cast<std::size_t>(input.offset() + plan->recipe_frame.size) : 0;
}

// The inner patch's header is read, its version as a uleb, before old', the windows and new are allocated: an inner
// version a reader does not know is unsupported, whatever its bytes look like; the inner patch gets what the transform
// leaves of the limit, the patch needing exactly what inspect reports, and none left is no room.
TEST(Transform, TheInnerHeaderIsReadBeforeAnythingIsAllocated)
{
	Bytes data = text(4'000'000, 21);
	Bytes edited = data;
	edited[2'000'000] = std::byte{'#'};
	// At level 1 the recipe has no checkpoints, so one thread rebuilds and the inner patch's phase holds the most.
	const Bytes old_data = gzip_of(data, 1);
	const Bytes new_data = gzip_of(edited, 1);
	const std::expected<Bytes, weld::Error> patch = weld::diff(old_data, new_data, {});
	ASSERT_TRUE(patch.has_value());
	const std::size_t inner = inner_start(*patch);
	ASSERT_GT(inner, 0U);
	ASSERT_EQ((*patch)[inner + 4], std::byte{1});
	Bytes later = *patch;
	later[inner + 4] = std::byte{0x80};
	later.insert(later.begin() + static_cast<std::ptrdiff_t>(inner) + 5, std::byte{0x41});
	EXPECT_EQ(weld::inspect(later).error().code, weld::ErrorCode::kUnsupported);
	EXPECT_EQ(weld::verify(later).error().code, weld::ErrorCode::kUnsupported);
	EXPECT_EQ(weld::apply(old_data, later).error().code, weld::ErrorCode::kUnsupported);

	const std::uint64_t memory = weld::inspect(*patch)->memory;
	EXPECT_EQ(weld::apply(old_data, *patch, {.memory_limit = memory}), new_data);
	EXPECT_TRUE(weld::verify(*patch, {.memory_limit = memory}).has_value());
	EXPECT_EQ(weld::apply(old_data, *patch, {.memory_limit = memory - 1}).error().code, weld::ErrorCode::kLimits);
	EXPECT_EQ(weld::verify(*patch, {.memory_limit = memory - 1}).error().code, weld::ErrorCode::kLimits);

	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{*patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	ASSERT_TRUE(header.has_value());
	const std::expected<weld::detail::TransformPlan, weld::Error> plan =
		weld::detail::decode_plan(input, header.value_or(weld::detail::Header{}));
	ASSERT_TRUE(plan.has_value());
	const weld::detail::TransformMemory held = weld::detail::transform_memory(
		header.value_or(weld::detail::Header{}), plan.value_or(weld::detail::TransformPlan{}));
	ASSERT_GE(held.inner, held.setup);
	const std::uint64_t none_left = held.shared + held.inner;
	EXPECT_EQ(weld::apply(old_data, *patch, {.memory_limit = none_left}).error().code, weld::ErrorCode::kLimits);
	EXPECT_EQ(weld::verify(*patch, {.memory_limit = none_left}).error().code, weld::ErrorCode::kLimits);
}

// A plan's streams are checked as they are read: no more of them than old or new has bytes, and none past what the
// limit holds of 64 bytes a stream and old's streams inflated.
TEST(Transform, StreamCountsAreCheckedAsTheyAreRead)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	const auto decode = [&](const Bytes &bytes, std::uint64_t limit) {
		std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
		weld::detail::SpanSource source{bytes};
		weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
		const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
		const std::expected<weld::detail::TransformPlan, weld::Error> plan =
			header ? weld::detail::decode_plan(input, *header, limit) : std::unexpected(header.error());
		return plan ? std::optional<weld::ErrorCode>{} : std::optional(plan.error().code);
	};
	const weld::detail::TransformPlan plan = plan_of(*patch);
	const std::uint64_t streams = plan.olds.size() + plan.news.size();
	std::uint64_t plain = 0;
	for (const weld::detail::OldStream &s : plan.olds) {
		plain += s.plain;
	}
	ASSERT_GT(plain, 0U);
	EXPECT_EQ(decode(*patch, plain + (64 * streams)), std::nullopt);
	EXPECT_EQ(decode(*patch, plain + (64 * streams) - 1), weld::ErrorCode::kLimits);
	EXPECT_EQ(decode(*patch, plain - 1), weld::ErrorCode::kLimits);
	const Bytes many = with_plan(*patch, [&](weld::detail::TransformPlan &p) {
		p.olds.assign(pair.old_data.size() + 1,
			      weld::detail::OldStream{.offset = 0, .compressed = 1, .plain = 1});
	});
	EXPECT_EQ(decode(many, std::numeric_limits<std::uint64_t>::max()), weld::ErrorCode::kInvalidPatch);
}

// Three streams of new among other bytes, the second empty: the plan, the recipes, new with the streams inflated as an
// inner patch writes it, and new.
struct Streams {
	weld::detail::TransformPlan plan;
	Bytes recipes;
	Bytes new_prime;
	Bytes new_data;
};

Streams three_streams()
{
	Streams out;
	const std::array<Bytes, 3> texts{text(20'000, 31), Bytes{}, text(50'000, 32)};
	const std::array<Bytes, 4> between{weld_test::random_bytes(100, 33), weld_test::random_bytes(3000, 34),
					   weld_test::random_bytes(10, 35), weld_test::random_bytes(500, 36)};
	for (std::size_t i = 0; i < between.size(); ++i) {
		out.new_data.insert(out.new_data.end(), between[i].begin(), between[i].end());
		out.new_prime.insert(out.new_prime.end(), between[i].begin(), between[i].end());
		if (i == texts.size()) {
			break;
		}
		const Bytes compressed = raw_deflate(texts[i], 6);
		const std::optional<weld::detail::deflate::Stream> stream =
			weld::detail::deflate::parse(compressed, std::uint64_t{1} << 30);
		EXPECT_TRUE(stream.has_value());
		const Bytes recipe = stream ? weld::detail::deflate::make_recipe(*stream, 6).value_or(Bytes{})
					    : Bytes{};
		EXPECT_FALSE(recipe.empty());
		out.plan.news.push_back({.offset = out.new_data.size(),
					 .compressed = compressed.size(),
					 .plain = texts[i].size(),
					 .recipe = recipe.size()});
		out.new_data.insert(out.new_data.end(), compressed.begin(), compressed.end());
		out.new_prime.insert(out.new_prime.end(), texts[i].begin(), texts[i].end());
		out.recipes.insert(out.recipes.end(), recipe.begin(), recipe.end());
	}
	out.plan.recipe_size = out.recipes.size();
	out.plan.new_plain_size = out.new_prime.size();
	return out;
}

// However new' comes in pieces and however few bytes a batch may hold, a Contractor writes new in order.
TEST(Transform, AContractorWritesNewInOrderWhateverItsBatchesAndPieces)
{
	const Streams streams = three_streams();
	const std::span<const std::byte> prime = streams.new_prime;
	weld::detail::Workers four(4);
	for (const std::uint64_t pending : {std::uint64_t{0}, std::uint64_t{150'000}, weld::detail::kPendingBytes}) {
		for (const std::size_t piece : {std::size_t{1}, std::size_t{777}, prime.size()}) {
			for (weld::detail::Workers *workers : {static_cast<weld::detail::Workers *>(nullptr), &four}) {
				Bytes out;
				auto write = [&](std::span<const std::byte> data) {
					out.insert(out.end(), data.begin(), data.end());
					return true;
				};
				weld::detail::Contractor contractor(streams.plan, streams.recipes,
								    weld::detail::writer(write), workers, {}, pending,
								    std::min(pending, weld::detail::kBetweenBytes));
				bool written = true;
				for (std::size_t at = 0; written && at < prime.size(); at += piece) {
					written =
						contractor.write(prime.subspan(at, std::min(piece, prime.size() - at)));
				}
				EXPECT_TRUE(written && contractor.finish()) << pending << " " << piece;
				EXPECT_EQ(out, streams.new_data) << pending << " " << piece;
			}
		}
	}
}

TEST(Transform, AContractorRefusesNewPrimeThatDoesNotFitThePlanAndReportsAFailedWrite)
{
	const Streams streams = three_streams();
	const std::span<const std::byte> prime = streams.new_prime;
	auto discard = [](std::span<const std::byte>) {
		return true;
	};
	weld::detail::Contractor shorter(streams.plan, streams.recipes, weld::detail::writer(discard));
	EXPECT_TRUE(shorter.write(prime.first(prime.size() - 1)));
	EXPECT_FALSE(shorter.finish());
	EXPECT_EQ(shorter.error(), weld::ErrorCode::kInvalidPatch);

	Bytes longer = streams.new_prime;
	longer.push_back(std::byte{0});
	weld::detail::Contractor more(streams.plan, streams.recipes, weld::detail::writer(discard));
	EXPECT_FALSE(more.write(longer));
	EXPECT_EQ(more.error(), weld::ErrorCode::kInvalidPatch);

	auto refuse = [](std::span<const std::byte>) {
		return false;
	};
	weld::detail::Contractor failing(streams.plan, streams.recipes, weld::detail::writer(refuse));
	EXPECT_FALSE(failing.write(prime) && failing.finish());
	EXPECT_EQ(failing.error(), weld::ErrorCode::kIo);
}

// InflatedOld reads old with its streams inflated as expand() writes it, from old in memory or through a reader.
TEST(Transform, InflatedOldReadsOldWithItsStreamsInflated)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	const weld::detail::TransformPlan plan = plan_of(*patch);
	ASSERT_FALSE(plan.olds.empty());
	Bytes expected(plan.old_plain_size);
	ASSERT_TRUE(weld::detail::expand(pair.old_data, plan, expected));
	std::uint64_t plain = 0;
	for (const weld::detail::OldStream &s : plan.olds) {
		plain += s.plain;
	}
	weld::detail::SpanOld old_file{pair.old_data};
	const std::span<const std::byte> memory = pair.old_data;
	for (const std::span<const std::byte> *given :
	     {static_cast<const std::span<const std::byte> *>(nullptr), &memory}) {
		Bytes plains(plain);
		ASSERT_TRUE(
			weld::detail::inflate_olds(plan, weld::detail::old_reader(old_file), given, plains).has_value());
		const weld::detail::InflatedOld old_plain(plan, weld::detail::old_reader(old_file), plains);
		ASSERT_EQ(old_plain.size(), expected.size());
		for (std::size_t at = 0; at < expected.size(); at += 997) {
			Bytes part(std::min<std::size_t>(3000, expected.size() - at));
			ASSERT_TRUE(old_plain.read(at, part)) << at;
			EXPECT_TRUE(std::ranges::equal(part, std::span(expected).subspan(at, part.size()))) << at;
		}
		Bytes past(11);
		EXPECT_FALSE(old_plain.read(expected.size() - 10, past));
	}
}

// The inner patch's old_hash is that of old', which apply checks when it checks old.
TEST(Transform, TheInnerOldHashIsChecked)
{
	const Pair pair = zip_pair();
	const std::expected<Bytes, weld::Error> patch = weld::diff(pair.old_data, pair.new_data, {});
	ASSERT_TRUE(patch.has_value());
	const std::size_t inner = inner_start(*patch);
	const Bytes rest(patch->begin() + static_cast<std::ptrdiff_t>(inner), patch->end());
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{rest};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	ASSERT_TRUE(header.has_value());
	const auto length = static_cast<std::ptrdiff_t>(input.offset());
	weld::detail::Header changed = header.value_or(weld::detail::Header{});
	changed.old_hash[0] ^= std::byte{1};
	Bytes damaged(patch->begin(), patch->begin() + static_cast<std::ptrdiff_t>(inner));
	const Bytes encoded = weld::detail::encode_header(changed);
	damaged.insert(damaged.end(), encoded.begin(), encoded.end());
	damaged.insert(damaged.end(), rest.begin() + length, rest.end());
	EXPECT_EQ(weld::apply(pair.old_data, damaged).error().code, weld::ErrorCode::kInvalidPatch);
	EXPECT_EQ(weld::apply(pair.old_data, damaged, {.verify_old = false}), pair.new_data);
}

} // namespace
