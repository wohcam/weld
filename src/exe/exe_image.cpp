#include "exe/exe_image.hpp"

#include "exe/cil.hpp"
#include "exe/dex.hpp"
#include "exe/exe_references.hpp"
#include "exe/leb.hpp"
#include "exe/wasm.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint16_t kPe32 = 0x10B;
constexpr std::uint16_t kPe32Plus = 0x20B;
constexpr std::uint32_t kCodeSection = 0x20;
constexpr std::uint32_t kExecutable = 0x20000000;
constexpr unsigned kBaseRelocDirectory = 5;
constexpr unsigned kExceptionDirectory = 3;
constexpr unsigned kRelocHighLow = 3;
constexpr unsigned kRelocDir64 = 10;

constexpr std::uint16_t kElfExec = 2;
constexpr std::uint32_t kPtLoad = 1;
constexpr std::uint32_t kPtGnuEhFrame = 0x6474E550;
constexpr std::uint32_t kShtProgbits = 1;
constexpr std::uint32_t kShtSymtab = 2;
constexpr std::uint32_t kShtRela = 4;
constexpr std::uint32_t kShtNobits = 8;
constexpr std::uint32_t kShtDynamic = 6;
constexpr std::uint32_t kShtRel = 9;
constexpr std::uint32_t kShtDynsym = 11;
constexpr std::uint32_t kShtRelr = 19;
constexpr std::uint32_t kShtArmExidx = 0x70000001;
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
	std::array<std::uint16_t, SectionIndex::kIndexed> held{};
	std::size_t count = 0;
	for (std::size_t i = 0; i < image.sections.size(); ++i) {
		const Section &s = image.sections[i];
		if (s.size == 0 || (!s.allocated && !s.code)) {
			continue;
		}
		if (count == held.size()) {
			image.shared_bytes = true;
			return;
		}
		held.at(count++) = static_cast<std::uint16_t>(i);
	}
	const std::span<std::uint16_t> order = std::span(held).first(count);
	std::ranges::sort(order, {}, [&](std::uint16_t i) { return image.sections[i].offset; });
	image.shared_bytes = std::ranges::adjacent_find(order, [&](std::uint16_t a, std::uint16_t b) {
				     return image.sections[b].offset - image.sections[a].offset <
					    image.sections[a].size;
			     }) != order.end();
}

constexpr unsigned kCliDirectory = 14;
constexpr std::uint32_t kMetadataSignature = 0x424A5342;
constexpr std::uint64_t kCliHeader = 72;

