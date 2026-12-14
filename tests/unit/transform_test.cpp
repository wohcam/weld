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
#include <optional>
#include <span>
#include <stop_token>
#include <string>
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
		const auto stream = std::ranges::find(found, s.offset, &weld::detail::FoundStream::offset);
		ASSERT_NE(stream, found.end());
		const Bytes recipe = weld::detail::deflate::best_recipe(stream->stream).value_or(Bytes{});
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

} // namespace
