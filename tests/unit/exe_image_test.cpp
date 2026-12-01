#include "exe/exe_image.hpp"
#include "exe/exe_references.hpp"
#include "engine/memory_io.hpp"
#include "core/parallel.hpp"
#include "test_data.hpp"

#include <weld/io.hpp>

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
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using weld::detail::ExeFile;
using weld::detail::ExeFormat;
using weld::detail::ImageError;
using weld::detail::Reference;
using weld::detail::TableBudget;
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

// The lookups by halves find what the walk through the sections in header order finds, at every place near a
// section's ends.
TEST(ExeImage, SectionLookupsFindWhatTheWalkInOrderFinds)
{
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		const auto image = weld::detail::parse_image(file);
		ASSERT_TRUE(image) << seed.name;
		EXPECT_GT(image->by_offset.count, 0U) << seed.name;
		for (const weld::detail::Section &s : image->sections) {
			for (const std::uint64_t base : {s.offset, s.address, s.offset + s.size, s.address + s.size}) {
				for (std::uint64_t place = base - std::min<std::uint64_t>(base, 16); place < base + 16;
				     ++place) {
					EXPECT_EQ(weld::detail::to_offset(*image, place),
						  weld::detail::to_offset_in_order(*image, place))
						<< seed.name << " " << place;
					EXPECT_EQ(weld::detail::to_address(*image, place),
						  weld::detail::to_address_in_order(*image, place))
						<< seed.name << " " << place;
				}
			}
		}
	}
}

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

struct Found {
	std::vector<Reference> refs;
	std::uint64_t units = 0;
	bool done = false;
};

// Parses and searches the file through a window of the given size, on the workers if any.
Found find_through(const Bytes &file, std::size_t window, std::uint64_t limit, bool fail = false,
		   weld::detail::Workers *workers = nullptr)
{
	weld::detail::SpanOld source{file};
	weld::detail::OldReader reader = weld::detail::old_reader(source);
	if (fail) {
		reader.read = [](void *, std::uint64_t, std::span<std::byte>) noexcept {
			return false;
		};
	}
	Bytes buffer(window);
	ExeFile view(reader, file.size(), buffer);
	TableBudget budget(limit);
	Found found;
	const auto image = weld::detail::parse_image(view, budget);
	if (!image) {
		found.units = budget.used();
		return found;
	}
	Bytes taken(static_cast<std::size_t>(weld::detail::taken_bytes(file.size())));
	std::mutex mutex;
	const auto add = [&](std::span<const Reference> batch) {
		const std::scoped_lock lock(mutex);
		found.refs.insert(found.refs.end(), batch.begin(), batch.end());
	};
	found.done = weld::detail::for_each_reference(*image, view, taken, budget, weld::detail::ReferenceSink(add),
						      workers) &&
		     !view.failed();
	found.units = budget.used();
	std::ranges::sort(found.refs, {}, &Reference::location);
	return found;
}

bool same(const std::vector<Reference> &a, const std::vector<Reference> &b)
{
	return std::ranges::equal(a, b, [](const Reference &x, const Reference &y) {
		return x.location == y.location && x.target == y.target && x.bias == y.bias && x.value == y.value &&
		       x.pc_offset == y.pc_offset && x.width == y.width && x.kind == y.kind &&
		       x.pc_relative == y.pc_relative && x.negated == y.negated;
	});
}

TEST(ExeImage, ThreadsAndWindowsFindWhatOneThreadFindsInMemory)
{
	constexpr std::uint64_t kNoLimit = std::numeric_limits<std::uint64_t>::max();
	weld::detail::Workers two(2);
	weld::detail::Workers five(5);
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		const auto image = weld::detail::parse_image(file);
		ASSERT_TRUE(image) << seed.name;
		const std::vector<Reference> refs = weld::detail::find_references(*image, file);
		for (weld::detail::Workers *workers : {&two, &five}) {
			EXPECT_TRUE(same(weld::detail::find_references(*image, file, workers), refs)) << seed.name;
			for (const std::size_t window : {std::size_t{15}, std::size_t{61}, std::size_t{4096}}) {
				const Found found = find_through(file, window, kNoLimit, false, workers);
				EXPECT_TRUE(found.done) << seed.name << " " << window;
				EXPECT_TRUE(same(found.refs, refs))
					<< seed.name << " " << window << " " << workers->count();
			}
		}
	}
}

// An ELF executable image of one code section that holds the whole file, at 0x400000, whose targets are every
// 32-bit address.
weld::detail::Image code_image(std::uint64_t size)
{
	weld::detail::Image image;
	image.format = ExeFormat::kElf;
	image.fixed_address = true;
	image.address_ranges = {{.offset = 0, .size = std::uint64_t{1} << 32}};
	image.sections = {
		{.offset = 0, .size = size, .address = 0x400000, .memory_size = size, .code = true, .allocated = true}};
	return image;
}

