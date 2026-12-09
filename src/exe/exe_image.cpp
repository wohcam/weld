#include "exe/exe_image.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint16_t kPe32Plus = 0x20B;
constexpr std::uint32_t kCodeSection = 0x20;
constexpr std::uint32_t kExecutable = 0x20000000;
constexpr unsigned kBaseRelocDirectory = 5;
constexpr unsigned kExceptionDirectory = 3;
constexpr unsigned kRelocDir64 = 10;

constexpr std::uint16_t kElfExec = 2;
constexpr std::uint32_t kPtLoad = 1;
constexpr std::uint32_t kPtGnuEhFrame = 0x6474E550;
constexpr std::uint32_t kShtProgbits = 1;
constexpr std::uint32_t kShtRela = 4;
constexpr std::uint32_t kShtNobits = 8;
constexpr std::uint32_t kShtRelr = 19;
constexpr std::uint64_t kShfAlloc = 2;
constexpr std::uint64_t kShfExecinstr = 4;

template<class T> bool reserve(std::vector<T> &out, std::uint64_t count, std::uint64_t units, TableBudget &budget)
{
	if (!budget.take(count, units)) {
		return false;
	}
	out.reserve(static_cast<std::size_t>(count));
	return true;
}

// Calls block(offset, size) for each block of the PE base relocation table, as far as the table is well formed.
template<class Block> void for_each_reloc_block(ExeFile &file, Range relocs, const Block &block)
{
	std::uint64_t o = relocs.offset;
	const std::uint64_t end = relocs.offset + relocs.size;
	while (end - o >= 8) {
		const std::uint64_t size = file.le(o + 4, 4);
		if (size < 8 || size > end - o) {
			break;
		}
		block(o, size);
		o += size;
	}
}

// Sections may overlap or be many in a crafted file; the index is left empty then.
template<class Start> SectionIndex index_sections(const Image &image, const Start &start)
{
	SectionIndex index;
	for (std::size_t i = 0; i < image.sections.size(); ++i) {
		const Section &s = image.sections[i];
		if (!s.allocated || s.size == 0) {
			continue;
		}
		if (index.count == SectionIndex::kIndexed) {
			return {};
		}
		index.order[index.count++] = static_cast<std::uint16_t>(i);
	}
	const std::span<std::uint16_t> order = std::span(index.order).first(index.count);
	std::ranges::sort(order, {}, [&](std::uint16_t i) { return start(image.sections[i]); });
	for (std::size_t i = 1; i < order.size(); ++i) {
		const Section &before = image.sections[order[i - 1]];
		if (start(image.sections[order[i]]) - start(before) < before.size) {
			return {};
		}
	}
	return index;
}

void index_sections(Image &image)
{
	image.by_offset = index_sections(image, [](const Section &s) { return s.offset; });
	image.by_address = index_sections(image, [](const Section &s) { return s.address; });
}

