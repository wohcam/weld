#include "exe_image.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint16_t kMachineAmd64 = 0x8664;
constexpr std::uint16_t kPe32Plus = 0x20B;
constexpr std::uint32_t kCodeSection = 0x20;
constexpr std::uint32_t kExecutable = 0x20000000;
constexpr unsigned kBaseRelocDirectory = 5;
constexpr unsigned kExceptionDirectory = 3;
constexpr unsigned kRelocDir64 = 10;

constexpr std::uint16_t kElfX8664 = 62;
constexpr std::uint16_t kElfExec = 2;
constexpr std::uint32_t kPtLoad = 1;
constexpr std::uint32_t kPtGnuEhFrame = 0x6474E550;
constexpr std::uint32_t kShtProgbits = 1;
constexpr std::uint32_t kShtRela = 4;
constexpr std::uint32_t kShtNobits = 8;
constexpr std::uint32_t kShtRelr = 19;
constexpr std::uint64_t kShfAlloc = 2;
constexpr std::uint64_t kShfExecinstr = 4;
constexpr std::uint32_t kRelative = 8;

bool fits(std::span<const std::byte> file, std::uint64_t offset, std::uint64_t size) noexcept
{
	return offset <= file.size() && size <= file.size() - offset;
}

std::expected<Image, ImageError> parse_pe(std::span<const std::byte> file)
{
	if (!fits(file, 0, 64)) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t pe = load_le(file, 0x3C, 4);
	if (!fits(file, pe, 24) || load_le(file, pe, 4) != 0x00004550 || load_le(file, pe + 4, 2) != kMachineAmd64) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t sections = load_le(file, pe + 6, 2);
	const std::uint64_t optional_size = load_le(file, pe + 20, 2);
	const std::uint64_t opt = pe + 24;
	if (optional_size < 112 || !fits(file, opt, optional_size) || load_le(file, opt, 2) != kPe32Plus) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t directories = load_le(file, opt + 108, 4);
	if (directories > 16 || 112 + (8 * directories) > optional_size) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	Image image;
	image.format = ExeFormat::kPe;
	image.base = load_le(file, opt + 24, 8);
	const std::uint64_t size_of_image = load_le(file, opt + 56, 4);
	image.image_size = size_of_image;
	const std::uint64_t size_of_headers = load_le(file, opt + 60, 4);
	if (size_of_headers < size_of_image) {
		image.address_ranges.push_back({size_of_headers, size_of_image - size_of_headers});
	}
	const std::uint64_t table = opt + optional_size;
	if (!fits(file, table, sections * 40)) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	for (std::uint64_t i = 0; i < sections; ++i) {
		const std::uint64_t h = table + (40 * i);
		Section s;
		for (std::uint64_t c = 0; c < 8 && file[h + c] != std::byte{0}; ++c) {
			s.name.push_back(static_cast<char>(file[h + c]));
		}
		s.memory_size = load_le(file, h + 8, 4);
		s.address = load_le(file, h + 12, 4);
		s.size = load_le(file, h + 16, 4);
		s.offset = load_le(file, h + 20, 4);
		const auto flags = static_cast<std::uint32_t>(load_le(file, h + 36, 4));
		if (!fits(file, s.offset, s.size)) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		s.size = s.memory_size != 0 ? std::min(s.size, s.memory_size) : s.size;
		s.code = (flags & kCodeSection) != 0 && (flags & kExecutable) != 0;
		s.allocated = true;
		image.sections.push_back(std::move(s));
	}
	const auto directory = [&](unsigned index) -> std::optional<Range> {
		if (index >= directories) {
			return std::nullopt;
		}
		const std::uint64_t rva = load_le(file, opt + 112 + (std::uint64_t{8} * index), 4);
		const std::uint64_t size = load_le(file, opt + 116 + (std::uint64_t{8} * index), 4);
		const std::optional<std::uint64_t> at = to_offset(image, rva);
		if (size == 0 || !at || !to_offset(image, rva + size - 1) || !fits(file, *at, size)) {
			return std::nullopt;
		}
		return Range{*at, size};
	};
	if (const std::optional<Range> relocs = directory(kBaseRelocDirectory)) {
		std::uint64_t o = relocs->offset;
		const std::uint64_t end = relocs->offset + relocs->size;
		while (end - o >= 8) {
			const std::uint64_t page = load_le(file, o, 4);
			const std::uint64_t block = load_le(file, o + 4, 4);
			if (block < 8 || block > end - o) {
				break;
			}
			for (std::uint64_t e = o + 8; e + 2 <= o + block; e += 2) {
				const std::uint64_t entry = load_le(file, e, 2);
				if ((entry >> 12U) != kRelocDir64) {
					continue;
				}
				const std::optional<std::uint64_t> place = to_offset(image, page + (entry & 0xFFFU));
				if (place && fits(file, *place, 8)) {
					image.relocated.push_back(*place);
				}
			}
			o += block;
		}
	}
	if (const std::optional<Range> pdata = directory(kExceptionDirectory)) {
		for (std::uint64_t o = pdata->offset; o + 12 <= pdata->offset + pdata->size; o += 12) {
			image.pdata.push_back(o);
		}
	}
	return image;
}