// Long code without function starts is cut at guesses, whose sweeps must meet the sweep from before them; in a run of
// B0 bytes (mov al, imm8) the sweeps from odd and even offsets never meet.
TEST(ExeImage, CutsInLongCodeFindWhatOneSweepFinds)
{
	constexpr std::size_t kSize = std::size_t{1} << 20;
	const Bytes noise = weld_test::random_bytes(kSize, 7);
	Bytes stuck(kSize, std::byte{0xB0});
	for (std::size_t at = 1000; at + 5 < kSize; at += 2053) {
		const std::array<std::byte, 5> call = {std::byte{0xE8}, std::byte{0}, std::byte{1}, std::byte{0},
						       std::byte{0}};
		std::ranges::copy(call, stuck.begin() + static_cast<std::ptrdiff_t>(at));
	}
	weld::detail::Workers workers(4);
	for (const Bytes *file : std::array<const Bytes *, 2>{&noise, &stuck}) {
		const weld::detail::Image image = code_image(file->size());
		const std::vector<Reference> refs = weld::detail::find_references(image, *file);
		ASSERT_GT(refs.size(), 100U);
		EXPECT_TRUE(same(weld::detail::find_references(image, *file, &workers), refs));
		for (const std::size_t window : {std::size_t{4096}, std::size_t{200} << 10}) {
			weld::detail::SpanOld source{*file};
			Bytes buffer(window);
			ExeFile view(weld::detail::old_reader(source), file->size(), buffer);
			Bytes taken(static_cast<std::size_t>(weld::detail::taken_bytes(file->size())));
			TableBudget budget;
			std::vector<Reference> found;
			std::mutex mutex;
			const auto add = [&](std::span<const Reference> batch) {
				const std::scoped_lock lock(mutex);
				found.insert(found.end(), batch.begin(), batch.end());
			};
			ASSERT_TRUE(weld::detail::for_each_reference(image, view, taken, budget,
								     weld::detail::ReferenceSink(add), &workers));
			std::ranges::sort(found, {}, &Reference::location);
			EXPECT_TRUE(same(found, refs)) << window;
		}
	}
}