std::expected<Image, ImageError> parse_pe(ExeFile &file, TableBudget &budget)
{
	if (!file.fits(0, 64)) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t pe = file.le(0x3C, 4);
	if (!file.fits(pe, 24) || file.le(pe, 4) != 0x00004550) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const FormatTraits *traits = format_traits(Container::kPe, static_cast<std::uint32_t>(file.le(pe + 4, 2)));
	if (traits == nullptr) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t sections = file.le(pe + 6, 2);
	const std::uint64_t optional_size = file.le(pe + 20, 2);
	const std::uint64_t opt = pe + 24;
	if (optional_size < 112 || !file.fits(opt, optional_size) || file.le(opt, 2) != kPe32Plus) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t directories = file.le(opt + 108, 4);
	if (directories > 16 || 112 + (8 * directories) > optional_size) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	Image image;
	image.format = traits->format;
	image.base = file.le(opt + 24, 8);
	const std::uint64_t size_of_image = file.le(opt + 56, 4);
	image.image_size = size_of_image;
	const std::uint64_t size_of_headers = file.le(opt + 60, 4);
	if (!reserve(image.address_ranges, 1, TableBudget::kRange, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	if (size_of_headers < size_of_image) {
		image.address_ranges.push_back({size_of_headers, size_of_image - size_of_headers});
	}
	const std::uint64_t table = opt + optional_size;
	if (!file.fits(table, sections * 40)) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	if (!reserve(image.sections, sections, TableBudget::kSection, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	for (std::uint64_t i = 0; i < sections; ++i) {
		const std::uint64_t h = table + (40 * i);
		Section s;
		s.memory_size = file.le(h + 8, 4);
		s.address = file.le(h + 12, 4);
		s.size = file.le(h + 16, 4);
		s.offset = file.le(h + 20, 4);
		const auto flags = static_cast<std::uint32_t>(file.le(h + 36, 4));
		if (!file.fits(s.offset, s.size)) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		s.size = s.memory_size != 0 ? std::min(s.size, s.memory_size) : s.size;
		s.code = (flags & kCodeSection) != 0 && (flags & kExecutable) != 0;
		s.allocated = true;
		image.sections.push_back(s);
	}
	index_sections(image);
	const auto directory = [&](unsigned index) -> std::optional<Range> {
		if (index >= directories) {
			return std::nullopt;
		}
		const std::uint64_t rva = file.le(opt + 112 + (std::uint64_t{8} * index), 4);
		const std::uint64_t size = file.le(opt + 116 + (std::uint64_t{8} * index), 4);
		const std::optional<std::uint64_t> at = to_offset(image, rva);
		if (size == 0 || !at || !to_offset(image, rva + size - 1) || !file.fits(*at, size)) {
			return std::nullopt;
		}
		return Range{*at, size};
	};
	if (const std::optional<Range> relocs = directory(kBaseRelocDirectory)) {
		image.base_relocations = *relocs;
		std::uint64_t count = 0;
		for_each_reloc_block(file, *relocs, [&](std::uint64_t o, std::uint64_t size) {
			for (std::uint64_t e = o + 8; e + 2 <= o + size; e += 2) {
				if ((file.le(e, 2) >> 12U) == kRelocDir64) {
					++count;
				}
			}
		});
		if (!reserve(image.relocated, count, TableBudget::kEntry, budget)) {
			return std::unexpected(ImageError::kBudget);
		}
		for_each_reloc_block(file, *relocs, [&](std::uint64_t o, std::uint64_t size) {
			const std::uint64_t page = file.le(o, 4);
			for (std::uint64_t e = o + 8; e + 2 <= o + size; e += 2) {
				const std::uint64_t entry = file.le(e, 2);
				if ((entry >> 12U) != kRelocDir64) {
					continue;
				}
				const std::optional<std::uint64_t> place = to_offset(image, page + (entry & 0xFFFU));
				if (place && file.fits(*place, 8)) {
					image.relocated.push_back(*place);
				}
			}
		});
	}
	if (const std::optional<Range> pdata = directory(kExceptionDirectory)) {
		// A function entry has 12 bytes on x86-64 and 8 on ARM64.
		const std::uint64_t entry = traits->isa == Isa::kArm64 ? 8 : 12;
		image.pdata = {pdata->offset, pdata->size / entry * entry};
	}
	return image;
}

// Calls place(address) for each place an SHT_RELR section relocates.
template<class Place> void for_each_relr(ExeFile &file, const Section &s, const Place &place)
{
	std::uint64_t where = 0;
	for (std::uint64_t o = s.offset; o + 8 <= s.offset + s.size; o += 8) {
		const std::uint64_t e = file.le(o, 8);
		if ((e & 1U) == 0) {
			place(e);
			where = e + 8;
			continue;
		}
		for (unsigned bit = 0; bit < 63; ++bit) {
			if (((e >> (bit + 1U)) & 1U) != 0) {
				place(where + (std::uint64_t{8} * bit));
			}
		}
		where += std::uint64_t{8} * 63;
	}
}

// Calls place(r_offset) for each RELATIVE entry of an SHT_RELA section.
template<class Place>
void for_each_relative(ExeFile &file, const Section &s, std::uint32_t relative, const Place &place)
{
	for (std::uint64_t o = s.offset; o + 24 <= s.offset + s.size; o += 24) {
		if (static_cast<std::uint32_t>(file.le(o + 8, 8)) == relative) {
			place(file.le(o, 8));
		}
	}
}

SectionName section_name(ExeFile &file, Range names, std::uint64_t name)
{
	// One more character than the longest name the rules compare, so that a longer name never compares equal.
	std::array<char, 14> text{};
	std::size_t length = 0;
	for (std::uint64_t c = name; c < names.size && length < text.size(); ++c) {
		const std::byte byte = file.at(names.offset + c);
		if (byte == std::byte{0}) {
			break;
		}
		text[length++] = static_cast<char>(byte);
	}
	const std::string_view seen(text.data(), length);
	if (seen == ".eh_frame") {
		return SectionName::kEhFrame;
	}
	if (seen == ".eh_frame_hdr") {
		return SectionName::kEhFrameHdr;
	}
	if (seen.starts_with(".eh_frame")) {
		return SectionName::kEhFrameOther;
	}
	return seen.starts_with(".rela") ? SectionName::kRela : SectionName::kOther;
}

std::expected<Image, ImageError> parse_elf(ExeFile &file, TableBudget &budget)
{
	if (!file.fits(0, 64) || file.le(0, 4) != 0x464C457F || file.le(4, 1) != 2 || file.le(5, 1) != 1) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const FormatTraits *traits = format_traits(Container::kElf, static_cast<std::uint32_t>(file.le(18, 2)));
	if (traits == nullptr) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	Image image;
	image.format = traits->format;
	image.fixed_address = file.le(16, 2) == kElfExec;
	const std::uint64_t phoff = file.le(32, 8);
	const std::uint64_t shoff = file.le(40, 8);
	const std::uint64_t phentsize = file.le(54, 2);
	const std::uint64_t phnum = file.le(56, 2);
	const std::uint64_t shentsize = file.le(58, 2);
	const std::uint64_t shnum = file.le(60, 2);
	const std::uint64_t shstrndx = file.le(62, 2);
	if (phnum != 0 && (phentsize < 56 || !file.fits(phoff, phentsize * phnum))) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	if (shnum != 0 && (shentsize < 64 || !file.fits(shoff, shentsize * shnum))) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	if (!reserve(image.address_ranges, phnum, TableBudget::kRange, budget) ||
	    !reserve(image.sections, shnum, TableBudget::kSection, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	Range gnu_eh_frame;
	for (std::uint64_t i = 0; i < phnum; ++i) {
		const std::uint64_t p = phoff + (phentsize * i);
		const auto type = static_cast<std::uint32_t>(file.le(p, 4));
		const std::uint64_t vaddr = file.le(p + 16, 8);
		const std::uint64_t memsz = file.le(p + 40, 8);
		if (type == kPtLoad && memsz != 0 && vaddr <= ~memsz) {
			image.address_ranges.push_back({vaddr, memsz});
		}
		if (type == kPtGnuEhFrame) {
			gnu_eh_frame = {file.le(p + 8, 8), file.le(p + 32, 8)};
		}
	}
	Range names;
	if (shstrndx < shnum) {
		const std::uint64_t h = shoff + (shentsize * shstrndx);
		names = {file.le(h + 24, 8), file.le(h + 32, 8)};
		if (!file.fits(names.offset, names.size)) {
			names = {};
		}
	}
	for (std::uint64_t i = 0; i < shnum; ++i) {
		const std::uint64_t h = shoff + (shentsize * i);
		const auto type = static_cast<std::uint32_t>(file.le(h + 4, 4));
		const std::uint64_t flags = file.le(h + 8, 8);
		Section s;
		s.name = section_name(file, names, file.le(h, 4));
		s.address = file.le(h + 16, 8);
		s.offset = file.le(h + 24, 8);
		s.memory_size = file.le(h + 32, 8);
		s.size = type == kShtNobits ? 0 : s.memory_size;
		// Go's linker gives SHT_NOBITS sections offsets past the end of the file.
		if ((type != kShtNobits && !file.fits(s.offset, s.size)) || s.address > ~s.memory_size) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		s.code = type == kShtProgbits && (flags & kShfExecinstr) != 0;
		s.allocated = (flags & kShfAlloc) != 0;
		s.rela = type == kShtRela && file.le(h + 56, 8) == 24;
		s.relr = type == kShtRelr && file.le(h + 56, 8) == 8;
		if (s.name == SectionName::kEhFrame && s.size != 0) {
			image.eh_frame = {s.offset, s.size};
		}
		if (s.name == SectionName::kEhFrameHdr && s.size != 0) {
			image.eh_frame_hdr = {s.offset, s.size};
		}
		image.sections.push_back(s);
	}
	index_sections(image);
	if (image.eh_frame_hdr.size == 0 && file.fits(gnu_eh_frame.offset, gnu_eh_frame.size)) {
		image.eh_frame_hdr = gnu_eh_frame;
	}
	std::uint64_t count = 0;
	const auto counted = [&](std::uint64_t) {
		++count;
	};
	const auto add = [&](std::uint64_t address) {
		const std::optional<std::uint64_t> o = to_offset(image, address);
		if (o && file.fits(*o, 8)) {
			image.relocated.push_back(*o);
		}
	};
	for (const Section &s : image.sections) {
		if (s.relr) {
			for_each_relr(file, s, counted);
		} else if (s.rela) {
			for_each_relative(file, s, traits->relative, counted);
		}
	}
	if (!reserve(image.relocated, count, TableBudget::kEntry, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	for (const Section &s : image.sections) {
		if (s.relr) {
			for_each_relr(file, s, add);
		} else if (s.rela) {
			for_each_relative(file, s, traits->relative, add);
		}
	}
	return image;
}

} // namespace

FileView ExeFile::view(std::uint64_t offset, std::uint64_t most) noexcept
{
	if (guard_ != nullptr) {
		return {mapped_, 0};
	}
	if (window_.empty()) {
		return {view_, 0};
	}
	if (offset >= ahead_begin_ && offset - ahead_begin_ <= kMaxRead && offset - ahead_begin_ < ahead_.size()) {
		current_ ^= 1U;
		view_ = ahead_.subspan(static_cast<std::size_t>(offset - ahead_begin_));
		begin_ = offset;
		ahead_ = {};
		return {view_, begin_};
	}
	ahead_ = {};
	load(offset, static_cast<std::size_t>(std::min<std::uint64_t>(window_.size(), most)));
	return {view_, begin_};
}

void ExeFile::read_ahead(std::uint64_t offset, std::uint64_t most) noexcept
{
	if (half_ != 0 && offset < size_) {
		ahead_ = fill(part(current_ ^ 1U), offset,
			      static_cast<std::size_t>(std::min<std::uint64_t>(half_, most)));
		ahead_begin_ = offset;
	}
}

std::span<const std::byte> ExeFile::fill(std::span<std::byte> into, std::uint64_t offset, std::size_t most) noexcept
{
	const auto length = static_cast<std::size_t>(std::min<std::uint64_t>({into.size(), most, size_ - offset}));
	const std::span<std::byte> bytes = into.first(length);
	if (!failed()) {
		bool ok = false;
		if (guard_ != nullptr) {
			ok = guard_read([&] { std::memcpy(bytes.data(), mapped_.data() + offset, length); });
		} else {
			ok = reader_.read(reader_.context, offset, bytes);
		}
		if (!ok) {
			mark_failed();
		}
	}
	if (failed()) {
		std::ranges::fill(bytes, std::byte{0});
	}
	return bytes;
}

void ExeFile::load(std::uint64_t offset, std::size_t most) noexcept
{
	view_ = fill(part(current_), offset, most);
	begin_ = offset;
}

std::expected<Image, ImageError> parse_image(ExeFile &file, TableBudget &budget)
{
	std::expected<Image, ImageError> image = file.fits(0, 4) && file.le(0, 2) == 0x5A4D ? parse_pe(file, budget)
											    : parse_elf(file, budget);
	if (image) {
		if (!image->address_ranges.empty()) {
			std::uint64_t lo = std::numeric_limits<std::uint64_t>::max();
			std::uint64_t hi = 0;
			for (const Range &r : image->address_ranges) {
				if (r.size == 0) {
					continue;
				}
				lo = std::min(lo, r.offset);
				hi = std::max(hi, r.offset + r.size);
			}
			if (hi > lo) {
				image->target_lo = lo;
				image->target_span = hi - lo;
			}
		}
		std::vector<std::uint64_t> &places = image->relocated;
		if (!std::ranges::is_sorted(places)) {
			std::ranges::sort(places);
		}
		const auto [first, last] = std::ranges::unique(places);
		places.erase(first, last);
	}
	return image;
}

std::expected<Image, ImageError> parse_image(std::span<const std::byte> file)
{
	ExeFile view(file);
	TableBudget budget;
	return parse_image(view, budget);
}

std::optional<std::uint64_t> to_offset_in_order(const Image &image, std::uint64_t address) noexcept
{
	for (const Section &s : image.sections) {
		if (s.allocated && s.size != 0 && address >= s.address && address - s.address < s.size) {
			return s.offset + (address - s.address);
		}
	}
	return std::nullopt;
}

std::optional<std::uint64_t> to_address_in_order(const Image &image, std::uint64_t offset) noexcept
{
	for (const Section &s : image.sections) {
		if (s.allocated && s.size != 0 && offset >= s.offset && offset - s.offset < s.size) {
			return s.address + (offset - s.offset);
		}
	}
	return std::nullopt;
}

} // namespace weld::detail
