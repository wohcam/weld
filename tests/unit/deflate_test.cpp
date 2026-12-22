#include "test_data.hpp"
#include "core/parallel.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>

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
#include <string>
#include <string_view>
#include <utility>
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

void put_uleb(Bytes &out, std::uint64_t value)
{
	for (; value >= 0x80; value >>= 7U) {
		out.push_back(static_cast<std::byte>((value & 0x7FU) | 0x80U));
	}
	out.push_back(static_cast<std::byte>(value));
}

// A recipe at level whose token fixes each replace a token, `gap` tokens on from the one after the fix before, with a
// literal; no block fixes, tail bits or checkpoints.
Bytes literal_fixes(int level, const std::vector<std::uint64_t> &gaps)
{
	Bytes recipe{static_cast<std::byte>(level)};
	put_uleb(recipe, gaps.size());
	for (const std::uint64_t gap : gaps) {
		put_uleb(recipe, gap);
		put_uleb(recipe, 0);
	}
	put_uleb(recipe, 0);
	recipe.push_back(std::byte{0});
	put_uleb(recipe, 0);
	return recipe;
}

// The tokens of a stream, or none when it does not parse.
std::vector<deflate::Token> tokens_of(const std::optional<Bytes> &stream)
{
	if (!stream) {
		return {};
	}
	const std::optional<deflate::Stream> parsed = deflate::parse(*stream, std::uint64_t{1} << 32);
	return parsed ? parsed->tokens : std::vector<deflate::Token>{};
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

// On these, zlib's level 6 makes the same first tokens as level 5 and departs from it later.
TEST(Deflate, ALevelThatMatchesOnlyTheFirstTokensIsNotChosen)
{
	for (const std::uint32_t seed : {1U, 2U, 3U}) {
		const Bytes compressed = zlib_deflate(sample(300'000, seed), 5);
		std::size_t recipe = 0;
		const std::optional<Bytes> rebuilt = round_trip(compressed, &recipe);
		ASSERT_TRUE(rebuilt.has_value()) << seed;
		EXPECT_EQ(rebuilt.value_or(Bytes{}), compressed) << seed;
		EXPECT_EQ(recipe, 5U) << seed;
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

// A piece runs before the plaintext past what it needs is there.
TEST(Deflate, PiecesNeedNoMoreThanTheyState)
{
	const Bytes data = sample(4'000'000, 12);
	for (const int level : {4, 6, 9}) {
		const Bytes compressed = zlib_deflate(data, level);
		const std::optional<deflate::Stream> parsed = deflate::parse(compressed, std::uint64_t{1} << 32);
		ASSERT_TRUE(parsed.has_value());
		const std::optional<Bytes> recipe = parsed ? deflate::make_recipe(*parsed, level) : std::nullopt;
		ASSERT_TRUE(recipe.has_value());
		if (!parsed || !recipe) {
			return;
		}
		const Bytes whole = deflate::padded(parsed->plain);
		Bytes window = weld_test::random_bytes(whole.size(), 13);
		std::fill(window.end() - static_cast<std::ptrdiff_t>(deflate::kPadding), window.end(), std::byte{0});
		deflate::Rebuild rebuild(window, *recipe);
		ASSERT_GE(rebuild.pieces(), 3U);
		EXPECT_LT(rebuild.needs(0), data.size() / 2);
		std::size_t there = 0;
		for (std::size_t i = 0; i < rebuild.pieces(); ++i) {
			ASSERT_GE(rebuild.needs(i), there);
			std::copy(whole.begin() + static_cast<std::ptrdiff_t>(there),
				  whole.begin() + static_cast<std::ptrdiff_t>(rebuild.needs(i)),
				  window.begin() + static_cast<std::ptrdiff_t>(there));
			there = rebuild.needs(i);
			rebuild.run(i);
		}
		EXPECT_EQ(there, parsed->plain.size());
		EXPECT_EQ(rebuild.join().value_or(Bytes{}), compressed) << level;
	}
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

// Recorded in sections that start inside blocks, some of them past stored blocks and overrides.
TEST(Deflate, LongStreamsOfEveryKindComeBackWhateverRecordsThem)
{
	Bytes data = sample(1'000'000, 21);
	const Bytes more = sample(1'200'000, 22);
	data.insert(data.end(), more.begin(), more.end());
	weld::detail::Workers workers(3);
	for (const Bytes &compressed :
	     {zlib_deflate(data, 6), zlib_deflate(data, 4, 9), zlib_deflate(data, 5, 8, Z_SYNC_FLUSH, 300'000),
	      zlib_deflate(data, 5, 8, Z_NO_FLUSH, std::size_t{1} << 30, Z_FILTERED)}) {
		const std::optional<deflate::Stream> stream = deflate::parse(compressed, std::uint64_t{1} << 32);
		ASSERT_TRUE(stream.has_value());
		if (!stream) {
			return;
		}
		const Bytes recipe = deflate::best_recipe(*stream).value_or(Bytes{});
		EXPECT_EQ(deflate::best_recipe(*stream, &workers), recipe);
		EXPECT_TRUE(deflate::rebuild(stream->plain, recipe) == compressed);
	}
}

// What a Contractor writes for new' in one piece, or its error.
std::expected<Bytes, weld::ErrorCode> contract(const weld::detail::TransformPlan &plan,
					       std::span<const std::byte> recipes, std::span<const std::byte> new_prime)
{
	Bytes out;
	auto write = [&](std::span<const std::byte> data) {
		out.insert(out.end(), data.begin(), data.end());
		return true;
	};
	weld::detail::Contractor contractor(plan, recipes, weld::detail::writer(write));
	if (contractor.write(new_prime)) {
		contractor.finish();
	}
	if (contractor.failed()) {
		return std::unexpected(contractor.error());
	}
	return out;
}

// A recipe's first byte from 10 to 255 names a baseline that later readers may define, so its stream is unsupported
// rather than invalid; a Contractor reports the first stream, in order, that it cannot rebuild.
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
	Bytes new_prime = data;
	new_prime.insert(new_prime.end(), data.begin(), data.end());
	const auto contract_with = [&](unsigned first, unsigned second) {
		Bytes recipes = with_first(first);
		const Bytes next = with_first(second);
		recipes.insert(recipes.end(), next.begin(), next.end());
		return contract(plan, recipes, new_prime);
	};
	Bytes twice = compressed;
	twice.insert(twice.end(), compressed.begin(), compressed.end());
	EXPECT_EQ(contract_with(6, 6), twice);
	EXPECT_EQ(contract_with(6, 10), std::unexpected(weld::ErrorCode::kUnsupported));
	EXPECT_EQ(contract_with(10, 0), std::unexpected(weld::ErrorCode::kUnsupported));
	EXPECT_EQ(contract_with(0, 10), std::unexpected(weld::ErrorCode::kInvalidPatch));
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

// A token fix's gap counts the tokens deflate emits between it and the fix before: the first fix replaces token gap,
// and each later one token p + 1 + gap, where p is the token the fix before replaced.
TEST(Deflate, ATokenFixGapCountsFromTheTokenAfterTheFixBefore)
{
	const Bytes data = sample(20'000, 9);
	const std::vector<deflate::Token> zlib = tokens_of(zlib_deflate(data, 6));
	const auto match_from = [](const std::vector<deflate::Token> &tokens, std::size_t from) {
		std::size_t i = from;
		while (i < tokens.size() && tokens[i].length == 0) {
			++i;
		}
		return i;
	};
	const std::size_t first = match_from(zlib, 10);
	ASSERT_LT(first, zlib.size());
	const std::vector<deflate::Token> one = tokens_of(deflate::rebuild(data, literal_fixes(6, {first})));
	ASSERT_GT(one.size(), first);
	EXPECT_EQ(one[first], deflate::Token{});
	EXPECT_TRUE(std::equal(zlib.begin(), zlib.begin() + static_cast<std::ptrdiff_t>(first), one.begin()));
	const std::size_t second = match_from(one, first + 1);
	ASSERT_LT(second, one.size());
	const std::vector<deflate::Token> two =
		tokens_of(deflate::rebuild(data, literal_fixes(6, {first, second - first - 1})));
	ASSERT_GT(two.size(), second);
	EXPECT_EQ(two[second], deflate::Token{});
	EXPECT_TRUE(std::equal(one.begin(), one.begin() + static_cast<std::ptrdiff_t>(second), two.begin()));
}

// Every recipe ends with its count of checkpoints, which at levels 1 to 3 is 0.
TEST(Deflate, TheCheckpointCountIsAlwaysThereAndZeroAtTheFastLevels)
{
	const Bytes data = sample(20'000, 10);
	for (const int level : {1, 3, 4}) {
		const Bytes recipe = literal_fixes(level, {});
		EXPECT_EQ(deflate::rebuild(data, recipe), zlib_deflate(data, level)) << level;
		EXPECT_FALSE(deflate::rebuild(data, std::span(recipe).first(recipe.size() - 1)).has_value()) << level;
	}
	Bytes one = literal_fixes(1, {});
	one.back() = std::byte{1};
	for (const unsigned field : {1U, 0U, 0U, 0U, 0U, 0U, 1U, 1U}) {
		one.push_back(static_cast<std::byte>(field));
	}
	EXPECT_FALSE(deflate::rebuild(data, one).has_value());
}

// A block fix that ends a block after a count of plaintext bytes cuts the token that would cross that end, and deflate
// goes on after the cut token as after a token fix; a token fix is never cut, so one that crosses the end is refused.
TEST(Deflate, ABlockEndingAfterBytesCutsATokenAndFollowsItAsAFix)
{
	const Bytes data = sample(20'000, 11);
	const std::vector<deflate::Token> zlib = tokens_of(zlib_deflate(data, 1));
	std::uint64_t at = 0;
	std::size_t crossing = 0;
	while (crossing < zlib.size() && (at < 1000 || zlib[crossing].length < 6)) {
		at += std::max<std::uint64_t>(zlib[crossing].length, 1);
		++crossing;
	}
	ASSERT_LT(crossing, zlib.size());
	const std::uint64_t end = at + 4;
	const auto recipe = [](const std::vector<std::pair<std::uint64_t, deflate::Token>> &fixes, unsigned kind,
			       std::uint64_t value) {
		Bytes r{std::byte{1}};
		put_uleb(r, fixes.size());
		for (const auto &[gap, token] : fixes) {
			put_uleb(r, gap);
			put_uleb(r, token.length);
			if (token.length != 0) {
				put_uleb(r, token.distance - 1U);
			}
		}
		put_uleb(r, 1);
		put_uleb(r, 0);
		r.push_back(static_cast<std::byte>(kind | (1U << 2U)));
		put_uleb(r, value);
		r.push_back(std::byte{0});
		put_uleb(r, 0);
		return r;
	};
	const std::optional<Bytes> by_bytes = deflate::rebuild(data, recipe({}, 2, end));
	ASSERT_TRUE(by_bytes.has_value());
	const std::vector<deflate::Token> cut = tokens_of(by_bytes);
	ASSERT_GT(cut.size(), crossing);
	const deflate::Token expected{.length = 4, .distance = zlib[crossing].distance};
	EXPECT_EQ(cut[crossing], expected);
	EXPECT_TRUE(std::equal(zlib.begin(), zlib.begin() + static_cast<std::ptrdiff_t>(crossing), cut.begin()));
	EXPECT_EQ(deflate::rebuild(data, recipe({{crossing, expected}}, 1, crossing + 1)), by_bytes);
	EXPECT_FALSE(deflate::rebuild(data, recipe({{crossing, zlib[crossing]}}, 2, end)).has_value());

	// Also where the fix runs to the end of the plaintext: the last token, a match, crosses an end inside it.
	Bytes tail = weld_test::random_bytes(5000, 41, 12);
	tail.insert(tail.end(), tail.begin() + 100, tail.begin() + 140);
	const std::vector<deflate::Token> tail_zlib = tokens_of(zlib_deflate(tail, 1));
	ASSERT_FALSE(tail_zlib.empty());
	const deflate::Token last = tail_zlib.back();
	ASSERT_GE(last.length, 10U);
	const std::uint64_t last_end = tail.size() - last.length + 5;
	EXPECT_FALSE(deflate::rebuild(tail, recipe({{tail_zlib.size() - 1, last}}, 2, last_end)).has_value());
}

// A checkpoint's emissions and blocks, each counted from the checkpoint before, are at most plain_size, as are the
// count of checkpoints and the checkpoint's own position; bit 1 of its flags needs a position before the end.
TEST(Deflate, CheckpointCountsStayWithinThePlaintext)
{
	constexpr std::uint64_t kPlain = 20'000;
	const auto recipe = [](std::uint64_t step, unsigned flags, std::uint64_t emissions, std::uint64_t blocks) {
		Bytes r{std::byte{6}};
		put_uleb(r, 0);
		put_uleb(r, 0);
		r.push_back(std::byte{0});
		put_uleb(r, 1);
		for (const std::uint64_t field : {step, std::uint64_t{0}}) {
			put_uleb(r, field);
		}
		r.push_back(static_cast<std::byte>(flags));
		for (const std::uint64_t field :
		     {std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, emissions, blocks}) {
			put_uleb(r, field);
		}
		return r;
	};
	EXPECT_EQ(deflate::check_recipe(recipe(1000, 0, kPlain, kPlain), kPlain), deflate::RecipeKind::kValid);
	EXPECT_EQ(deflate::check_recipe(recipe(1000, 0, kPlain + 1, kPlain), kPlain), deflate::RecipeKind::kMalformed);
	EXPECT_EQ(deflate::check_recipe(recipe(1000, 0, kPlain, kPlain + 1), kPlain), deflate::RecipeKind::kMalformed);
	EXPECT_EQ(deflate::check_recipe(recipe(kPlain, 0, 1, 1), kPlain), deflate::RecipeKind::kValid);
	EXPECT_EQ(deflate::check_recipe(recipe(kPlain + 1, 0, 1, 1), kPlain), deflate::RecipeKind::kMalformed);
	EXPECT_EQ(deflate::check_recipe(recipe(kPlain, 2, 1, 1), kPlain), deflate::RecipeKind::kMalformed);
	EXPECT_EQ(deflate::check_recipe(recipe(kPlain - 1, 2, 1, 1), kPlain), deflate::RecipeKind::kValid);
}

// A token fix that names the token deflate emits there anyway makes the recipe invalid, so that a stream has one
// recipe: a literal fix of a literal, at a fast and at a slow level.
TEST(Deflate, AFixOfTheTokenDeflateEmitsIsRefused)
{
	const Bytes data = sample(20'000, 12);
	for (const int level : {1, 6}) {
		const std::vector<deflate::Token> zlib = tokens_of(zlib_deflate(data, level));
		std::size_t literal = 10;
		while (literal < zlib.size() && zlib[literal].length != 0) {
			++literal;
		}
		std::size_t match = 10;
		while (match < zlib.size() && zlib[match].length == 0) {
			++match;
		}
		ASSERT_LT(std::max(literal, match), zlib.size()) << level;
		EXPECT_FALSE(deflate::rebuild(data, literal_fixes(level, {literal})).has_value()) << level;
		EXPECT_TRUE(deflate::rebuild(data, literal_fixes(level, {match})).has_value()) << level;
	}
}

// The bits after the last block are the low bits of tail, and its other bits are 0.
TEST(Deflate, TailBitsPastTheLastByteAreRefused)
{
	const Bytes data = sample(20'000, 13);
	Bytes recipe = literal_fixes(6, {});
	ASSERT_TRUE(deflate::rebuild(data, recipe).has_value());
	// The padding is the first bit of tail that the recipe cannot set; it is under 8 bits.
	unsigned room = 0;
	for (; room < 8; ++room) {
		recipe[recipe.size() - 2] = static_cast<std::byte>(1U << room);
		if (!deflate::rebuild(data, recipe).has_value()) {
			break;
		}
	}
	ASSERT_LT(room, 8U);
	for (unsigned bit = 0; bit < 8; ++bit) {
		recipe[recipe.size() - 2] = static_cast<std::byte>(1U << bit);
		EXPECT_EQ(deflate::rebuild(data, recipe).has_value(), bit < room) << bit;
	}
}

// Where each field of each checkpoint of a recipe starts, and its value.
std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> checkpoint_fields(const Bytes &recipe)
{
	std::size_t at = 1;
	const auto uleb = [&] {
		std::uint64_t value = 0;
		for (unsigned shift = 0;; shift += 7) {
			const auto b = std::to_integer<unsigned>(recipe.at(at++));
			value |= std::uint64_t{b & 0x7FU} << shift;
			if ((b & 0x80U) == 0) {
				return value;
			}
		}
	};
	for (std::uint64_t i = 0, fixes = uleb(); i < fixes; ++i) {
		uleb();
		if (uleb() != 0) {
			uleb();
		}
	}
	for (std::uint64_t i = 0, fixes = uleb(); i < fixes; ++i) {
		uleb();
		const auto kind = std::to_integer<unsigned>(recipe.at(at++));
		if ((kind & 3U) == 1 || (kind & 3U) == 2) {
			uleb();
		}
		if (((kind >> 2U) & 3U) == 2) {
			at += static_cast<std::size_t>(uleb());
		}
	}
	++at;
	std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> checkpoints(static_cast<std::size_t>(uleb()));
	for (auto &fields : checkpoints) {
		for (unsigned f = 0; f < 8; ++f) {
			const std::size_t start = at;
			fields.emplace_back(start, f == 2 ? std::to_integer<unsigned>(recipe.at(at++)) : uleb());
		}
	}
	return checkpoints;
}

// A piece that reaches a checkpoint compares every field the checkpoint states with its own state, so a checkpoint
// whose pending match starts elsewhere than deflate's is refused even where no match is pending and the bytes would
// come out the same.
TEST(Deflate, APieceComparesEveryFieldOfTheCheckpointItReaches)
{
	const Bytes data = sample(2'500'000, 14);
	const std::optional<deflate::Stream> parsed = deflate::parse(zlib_deflate(data, 6), std::uint64_t{1} << 32);
	ASSERT_TRUE(parsed.has_value());
	const Bytes recipe = parsed ? deflate::make_recipe(*parsed, 6).value_or(Bytes{}) : Bytes{};
	ASSERT_FALSE(recipe.empty());
	ASSERT_EQ(deflate::rebuild(data, recipe), zlib_deflate(data, 6));
	std::uint64_t position = 0;
	bool changed = false;
	for (const auto &fields : checkpoint_fields(recipe)) {
		position += fields[0].second;
		// Field 3 is the pending match's length and field 4 how far back it starts.
		if (fields[3].second >= 3 || fields[4].second >= position) {
			continue;
		}
		Bytes other(recipe.begin(), recipe.begin() + static_cast<std::ptrdiff_t>(fields[4].first));
		put_uleb(other, fields[4].second + 1);
		other.insert(other.end(), recipe.begin() + static_cast<std::ptrdiff_t>(fields[5].first), recipe.end());
		EXPECT_FALSE(deflate::rebuild(data, other).has_value());
		changed = true;
		break;
	}
	EXPECT_TRUE(changed);
}

// One dynamic block, the last, that holds the byte 'a': its literal/length code gives 'a' and end-of-block lengths of
// `length` and every other symbol none, and its distance code the lengths `distances`. The code length code gives 18 a
// length of 1, 0 of 2, 1 of 3 and, when complete, 2 of 3.
Bytes dynamic_a(unsigned length, const std::vector<unsigned> &distances, bool complete = true)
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
	const auto code = [&](std::uint32_t value, unsigned count) {
		for (unsigned i = count; i-- > 0;) {
			bits((value >> i) & 1U, 1);
		}
	};
	bits(1, 1);
	bits(2, 2);
	bits(0, 5);
	bits(static_cast<std::uint32_t>(distances.size() - 1), 5);
	bits(15, 4);
	constexpr std::array<unsigned, 19> kOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
	std::array<unsigned, 19> lengths{};
	lengths[18] = 1;
	lengths[0] = 2;
	lengths[1] = 3;
	lengths[2] = complete ? 3 : 0;
	for (const unsigned symbol : kOrder) {
		bits(lengths.at(symbol), 3);
	}
	// Canonical codes: 18 is 0, 0 is 10, 1 is 110 and 2 is 111.
	const auto length_symbol = [&](unsigned value) {
		if (value == 0) {
			code(2, 2);
		} else {
			code(value == 1 ? 6 : 7, 3);
		}
	};
	const auto zeros = [&](unsigned count) {
		code(0, 1);
		bits(count - 11, 7);
	};
	zeros(97);
	length_symbol(length);
	zeros(138);
	zeros(20);
	length_symbol(length);
	for (const unsigned d : distances) {
		length_symbol(d);
	}
	code(0, length);
	code(1, length);
	if (held != 0) {
		out.push_back(static_cast<std::byte>(buffer & 0xFFU));
	}
	return out;
}

// Inflate refuses what zlib 1.3.1's inflate refuses, incomplete codes among them: a code length code, a
// literal/length code or a distance code with room for more codes, but for a distance code without codes and one of a
// single code of 1 bit.
TEST(Deflate, IncompleteCodesAreRefusedAsZlibRefusesThem)
{
	const auto inflates = [](const Bytes &stream) {
		Bytes out(1);
		return deflate::inflate(stream, out) && out[0] == std::byte{'a'};
	};
	EXPECT_TRUE(inflates(dynamic_a(1, {0})));
	EXPECT_TRUE(inflates(dynamic_a(1, {1})));
	EXPECT_TRUE(inflates(dynamic_a(1, {1, 1})));
	EXPECT_FALSE(inflates(dynamic_a(2, {0})));
	EXPECT_FALSE(inflates(dynamic_a(1, {2, 2})));
	EXPECT_FALSE(inflates(dynamic_a(1, {0}, false)));
	EXPECT_TRUE(deflate::parse(dynamic_a(1, {1}), 1).has_value());
	EXPECT_FALSE(deflate::parse(dynamic_a(2, {0}), 1).has_value());
}

// A rebuilt stream inflates back to its plaintext: a token fix's match repeats the bytes it copies, and a block fix's
// dynamic header gives codes that zlib's inflate accepts.
TEST(Deflate, RebuiltStreamsInflateBackToTheirPlaintext)
{
	const Bytes data = weld_test::random_bytes(5000, 51, 12);
	const std::vector<deflate::Token> zlib = tokens_of(zlib_deflate(data, 1));
	// The first token from position 100 on whose byte differs from the one before, which a match of distance 1
	// does not repeat.
	std::size_t index = 0;
	for (std::size_t at = 0; index < zlib.size(); ++index) {
		if (at >= 100 && data[at] != data[at - 1]) {
			break;
		}
		at += std::max<std::size_t>(zlib[index].length, 1);
	}
	ASSERT_LT(index, zlib.size());
	Bytes wrong{std::byte{1}};
	put_uleb(wrong, 1);
	put_uleb(wrong, index);
	put_uleb(wrong, 3);
	put_uleb(wrong, 0);
	put_uleb(wrong, 0);
	wrong.push_back(std::byte{0});
	put_uleb(wrong, 0);
	EXPECT_FALSE(deflate::rebuild(data, wrong).has_value());

	// One literal 'a' in the last block, coded with dynamic codes that give 'a' and end-of-block length bits each.
	const auto header = [](unsigned length) {
		std::vector<unsigned> numbers{0, 0, 15};
		constexpr std::array<unsigned, 19> kOrder{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
							  11, 4,  12, 3, 13, 2, 14, 1, 15};
		std::array<unsigned, 19> lengths{};
		lengths[18] = 1;
		lengths[0] = 2;
		lengths[1] = 3;
		lengths[2] = 3;
		for (const unsigned symbol : kOrder) {
			numbers.push_back(lengths.at(symbol));
		}
		numbers.insert(numbers.end(), {18, 86, length, 18, 127, 18, 9, length, 0});
		Bytes r{std::byte{1}};
		put_uleb(r, 0);
		put_uleb(r, 1);
		put_uleb(r, 0);
		r.push_back(std::byte{3U | (2U << 2U)});
		put_uleb(r, numbers.size());
		for (const unsigned n : numbers) {
			r.push_back(static_cast<std::byte>(n));
		}
		r.push_back(std::byte{0});
		put_uleb(r, 0);
		return r;
	};
	const Bytes a{std::byte{'a'}};
	const std::optional<Bytes> complete = deflate::rebuild(a, header(1));
	ASSERT_TRUE(complete.has_value());
	Bytes back(1);
	EXPECT_TRUE(complete && deflate::inflate(*complete, back) && back == a);
	EXPECT_FALSE(deflate::rebuild(a, header(2)).has_value());
}

// A block fix of kind 0 changes nothing and is refused, as is one whose end after a count of tokens or bytes the
// plaintext never reaches.
TEST(Deflate, BlockFixesThatChangeNothingOrEndPastThePlaintextAreRefused)
{
	const Bytes data = weld_test::random_bytes(5000, 61, 12);
	const auto recipe = [](unsigned kind, std::uint64_t value) {
		Bytes r{std::byte{1}};
		put_uleb(r, 0);
		put_uleb(r, 1);
		put_uleb(r, 0);
		r.push_back(static_cast<std::byte>(kind));
		if ((kind & 3U) == 1 || (kind & 3U) == 2) {
			put_uleb(r, value);
		}
		r.push_back(std::byte{0});
		put_uleb(r, 0);
		return r;
	};
	EXPECT_FALSE(deflate::rebuild(data, recipe(0, 0)).has_value());
	EXPECT_TRUE(deflate::rebuild(data, recipe(1U | (1U << 2U), 100)).has_value());
	EXPECT_TRUE(deflate::rebuild(data, recipe(2U | (1U << 2U), 1000)).has_value());
	EXPECT_FALSE(deflate::rebuild(data, recipe(1U | (1U << 2U), data.size() + 1)).has_value());
	EXPECT_FALSE(deflate::rebuild(data, recipe(2U | (1U << 2U), data.size() + 1)).has_value());
}

// Reading a recipe checks its fields, not what only rebuilding finds: a kind with bits 4 to 7 set is malformed, while
// a tail bit past the padding is found by rebuilding and does not outrank a later stream's reserved baseline.
TEST(Deflate, WhatReadingARecipeFindsAndWhatRebuildingFinds)
{
	const Bytes data = weld_test::random_bytes(5000, 71, 12);
	Bytes kind = literal_fixes(1, {});
	kind[2] = std::byte{1};
	kind.insert(kind.begin() + 3, {std::byte{0}, std::byte{0x10U | 3U}});
	EXPECT_EQ(deflate::check_recipe(kind, data.size()), deflate::RecipeKind::kMalformed);
	Bytes tail = literal_fixes(1, {});
	tail[tail.size() - 2] = std::byte{0xFF};
	EXPECT_EQ(deflate::check_recipe(tail, data.size()), deflate::RecipeKind::kValid);
	EXPECT_FALSE(deflate::rebuild(data, tail).has_value());
	Bytes reserved = literal_fixes(1, {});
	reserved[0] = std::byte{10};
	weld::detail::TransformPlan plan;
	plan.news = {{.offset = 0, .compressed = 1, .plain = data.size(), .recipe = tail.size()},
		     {.offset = 1, .compressed = 1, .plain = data.size(), .recipe = reserved.size()}};
	plan.recipe_size = tail.size() + reserved.size();
	Bytes recipes = tail;
	recipes.insert(recipes.end(), reserved.begin(), reserved.end());
	EXPECT_EQ(weld::detail::check_recipes(plan, recipes), std::unexpected(weld::ErrorCode::kUnsupported));
}

// What zlib 1.3.1's deflate makes of each input at levels 1 to 9, as CRC-32 and size; tests/data/make_zlib_levels.py
// prints this table with a Python that links zlib 1.3.1, so it does not depend on the zlib the tests link.
struct LevelOutput {
	std::uint32_t crc;
	std::size_t size;
};
struct ZlibCase {
	std::string_view input;
	std::array<LevelOutput, 9> levels;
};
constexpr ZlibCase kZlib131[] = {
	{"text.old",
	 {{{0x0FFE9793, 4692},
	   {0x9984EC39, 4653},
	   {0xFD90BC1A, 4412},
	   {0xF9A3ED42, 4302},
	   {0x24FC14CD, 4105},
	   {0xB766BF7E, 3960},
	   {0xC59ECCEA, 3952},
	   {0xE7176E2F, 3953},
	   {0xE7176E2F, 3953}}}},
	{"table.old",
	 {{{0x09A30CDE, 7793},
	   {0x5616D195, 7797},
	   {0x5616D195, 7797},
	   {0xE405C28C, 7798},
	   {0xE405C28C, 7798},
	   {0xE405C28C, 7798},
	   {0xE405C28C, 7798},
	   {0xE405C28C, 7798},
	   {0xE405C28C, 7798}}}},
	{"noise.old",
	 {{{0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389},
	   {0x785B8960, 16389}}}},
	{"bundle.new",
	 {{{0x7C151ECA, 17833},
	   {0xAB96E05E, 17666},
	   {0x5E0A69AF, 17630},
	   {0xDFF2ADC0, 17089},
	   {0xC48D3431, 16811},
	   {0xB822221A, 16774},
	   {0xC2959DD3, 16753},
	   {0xF004DFE8, 16732},
	   {0xB3EDEE10, 16729}}}},
	{"zeros",
	 {{{0x8EF52DA9, 454},
	   {0x8EF52DA9, 454},
	   {0x8EF52DA9, 454},
	   {0x27390C0E, 114},
	   {0x27390C0E, 114},
	   {0x27390C0E, 114},
	   {0x27390C0E, 114},
	   {0x27390C0E, 114},
	   {0x27390C0E, 114}}}},
	{"period251",
	 {{{0xACEA5513, 2570},
	   {0xACEA5513, 2570},
	   {0xACEA5513, 2570},
	   {0x8878C811, 1482},
	   {0x8878C811, 1482},
	   {0x8878C811, 1482},
	   {0x8878C811, 1482},
	   {0x8878C811, 1482},
	   {0x8878C811, 1482}}}},
	{"big",
	 {{{0xA2B18ADF, 679273},
	   {0x6FD589F9, 676005},
	   {0x5073453A, 671920},
	   {0x3DD13DFE, 660764},
	   {0xB080AB06, 653521},
	   {0xA9508F75, 650112},
	   {0x0C019D9B, 649630},
	   {0x13039E24, 649348},
	   {0x8DBFAD99, 649322}}}},
};

Bytes data_file(std::string_view name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

// The inputs make_zlib_levels.py names.
Bytes level_input(std::string_view name)
{
	if (name == "zeros") {
		return Bytes(100'000, std::byte{0});
	}
	if (name == "period251") {
		Bytes out(300'000);
		for (std::size_t i = 0; i < out.size(); ++i) {
			out[i] = static_cast<std::byte>(i % 251);
		}
		return out;
	}
	if (name == "big") {
		Bytes joined;
		for (const std::string_view file : {"text.old", "table.old", "noise.old", "bundle.new"}) {
			const Bytes data = data_file(file);
			joined.insert(joined.end(), data.begin(), data.end());
		}
		Bytes big;
		while (big.size() < 1'200'000) {
			big.insert(big.end(), joined.begin(), joined.end());
			const auto size = static_cast<std::uint32_t>(big.size());
			for (unsigned b = 0; b < 4; ++b) {
				big.push_back(static_cast<std::byte>((size >> (8 * b)) & 0xFFU));
			}
		}
		return big;
	}
	return data_file(name);
}

// With no fixes the re-encoder must match zlib 1.3.1 byte for byte at each compression level.
TEST(Deflate, ZlibLevelsComeOutAsZlib131MakesThem)
{
	for (const ZlibCase &c : kZlib131) {
		const Bytes input = level_input(c.input);
		ASSERT_FALSE(input.empty()) << c.input;
		for (int level = 1; level <= 9; ++level) {
			const std::optional<Bytes> made = deflate::rebuild(input, literal_fixes(level, {}));
			ASSERT_TRUE(made.has_value()) << c.input << " " << level;
			const Bytes &stream = made.value_or(Bytes{});
			const LevelOutput expected = c.levels.at(static_cast<std::size_t>(level - 1));
			EXPECT_EQ(stream.size(), expected.size) << c.input << " " << level;
			EXPECT_EQ(crc32(0, reinterpret_cast<const Bytef *>(stream.data()),
					static_cast<uInt>(stream.size())),
				  expected.crc)
				<< c.input << " " << level;
		}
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
TEST(Deflate, AContractorStopsPiecesThatWriteMoreThanTheStreams)
{
	const Bytes data = weld_test::random_bytes(400'000, 8);
	const Bytes compressed = zlib_deflate(data, 1);
	ASSERT_GT(compressed.size(), 2 * deflate::kOutputChunk);
	const Bytes recipe{std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
	weld::detail::TransformPlan plan;
	plan.news = {{.offset = 0, .compressed = compressed.size(), .plain = data.size(), .recipe = recipe.size()}};
	plan.recipe_size = recipe.size();
	plan.new_plain_size = data.size();
	EXPECT_EQ(contract(plan, recipe, data), compressed);
	plan.news.front().compressed = compressed.size() - deflate::kOutputChunk - 1;
	EXPECT_EQ(contract(plan, recipe, data), std::unexpected(weld::ErrorCode::kInvalidPatch));
}

} // namespace