// The parser's reads of a few bytes each fill only part of a window of many MiB.
TEST(ExeImage, SmallReadsFillPartOfALargeWindow)
{
	struct CountingOld {
		std::span<const std::byte> data;
		std::uint64_t read_bytes = 0;

		std::uint64_t size() const noexcept { return data.size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
		{
			read_bytes += buffer.size();
			std::ranges::copy(data.subspan(static_cast<std::size_t>(offset), buffer.size()),
					  buffer.begin());
			return true;
		}
	};
	for (const Seed &seed : kSeeds) {
		Bytes file = read_seed(seed.name);
		file.resize(file.size() + (std::size_t{8} << 20));
		CountingOld source{.data = file};
		Bytes window(file.size());
		ExeFile view(weld::detail::old_reader(source), file.size(), window);
		TableBudget budget;
		ASSERT_TRUE(weld::detail::parse_image(view, budget)) << seed.name;
		EXPECT_LT(source.read_bytes, std::uint64_t{1} << 20) << seed.name;
	}
}

// A view that begins where a read ahead began, or up to kMaxRead bytes after, comes from it without another read,
// and the read ahead leaves the view before it as it was.
TEST(ExeImage, AViewComesFromTheReadAhead)
{
	struct CountingOld {
		std::span<const std::byte> data;
		int reads = 0;

		std::uint64_t size() const noexcept { return data.size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
		{
			++reads;
			std::ranges::copy(data.subspan(static_cast<std::size_t>(offset), buffer.size()),
					  buffer.begin());
			return true;
		}
	};
	const Bytes file = weld_test::random_bytes(std::size_t{1} << 16, 3);
	const auto holds_file = [&](const weld::detail::FileView &view) {
		return std::ranges::equal(view.bytes(view.begin(), static_cast<std::size_t>(view.end() - view.begin())),
					  std::span(file).subspan(static_cast<std::size_t>(view.begin()),
								  static_cast<std::size_t>(view.end() - view.begin())));
	};
	CountingOld source{.data = file};
	Bytes window(4096);
	ExeFile old(weld::detail::old_reader(source), file.size(), window);
	for (const std::uint64_t past : {std::uint64_t{0}, std::uint64_t{ExeFile::kMaxRead}}) {
		const weld::detail::FileView first = old.view(100);
		EXPECT_EQ(first.end() - first.begin(), 2048U);
		const std::uint64_t ahead = first.end() - ExeFile::kMaxRead;
		old.read_ahead(ahead);
		EXPECT_TRUE(holds_file(first));
		const int reads = source.reads;
		const weld::detail::FileView next = old.view(ahead + past);
		EXPECT_EQ(source.reads, reads) << past;
		EXPECT_EQ(next.begin(), ahead + past);
		EXPECT_TRUE(holds_file(next)) << past;
	}
	old.read_ahead(10000);
	const int reads = source.reads;
	EXPECT_TRUE(holds_file(old.view(10000 + ExeFile::kMaxRead + 1)));
	EXPECT_EQ(source.reads, reads + 1);
}

// Through a large window, a view holds only the bytes of its items or of a code section, and ends at a gap of more
// than 64 KiB between items.
TEST(ExeImage, ViewsReadOnlyWhatTheirItemsNeed)
{
	struct CountingOld {
		std::span<const std::byte> data;
		std::uint64_t read_bytes = 0;

		std::uint64_t size() const noexcept { return data.size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
		{
			read_bytes += buffer.size();
			std::ranges::copy(data.subspan(static_cast<std::size_t>(offset), buffer.size()),
					  buffer.begin());
			return true;
		}
	};
	constexpr std::uint64_t kCluster = std::uint64_t{64} << 10;
	constexpr std::size_t kSize = std::size_t{6} << 20;
	Bytes file(kSize);
	weld::detail::Image places;
	places.format = ExeFormat::kElf;
	places.address_ranges = {{.offset = 0, .size = kSize}};
	for (const std::uint64_t cluster : {std::uint64_t{0}, std::uint64_t{1} << 20, std::uint64_t{5} << 20}) {
		for (std::uint64_t place = cluster; place < cluster + kCluster; place += 8) {
			places.relocated.push_back(place);
			file[static_cast<std::size_t>(place)] = std::byte{0x40};
		}
	}
	weld::detail::Image code = code_image(kCluster);
	code.sections[0].offset = std::uint64_t{2} << 20;
	std::ranges::copy(weld_test::random_bytes(kCluster, 5), file.begin() + (std::ptrdiff_t{2} << 20));
	weld::detail::Workers four(4);
	for (const auto &[image, bytes] : {std::pair{&places, 3 * kCluster}, std::pair{&code, kCluster}}) {
		const std::vector<Reference> refs = weld::detail::find_references(*image, file);
		ASSERT_FALSE(refs.empty());
		for (weld::detail::Workers *workers : {static_cast<weld::detail::Workers *>(nullptr), &four}) {
			CountingOld source{.data = file};
			Bytes window(std::size_t{8} << 20);
			ExeFile view(weld::detail::old_reader(source), file.size(), window);
			Bytes taken(static_cast<std::size_t>(weld::detail::taken_bytes(file.size())));
			TableBudget budget;
			std::vector<Reference> found;
			std::mutex mutex;
			const auto add = [&](std::span<const Reference> batch) {
				const std::scoped_lock lock(mutex);
				found.insert(found.end(), batch.begin(), batch.end());
			};
			ASSERT_TRUE(weld::detail::for_each_reference(*image, view, taken, budget,
								     weld::detail::ReferenceSink(add), workers));
			std::ranges::sort(found, {}, &Reference::location);
			EXPECT_TRUE(same(found, refs));
			EXPECT_EQ(source.read_bytes, bytes) << (workers != nullptr);
		}
	}
}

TEST(ExeImage, AWindowOfAnySizeFindsWhatMemoryFinds)
{
	constexpr std::uint64_t kNoLimit = std::numeric_limits<std::uint64_t>::max();
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		const auto image = weld::detail::parse_image(file);
		ASSERT_TRUE(image) << seed.name;
		const std::vector<Reference> refs = weld::detail::find_references(*image, file);
		for (const std::size_t window :
		     {std::size_t{15}, std::size_t{16}, std::size_t{61}, std::size_t{4096}}) {
			const Found found = find_through(file, window, kNoLimit);
			EXPECT_TRUE(found.done) << seed.name << " " << window;
			EXPECT_TRUE(same(found.refs, refs)) << seed.name << " " << window;
		}
	}
}

TEST(ExeImage, StopsAtTheBudgetOfTableMemory)
{
	for (const Seed &seed : kSeeds) {
		const Bytes file = read_seed(seed.name);
		const Found all = find_through(file, 64, std::numeric_limits<std::uint64_t>::max());
		ASSERT_TRUE(all.done) << seed.name;
		EXPECT_TRUE(find_through(file, 64, all.units).done) << seed.name;
		const Found short_one = find_through(file, 64, all.units - 1);
		EXPECT_FALSE(short_one.done) << seed.name;
		EXPECT_LE(short_one.units, all.units - 1) << seed.name;
	}
	const Bytes pe = read_seed("pe/tables");
	TableBudget none(0);
	ExeFile view(pe);
	EXPECT_EQ(weld::detail::parse_image(view, none).error(), ImageError::kBudget);
}

TEST(ExeImage, AFailedReadIsReported)
{
	const Found found = find_through(read_seed("elf/pie"), 64, std::numeric_limits<std::uint64_t>::max(), true);
	EXPECT_FALSE(found.done);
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
