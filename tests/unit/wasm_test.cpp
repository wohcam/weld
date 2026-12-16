#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "exe/leb.hpp"
#include "exe/wasm.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {

using weld::detail::Kind;
using weld::detail::wasm::Space;
using Bytes = std::vector<std::byte>;

void put(Bytes &out, std::initializer_list<unsigned> bytes)
{
	for (const unsigned b : bytes) {
		out.push_back(static_cast<std::byte>(b));
	}
}

void put_leb(Bytes &out, std::uint64_t value, unsigned bytes, bool is_signed)
{
	const std::optional<std::uint64_t> coded = weld::detail::leb::encode(value, bytes, is_signed);
	ASSERT_TRUE(coded);
	for (unsigned i = 0; i < bytes; ++i) {
		out.push_back(static_cast<std::byte>(coded.value_or(0) >> (8 * i)));
	}
}

void section(Bytes &out, unsigned id, const Bytes &body)
{
	put(out, {id, static_cast<unsigned>(body.size())});
	out.insert(out.end(), body.begin(), body.end());
}

// A module with an imported function and two of its own, a global, a memory of two pages and a data segment placed at
// 0x10000, whose references to functions after the first add moved and whose addresses add shift.
Bytes module(unsigned moved, std::uint64_t shift)
{
	Bytes out;
	put(out, {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00});
	const auto simple = [&](unsigned id, std::initializer_list<unsigned> bytes) {
		Bytes body;
		put(body, bytes);
		section(out, id, body);
	};
	simple(1, {1, 0x60, 1, 0x7F, 1, 0x7F});
	simple(2, {1, 1, 'm', 1, 'f', 0, 0});
	simple(3, {2, 0, 0});
	simple(5, {1, 0, 2});
	Bytes globals;
	put(globals, {1, 0x7F, 1, 0x41});
	put_leb(globals, 0x10010 + shift, 3, true);
	put(globals, {0x0B});
	section(out, 6, globals);
	simple(7, {1, 1, 'g', 0, 2 + moved});
	simple(8, {1 + moved});
	simple(9, {1, 0, 0x41, 1, 0x0B, 2, 1 + moved, 2 + moved});
	Bytes first;
	put(first, {0, 0x10, 2 + moved, 0x23, 0, 0x41});
	put_leb(first, 0x10004 + shift, 3, true);
	put(first, {0x28, 2});
	put_leb(first, 0x10008 + shift, 3, false);
	put(first, {0x11, 0, 0, 0xFD, 0x0C});
	first.insert(first.end(), 16, std::byte{0x10});
	put(first, {0x0B});
	Bytes code;
	put(code, {2, static_cast<unsigned>(first.size())});
	code.insert(code.end(), first.begin(), first.end());
	put(code, {8, 1, 1, 0x7F, 0x10, 1 + moved, 0x41, 0x7F, 0x0B});
	section(out, 10, code);
	Bytes data;
	put(data, {1, 0, 0x41});
	put_leb(data, 0x10000 + shift, 3, true);
	put(data, {0x0B, 8});
	const std::uint64_t pointer = 0x10004 + shift;
	for (unsigned i = 0; i < 4; ++i) {
		data.push_back(static_cast<std::byte>(pointer >> (8 * i)));
	}
	put(data, {5, 0, 0, 0});
	section(out, 11, data);
	simple(0, {4, 'n', 'a', 'm', 'e', 1, 7, 2, 1 + moved, 1, 'a', 2 + moved, 1, 'b'});
	// The last field's word must lie inside the file.
	simple(0, {3, 'p', 'a', 'd', 0, 0, 0});
	return out;
}

std::array<std::size_t, weld::detail::kKindNames.size()> count(std::span<const weld::detail::Reference> refs)
{
	std::array<std::size_t, weld::detail::kKindNames.size()> counts{};
	for (const weld::detail::Reference &r : refs) {
		++counts[static_cast<std::size_t>(r.kind)];
	}
	return counts;
}

TEST(Wasm, LebNumbersOfEachLengthCodeBackToTheirBytes)
{
	for (unsigned bytes = 1; bytes <= 8; ++bytes) {
		for (const std::uint64_t value :
		     {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{0x3F}, std::uint64_t{0x40}, std::uint64_t{0x7F},
		      std::uint64_t{0x80}, std::uint64_t{0x12345678}, ~std::uint64_t{0}, ~std::uint64_t{0x40}}) {
			for (const bool is_signed : {false, true}) {
				const std::optional<std::uint64_t> coded =
					weld::detail::leb::encode(value, bytes, is_signed);
				if (!coded) {
					continue;
				}
				Bytes file;
				for (unsigned i = 0; i < bytes; ++i) {
					file.push_back(static_cast<std::byte>(*coded >> (8 * i)));
				}
				const weld::detail::FileView view(file, 0);
				const std::optional<weld::detail::leb::Number> n =
					is_signed ? weld::detail::leb::read_signed(view, 0, file.size(), 10)
						  : weld::detail::leb::read_unsigned(view, 0, file.size(), 10);
				ASSERT_TRUE(n);
				EXPECT_EQ(n.value_or(weld::detail::leb::Number{}).bytes, bytes);
				EXPECT_EQ(n.value_or(weld::detail::leb::Number{}).value, value)
					<< bytes << " " << is_signed;
			}
		}
	}
	EXPECT_FALSE(weld::detail::leb::encode(0x80, 1, false));
	EXPECT_FALSE(weld::detail::leb::encode(0x40, 1, true));
	EXPECT_EQ(weld::detail::leb::encode(~std::uint64_t{0x3F}, 1, true), 0x40U);
}