void relr_places(std::span<const std::byte> file, const Section &s, std::vector<std::uint64_t> &out)
{
	std::uint64_t where = 0;
	for (std::uint64_t o = s.offset; o + 8 <= s.offset + s.size; o += 8) {
		const std::uint64_t e = load_le(file, o, 8);
		if ((e & 1U) == 0) {
			out.push_back(e);
			where = e + 8;
			continue;
		}
		for (unsigned bit = 0; bit < 63; ++bit) {
			if (((e >> (bit + 1U)) & 1U) != 0) {
				out.push_back(where + (std::uint64_t{8} * bit));
			}
		}
		where += std::uint64_t{8} * 63;
	}
}

std::expected<Image, ImageError> parse_elf(std::span<const std::byte> file)
{
	if (!fits(file, 0, 64) || load_le(file, 0, 4) != 0x464C457F || load_le(file, 4, 1) != 2 ||
	    load_le(file, 5, 1) != 1 || load_le(file, 18, 2) != kElfX8664) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	Image image;
	image.format = ExeFormat::kElf;
	image.fixed_address = load_le(file, 16, 2) == kElfExec;
	const std::uint64_t phoff = load_le(file, 32, 8);
	const std::uint64_t shoff = load_le(file, 40, 8);
	const std::uint64_t phentsize = load_le(file, 54, 2);
	const std::uint64_t phnum = load_le(file, 56, 2);
	const std::uint64_t shentsize = load_le(file, 58, 2);
	const std::uint64_t shnum = load_le(file, 60, 2);
	const std::uint64_t shstrndx = load_le(file, 62, 2);
	if (phnum != 0 && (phentsize < 56 || !fits(file, phoff, phentsize * phnum))) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	if (shnum != 0 && (shentsize < 64 || !fits(file, shoff, shentsize * shnum))) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	Range gnu_eh_frame;
	for (std::uint64_t i = 0; i < phnum; ++i) {
		const std::uint64_t p = phoff + (phentsize * i);
		const auto type = static_cast<std::uint32_t>(load_le(file, p, 4));
		const std::uint64_t vaddr = load_le(file, p + 16, 8);
		const std::uint64_t memsz = load_le(file, p + 40, 8);
		if (type == kPtLoad && memsz != 0 && vaddr <= ~memsz) {
			image.address_ranges.push_back({vaddr, memsz});
		}
		if (type == kPtGnuEhFrame) {
			gnu_eh_frame = {load_le(file, p + 8, 8), load_le(file, p + 32, 8)};
		}
	}
	Range names;
	if (shstrndx < shnum) {
		const std::uint64_t h = shoff + (shentsize * shstrndx);
		names = {load_le(file, h + 24, 8), load_le(file, h + 32, 8)};
		if (!fits(file, names.offset, names.size)) {
			names = {};
		}
	}
	std::vector<std::uint64_t> addresses;
	for (std::uint64_t i = 0; i < shnum; ++i) {
		const std::uint64_t h = shoff + (shentsize * i);
		const auto type = static_cast<std::uint32_t>(load_le(file, h + 4, 4));
		const std::uint64_t flags = load_le(file, h + 8, 8);
		Section s;
		const std::uint64_t name = load_le(file, h, 4);
		for (std::uint64_t c = name; c < names.size && file[names.offset + c] != std::byte{0}; ++c) {
			s.name.push_back(static_cast<char>(file[names.offset + c]));
		}
		s.address = load_le(file, h + 16, 8);
		s.offset = load_le(file, h + 24, 8);
		s.memory_size = load_le(file, h + 32, 8);
		s.size = type == kShtNobits ? 0 : s.memory_size;
		// Go's linker gives SHT_NOBITS sections offsets past the end of the file.
		if ((type != kShtNobits && !fits(file, s.offset, s.size)) || s.address > ~s.memory_size) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		s.code = type == kShtProgbits && (flags & kShfExecinstr) != 0;
		s.allocated = (flags & kShfAlloc) != 0;
		if (type == kShtRela && load_le(file, h + 56, 8) == 24) {
			for (std::uint64_t o = s.offset; o + 24 <= s.offset + s.size; o += 24) {
				image.rela.push_back(o);
			}
		}
		if (type == kShtRelr && load_le(file, h + 56, 8) == 8) {
			relr_places(file, s, addresses);
		}
		if (s.name == ".eh_frame" && s.size != 0) {
			image.eh_frame = {s.offset, s.size};
		}
		if (s.name == ".eh_frame_hdr" && s.size != 0) {
			image.eh_frame_hdr = {s.offset, s.size};
		}
		image.sections.push_back(std::move(s));
	}
	if (image.eh_frame_hdr.size == 0 && fits(file, gnu_eh_frame.offset, gnu_eh_frame.size)) {
		image.eh_frame_hdr = gnu_eh_frame;
	}
	for (const std::uint64_t address : addresses) {
		const std::optional<std::uint64_t> o = to_offset(image, address);
		if (o && fits(file, *o, 8)) {
			image.relocated.push_back(*o);
		}
	}
	for (const std::uint64_t r : image.rela) {
		if (static_cast<std::uint32_t>(load_le(file, r + 8, 8)) == kRelative) {
			const std::optional<std::uint64_t> o = to_offset(image, load_le(file, r, 8));
			if (o && fits(file, *o, 8)) {
				image.relocated.push_back(*o);
			}
		}
	}
	return image;
}

} // namespace

