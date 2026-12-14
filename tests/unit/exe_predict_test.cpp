#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"
#include "match/matcher.hpp"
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
#include <optional>
#include <random>
#include <span>
#include <vector>

namespace {

using weld::detail::Block;
using weld::detail::Copy;
using weld::detail::Kind;
using weld::detail::OverlayField;
using weld::detail::Reference;
using weld_test::Bytes;

Bytes read_file(const std::filesystem::path &path)
{
	std::ifstream file(path, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

Bytes read_seed(const char *name)
{
	return read_file(std::filesystem::path(WELD_TEST_EXE_DIR) / name);
}

bool in_table(const weld::detail::Image &image, const OverlayField &f)
{
	const weld::detail::Range table = image.base_relocations;
	return f.location() >= table.offset && f.location() + f.width() <= table.offset + table.size;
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

// project against the upper bound by its definition, on random maps of 1 to 40 blocks, some starting together.
void check_projections(std::uint64_t seed)
{
	std::mt19937_64 rng(seed);
	for (std::size_t size = 1; size <= 40; ++size) {
		std::vector<Block> map;
		std::uint64_t start = 0;
		for (std::size_t i = 0; i < size; ++i) {
			start += rng() % 4;
			map.push_back({.old_address = start, .new_address = start + (rng() % 1000)});
		}
		for (std::uint64_t address = 0; address <= start + 2; ++address) {
			const auto next = std::ranges::upper_bound(map, address, {}, &Block::old_address);
			const Block &b = next == map.begin() ? *next : *std::prev(next);
			EXPECT_EQ(weld::detail::project(map, address), address + (b.new_address - b.old_address))
				<< size << " blocks, address " << address;
		}
	}
}

TEST(ExePredict, ProjectTakesTheLastBlockThatStartsAtOrBeforeTheAddress)
{
	check_projections(7);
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

// The PE seed's base relocation table is not in the form the rules rebuild it in: it has an entry of another type
// than DIR64 and a block size that is not a multiple of 4. A linker's table is.
TEST(ExePredict, AnEmptyMapChangesOnlyATableNotInTheRebuiltForm)
{
	for (const char *seed : {"pe/tables", "elf/pie", "elf/exec", "elf/nobits"}) {
		const Bytes old = read_seed(seed);
		const auto image = weld::detail::parse_image(old);
		ASSERT_TRUE(image) << seed;
		for (const OverlayField &f : weld::detail::predict(*image, old, {})) {
			EXPECT_TRUE(in_table(*image, f)) << seed << " " << f.location();
		}
	}
	const Bytes linked = read_file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" / "pe-base.exe");
	const auto image = weld::detail::parse_image(linked);
	ASSERT_TRUE(image);
	EXPECT_GT(image->base_relocations.size, 0U);
	EXPECT_TRUE(weld::detail::predict(*image, linked, {}).empty());
}

// The seed's two code sections share file bytes, where the second one's sweep reads an instruction whose offset maps
// back through the first section to another address. Its field is not kept, so an empty map changes no field.
TEST(ExePredict, AnEmptyMapChangesNoFieldWhereSectionsShareFileBytes)
{
	const Bytes old = read_seed("cil/shared-section-bytes");
	auto image = weld::detail::parse_image(old);
	ASSERT_TRUE(image);
	EXPECT_TRUE(image->shared_bytes);
	image->base_relocations = {};
	EXPECT_TRUE(weld::detail::predict(*image, old, {}).empty());
}

// Two instructions of 2 bytes side by side whose targets both move are both recoded: the second one's word, written
// after the first's, holds its own halfword. One in the last 2 bytes of its section and of the file, where its word
// would end past them, is not a field and keeps its bytes.
TEST(ExePredict, AdjacentNarrowFieldsBothMoveAndOneAtTheEndStays)
{
	constexpr std::uint64_t kAddress = 0x40000000;
	constexpr std::size_t kSize = 64;
	for (const bool riscv : {false, true}) {
		weld::detail::Image image;
		image.format = riscv ? weld::detail::ExeFormat::kElfRiscV64 : weld::detail::ExeFormat::kElfArm;
		image.address_ranges.push_back({.offset = kAddress, .size = kSize});
		image.target_lo = kAddress;
		image.target_span = kSize;
		image.sections.push_back({.offset = 0,
					  .size = kSize,
					  .address = kAddress,
					  .memory_size = kSize,
					  .code = true,
					  .allocated = true});
		const Kind first = riscv ? Kind::kRvJump11 : Kind::kThumb11;
		const Kind second = riscv ? Kind::kRvBranch8 : Kind::kThumb11;
		const auto encode = [&](Kind kind, std::uint32_t base, std::uint64_t at, std::uint64_t to) {
			const std::optional<std::uint32_t> word =
				riscv ? weld::detail::riscv::recode(kind, base, kAddress + at, kAddress + to)
				      : weld::detail::thumb::recode(kind, base, kAddress + at, kAddress + to);
			return word.value_or(0);
		};
		const std::uint32_t jump = riscv ? 0xA001U : 0xE000U;
		Bytes old(kSize, std::byte{0});
		const auto put16 = [&](std::size_t at, std::uint32_t h) {
			old[at] = static_cast<std::byte>(h & 0xFFU);
			old[at + 1] = static_cast<std::byte>(h >> 8U);
		};
		put16(0, encode(first, jump, 0, 0x20));
		put16(2, encode(second, riscv ? 0xC001U : 0xE000U, 2, 0x30));
		put16(kSize - 2, encode(first, jump, kSize - 2, 0));
		const std::vector<Reference> refs = weld::detail::find_references(image, old);
		ASSERT_EQ(refs.size(), 2U) << riscv;
		EXPECT_EQ(refs[0].location, 0U);
		EXPECT_EQ(refs[1].location, 2U);
		const std::vector<Block> map = {{.old_address = kAddress, .new_address = kAddress},
						{.old_address = kAddress + 0x20, .new_address = kAddress + 0x30}};
		const std::vector<OverlayField> overlay = weld::detail::predict(image, old, map);
		ASSERT_EQ(overlay.size(), 2U) << riscv;
		Bytes rebuilt = old;
		weld::detail::apply_overlay(overlay, 0, rebuilt);
		const auto word = [&](std::size_t at) {
			std::uint32_t w = 0;
			for (std::size_t i = 0; i < 4; ++i) {
				w |= std::to_integer<std::uint32_t>(rebuilt[at + i]) << (8 * i);
			}
			return w;
		};
		const auto target = [&](Kind kind, std::size_t at) {
			return riscv ? weld::detail::riscv::target_of(kind, word(at), kAddress + at)
				     : weld::detail::thumb::target_of(kind, word(at), kAddress + at);
		};
		EXPECT_EQ(target(first, 0), kAddress + 0x30) << riscv;
		EXPECT_EQ(target(second, 2), kAddress + 0x40) << riscv;
		EXPECT_TRUE(std::ranges::equal(std::span(rebuilt).subspan(4), std::span(old).subspan(4))) << riscv;
	}
}

// A 2-byte branch is a field only when its 4-byte word ends inside its section and its 16 KiB sweep block. Neither
// the one in the last 2 bytes of the first block nor the one in the last 2 bytes of a section that the file goes on
// after is a field; the ones just before them and the first of the next block are.
TEST(ExePredict, ANarrowBranchWhoseWordCrossesItsBlockOrSectionIsNoField)
{
	constexpr std::uint64_t kAddress = 0x40000000;
	constexpr std::size_t kBlock = std::size_t{16} << 10;
	constexpr std::size_t kSection = (2 * kBlock) + 8;
	for (const bool riscv : {false, true}) {
		weld::detail::Image image;
		image.format = riscv ? weld::detail::ExeFormat::kElfRiscV64 : weld::detail::ExeFormat::kElfArm;
		image.address_ranges.push_back({.offset = kAddress, .size = kSection});
		image.target_lo = kAddress;
		image.target_span = kSection;
		image.sections.push_back({.offset = 0,
					  .size = kSection,
					  .address = kAddress,
					  .memory_size = kSection,
					  .code = true,
					  .allocated = true});
		const Kind kind = riscv ? Kind::kRvJump11 : Kind::kThumb11;
		Bytes old(kSection + 64, std::byte{0});
		for (const std::size_t at : {kBlock - 4, kBlock - 2, kBlock, kSection - 4, kSection - 2}) {
			const std::uint64_t address = kAddress + at;
			const std::optional<std::uint32_t> word =
				riscv ? weld::detail::riscv::recode(kind, riscv ? 0xA001U : 0xE000U, address,
								    address - 0x100)
				      : weld::detail::thumb::recode(kind, 0xE000U, address, address - 0x100);
			ASSERT_TRUE(word.has_value());
			old[at] = static_cast<std::byte>(word.value_or(0) & 0xFFU);
			old[at + 1] = static_cast<std::byte>((word.value_or(0) >> 8U) & 0xFFU);
		}
		const std::vector<Reference> refs = weld::detail::find_references(image, old);
		std::vector<std::uint64_t> locations;
		locations.reserve(refs.size());
		for (const Reference &r : refs) {
			locations.push_back(r.location);
		}
		EXPECT_EQ(locations, (std::vector<std::uint64_t>{kBlock - 4, kBlock, kSection - 4})) << riscv;
	}
}

// const-string/jumbo is opcode 0x1B in an instruction's low byte, whatever register its high byte names: its string
// index is 4 bytes. Written over a 3-unit invoke of the DEX fixture, with register 5 and string 1.
TEST(ExePredict, AJumboStringIndexIsFourBytesForAnyRegister)
{
	Bytes dex = read_file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" / "dex-base.dex");
	const auto image = weld::detail::parse_image(dex);
	ASSERT_TRUE(image.has_value());
	std::optional<std::uint64_t> at;
	for (const Reference &r : weld::detail::find_references(*image, dex)) {
		const auto op = std::to_integer<unsigned>(dex[static_cast<std::size_t>(r.location - 2)]);
		if (!at && r.kind == Kind::kIndex && (r.target >> 40U) == 5 && op >= 0x6E && op <= 0x72) {
			at = r.location - 2;
		}
	}
	ASSERT_TRUE(at.has_value());
	const auto unit = static_cast<std::size_t>(at.value_or(0));
	put32(dex, unit, 0x0001051BU);
	dex[unit + 4] = std::byte{0};
	dex[unit + 5] = std::byte{0};
	const auto again = weld::detail::parse_image(dex);
	ASSERT_TRUE(again.has_value());
	bool found = false;
	for (const Reference &r : weld::detail::find_references(again.value_or(weld::detail::Image{}), dex)) {
		if (r.location == unit + 2) {
			found = true;
			EXPECT_EQ(r.bits, 32U);
			EXPECT_EQ(r.target, (std::uint64_t{1} << 40U) + 1);
		}
	}
	EXPECT_TRUE(found);
}

// When everything moves by the same amount, pc-relative fields keep their values and absolute ones move.
TEST(ExePredict, AUniformShiftMovesTheAbsoluteFields)
{
	const Bytes old = read_seed("pe/tables");
	const auto image = weld::detail::parse_image(old);
	ASSERT_TRUE(image);
	const std::vector<Block> map = {{.old_address = 0, .new_address = 0x10}};
	std::vector<OverlayField> overlay = weld::detail::predict(*image, old, map);
	const auto moved_entries = std::erase_if(overlay, [&](const OverlayField &f) { return in_table(*image, f); });
	EXPECT_GT(moved_entries, 0U);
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
	EXPECT_EQ(weld::detail::predict(*image, old, map).size(), overlay.size() + moved_entries);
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

// A PE image whose offsets are its addresses, with ImageBase 0, an 8-byte field naming 0x1800 at each of four
// relocated places, and a map that moves the places from 0xF00 on by 0x10: 0xFF8 into the next page.
class Relocations : public testing::Test {
protected:
	Relocations() : old_(0x3000)
	{
		image_.format = weld::detail::ExeFormat::kPe;
		image_.image_size = 0x3000;
		image_.address_ranges.push_back({.offset = 0, .size = 0x3000});
		image_.sections.push_back(
			{.offset = 0, .size = 0x3000, .address = 0, .memory_size = 0x3000, .allocated = true});
		image_.relocated = {0x100, 0x108, 0xFF8, 0x1100};
		for (const std::uint64_t place : image_.relocated) {
			put32(old_, static_cast<std::size_t>(place), 0x1800);
		}
	}

	std::vector<OverlayField> predict(std::uint64_t max_fields, bool &found, std::uint64_t &units)
	{
		weld::detail::ExeFile view(old_);
		Bytes taken(static_cast<std::size_t>(weld::detail::taken_bytes(old_.size())));
		weld::detail::TableBudget budget;
		std::vector<OverlayField> overlay;
		found = weld::detail::predict(image_, view, map_, taken, budget, max_fields, overlay);
		units = budget.used();
		return overlay;
	}

	std::vector<OverlayField> predict()
	{
		bool found = false;
		std::uint64_t units = 0;
		std::vector<OverlayField> overlay = predict(~std::uint64_t{0}, found, units);
		EXPECT_TRUE(found);
		return overlay;
	}

	static std::vector<OverlayField> moved_fields()
	{
		std::vector<OverlayField> fields;
		for (const std::uint64_t place : {0x100U, 0x108U, 0xFF8U, 0x1100U}) {
			fields.push_back({.place = (place << 1U) | 1U, .value = 0x1810});
		}
		return fields;
	}

	weld::detail::Image image_;
	Bytes old_;
	std::vector<Block> map_ = {{.old_address = 0, .new_address = 0}, {.old_address = 0xF00, .new_address = 0xF10}};
};

// The table as linked: pages 0 (entries 100, 108 and FF8, and a padding entry) and 1000 (entry 100 and padding). The
// rebuilt one has pages 0 (100, 108) and 1000 (008, 110); the words that differ change.
TEST_F(Relocations, RebuildTheTableAsTheMapMovesThePlaces)
{
	image_.base_relocations = {.offset = 0x2800, .size = 0x40};
	const std::uint32_t linked[] = {0, 16, 0xA108A100, 0xAFF8, 0x1000, 12, 0xA100};
	for (std::size_t i = 0; i < std::size(linked); ++i) {
		put32(old_, 0x2800 + (4 * i), linked[i]);
	}
	std::vector<OverlayField> expected = moved_fields();
	expected.push_back({.place = 0x2804 << 1U, .value = 12});
	expected.push_back({.place = 0x280C << 1U, .value = 0x1000});
	expected.push_back({.place = 0x2810 << 1U, .value = 12});
	expected.push_back({.place = 0x2814 << 1U, .value = 0xA110A008});
	EXPECT_EQ(predict(), expected);

	bool found = false;
	std::uint64_t units = 0;
	predict(expected.size() - 1, found, units);
	EXPECT_FALSE(found);
	predict(expected.size(), found, units);
	EXPECT_TRUE(found);
	const std::uint64_t with_table = units;
	image_.base_relocations = {};
	EXPECT_EQ(predict(), moved_fields());
	predict(~std::uint64_t{0}, found, units);
	EXPECT_EQ(with_table - units, image_.relocated.size());
}

// Words that a kept field touches keep it, and so do the words past the directory's end.
TEST_F(Relocations, RebuildOnlyTheWordsInsideTheDirectoryThatNoFieldTouches)
{
	image_.base_relocations = {.offset = 0xFF0, .size = 0x20};
	std::vector<OverlayField> expected = moved_fields();
	expected.insert(expected.begin() + 2, {.place = 0xFF4 << 1U, .value = 12});
	expected.insert(expected.begin() + 4, {.place = 0x1000 << 1U, .value = 12});
	expected.insert(expected.begin() + 5, {.place = 0x1004 << 1U, .value = 0xA110A008});
	EXPECT_EQ(predict(), expected);

	image_.base_relocations = {.offset = 0x2800, .size = 14};
	expected = moved_fields();
	expected.push_back({.place = 0x2804 << 1U, .value = 12});
	expected.push_back({.place = 0x2808 << 1U, .value = 0xA108A100});
	EXPECT_EQ(predict(), expected);
}

// Places that the map puts out of order come out sorted, a few out of place and all in reverse, far more moves than
// sorting by insertion takes before it gives way to a full sort.
TEST_F(Relocations, SortThePlacesHoweverTheMapOrdersThem)
{
	image_.base_relocations = {.offset = 0x2800, .size = 0x100};
	for (const bool reverse : {false, true}) {
		image_.relocated.clear();
		map_.clear();
		std::vector<std::uint64_t> expected;
		for (std::uint64_t i = 0; i < 64; ++i) {
			const std::uint64_t place = 0x100 + (8 * i);
			const std::uint64_t moved = reverse ? 0x2000 - (8 * i)
							    : place + (i % 8 == 7 ? 0x1000 - 0x20 : 0x1000);
			image_.relocated.push_back(place);
			map_.push_back({.old_address = place, .new_address = moved});
			expected.push_back(moved);
		}
		std::ranges::sort(expected);
		Bytes predicted = old_;
		weld::detail::apply_overlay(predict(), 0, predicted);
		std::vector<std::uint64_t> entries;
		for (std::uint64_t at = 0x2800; at + 8 <= 0x2900;) {
			const std::uint64_t page = weld::detail::load_le(predicted, at, 4);
			const std::uint64_t size = weld::detail::load_le(predicted, at + 4, 4);
			if (size < 8) {
				break;
			}
			EXPECT_EQ(size % 4, 0U);
			for (std::uint64_t e = at + 8; e < at + size; e += 2) {
				const std::uint64_t entry = weld::detail::load_le(predicted, e, 2);
				if (entry != 0) {
					EXPECT_EQ(entry >> 12U, 0xAU);
					entries.push_back(page + (entry & 0xFFFU));
				}
			}
			at += size;
		}
		EXPECT_EQ(entries, expected) << reverse;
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