// The .NET metadata of a PE image whose CLI header, metadata root, streams and tables lie inside the file and its
// sections, the tables being of the kinds 0 to 0x2C. Leaves image.cli as it is otherwise.
template<class Offset> void parse_cli(ExeFile &file, Image &image, Range cli, const Offset &offset_of)
{
	CliMetadata m;
	if (cli.size < kCliHeader) {
		return;
	}
	m.header = {.offset = cli.offset, .size = kCliHeader};
	const std::optional<Range> root = offset_of(file.le(cli.offset + 8, 4), file.le(cli.offset + 12, 4));
	if (!root || root->size < 20 || file.le(root->offset, 4) != kMetadataSignature) {
		return;
	}
	const std::uint64_t version = file.le(root->offset + 12, 4);
	if (version > root->size - 20) {
		return;
	}
	const std::uint64_t end = root->offset + root->size;
	std::uint64_t p = root->offset + 16 + version + 2;
	const std::uint64_t streams = file.le(p, 2);
	p += 2;
	std::optional<Range> tables;
	for (std::uint64_t i = 0; i < streams; ++i) {
		if (end - p < 9) {
			return;
		}
		const Range stream{.offset = root->offset + file.le(p, 4), .size = file.le(p + 4, 4)};
		// A name has at most 31 bytes before its 0 byte; only names of at most 8 are compared.
		std::array<char, 9> name{};
		std::uint64_t length = 0;
		while (length < 32 && p + 8 + length < end && file.at(p + 8 + length) != std::byte{0}) {
			if (length < name.size()) {
				name.at(static_cast<std::size_t>(length)) = static_cast<char>(file.at(p + 8 + length));
			}
			++length;
		}
		if (length == 32) {
			return;
		}
		p += 8 + ((length + 4) & ~std::uint64_t{3});
		if (stream.offset > end || stream.size > end - stream.offset || p > end) {
			return;
		}
		const std::string_view seen(name.data(), static_cast<std::size_t>(std::min<std::uint64_t>(length, 9)));
		if (seen == "#~" || seen == "#-") {
			tables = stream;
		} else if (seen == "#Strings") {
			m.strings = stream.size;
		} else if (seen == "#US") {
			m.user_strings = stream.size;
		} else if (seen == "#Blob") {
			m.blobs = stream.size;
		}
	}
	if (!tables || tables->size < 24) {
		return;
	}
	const std::uint64_t heaps = file.le(tables->offset + 6, 1);
	const std::uint64_t valid = file.le(tables->offset + 8, 8);
	if ((valid >> cil::kTables) != 0) {
		return;
	}
	m.string_index = (heaps & 1U) != 0 ? 4 : 2;
	m.guid_index = (heaps & 2U) != 0 ? 4 : 2;
	m.blob_index = (heaps & 4U) != 0 ? 4 : 2;
	p = tables->offset + 24;
	const std::uint64_t tables_end = tables->offset + tables->size;
	for (unsigned t = 0; t < cil::kTables; ++t) {
		if (((valid >> t) & 1U) != 0) {
			if (tables_end - p < 4) {
				return;
			}
			m.rows.at(t) = file.le(p, 4);
			p += 4;
			if (m.rows.at(t) >= (std::uint64_t{1} << 24)) {
				return;
			}
		}
	}
	if ((heaps & 0x40U) != 0) {
		p += 4;
	}
	for (unsigned t = 0; t < cil::kTables; ++t) {
		m.table_index.at(t) = m.rows.at(t) < 0x10000 ? 2 : 4;
	}
	for (unsigned f = 0; f < cil::kFamilies; ++f) {
		const cil::FamilySpec &family = cil::kFamilySpecs.at(f);
		std::uint64_t most = 0;
		for (unsigned k = 0; k < family.count; ++k) {
			const std::uint8_t t = family.tables.at(k);
			most = std::max(most, t < cil::kTables ? m.rows.at(t) : 0);
		}
		m.coded_index.at(f) = most < (std::uint64_t{1} << (16U - family.bits)) ? 2 : 4;
	}
	for (unsigned t = 0; t < cil::kTables; ++t) {
		const cil::TableSpec &spec = cil::kTableSpecs.at(t);
		unsigned bytes = 0;
		for (unsigned c = 0; c < spec.count; ++c) {
			const cil::ColumnSpec column = spec.columns.at(c);
			switch (column.column) {
			case cil::Column::kFixed1:
				bytes += 1;
				break;
			case cil::Column::kFixed2:
				bytes += 2;
				break;
			case cil::Column::kFixed4:
			case cil::Column::kRva:
				bytes += 4;
				break;
			case cil::Column::kString:
				bytes += m.string_index;
				break;
			case cil::Column::kGuid:
				bytes += m.guid_index;
				break;
			case cil::Column::kBlob:
				bytes += m.blob_index;
				break;
			case cil::Column::kTable:
				bytes += m.table_index.at(column.of);
				break;
			case cil::Column::kCoded:
				bytes += m.coded_index.at(column.of);
				break;
			}
		}
		m.row_bytes.at(t) = static_cast<std::uint8_t>(bytes);
		m.table.at(t) = p;
		if (p > tables_end || m.rows.at(t) * bytes > tables_end - p) {
			return;
		}
		p += m.rows.at(t) * bytes;
	}
	const std::uint64_t flags = file.le(cli.offset + 16, 4);
	m.native = (flags & 1U) == 0 || file.le(cli.offset + 68, 4) != 0;
	m.present = true;
	image.cli = m;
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
	// PE32 has a 4-byte ImageBase where PE32+ has 8, and a BaseOfData field before it.
	const bool wide = traits->pointer == 8;
	const std::uint64_t fixed = wide ? 112 : 96;
	if (optional_size < fixed || !file.fits(opt, optional_size) || file.le(opt, 2) != (wide ? kPe32Plus : kPe32)) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t directories = file.le(opt + fixed - 4, 4);
	if (directories > 16 || fixed + (8 * directories) > optional_size) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	Image image;
	image.format = traits->format;
	image.base = wide ? file.le(opt + 24, 8) : file.le(opt + 28, 4);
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
		const std::uint64_t rva = file.le(opt + fixed + (std::uint64_t{8} * index), 4);
		const std::uint64_t size = file.le(opt + fixed + 4 + (std::uint64_t{8} * index), 4);
		const std::optional<std::uint64_t> at = to_offset(image, rva);
		if (size == 0 || !at || !to_offset(image, rva + size - 1) || !file.fits(*at, size)) {
			return std::nullopt;
		}
		return Range{*at, size};
	};
	if (const std::optional<Range> relocs = directory(kBaseRelocDirectory)) {
		image.base_relocations = *relocs;
		const unsigned type = wide ? kRelocDir64 : kRelocHighLow;
		std::uint64_t count = 0;
		for_each_reloc_block(file, *relocs, [&](std::uint64_t o, std::uint64_t size) {
			for (std::uint64_t e = o + 8; e + 2 <= o + size; e += 2) {
				if ((file.le(e, 2) >> 12U) == type) {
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
				if ((entry >> 12U) != type) {
					continue;
				}
				const std::optional<std::uint64_t> place = to_offset(image, page + (entry & 0xFFFU));
				if (place && file.fits(*place, traits->pointer)) {
					image.relocated.push_back(*place);
				}
			}
		});
	}
	// A function entry has 12 bytes on x86-64 and 8 on ARM64; x86 code has none.
	const std::optional<Range> pdata = traits->isa != Isa::kX86 ? directory(kExceptionDirectory)
								    : std::optional<Range>{};
	if (pdata) {
		const std::uint64_t entry = traits->isa == Isa::kArm64 ? 8 : 12;
		image.pdata = {pdata->offset, pdata->size / entry * entry};
	}
	if (const std::optional<Range> cli = directory(kCliDirectory)) {
		parse_cli(file, image, *cli, [&](std::uint64_t rva, std::uint64_t size) -> std::optional<Range> {
			const std::optional<std::uint64_t> at = to_offset(image, rva);
			if (size == 0 || !at || !to_offset(image, rva + size - 1) || !file.fits(*at, size)) {
				return std::nullopt;
			}
			return Range{*at, size};
		});
	}
	if (image.cli.present) {
		const CliMetadata &m = image.cli;
		std::vector<Range> spaces;
		for (unsigned t = 0; t < cil::kTables; ++t) {
			if (m.rows.at(t) != 0) {
				spaces.push_back({cil::base(cil::Space::kToken) + (std::uint64_t{t} << 24U) + 1,
						  m.rows.at(t) + 1});
			}
		}
		spaces.push_back({cil::base(cil::Space::kToken) + (std::uint64_t{cil::kUserStrings} << 24U) + 1,
				  std::min<std::uint64_t>(m.user_strings, (std::uint64_t{1} << 24U) - 1)});
		spaces.push_back({cil::base(cil::Space::kStrings) + 1, m.strings});
		spaces.push_back({cil::base(cil::Space::kBlob) + 1, m.blobs});
		if (!budget.take(spaces.size(), TableBudget::kRange)) {
			return std::unexpected(ImageError::kBudget);
		}
		image.address_ranges.insert(image.address_ranges.end(), spaces.begin(), spaces.end());
	}
	return image;
}