std::uint64_t load_le(std::span<const std::byte> file, std::uint64_t offset, unsigned width) noexcept
{
	std::uint64_t v = 0;
	for (unsigned i = 0; i < width; ++i) {
		v |= std::to_integer<std::uint64_t>(file[offset + i]) << (8U * i);
	}
	return v;
}

std::expected<Image, ImageError> parse_image(std::span<const std::byte> file)
{
	std::expected<Image, ImageError> image = fits(file, 0, 4) && load_le(file, 0, 2) == 0x5A4D ? parse_pe(file)
												   : parse_elf(file);
	if (image) {
		std::ranges::sort(image->relocated);
		const auto [first, last] = std::ranges::unique(image->relocated);
		image->relocated.erase(first, last);
	}
	return image;
}

std::optional<std::uint64_t> to_offset(const Image &image, std::uint64_t address) noexcept
{
	for (const Section &s : image.sections) {
		if (s.allocated && s.size != 0 && address >= s.address && address - s.address < s.size) {
			return s.offset + (address - s.address);
		}
	}
	return std::nullopt;
}

std::optional<std::uint64_t> to_address(const Image &image, std::uint64_t offset) noexcept
{
	for (const Section &s : image.sections) {
		if (s.allocated && s.size != 0 && offset >= s.offset && offset - s.offset < s.size) {
			return s.address + (offset - s.offset);
		}
	}
	return std::nullopt;
}

bool is_target(const Image &image, std::uint64_t address) noexcept
{
	return std::ranges::any_of(image.address_ranges,
				   [&](const Range &r) { return address >= r.offset && address - r.offset < r.size; });
}

} // namespace weld::detail