TEST(Wasm, FindsTheIndexesAndAddressesOfEverySection)
{
	const Bytes file = module(0, 0);
	const auto image = weld::detail::parse_image(file);
	ASSERT_TRUE(image);
	EXPECT_EQ(image->format, weld::detail::ExeFormat::kWasm);
	EXPECT_EQ(image->wasm.function_count, 3U);
	EXPECT_EQ(image->wasm.global_count, 1U);
	ASSERT_FALSE(image->address_ranges.empty());
	EXPECT_EQ(image->address_ranges.front().offset, 0x10000U);
	EXPECT_EQ(image->address_ranges.front().size, 0x10000U);
	const std::vector<weld::detail::Reference> refs = weld::detail::find_references(*image, file);
	const auto counts = count(refs);
	EXPECT_EQ(counts[static_cast<std::size_t>(Kind::kLeb)], 14U);
	EXPECT_EQ(counts[static_cast<std::size_t>(Kind::kSleb)], 3U);
	EXPECT_EQ(counts[static_cast<std::size_t>(Kind::kData32)], 1U);
	EXPECT_EQ(refs.size(), 18U);
	EXPECT_TRUE(weld::detail::predict(*image, file, {}).empty());
}

// Memory addresses exist only when a placed data segment holds a byte: two empty ones at different addresses place
// none.
TEST(Wasm, EmptyDataSegmentsPlaceNoAddresses)
{
	for (const unsigned length : {0U, 1U}) {
		Bytes file;
		put(file, {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00});
		Bytes memory;
		put(memory, {1, 0, 2});
		section(file, 5, memory);
		Bytes data;
		put(data, {2, 0, 0x41});
		put_leb(data, 0x100, 3, true);
		put(data, {0x0B, 0, 0, 0x41});
		put_leb(data, 0x200, 3, true);
		put(data, {0x0B, length});
		data.insert(data.end(), length, std::byte{1});
		section(file, 11, data);
		const auto image = weld::detail::parse_image(file);
		ASSERT_TRUE(image) << length;
		const bool has_memory = std::ranges::any_of(image->address_ranges, [](const weld::detail::Range &r) {
			return r.offset < (std::uint64_t{1} << 40U);
		});
		EXPECT_EQ(has_memory, length != 0) << length;
	}
}

TEST(Wasm, PredictsMovedIndexesAndAddressesInTheirOwnBytes)
{
	const Bytes old_file = module(0, 0);
	const auto image = weld::detail::parse_image(old_file);
	ASSERT_TRUE(image);
	const auto base = [](Space space) {
		return weld::detail::wasm::base(space);
	};
	const auto predicted = [&](std::uint64_t moved) {
		const std::vector<weld::detail::Block> map = {
			{.old_address = 0x10000, .new_address = 0x10010},
			{.old_address = base(Space::kFunction), .new_address = base(Space::kFunction)},
			{.old_address = base(Space::kFunction) + 1, .new_address = base(Space::kFunction) + 1 + moved},
			{.old_address = base(Space::kType), .new_address = base(Space::kType)}};
		const std::vector<weld::detail::OverlayField> overlay = weld::detail::predict(*image, old_file, map);
		Bytes out = old_file;
		weld::detail::apply_overlay(overlay, 0, out);
		return out;
	};
	EXPECT_EQ(predicted(1), module(1, 0x10));
	// Function indexes of 2 bytes do not fit the 1-byte numbers, which keep their bytes; the addresses still move.
	EXPECT_EQ(predicted(200), module(0, 0x10));
}

TEST(Wasm, InstructionsReportTheirFieldsAndStopAtAnUnknownOpcode)
{
	Bytes code;
	put(code, {0x0E, 2,    0,    1,    0,             // br_table
		   0x1C, 1,    0x64, 0x70,                // select (ref func)
		   0x1F, 0x40, 1,    0,    3,    0,       // try_table with one catch
		   0xFC, 8,    1,    0,                   // memory.init
		   0xFD, 0x54, 0x40, 1,    0x80, 0x01, 3, // v128.load8_lane on memory 1, offset 128, lane 3
		   0xFE, 0x10, 2,    9,                   // i32.atomic.load offset 9
		   0xFB, 2,    5,    1,                   // struct.get
		   0x02, 0x05,                            // block of type 5
		   0x12, 4,                               // return_call
		   0xC5,                                  // not an instruction
		   0x10, 6});
	const weld::detail::FileView view(code, 0);
	std::vector<std::pair<Space, std::uint64_t>> fields;
	weld::detail::wasm::instructions(view, 0, code.size(), false,
					 [&](Space space, std::uint64_t, const weld::detail::leb::Number &n, bool) {
						 fields.emplace_back(space, n.value);
					 });
	const std::vector<std::pair<Space, std::uint64_t>> want = {{Space::kMemory, 128},
								   {Space::kMemory, 9},
								   {Space::kType, 5},
								   {Space::kFunction, 4}};
	EXPECT_EQ(fields, want);
}

} // namespace
