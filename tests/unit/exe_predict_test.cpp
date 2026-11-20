#include "exe_image.hpp"
#include "exe_predict.hpp"
#include "exe_references.hpp"
#include "matcher.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <span>
#include <vector>

namespace {

using weld::detail::Block;
using weld::detail::Copy;
using weld::detail::Kind;
using weld::detail::OverlayField;
using weld::detail::Reference;
using weld_test::Bytes;

Bytes read_seed(const char *name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_EXE_DIR) / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

void put32(Bytes &bytes, std::size_t at, std::uint32_t value)
{
	for (std::size_t i = 0; i < 4; ++i) {
		bytes[at + i] = static_cast<std::byte>((value >> (8 * i)) & 0xFFU);
	}
}

TEST(ExePredict, EntryCopiesAreCutAtChunkBoundaries)
{
	const std::vector<Copy> copies = {{.new_pos = 2, .old_pos = 50, .length = 3},
					  {.new_pos = 7, .old_pos = 10, .length = 12},
					  {.new_pos = 20, .old_pos = 0, .length = 4}};
	const std::vector<Copy> expected = {{.new_pos = 2, .old_pos = 50, .length = 3},
					    {.new_pos = 7, .old_pos = 10, .length = 1},
					    {.new_pos = 8, .old_pos = 11, .length = 8},
					    {.new_pos = 16, .old_pos = 19, .length = 3},
					    {.new_pos = 20, .old_pos = 0, .length = 4}};
	EXPECT_EQ(weld::detail::entry_copies(copies, 8), expected);
}

TEST(ExePredict, ProjectMovesAGapAsTheBlockBeforeIt)
{
	const std::vector<Block> map = {{.old_address = 100, .new_address = 110},
					{.old_address = 200, .new_address = 150}};
	EXPECT_EQ(weld::detail::project({}, 42), 42U);
	EXPECT_EQ(weld::detail::project(map, 0), 10U);
	EXPECT_EQ(weld::detail::project(map, 105), 115U);
	EXPECT_EQ(weld::detail::project(map, 190), 200U);
	EXPECT_EQ(weld::detail::project(map, 200), 150U);
	EXPECT_EQ(weld::detail::project(map, 1000), 950U);
}

// An image whose file offsets are its addresses, with absolute 4-byte references read from fixed places.
class Votes : public testing::Test {
protected:
	Votes()
	{
		image_.format = weld::detail::ExeFormat::kPe;
		image_.image_size = 0x10000;
		image_.address_ranges.push_back({.offset = 0, .size = 0x10000});
		image_.sections.push_back(
			{.offset = 0, .size = 0x1000, .address = 0, .memory_size = 0x1000, .allocated = true});
		new_file_.resize(0x1000);
	}

	// A field at location in old naming old_target, and the value new holds at the same place.
	void field(std::uint64_t location, std::uint64_t old_target, std::uint32_t new_target)
	{
		refs_.push_back({.location = location, .target = old_target, .kind = Kind::kPdata});
		put32(new_file_, static_cast<std::size_t>(location), new_target);
	}

	std::vector<Block> map() const
	{
		const std::vector<Copy> whole = {{.new_pos = 0, .old_pos = 0, .length = new_file_.size()}};
		return weld::detail::vote_map(image_, new_file_, refs_, whole);
	}

