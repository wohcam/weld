#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "fixture_data.hpp"
#include "format/format.hpp"
#include "transform/deflate.hpp"
#include "transform/transform.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

// How many token fixes, block fixes and checkpoints a recipe of stream rules 1 holds.
struct RecipeShape {
	std::uint64_t token_fixes = 0;
	std::uint64_t block_fixes = 0;
	std::uint64_t checkpoints = 0;
};

RecipeShape shape_of(std::span<const std::byte> recipe)
{
	std::size_t at = 1;
	const auto byte = [&] {
		return std::to_integer<unsigned>(recipe[at++]);
	};
	const auto uleb = [&] {
		std::uint64_t value = 0;
		for (unsigned shift = 0;; shift += 7) {
			const unsigned b = byte();
			value |= std::uint64_t{b & 0x7FU} << shift;
			if ((b & 0x80U) == 0) {
				return value;
			}
		}
	};
	RecipeShape shape;
	shape.token_fixes = uleb();
	for (std::uint64_t i = 0; i < shape.token_fixes; ++i) {
		uleb();
		if (uleb() != 0) {
			uleb();
		}
	}
	shape.block_fixes = uleb();
	for (std::uint64_t i = 0; i < shape.block_fixes; ++i) {
		uleb();
		const unsigned kind = byte();
		if ((kind & 3U) == 1 || (kind & 3U) == 2) {
			uleb();
		}
		if (((kind >> 2U) & 3U) == 2) {
			at += static_cast<std::size_t>(uleb());
		}
	}
	byte();
	shape.checkpoints = uleb();
	return shape;
}

TEST(DataPairs, ReadsFrozenVersionOne)
{
	for (const auto &fixture : weld_test::kFixtures) {
		SCOPED_TRACE(fixture.patch);
		const auto patch = weld_test::read_fixture(fixture.patch);
		const auto info = weld::inspect(patch);
		ASSERT_TRUE(info) << info.error().detail;
		EXPECT_EQ(info->version, 1U);
		const bool executable = fixture.format != weld::ExecutableFormat::kNone;
		EXPECT_EQ(info->executable_aware, executable);
		EXPECT_EQ(info->executable_rules, executable ? 1U : 0U);
		EXPECT_EQ(info->executable_format, fixture.format);
		EXPECT_EQ(info->instruction_set, fixture.instruction_set);
		if (executable) {
			EXPECT_GT(info->changed_fields, 0U);
			EXPECT_EQ(info->executable_elements > 1, fixture.elements);
		}
		EXPECT_EQ(info->compressed_streams > 0, fixture.streams);
		const auto rebuilt = weld::apply(weld_test::read_fixture(fixture.old_file), patch);
		ASSERT_TRUE(rebuilt) << rebuilt.error().detail;
		EXPECT_EQ(*rebuilt, weld_test::read_fixture(fixture.new_file));
	}
}

// The recipes pair's patch codes its streams with recipes that hold every kind of record, as the differ makes them.
TEST(DataPairs, FrozenRecipesHoldFixesAndCheckpoints)
{
	const std::vector<std::byte> new_data = weld_test::read_fixture("recipes.new");
	const std::vector<weld::detail::FoundStream> streams =
		weld::detail::find_streams(new_data, std::uint64_t{1} << 30);
	ASSERT_EQ(streams.size(), 2U);
	RecipeShape total;
	for (const weld::detail::FoundStream &found : streams) {
		namespace deflate = weld::detail::deflate;
		const std::optional<deflate::Stream> stream =
			deflate::parse(std::span(new_data).subspan(found.offset), found.plain);
		ASSERT_TRUE(stream.has_value());
		if (!stream) {
			return;
		}
		const std::vector<std::byte> recipe = deflate::best_recipe(*stream).value_or(std::vector<std::byte>{});
		ASSERT_FALSE(recipe.empty());
		const RecipeShape shape = shape_of(recipe);
		total.token_fixes += shape.token_fixes;
		total.block_fixes += shape.block_fixes;
		total.checkpoints += shape.checkpoints;
	}
	EXPECT_GT(total.token_fixes, 0U);
	EXPECT_GT(total.block_fixes, 0U);
	EXPECT_GT(total.checkpoints, 0U);
	EXPECT_EQ(weld::inspect(weld_test::read_fixture("recipes.weld"))->compressed_streams, 2U);
}

std::uint64_t table_entries_of(const std::vector<std::byte> &patch)
{
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource source{patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(source), buffer);
	const std::expected<weld::detail::Header, weld::Error> header = weld::detail::decode_header(input);
	return header ? header->exe.table_entries : 0;
}

// CIE and FDE records of an .eh_frame range, up to its zero terminator.
std::pair<std::uint64_t, std::uint64_t> eh_records(std::span<const std::byte> file, weld::detail::Range range)
{
	std::uint64_t cies = 0;
	std::uint64_t fdes = 0;
	for (std::uint64_t at = range.offset; at + 8 <= range.offset + range.size;) {
		const std::uint64_t length = weld::detail::load_le(file, at, 4);
		if (length == 0) {
			break;
		}
		++(weld::detail::load_le(file, at + 4, 4) == 0 ? cies : fdes);
		at += 4 + length;
	}
	return {cies, fdes};
}

