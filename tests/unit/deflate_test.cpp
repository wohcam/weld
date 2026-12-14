#include "test_data.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/error.hpp>

#include <gtest/gtest.h>

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

using weld_test::Bytes;
namespace deflate = weld::detail::deflate;

// Raw DEFLATE of data by the zlib the tests link, in pieces of piece bytes, with flush after each piece.
Bytes zlib_deflate(const Bytes &data, int level, int mem_level = 8, int flush = Z_NO_FLUSH,
		   std::size_t piece = std::size_t{1} << 30, int strategy = Z_DEFAULT_STRATEGY)
{
	z_stream s{};
	EXPECT_EQ(deflateInit2(&s, level, Z_DEFLATED, -15, mem_level, strategy), Z_OK);
	Bytes out(deflateBound(&s, static_cast<uLong>(data.size())) + 1024 + ((data.size() / piece) * 16));
	s.next_out = reinterpret_cast<Bytef *>(out.data());
	s.avail_out = static_cast<uInt>(out.size());
	std::size_t at = 0;
	do {
		const std::size_t count = std::min(piece, data.size() - at);
		s.next_in = reinterpret_cast<const Bytef *>(data.data() + at);
		s.avail_in = static_cast<uInt>(count);
		at += count;
		const int mode = at == data.size() ? Z_FINISH : flush;
		const int result = ::deflate(&s, mode);
		EXPECT_TRUE(result == Z_OK || result == Z_STREAM_END || result == Z_BUF_ERROR);
	} while (at < data.size());
	out.resize(s.total_out);
	deflateEnd(&s);
	return out;
}

// Text-like data with repeats near and far, then a stretch of noise.
Bytes sample(std::size_t size, std::uint32_t seed)
{
	Bytes text = weld_test::random_bytes(size, seed, 12);
	for (std::size_t i = 4096; i + 600 < text.size(); i += 7919) {
		std::copy_n(text.begin() + static_cast<std::ptrdiff_t>(i - 4000), 300,
			    text.begin() + static_cast<std::ptrdiff_t>(i));
	}
	const Bytes noise = weld_test::random_bytes(size / 8, seed + 1);
	text.insert(text.end(), noise.begin(), noise.end());
	return text;
}

std::optional<Bytes> round_trip(const Bytes &compressed, std::size_t *recipe_size = nullptr)
{
	const std::optional<deflate::Stream> stream = deflate::parse(compressed, std::uint64_t{1} << 32);
	if (!stream || stream->size != compressed.size()) {
		return std::nullopt;
	}
	const std::optional<Bytes> recipe = deflate::best_recipe(*stream);
	if (!recipe) {
		return std::nullopt;
	}
	if (recipe_size != nullptr) {
		*recipe_size = recipe->size();
	}
	return deflate::rebuild(stream->plain, *recipe);
}

TEST(Deflate, ZlibStreamsOfEveryLevelComeBackWithNothingRecorded)
{
	for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{100}, std::size_t{300'000}}) {
		const Bytes data = sample(size, 7);
		for (int level = 1; level <= 9; ++level) {
			const Bytes compressed = zlib_deflate(data, level);
			std::size_t recipe = 0;
			const std::optional<Bytes> rebuilt = round_trip(compressed, &recipe);
			ASSERT_TRUE(rebuilt.has_value()) << size << " " << level;
			EXPECT_EQ(rebuilt.value_or(Bytes{}), compressed) << size << " " << level;
			// The level, no token or block departures, the tail bits and no checkpoints.
			EXPECT_EQ(recipe, 5U) << size << " " << level;
		}
	}
}