	weld::detail::Image image_;
	Bytes new_file_;
	std::vector<Reference> refs_;
};

TEST_F(Votes, KeepsRunsNamedTwiceAndTheLowerTargetOnATie)
{
	field(0x00, 0x2000, 0x2010);
	field(0x04, 0x2000, 0x2010);
	field(0x08, 0x2004, 0x2014);
	// Named once and alone in its run: left out.
	field(0x0C, 0x3000, 0x3100);
	// Two votes each way: the lower new target wins.
	field(0x10, 0x4000, 0x4008);
	field(0x14, 0x4000, 0x4008);
	field(0x18, 0x4000, 0x4004);
	field(0x1C, 0x4000, 0x4004);
	const std::vector<Block> expected = {{.old_address = 0x2000, .new_address = 0x2010},
					     {.old_address = 0x4000, .new_address = 0x4004}};
	EXPECT_EQ(map(), expected);
}

TEST_F(Votes, LeavesOutABlockThatMovesAsTheOneBeforeIt)
{
	field(0x00, 0x2000, 0x2010);
	field(0x04, 0x2000, 0x2010);
	// Named once and left out; the run after it then moves as the first block and adds nothing.
	field(0x08, 0x3000, 0x3100);
	field(0x0C, 0x4000, 0x4010);
	field(0x10, 0x4000, 0x4010);
	EXPECT_EQ(map(), (std::vector<Block>{{.old_address = 0x2000, .new_address = 0x2010}}));
}

TEST_F(Votes, IgnoresFieldsOutsideACopyAndInvalidTargets)
{
	field(0x00, 0x2000, 0x2010);
	field(0x04, 0x2000, 0x2010);
	// Its new target lies outside the image.
	field(0x08, 0x2000, 0x20000);
	EXPECT_EQ(map(), (std::vector<Block>{{.old_address = 0x2000, .new_address = 0x2010}}));
	const std::vector<Copy> part = {{.new_pos = 0, .old_pos = 0, .length = 6}};
	EXPECT_TRUE(weld::detail::vote_map(image_, new_file_, refs_, part).empty());
}

TEST(ExePredict, AnEmptyMapChangesNothing)
{
	for (const char *seed : {"pe/tables", "elf/pie", "elf/exec", "elf/nobits"}) {
		const Bytes old = read_seed(seed);
		const auto image = weld::detail::parse_image(old);
		ASSERT_TRUE(image) << seed;
		EXPECT_TRUE(weld::detail::predict(*image, old, {}).empty()) << seed;
	}
}

// When everything moves by the same amount, pc-relative fields keep their values and absolute ones move.
TEST(ExePredict, AUniformShiftMovesTheAbsoluteFields)
{
	const Bytes old = read_seed("pe/tables");
	const auto image = weld::detail::parse_image(old);
	ASSERT_TRUE(image);
	const std::vector<Block> map = {{.old_address = 0, .new_address = 0x10}};
	const std::vector<OverlayField> overlay = weld::detail::predict(*image, old, map);
	const std::vector<Reference> refs = weld::detail::find_references(*image, old);
	std::vector<std::uint64_t> absolute;
	for (const Reference &r : refs) {
		if (!r.pc_relative) {
			absolute.push_back(r.location);
		}
	}
	ASSERT_EQ(overlay.size(), absolute.size());
	for (std::size_t i = 0; i < overlay.size(); ++i) {
		EXPECT_EQ(overlay[i].location(), absolute[i]);
		EXPECT_EQ(overlay[i].value,
			  weld::detail::load_le(old, overlay[i].location(), overlay[i].width()) + 0x10);
	}
	EXPECT_EQ(weld::detail::predict(*image, old, map).size(), overlay.size());
}

TEST(ExePredict, StopsAtTheHeadersFieldCount)
{
	const Bytes old = read_seed("pe/tables");
	const auto image = weld::detail::parse_image(old);
	ASSERT_TRUE(image);
	const std::vector<Block> map = {{.old_address = 0, .new_address = 0x10}};
	const std::size_t fields = weld::detail::predict(*image, old, map).size();
	ASSERT_GT(fields, 0U);
	for (const std::size_t limit : {fields, fields - 1}) {
		weld::detail::ExeFile view(old);
		Bytes taken(static_cast<std::size_t>(weld::detail::taken_bytes(old.size())));
		weld::detail::TableBudget budget;
		std::vector<OverlayField> overlay;
		EXPECT_EQ(weld::detail::predict(*image, view, map, taken, budget, limit, overlay), limit == fields);
		EXPECT_LE(overlay.size(), limit);
	}
}

TEST(ExePredict, OverlayWritesThePartsInsideTheBuffer)
{
	const std::vector<OverlayField> overlay = {{.place = 2 << 1, .value = 0x44332211},
						   {.place = (8 << 1) | 1, .value = 0x8877665544332211}};
	Bytes all(20);
	weld::detail::apply_overlay(overlay, 0, all);
	const Bytes expected_all = {std::byte{0},    std::byte{0},    std::byte{0x11}, std::byte{0x22}, std::byte{0x33},
				    std::byte{0x44}, std::byte{0},    std::byte{0},    std::byte{0x11}, std::byte{0x22},
				    std::byte{0x33}, std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0x77},
				    std::byte{0x88}, std::byte{0},    std::byte{0},    std::byte{0},    std::byte{0}};
	EXPECT_EQ(all, expected_all);
	for (std::size_t at = 0; at < all.size(); ++at) {
		for (std::size_t size = 0; at + size <= all.size(); ++size) {
			Bytes part(size);
			weld::detail::apply_overlay(overlay, at, part);
			EXPECT_TRUE(std::ranges::equal(part, std::span(expected_all).subspan(at, size)))
				<< at << " " << size;
		}
	}
}

} // namespace