// Calls place(address) for each place an SHT_RELR section with entries of pointer bytes relocates.
template<class Place> void for_each_relr(ExeFile &file, const Section &s, unsigned pointer, const Place &place)
{
	const unsigned bits = (8 * pointer) - 1;
	std::uint64_t where = 0;
	for (std::uint64_t o = s.offset; o + pointer <= s.offset + s.size; o += pointer) {
		const std::uint64_t e = file.le(o, pointer);
		if ((e & 1U) == 0) {
			place(e);
			where = e + pointer;
			continue;
		}
		for (unsigned bit = 0; bit < bits; ++bit) {
			if (((e >> (bit + 1U)) & 1U) != 0) {
				place(where + (std::uint64_t{pointer} * bit));
			}
		}
		where += std::uint64_t{pointer} * bits;
	}
}

// Calls place(r_offset) for each RELATIVE entry of an ELF64 SHT_RELA or an ELF32 SHT_REL section.
template<class Place>
void for_each_relative(ExeFile &file, const Section &s, std::uint32_t relative, unsigned pointer, const Place &place)
{
	const std::uint64_t entry = pointer == 8 ? 24 : 8;
	for (std::uint64_t o = s.offset; o + entry <= s.offset + s.size; o += entry) {
		const std::uint64_t info = file.le(o + pointer, pointer);
		if ((pointer == 8 ? static_cast<std::uint32_t>(info) : info & 0xFFU) == relative) {
			place(file.le(o, pointer));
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
	if (!file.fits(0, 52) || file.le(0, 4) != 0x464C457F || file.le(5, 1) != 1) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const FormatTraits *traits = format_traits(Container::kElf, static_cast<std::uint32_t>(file.le(18, 2)));
	if (traits == nullptr) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	// ELF32 (class 1) has 4-byte addresses and offsets, so its headers are laid out more tightly than ELF64's.
	const unsigned pointer = traits->pointer;
	const bool wide = pointer == 8;
	if (file.le(4, 1) != (wide ? 2U : 1U) || (wide && !file.fits(0, 64))) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const auto at = [&](std::uint64_t base, std::uint64_t wide_at, std::uint64_t narrow_at) {
		return file.le(base + (wide ? wide_at : narrow_at), pointer);
	};
	const std::uint64_t half = wide ? 0 : 12;
	Image image;
	image.format = traits->format;
	image.fixed_address = file.le(16, 2) == kElfExec;
	const std::uint64_t phoff = at(0, 32, 28);
	const std::uint64_t shoff = at(0, 40, 32);
	const std::uint64_t phentsize = file.le(54 - half, 2);
	const std::uint64_t phnum = file.le(56 - half, 2);
	const std::uint64_t shentsize = file.le(58 - half, 2);
	const std::uint64_t shnum = file.le(60 - half, 2);
	const std::uint64_t shstrndx = file.le(62 - half, 2);
	if (phnum != 0 && (phentsize < (wide ? 56U : 32U) || !file.fits(phoff, phentsize * phnum))) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	if (shnum != 0 && (shentsize < (wide ? 64U : 40U) || !file.fits(shoff, shentsize * shnum))) {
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
		const std::uint64_t vaddr = at(p, 16, 8);
		const std::uint64_t memsz = at(p, 40, 20);
		if (type == kPtLoad && memsz != 0 && vaddr <= ~memsz) {
			image.address_ranges.push_back({vaddr, memsz});
		}
		if (type == kPtGnuEhFrame) {
			gnu_eh_frame = {at(p, 8, 4), at(p, 32, 16)};
		}
	}
	Range names;
	if (shstrndx < shnum) {
		const std::uint64_t h = shoff + (shentsize * shstrndx);
		names = {at(h, 24, 16), at(h, 32, 20)};
		if (!file.fits(names.offset, names.size)) {
			names = {};
		}
	}
	const std::uint64_t relocation_entry = wide ? 24 : 8;
	const std::uint64_t symbol_entry = wide ? 24 : 16;
	for (std::uint64_t i = 0; i < shnum; ++i) {
		const std::uint64_t h = shoff + (shentsize * i);
		const auto type = static_cast<std::uint32_t>(file.le(h + 4, 4));
		const std::uint64_t flags = at(h, 8, 8);
		const std::uint64_t entry_size = at(h, 56, 36);
		Section s;
		s.name = section_name(file, names, file.le(h, 4));
		s.address = at(h, 16, 12);
		s.offset = at(h, 24, 16);
		s.memory_size = at(h, 32, 20);
		s.size = type == kShtNobits ? 0 : s.memory_size;
		// Go's linker gives SHT_NOBITS sections offsets past the end of the file.
		if ((type != kShtNobits && !file.fits(s.offset, s.size)) || s.address > ~s.memory_size) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		s.code = type == kShtProgbits && (flags & kShfExecinstr) != 0;
		s.allocated = (flags & kShfAlloc) != 0;
		s.rela = type == (wide ? kShtRela : kShtRel) && entry_size == relocation_entry;
		s.relr = type == kShtRelr && entry_size == pointer;
		if ((type == kShtSymtab || type == kShtDynsym) && entry_size == symbol_entry && s.size != 0) {
			(type == kShtSymtab ? image.symbols : image.dynamic_symbols) = {s.offset, s.size};
		}
		if (s.name == SectionName::kEhFrame && s.size != 0) {
			image.eh_frame = {s.offset, s.size};
		}
		if (type == kShtArmExidx && traits->isa == Isa::kArm && s.size >= 8) {
			image.exidx = {s.offset, s.size / 8 * 8};
		}
		if (type == kShtDynamic && traits->isa == Isa::kX86) {
			for (std::uint64_t d = s.offset; s.offset + s.size - d >= 8; d += 8) {
				const std::uint64_t tag = file.le(d, 4);
				if (tag == 3) {
					image.got = file.le(d + 4, 4);
				}
				if (tag == 0 || tag == 3) {
					break;
				}
			}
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
		if (o && file.fits(*o, pointer)) {
			image.relocated.push_back(*o);
		}
	};
	for (const Section &s : image.sections) {
		if (s.relr) {
			for_each_relr(file, s, pointer, counted);
		} else if (s.rela) {
			for_each_relative(file, s, traits->relative, pointer, counted);
		}
	}
	if (!reserve(image.relocated, count, TableBudget::kEntry, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	for (const Section &s : image.sections) {
		if (s.relr) {
			for_each_relr(file, s, pointer, add);
		} else if (s.rela) {
			for_each_relative(file, s, traits->relative, pointer, add);
		}
	}
	return image;
}

constexpr std::uint32_t kMachMagic64 = 0xFEEDFACF;
// CA FE BA BE read little-endian; a Universal file's header is big-endian.
constexpr std::uint32_t kUniversalMagic = 0xBEBAFECA;
constexpr std::uint32_t kLcSegment64 = 0x19;
constexpr std::uint32_t kLcSymtab = 0x2;
constexpr std::uint32_t kLcDyldInfo = 0x22;
constexpr std::uint32_t kLcDyldInfoOnly = 0x80000022;
constexpr std::uint32_t kLcDyldChainedFixups = 0x80000034;
constexpr std::uint32_t kMachCode = 0x80000400;

struct Segment {
	std::uint64_t address = 0;
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
};

// The uleb128 at at, which moves past it, when it ends before end and has at most 64 bits.
std::optional<std::uint64_t> uleb_at(ExeFile &file, std::uint64_t &at, std::uint64_t end)
{
	std::uint64_t value = 0;
	for (unsigned shift = 0; at < end && shift < 64; shift += 7) {
		const std::uint64_t byte = file.le(at++, 1);
		value |= (byte & 0x7FU) << shift;
		if ((byte & 0x80U) == 0) {
			return value;
		}
	}
	return std::nullopt;
}

// Calls place(offset) for each pointer the rebase opcodes of info rebase, until an opcode ends them, one is unknown or
// malformed, a pointer lies outside its segment's file bytes, or as many pointers as the file has 8-byte words.
template<class Place>
void for_each_rebase(ExeFile &file, Range info, std::span<const Segment> segments, const Place &place)
{
	const std::uint64_t end = info.offset + info.size;
	std::uint64_t left = file.size() / 8;
	std::uint64_t type = 0;
	const Segment *segment = nullptr;
	std::uint64_t at = 0;
	const auto rebase = [&]() {
		if (segment == nullptr || at > segment->size || segment->size - at < 8 || left == 0) {
			return false;
		}
		if (type == 1) {
			place(segment->offset + at);
		}
		--left;
		at += 8;
		return true;
	};
	for (std::uint64_t o = info.offset; o < end;) {
		const std::uint64_t byte = file.le(o++, 1);
		const std::uint64_t immediate = byte & 0xFU;
		std::optional<std::uint64_t> a;
		std::optional<std::uint64_t> b;
		switch (byte & 0xF0U) {
		case 0x10:
			type = immediate;
			continue;
		case 0x20:
			a = uleb_at(file, o, end);
			if (!a || immediate >= segments.size()) {
				return;
			}
			segment = &segments[static_cast<std::size_t>(immediate)];
			at = *a;
			continue;
		case 0x30:
			a = uleb_at(file, o, end);
			if (!a) {
				return;
			}
			at += *a;
			continue;
		case 0x40:
			at += immediate * 8;
			continue;
		case 0x50:
			for (std::uint64_t k = 0; k < immediate; ++k) {
				if (!rebase()) {
					return;
				}
			}
			continue;
		case 0x60:
			a = uleb_at(file, o, end);
			for (std::uint64_t k = 0; a && k < *a; ++k) {
				if (!rebase()) {
					return;
				}
			}
			if (!a) {
				return;
			}
			continue;
		case 0x70:
			a = uleb_at(file, o, end);
			if (!a || !rebase()) {
				return;
			}
			at += *a;
			continue;
		case 0x80:
			a = uleb_at(file, o, end);
			b = a ? uleb_at(file, o, end) : std::nullopt;
			if (!b) {
				return;
			}
			for (std::uint64_t k = 0; k < *a; ++k) {
				if (!rebase()) {
					return;
				}
				at += *b;
			}
			continue;
		default:
			return;
		}
	}
}

// Calls place(offset, format) for each pointer the chains of fixups in fixups rebase: of the 64-bit pointer formats 1,
// 2, 6, 9 and 12, in pages with one chain start, each pointer lying inside its segment's file bytes. Segments may share
// file bytes and start records, so the walk ends after as many page starts and pointers in all as the file has 4-byte
// words.
template<class Place>
void for_each_chained(ExeFile &file, Range fixups, std::span<const Segment> segments, const Place &place)
{
	const std::uint64_t end = fixups.offset + fixups.size;
	const auto inside = [&](std::uint64_t at, std::uint64_t count) {
		return at >= fixups.offset && at <= end && count <= end - at;
	};
	if (!inside(fixups.offset, 28)) {
		return;
	}
	const std::uint64_t starts = fixups.offset + file.le(fixups.offset + 4, 4);
	if (!inside(starts, 4)) {
		return;
	}
	const std::uint64_t count = std::min<std::uint64_t>(file.le(starts, 4), segments.size());
	std::uint64_t left = file.size() / 4;
	for (std::uint64_t i = 0; i < count && inside(starts + 4 + (4 * i), 4); ++i) {
		const std::uint64_t info = file.le(starts + 4 + (4 * i), 4);
		const std::uint64_t in = starts + info;
		if (info == 0 || !inside(in, 22)) {
			continue;
		}
		const Segment &segment = segments[static_cast<std::size_t>(i)];
		const std::uint64_t page_size = file.le(in + 4, 2);
		const auto format = static_cast<std::uint16_t>(file.le(in + 6, 2));
		const std::uint64_t pages = file.le(in + 20, 2);
		const bool arm64e = format == 1 || format == 9 || format == 12;
		if ((!arm64e && format != 2 && format != 6) || page_size == 0 || !inside(in + 22, 2 * pages)) {
			continue;
		}
		const std::uint64_t stride = arm64e ? 8 : 4;
		for (std::uint64_t p = 0; p < pages; ++p) {
			if (left == 0) {
				return;
			}
			--left;
			std::uint64_t at = file.le(in + 22 + (2 * p), 2);
			if ((at & 0x8000U) != 0) {
				continue;
			}
			while (at < page_size) {
				const std::uint64_t within = (p * page_size) + at;
				if (within > segment.size || segment.size - within < 8) {
					break;
				}
				if (left == 0) {
					return;
				}
				--left;
				const std::uint64_t word = file.le(segment.offset + within, 8);
				const bool bind = arm64e ? ((word >> 62U) & 1U) != 0 : (word >> 63U) != 0;
				if (!bind) {
					place(segment.offset + within, format);
				}
				const std::uint64_t next = (word >> 51U) & (arm64e ? 0x7FFU : 0xFFFU);
				if (next == 0) {
					break;
				}
				at += next * stride;
			}
		}
	}
}

// A Mach-O file, or a slice of a Universal file, whose offsets count from slice.offset.
std::expected<Image, ImageError> parse_macho(ExeFile &file, TableBudget &budget, Range slice)
{
	const std::uint64_t start = slice.offset;
	const auto le = [&](std::uint64_t at, unsigned width) {
		return file.le(start + at, width);
	};
	const auto fits = [&](std::uint64_t at, std::uint64_t count) {
		return at <= slice.size && count <= slice.size - at;
	};
	if (!fits(0, 32) || le(0, 4) != kMachMagic64) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const FormatTraits *traits = format_traits(Container::kMachO, static_cast<std::uint32_t>(le(4, 4)));
	if (traits == nullptr) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	const std::uint64_t commands = le(16, 4);
	const std::uint64_t end = 32 + le(20, 4);
	if (!fits(32, end - 32)) {
		return std::unexpected(ImageError::kOutsideFile);
	}
	// The load commands, each inside the commands' bytes, and the segments' and sections' counts.
	std::uint64_t segment_count = 0;
	std::uint64_t section_count = 0;
	for (std::uint64_t i = 0, at = 32; i < commands; ++i) {
		const std::uint64_t size = end - at >= 8 ? le(at + 4, 4) : 0;
		if (size < 8 || size > end - at) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		if (le(at, 4) == kLcSegment64) {
			const std::uint64_t sections = size >= 72 ? le(at + 64, 4) : 0;
			if (size < 72 || sections > (size - 72) / 80) {
				return std::unexpected(ImageError::kOutsideFile);
			}
			++segment_count;
			section_count += sections;
		}
		at += size;
	}
	Image image;
	image.format = traits->format;
	std::vector<Segment> segments;
	if (!reserve(segments, segment_count, TableBudget::kRange, budget) ||
	    !reserve(image.address_ranges, segment_count, TableBudget::kRange, budget) ||
	    !reserve(image.sections, section_count, TableBudget::kSection, budget)) {
		return std::unexpected(ImageError::kBudget);
	}
	Range rebases;
	Range fixups;
	bool based = false;
	for (std::uint64_t i = 0, at = 32; i < commands; ++i) {
		const std::uint64_t cmd = le(at, 4);
		const std::uint64_t size = le(at + 4, 4);
		if (cmd == kLcSegment64) {
			const Segment segment{.address = le(at + 24, 8),
					      .offset = start + le(at + 40, 8),
					      .size = le(at + 48, 8)};
			const std::uint64_t memory = le(at + 32, 8);
			if (!fits(segment.offset - start, segment.size) || segment.address > ~memory) {
				return std::unexpected(ImageError::kOutsideFile);
			}
			segments.push_back(segment);
			if (memory != 0 && le(at + 60, 4) != 0) {
				image.address_ranges.push_back({segment.address, memory});
			}
			if (!based && segment.offset == start && segment.size != 0) {
				image.base = segment.address;
				based = true;
			}
			for (std::uint64_t k = 0; k < le(at + 64, 4); ++k) {
				const std::uint64_t h = at + 72 + (80 * k);
				const auto flags = static_cast<std::uint32_t>(le(h + 64, 4));
				const std::uint32_t type = flags & 0xFFU;
				Section s;
				s.address = le(h + 32, 8);
				s.memory_size = le(h + 40, 8);
				s.offset = le(h + 48, 4);
				s.size = type == 0x1 || type == 0xC || type == 0x12 ? 0 : s.memory_size;
				if (!fits(s.offset, s.size) || s.address > ~s.memory_size) {
					return std::unexpected(ImageError::kOutsideFile);
				}
				s.offset += start;
				s.code = (flags & kMachCode) != 0;
				s.allocated = true;
				std::array<char, 16> name{};
				for (std::size_t c = 0; c < name.size(); ++c) {
					name.at(c) = std::to_integer<char>(file.at(start + h + c));
				}
				const std::string_view text(
					name.data(),
					static_cast<std::size_t>(std::ranges::find(name, '\0') - name.begin()));
				if (text == "__eh_frame" && s.size != 0) {
					s.name = SectionName::kEhFrame;
					image.eh_frame = {s.offset, s.size};
				} else if (text == "__unwind_info" && s.size != 0) {
					image.unwind_info = {s.offset, s.size};
				}
				image.sections.push_back(s);
			}
		} else if (cmd == kLcSymtab && size >= 24) {
			const Range symbols{le(at + 8, 4), le(at + 12, 4) * 16};
			if (fits(symbols.offset, symbols.size)) {
				image.symbols = {start + symbols.offset, symbols.size};
			}
		} else if ((cmd == kLcDyldInfo || cmd == kLcDyldInfoOnly) && size >= 48) {
			rebases = {le(at + 8, 4), le(at + 12, 4)};
		} else if (cmd == kLcDyldChainedFixups && size >= 16) {
			fixups = {le(at + 8, 4), le(at + 12, 4)};
		}
		at += size;
	}
	index_sections(image);
	if (fits(rebases.offset, rebases.size)) {
		rebases.offset += start;
		std::uint64_t count = 0;
		for_each_rebase(file, rebases, segments, [&](std::uint64_t) { ++count; });
		if (!reserve(image.relocated, count, TableBudget::kEntry, budget)) {
			return std::unexpected(ImageError::kBudget);
		}
		for_each_rebase(file, rebases, segments, [&](std::uint64_t o) { image.relocated.push_back(o); });
	}
	if (fits(fixups.offset, fixups.size)) {
		fixups.offset += start;
		std::uint64_t count = 0;
		for_each_chained(file, fixups, segments, [&](std::uint64_t, std::uint16_t) { ++count; });
		if (!reserve(image.chained, count, TableBudget::kRange, budget)) {
			return std::unexpected(ImageError::kBudget);
		}
		for_each_chained(file, fixups, segments, [&](std::uint64_t o, std::uint16_t format) {
			image.chained.push_back({.offset = o, .format = format});
		});
	}
	return image;
}

// A Universal file's slice the rules read: the first ARM64 one, else the first x86-64 one, inside the file.
std::expected<Image, ImageError> parse_universal(ExeFile &file, TableBudget &budget)
{
	const auto big = [&](std::uint64_t at) {
		return std::byteswap(static_cast<std::uint32_t>(file.le(at, 4)));
	};
	const std::uint64_t count = big(4);
	for (const FormatTraits *wanted : {format_traits(static_cast<std::uint64_t>(ExeFormat::kMachOArm64)),
					   format_traits(static_cast<std::uint64_t>(ExeFormat::kMachO))}) {
		for (std::uint64_t i = 0; i < count && file.fits(8 + (20 * i), 20); ++i) {
			const std::uint64_t entry = 8 + (20 * i);
			const Range slice{big(entry + 8), big(entry + 12)};
			if (big(entry) == wanted->machine && file.fits(slice.offset, slice.size)) {
				return parse_macho(file, budget, slice);
			}
		}
	}
	return std::unexpected(ImageError::kUnknownFormat);
}

constexpr std::uint32_t kWasmMagic = 0x6D736100;
constexpr std::uint32_t kWasmName = 0x656D616E;
constexpr std::uint64_t kWasmPage = 65536;

// A WebAssembly module of version 1. Its sections must lie inside the file, and the sections whose entries give the
// sizes of the index spaces and the addresses of its data must read to their ends.
std::expected<Image, ImageError> parse_wasm(ExeFile &file)
{
	if (!file.fits(0, 8) || file.le(4, 4) != 1) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	Image image;
	image.format = ExeFormat::kWasm;
	WasmModule &m = image.wasm;
	const std::uint64_t size = file.size();
	std::uint64_t p = 8;
	std::uint64_t end = size;
	bool ok = true;
	const auto u = [&](unsigned most) -> std::uint64_t {
		const std::optional<leb::Number> n = ok ? leb::read_unsigned(file, p, end, most) : std::nullopt;
		if (!n) {
			ok = false;
			return 0;
		}
		p += n->bytes;
		return n->value;
	};
	const auto s = [&](unsigned most) -> std::uint64_t {
		const std::optional<leb::Number> n = ok ? leb::read_signed(file, p, end, most) : std::nullopt;
		if (!n) {
			ok = false;
			return 0;
		}
		p += n->bytes;
		return n->value;
	};
	const auto byte = [&]() -> unsigned {
		if (!ok || p == end) {
			ok = false;
			return 0;
		}
		return std::to_integer<unsigned>(file.at(p++));
	};
	const auto skip = [&](std::uint64_t bytes) {
		if (!ok || end - p < bytes) {
			ok = false;
			return;
		}
		p += bytes;
	};
	const auto value_type = [&] {
		const unsigned b = byte();
		if (b == 0x63 || b == 0x64) {
			s(5);
		}
	};
	// The minimum of a table's or memory's limits.
	const auto limits = [&]() -> std::uint64_t {
		const unsigned flags = byte();
		if (flags > 7) {
			ok = false;
		}
		const unsigned most = (flags & 4U) != 0 ? 10 : 5;
		const std::uint64_t minimum = u(most);
		if ((flags & 1U) != 0) {
			u(most);
		}
		return minimum;
	};
	Range memories;
	while (p < size) {
		end = size;
		const unsigned id = byte();
		const std::uint64_t length = u(5);
		if (!ok || length > size - p) {
			return std::unexpected(ImageError::kOutsideFile);
		}
		const Range section{.offset = p, .size = length};
		switch (id) {
		case 0:
			end = p + length;
			if (u(5) == 4 && ok && end - p >= 4 && file.le(p, 4) == kWasmName) {
				m.names = {.offset = p + 4, .size = end - p - 4};
			}
			ok = true;
			break;
		case 2:
			m.imports = section;
			break;
		case 3:
			m.functions = section;
			break;
		case 5:
			memories = section;
			break;
		case 6:
			m.globals = section;
			break;
		case 7:
			m.exports = section;
			break;
		case 8:
			m.start = section;
			break;
		case 9:
			m.elements = section;
			break;
		case 10:
			m.code = section;
			break;
		case 11:
			m.data = section;
			break;
		default:
			break;
		}
		p = section.offset + section.size;
	}
	std::optional<std::uint64_t> pages;
	p = m.imports.offset;
	end = m.imports.offset + m.imports.size;
	for (std::uint64_t i = 0, n = m.imports.size != 0 ? u(5) : 0; i < n && ok; ++i) {
		skip(u(5));
		skip(u(5));
		switch (byte()) {
		case 0:
			u(5);
			++m.function_count;
			break;
		case 1:
			value_type();
			limits();
			break;
		case 2:
			if (const std::uint64_t minimum = limits(); !pages) {
				pages = minimum;
			}
			break;
		case 3:
			value_type();
			byte();
			++m.global_count;
			break;
		case 4:
			byte();
			u(5);
			break;
		default:
			ok = false;
			break;
		}
	}
	const std::array<std::pair<Range, std::uint64_t *>, 2> spaces = {
		{{m.functions, &m.function_count}, {m.globals, &m.global_count}}};
	for (const auto &[section, count] : spaces) {
		p = section.offset;
		end = section.offset + section.size;
		*count += section.size != 0 ? u(5) : 0;
	}
	p = memories.offset;
	end = memories.offset + memories.size;
	if (memories.size != 0 && u(5) != 0 && !pages) {
		pages = limits();
	}
	// The addresses of the data that active segments of memory 0 place with an i32.const, which exist only when one of
	// those segments holds a byte.
	std::uint64_t lo = std::numeric_limits<std::uint64_t>::max();
	std::uint64_t hi = 0;
	bool holds_bytes = false;
	p = m.data.offset;
	end = m.data.offset + m.data.size;
	for (std::uint64_t i = 0, n = m.data.size != 0 ? u(5) : 0; i < n && ok; ++i) {
		const std::uint64_t flags = u(5);
		std::optional<std::uint64_t> address;
		if (flags == 0 || flags == 2) {
			const std::uint64_t memory = flags == 2 ? u(5) : 0;
			const std::uint64_t at = p;
			if (ok) {
				const std::optional<std::uint64_t> after =
					wasm::instructions(file, p, end, true, [](auto, auto, auto, auto) {});
				ok = after.has_value();
				p = after.value_or(p);
			}
			const std::optional<leb::Number> value = ok && file.at(at) == std::byte{0x41}
									 ? leb::read_signed(file, at + 1, p, 5)
									 : std::nullopt;
			if (memory == 0 && value && at + 2 + value->bytes == p && (value->value >> 31U) == 0) {
				address = value->value;
			}
		} else if (flags != 1) {
			ok = false;
		}
		const std::uint64_t length = u(5);
		skip(length);
		if (ok && address) {
			lo = std::min(lo, *address);
			hi = std::max(hi, *address + length);
			holds_bytes = holds_bytes || length != 0;
		}
	}
	if (!ok) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	constexpr std::uint64_t kMemoryEnd = std::uint64_t{1} << kSpaceShift;
	if (holds_bytes) {
		hi = std::max(hi, std::min(pages.value_or(0), kMemoryEnd / kWasmPage) * kWasmPage);
		hi = std::min(hi, kMemoryEnd);
		if (lo < hi) {
			image.address_ranges.push_back({.offset = lo, .size = hi - lo});
		}
	}
	image.address_ranges.push_back({.offset = wasm::base(wasm::Space::kFunction), .size = m.function_count});
	image.address_ranges.push_back({.offset = wasm::base(wasm::Space::kType), .size = std::uint64_t{1} << 32});
	image.address_ranges.push_back({.offset = wasm::base(wasm::Space::kGlobal), .size = m.global_count});
	return image;
}

constexpr std::uint32_t kDexMagic = 0x0A786564;
constexpr std::uint32_t kDexEndian = 0x12345678;
constexpr std::uint64_t kDexHeader = 0x70;

// A DEX file of format version 035 to 041. Its header and its pools and class definitions lie inside the file; the map
// is read when its count and items do.
std::expected<Image, ImageError> parse_dex(ExeFile &file)
{
	if (!file.fits(0, kDexHeader) || file.le(0, 4) != kDexMagic || file.le(0x28, 4) != kDexEndian ||
	    file.le(0x24, 4) < kDexHeader) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	std::uint64_t version = 0;
	for (unsigned at = 4; at < 7; ++at) {
		const std::uint64_t digit = file.le(at, 1) - '0';
		version = (version * 10) + (digit < 10 ? digit : 1000);
	}
	if (version < 35 || version > 41 || file.le(7, 1) != 0) {
		return std::unexpected(ImageError::kUnknownFormat);
	}
	Image image;
	image.format = ExeFormat::kDex;
	DexFile &d = image.dex;
	const std::array<std::pair<Table *, std::uint64_t>, 6> pools = {
		{{&d.strings, 4}, {&d.types, 4}, {&d.protos, 12}, {&d.fields, 8}, {&d.methods, 8}, {&d.classes, 32}}};
	for (std::size_t i = 0; i < pools.size(); ++i) {
		const auto &[table, stride] = pools[i];
		table->count = file.le(0x38 + (8 * i), 4);
		table->offset = file.le(0x3C + (8 * i), 4);
		if (!file.fits(table->offset, table->count * stride)) {
			return std::unexpected(ImageError::kOutsideFile);
		}
	}
	const std::uint64_t map = file.le(0x34, 4);
	if (file.fits(map, 4) && file.fits(map + 4, file.le(map, 4) * 12)) {
		d.map = {.offset = map + 4, .count = file.le(map, 4)};
		for (std::uint64_t i = 0; i < d.map.count; ++i) {
			const std::uint64_t item = d.map.offset + (12 * i);
			const Table table{.offset = file.le(item + 8, 4), .count = file.le(item + 4, 4)};
			switch (file.le(item, 2)) {
			case 0x0007:
				d.call_sites = table;
				break;
			case 0x0008:
				d.method_handles = table;
				break;
			case 0x1001:
				d.type_lists = table;
				break;
			case 0x1002:
				d.annotation_set_refs = table;
				break;
			case 0x1003:
				d.annotation_sets = table;
				break;
			case 0x2000:
				d.class_data = table;
				break;
			case 0x2001:
				d.code = table;
				break;
			case 0x2003:
				d.debug_info = table;
				break;
			case 0x2004:
				d.annotations = table;
				break;
			case 0x2005:
				d.encoded_arrays = table;
				break;
			case 0x2006:
				d.annotation_directories = table;
				break;
			default:
				break;
			}
		}
	}
	image.address_ranges.push_back({.offset = 0, .size = file.size()});
	const std::array<std::pair<dex::Space, std::uint64_t>, 7> spaces = {
		{{dex::Space::kString, d.strings.count},
		 {dex::Space::kType, d.types.count},
		 {dex::Space::kProto, d.protos.count},
		 {dex::Space::kField, d.fields.count},
		 {dex::Space::kMethod, d.methods.count},
		 {dex::Space::kCallSite, d.call_sites.count},
		 {dex::Space::kMethodHandle, d.method_handles.count}}};
	for (const auto &[space, count] : spaces) {
		image.address_ranges.push_back({.offset = dex::base(space), .size = count});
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
			ok = reader_.read(reader_.context, base_ + offset, bytes);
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
	std::expected<Image, ImageError> image = std::unexpected(ImageError::kUnknownFormat);
	if (file.fits(0, 4) && file.le(0, 2) == 0x5A4D) {
		image = parse_pe(file, budget);
	} else if (file.fits(0, 4) && file.le(0, 4) == kMachMagic64) {
		image = parse_macho(file, budget, {0, file.size()});
	} else if (file.fits(0, 8) && file.le(0, 4) == kUniversalMagic) {
		image = parse_universal(file, budget);
	} else if (file.fits(0, 4) && file.le(0, 4) == kWasmMagic) {
		image = parse_wasm(file);
	} else if (file.fits(0, 4) && file.le(0, 4) == kDexMagic) {
		image = parse_dex(file);
	} else {
		image = parse_elf(file, budget);
	}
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