// table_entries as the appendix counts it, pinned for one frozen patch of each executable format, and worked out from
// the old file for an x86-64 PE file, which counts each function entry twice, and an ARM64 ELF file, which counts
// nothing per pc_begin.
TEST(DataPairs, TableEntriesAreCountedAsTheAppendixSays)
{
	constexpr std::pair<std::string_view, std::uint64_t> kPinned[] = {
		{"exe/pe-shifted.weld", 285},
		{"exe/elf-pie-shifted.weld", 272},
		{"exe/elf-exec-shifted.weld", 135},
		{"exe/arm64-pe-shifted.weld", 252},
		{"exe/arm64-elf-pie-shifted.weld", 239},
		{"exe/arm64-macho-chained-shifted.weld", 247},
		{"exe/macho-shifted.weld", 158},
		{"exe/universal-shifted.weld", 151},
		{"exe/x86-pe-shifted.weld", 972},
		{"exe/x86-elf-pie-shifted.weld", 277},
		{"exe/arm-elf-pie-shifted.weld", 204},
		{"exe/riscv64-elf-pie-shifted.weld", 246},
		{"exe/wasm-inserted.weld", 70},
		{"exe/dex-shifted.weld", 128},
		{"exe/cil-shifted.weld", 485},
	};
	for (const auto &[patch, entries] : kPinned) {
		EXPECT_EQ(table_entries_of(weld_test::read_fixture(patch)), entries) << patch;
	}
	const std::vector<std::byte> pe = weld_test::read_fixture("exe/pe-base.exe");
	const auto pe_image = weld::detail::parse_image(pe);
	ASSERT_TRUE(pe_image.has_value());
	const std::uint64_t places = pe_image->relocated.size();
	const std::uint64_t entries = pe_image->pdata.size / 12;
	EXPECT_GT(entries, 0U);
	EXPECT_GT(pe_image->base_relocations.size, 0U);
	EXPECT_EQ(table_entries_of(weld_test::read_fixture("exe/pe-shifted.weld")),
		  (5 * weld::detail::load_le(pe, weld::detail::load_le(pe, 0x3C, 4) + 6, 2)) + 2 + places +
			  (2 * entries) + places);
	const std::vector<std::byte> elf = weld_test::read_fixture("exe/arm64-elf-pie-base.elf");
	const auto elf_image = weld::detail::parse_image(elf);
	ASSERT_TRUE(elf_image.has_value());
	const auto [cies, fdes] = eh_records(elf, elf_image->eh_frame);
	EXPECT_GT(fdes, 0U);
	EXPECT_EQ(table_entries_of(weld_test::read_fixture("exe/arm64-elf-pie-shifted.weld")),
		  (5 * weld::detail::load_le(elf, 60, 2)) + (2 * weld::detail::load_le(elf, 56, 2)) +
			  elf_image->relocated.size() + (2 * cies) + fdes);
}

TEST(DataPairs, ReadsFrozenTreePatch)
{
	const fs::path data(WELD_TEST_DATA_DIR);
	const fs::path work =
		fs::path(testing::TempDir()) / ("weld-data-tree-" + std::to_string(std::random_device{}()));
	std::error_code ignored;
	fs::remove_all(work, ignored);
	fs::copy(data / "tree" / "old", work, fs::copy_options::recursive);

	const auto info = weld::inspect_tree(data / weld_test::kTreeFixture);
	ASSERT_TRUE(info) << info.error().detail;
	EXPECT_EQ(info->patch.version, 1U);
	EXPECT_GT(info->kept, 0U);
	EXPECT_GT(info->copied, 0U);
	EXPECT_GT(info->rebuilt, 0U);
	EXPECT_GT(info->removed, 0U);
	const auto applied = weld::apply_tree(work, data / weld_test::kTreeFixture);
	ASSERT_TRUE(applied) << applied.error().detail;

	std::size_t files = 0;
	for (const auto &entry : fs::recursive_directory_iterator(work)) {
		const fs::path relative = fs::relative(entry.path(), work);
		SCOPED_TRACE(relative.generic_string());
		ASSERT_TRUE(fs::exists(data / "tree" / "new" / relative));
		if (entry.is_regular_file()) {
			EXPECT_EQ(weld_test::read_fixture(fs::path("tree") / "new" / relative),
				  weld_test::read_fixture(entry.path()));
			++files;
		}
	}
	std::size_t expected = 0;
	for (const auto &entry : fs::recursive_directory_iterator(data / "tree" / "new")) {
		if (entry.is_regular_file()) {
			++expected;
		}
	}
	EXPECT_EQ(files, expected);
	fs::remove_all(work, ignored);
}

TEST(FastProfile, CompressesSmallPatchesAtHigherLevelsUnlessGivenOne)
{
	const std::vector<std::byte> text = weld_test::read_fixture("text.new");
	weld::DiffOptions options{.profile = weld::Profile::kFast};
	const auto chosen = weld::diff({}, text, options);
	options.level = 3;
	const auto given = weld::diff({}, text, options);
	ASSERT_TRUE(chosen);
	ASSERT_TRUE(given);
	EXPECT_LT(chosen->size() * 100, given->size() * 98);
}

} // namespace