TEST(Deflate, StreamsZlibMakesOtherwiseComeBackExactly)
{
	const Bytes data = sample(200'000, 9);
	const std::vector<Bytes> streams = {
		zlib_deflate(data, 6, 9),
		zlib_deflate(data, 6, 4),
		zlib_deflate(data, 0),
		zlib_deflate(data, 6, 8, Z_SYNC_FLUSH, 5000),
		zlib_deflate(data, 9, 8, Z_FULL_FLUSH, 30'000),
		zlib_deflate(data, 6, 8, Z_NO_FLUSH, std::size_t{1} << 30, Z_FILTERED),
		zlib_deflate(data, 6, 8, Z_NO_FLUSH, std::size_t{1} << 30, Z_HUFFMAN_ONLY),
		zlib_deflate(data, 6, 8, Z_NO_FLUSH, std::size_t{1} << 30, Z_RLE),
		zlib_deflate(data, 6, 8, Z_NO_FLUSH, std::size_t{1} << 30, Z_FIXED),
	};
	for (std::size_t i = 0; i < streams.size(); ++i) {
		const std::optional<Bytes> rebuilt = round_trip(streams[i]);
		ASSERT_TRUE(rebuilt.has_value()) << i;
		EXPECT_EQ(rebuilt.value_or(Bytes{}), streams[i]) << i;
	}
}

TEST(Deflate, ConsecutiveCorrectionsPreserveTheDynamicHeader)
{
	// A dynamic block of fifteen literal 'a' bytes. At level six the predictor keeps offering
	// a match until fewer than three bytes remain.
	const Bytes encoded{std::byte{5},   std::byte{193}, std::byte{129}, std::byte{},    std::byte{},
			    std::byte{},    std::byte{},    std::byte{},    std::byte{144}, std::byte{86},
			    std::byte{255}, std::byte{19},  std::byte{},    std::byte{},    std::byte{4}};
	const auto stream = deflate::parse(encoded, 15);
	if (!stream) {
		FAIL() << "The literal-only dynamic block did not parse";
	}
	Bytes expected{std::byte{6}, std::byte{11}, std::byte{2}};
	expected.resize(27);
	EXPECT_EQ(deflate::make_recipe(*stream, 6), expected);
	EXPECT_EQ(deflate::rebuild(stream->plain, expected), encoded);
}

TEST(Deflate, LongStreamsRebuildInPiecesInAnyOrder)
{
	const Bytes data = sample(2'500'000, 11);
	const Bytes compressed = zlib_deflate(data, 6);
	const std::optional<deflate::Stream> parsed = deflate::parse(compressed, std::uint64_t{1} << 32);
	ASSERT_TRUE(parsed.has_value());
	const std::optional<Bytes> recipe = parsed ? deflate::make_recipe(*parsed, 6) : std::nullopt;
	ASSERT_TRUE(recipe.has_value());
	if (!parsed || !recipe) {
		return;
	}
	const Bytes window = deflate::padded(parsed->plain);
	deflate::Rebuild rebuild(window, *recipe);
	ASSERT_TRUE(rebuild.valid());
	EXPECT_GE(rebuild.pieces(), 2U);
	for (std::size_t i = rebuild.pieces(); i-- > 0;) {
		rebuild.run(i);
	}
	const std::optional<Bytes> rebuilt = rebuild.join();
	ASSERT_TRUE(rebuilt.has_value());
	EXPECT_EQ(rebuilt.value_or(Bytes{}), compressed);
}

// A recipe's first byte from 10 to 255 names a baseline that later readers may define, so its stream is unsupported
// rather than invalid; contract() reports the first stream, in order, that it cannot rebuild.
TEST(Deflate, ReservedBaselinesAreUnsupported)
{
	const Bytes data = sample(20'000, 5);
	const Bytes compressed = zlib_deflate(data, 6);
	const std::optional<deflate::Stream> parsed = deflate::parse(compressed, std::uint64_t{1} << 32);
	ASSERT_TRUE(parsed.has_value());
	const std::optional<Bytes> recipe = parsed ? deflate::make_recipe(*parsed, 6) : std::nullopt;
	ASSERT_TRUE(recipe.has_value());
	if (!parsed || !recipe) {
		return;
	}
	const auto with_first = [&](unsigned first) {
		Bytes changed = *recipe;
		changed[0] = static_cast<std::byte>(first);
		return changed;
	};
	const Bytes window = deflate::padded(parsed->plain);
	for (const unsigned first : {10U, 128U, 255U}) {
		const deflate::Rebuild rebuild(window, with_first(first));
		EXPECT_FALSE(rebuild.valid()) << first;
		EXPECT_TRUE(rebuild.reserved()) << first;
	}
	const deflate::Rebuild zero(window, with_first(0));
	EXPECT_FALSE(zero.valid());
	EXPECT_FALSE(zero.reserved());
	EXPECT_EQ(deflate::check_recipe(*recipe, data.size()), deflate::RecipeKind::kValid);
	EXPECT_EQ(deflate::check_recipe(with_first(0), data.size()), deflate::RecipeKind::kMalformed);
	// The first byte comes before the limits of baselines 1 to 9.
	constexpr std::uint64_t kTooLong = std::uint64_t{1} << 31U;
	EXPECT_EQ(deflate::check_recipe(*recipe, kTooLong), deflate::RecipeKind::kMalformed);
	EXPECT_EQ(deflate::check_recipe(with_first(10), kTooLong), deflate::RecipeKind::kReserved);

	weld::detail::TransformPlan plan;
	plan.news = {{.offset = 0, .compressed = compressed.size(), .plain = data.size(), .recipe = recipe->size()},
		     {.offset = compressed.size(),
		      .compressed = compressed.size(),
		      .plain = data.size(),
		      .recipe = recipe->size()}};
	plan.recipe_size = 2 * recipe->size();
	plan.new_plain_size = 2 * data.size();
	Bytes windows = window;
	windows.insert(windows.end(), window.begin(), window.end());
	Bytes new_data(2 * compressed.size());
	const auto contract = [&](unsigned first, unsigned second) {
		Bytes recipes = with_first(first);
		const Bytes next = with_first(second);
		recipes.insert(recipes.end(), next.begin(), next.end());
		return weld::detail::contract(windows, plan, recipes, new_data);
	};
	EXPECT_TRUE(contract(6, 6).has_value());
	Bytes twice = compressed;
	twice.insert(twice.end(), compressed.begin(), compressed.end());
	EXPECT_EQ(new_data, twice);
	EXPECT_EQ(contract(6, 10), std::unexpected(weld::ErrorCode::kUnsupported));
	EXPECT_EQ(contract(10, 0), std::unexpected(weld::ErrorCode::kUnsupported));
	EXPECT_EQ(contract(0, 10), std::unexpected(weld::ErrorCode::kInvalidPatch));
	const auto check = [&](unsigned first, unsigned second) {
		Bytes recipes = with_first(first);
		const Bytes next = with_first(second);
		recipes.insert(recipes.end(), next.begin(), next.end());
		return weld::detail::check_recipes(plan, recipes);
	};
	EXPECT_TRUE(check(6, 6).has_value());
	EXPECT_EQ(check(6, 10), std::unexpected(weld::ErrorCode::kUnsupported));
	EXPECT_EQ(check(0, 10), std::unexpected(weld::ErrorCode::kInvalidPatch));
}

TEST(Deflate, InflateFillsExactlyOrFails)
{
	const Bytes data = sample(50'000, 3);
	Bytes compressed = zlib_deflate(data, 6);
	Bytes out(data.size());
	ASSERT_TRUE(deflate::inflate(compressed, out));
	EXPECT_EQ(out, data);
	Bytes shorter(data.size() - 1);
	EXPECT_FALSE(deflate::inflate(compressed, shorter));
	Bytes longer(data.size() + 1);
	EXPECT_FALSE(deflate::inflate(compressed, longer));
	compressed.push_back(std::byte{0});
	EXPECT_FALSE(deflate::inflate(compressed, out));
	compressed.pop_back();
	compressed.pop_back();
	EXPECT_FALSE(deflate::inflate(compressed, out));
	EXPECT_FALSE(deflate::parse(compressed, std::uint64_t{1} << 32).has_value());
	EXPECT_FALSE(deflate::parse(zlib_deflate(data, 6), data.size() - 1).has_value());
}

TEST(Deflate, BadRecipesAreRefused)
{
	const Bytes data = sample(20'000, 4);
	const Bytes compressed = zlib_deflate(data, 6);
	const std::optional<deflate::Stream> parsed = deflate::parse(compressed, std::uint64_t{1} << 32);
	ASSERT_TRUE(parsed.has_value());
	const std::optional<Bytes> made = parsed ? deflate::make_recipe(*parsed, 6) : std::nullopt;
	ASSERT_TRUE(made.has_value());
	if (!parsed || !made) {
		return;
	}
	const Bytes &plain = parsed->plain;
	const Bytes &recipe = *made;
	for (std::size_t cut = 0; cut < recipe.size(); ++cut) {
		EXPECT_FALSE(deflate::rebuild(plain, std::span(recipe).first(cut)).has_value()) << cut;
	}
	Bytes level = recipe;
	level[0] = std::byte{10};
	EXPECT_FALSE(deflate::rebuild(plain, level).has_value());
	for (std::uint32_t seed = 0; seed < 200; ++seed) {
		Bytes noise = weld_test::random_bytes(1 + (seed % 40), seed);
		noise[0] = std::byte{6};
		// Any outcome but a crash will do: the patch's hash check catches a stream that comes out wrong.
		static_cast<void>(deflate::rebuild(plain, noise));
	}
}

// A fixed-code block of literals: one block, the last.
Bytes fixed_literals(const Bytes &plain)
{
	Bytes out;
	std::uint32_t buffer = 0;
	unsigned held = 0;
	const auto bits = [&](std::uint32_t value, unsigned count) {
		buffer |= value << held;
		held += count;
		while (held >= 8) {
			out.push_back(static_cast<std::byte>(buffer & 0xFFU));
			buffer >>= 8U;
			held -= 8;
		}
	};
	// Huffman codes go out from their top bit.
	const auto code = [&](std::uint32_t value, unsigned count) {
		for (unsigned i = count; i-- > 0;) {
			bits((value >> i) & 1U, 1);
		}
	};
	bits(1, 1);
	bits(1, 2);
	for (const std::byte b : plain) {
		const auto v = std::to_integer<std::uint32_t>(b);
		if (v < 144) {
			code(0x30 + v, 8);
		} else {
			code(0x190 + v - 144, 9);
		}
	}
	code(0, 7);
	if (held != 0) {
		out.push_back(static_cast<std::byte>(buffer & 0xFFU));
	}
	return out;
}

// A block holds at most kMaxBlockTokens tokens, which bounds what rebuilding one holds: a stream with a longer block
// gets no recipe, and a recipe that makes one does not rebuild.
TEST(Deflate, BlocksOfMoreThanTheMostTokensAreRefused)
{
	const auto most = static_cast<std::size_t>(deflate::kMaxBlockTokens);
	const Bytes plain = weld_test::random_bytes(most + 1000, 21);
	const Bytes compressed = fixed_literals(plain);
	Bytes inflated(plain.size());
	ASSERT_TRUE(deflate::inflate(compressed, inflated));
	ASSERT_EQ(inflated, plain);
	const std::optional<deflate::Stream> parsed = deflate::parse(compressed, std::uint64_t{1} << 32);
	ASSERT_TRUE(parsed.has_value());
	EXPECT_EQ(parsed ? parsed->blocks.front().count : 0U, plain.size());
	EXPECT_FALSE(parsed && deflate::make_recipe(*parsed, 6).has_value());
	EXPECT_EQ(round_trip(fixed_literals(Bytes(plain.begin(), plain.begin() + static_cast<std::ptrdiff_t>(most)))),
		  fixed_literals(Bytes(plain.begin(), plain.begin() + static_cast<std::ptrdiff_t>(most))));

	// Level 1, no token fixes, one block fix ending the first block after count tokens and coding it with the fixed
	// codes, no tail bits and no checkpoints.
	const auto recipe = [](std::uint64_t count) {
		Bytes r{std::byte{1}, std::byte{0}, std::byte{1}, std::byte{0}, std::byte{1U | (1U << 2U)}};
		for (; count >= 0x80; count >>= 7U) {
			r.push_back(static_cast<std::byte>((count & 0x7FU) | 0x80U));
		}
		r.push_back(static_cast<std::byte>(count));
		r.push_back(std::byte{0});
		r.push_back(std::byte{0});
		return r;
	};
	const std::optional<Bytes> at_most = deflate::rebuild(plain, recipe(most));
	ASSERT_TRUE(at_most.has_value());
	Bytes back(plain.size());
	EXPECT_TRUE(at_most && deflate::inflate(*at_most, back) && back == plain);
	EXPECT_FALSE(deflate::rebuild(plain, recipe(most + 1)).has_value());
}

// The pieces of a stream share one budget of bytes, so a recipe that makes more than its stream's bytes stops once the
// budget runs out.
TEST(Deflate, ContractStopsPiecesThatWriteMoreThanTheStreams)
{
	const Bytes data = weld_test::random_bytes(400'000, 8);
	const Bytes compressed = zlib_deflate(data, 1);
	ASSERT_GT(compressed.size(), 2 * deflate::kOutputChunk);
	const Bytes recipe{std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
	weld::detail::TransformPlan plan;
	plan.news = {{.offset = 0, .compressed = compressed.size(), .plain = data.size(), .recipe = recipe.size()}};
	plan.recipe_size = recipe.size();
	plan.new_plain_size = data.size();
	const Bytes windows = deflate::padded(data);
	Bytes new_data(compressed.size());
	ASSERT_TRUE(weld::detail::contract(windows, plan, recipe, new_data).has_value());
	EXPECT_EQ(new_data, compressed);
	plan.news.front().compressed = compressed.size() - deflate::kOutputChunk - 1;
	Bytes shorter(plan.news.front().compressed);
	EXPECT_EQ(weld::detail::contract(windows, plan, recipe, shorter),
		  std::unexpected(weld::ErrorCode::kInvalidPatch));
}

} // namespace
