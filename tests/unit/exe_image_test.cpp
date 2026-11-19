#include "exe_image.hpp"
#include "exe_references.hpp"
#include "test_data.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace {

using weld::detail::ExeFormat;
using weld::detail::ImageError;
using weld_test::Bytes;

Bytes read_seed(std::string_view name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_EXE_DIR) / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

using Counts = std::array<std::size_t, weld::detail::kKindNames.size()>;

Counts count(std::span<const weld::detail::Reference> refs)
{
	Counts counts{};
	for (const weld::detail::Reference &r : refs) {
		++counts[static_cast<std::size_t>(r.kind)];
	}
	return counts;
}

// The fields must lie inside the file, in order, without overlapping, whatever the bytes.
void expect_well_formed(std::span<const weld::detail::Reference> refs, std::size_t size)
{
	std::uint64_t end = 0;
	for (const weld::detail::Reference &r : refs) {
		ASSERT_TRUE(r.width == 4 || r.width == 8);
		ASSERT_GE(r.location, end);
		ASSERT_LE(r.location + r.width, size);
		end = r.location + r.width;
	}
}

struct Seed {
	std::string_view name;
	ExeFormat format;
	// rel32 rip32 abs32 abs64 pdata unwind rela ehhdr ehframe data64
	Counts counts;
};

// Bytes that do not decode in pe/tables and the ELF seeds carry the sweep into a call, so each has 3 rel32 of 4.
constexpr std::array<Seed, 4> kSeeds = {{
	{"pe/tables", ExeFormat::kPe, {3, 4, 0, 3, 14, 6, 0, 0, 0, 0}},
	{"elf/pie", ExeFormat::kElf, {3, 4, 0, 7, 0, 0, 12, 7, 8, 0}},
	{"elf/exec", ExeFormat::kElf, {3, 4, 3, 4, 0, 0, 10, 7, 8, 4}},
	{"elf/nobits", ExeFormat::kElf, {3, 4, 3, 4, 0, 0, 10, 0, 0, 4}},
}};

TEST(ExeImage, SeedsHaveEveryKindOfTheirFormat)
{
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		const auto image = weld::detail::parse_image(file);
		ASSERT_TRUE(image) << seed.name;
		EXPECT_EQ(image->format, seed.format) << seed.name;
		const std::vector<weld::detail::Reference> refs = weld::detail::find_references(*image, file);
		EXPECT_EQ(count(refs), seed.counts) << seed.name;
		expect_well_formed(refs, file.size());
	}
}

TEST(ExeImage, EveryTruncationStaysInsideTheFile)
{
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		for (std::size_t size = 0; size <= file.size(); ++size) {
			// An allocation of exactly size bytes, so that a sanitizer sees any read past the end.
			const auto copy = std::make_unique_for_overwrite<std::byte[]>(size);
			std::copy_n(file.begin(), size, copy.get());
			const std::span<const std::byte> part(copy.get(), size);
			if (const auto image = weld::detail::parse_image(part)) {
				expect_well_formed(weld::detail::find_references(*image, part), size);
			}
		}
	}
}

TEST(ExeImage, EveryByteFlipStaysInsideTheFile)
{
	for (const Seed &seed : kSeeds) {
		Bytes file = read_seed(seed.name);
		for (std::size_t at = 0; at < file.size(); ++at) {
			for (const std::byte flip : {std::byte{0x01}, std::byte{0x80}, std::byte{0xFF}}) {
				file[at] ^= flip;
				if (const auto image = weld::detail::parse_image(file)) {
					expect_well_formed(weld::detail::find_references(*image, file), file.size());
				}
				file[at] ^= flip;
			}
		}
	}
}

TEST(ExeImage, RejectsWhatIsNotAnExecutable)
{
	EXPECT_EQ(weld::detail::parse_image({}).error(), ImageError::kUnknownFormat);
	EXPECT_EQ(weld::detail::parse_image(weld_test::from_string("MZ")).error(), ImageError::kUnknownFormat);
	EXPECT_EQ(weld::detail::parse_image(weld_test::random_bytes(4096, 3)).error(), ImageError::kUnknownFormat);
	Bytes pe = read_seed("pe/tables");
	pe[0x44] = std::byte{0x4C};
	pe[0x45] = std::byte{0x01};
	EXPECT_EQ(weld::detail::parse_image(pe).error(), ImageError::kUnknownFormat);
	Bytes elf = read_seed("elf/pie");
	elf[4] = std::byte{1};
	EXPECT_EQ(weld::detail::parse_image(elf).error(), ImageError::kUnknownFormat);
}

TEST(ExeImage, RejectsASectionOutsideTheFile)
{
	Bytes pe = read_seed("pe/tables");
	// The first section header's PointerToRawData.
	pe[0x148 + 20 + 3] = std::byte{0x7F};
	EXPECT_EQ(weld::detail::parse_image(pe).error(), ImageError::kOutsideFile);
	Bytes elf = read_seed("elf/pie");
	const auto shoff = static_cast<std::size_t>(weld::detail::load_le(elf, 40, 8));
	// The .text header's sh_offset.
	elf[shoff + 64 + 24 + 7] = std::byte{0x40};
	EXPECT_EQ(weld::detail::parse_image(elf).error(), ImageError::kOutsideFile);
}

TEST(ExeImage, MapsAddressesToOffsets)
{
	const Bytes file = read_seed("pe/tables");
	const auto image = weld::detail::parse_image(file);
	ASSERT_TRUE(image);
	EXPECT_EQ(weld::detail::to_offset(*image, 0x1000), 0x200U);
	EXPECT_EQ(weld::detail::to_offset(*image, 0x21FF), 0x5FFU);
	EXPECT_FALSE(weld::detail::to_offset(*image, 0x2200));
	EXPECT_FALSE(weld::detail::to_offset(*image, 0));
	EXPECT_EQ(weld::detail::to_address(*image, 0x600), 0x3000U);
	EXPECT_FALSE(weld::detail::to_address(*image, 0x100));
	EXPECT_TRUE(weld::detail::is_target(*image, 0x200));
	EXPECT_FALSE(weld::detail::is_target(*image, 0x1FF));
	EXPECT_FALSE(weld::detail::is_target(*image, 0x5000));
}

} // namespace
