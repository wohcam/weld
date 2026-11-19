#include "exe_references.hpp"

#include "exe_image.hpp"
#include "x86_decode.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint8_t kPcRelSdata4 = 0x1B;
constexpr std::uint8_t kUdata4 = 0x03;
constexpr std::uint8_t kDataRelSdata4 = 0x3B;
constexpr std::uint64_t kUnwindChained = 4;
constexpr std::uint64_t kUnwindHandlers = 3;

std::int64_t sign_extend32(std::uint64_t v) noexcept
{
	return static_cast<std::int32_t>(static_cast<std::uint32_t>(v));
}

// The finder's rules are part of the patch format: which fields it finds, and which of two overlapping fields it
// keeps, decide the old file that executable-aware patches were made against.
class Finder {
public:
	Finder(const Image &image, std::span<const std::byte> file, const ReferenceSink &found)
		: image_(image), file_(file), found_(found), taken_(file.size())
	{
	}

	void pe_tables()
	{
		for (const std::uint64_t place : image_.relocated) {
			absolute(place, 8, Kind::kAbs64, std::uint64_t{0} - image_.base);
		}
		std::vector<std::uint64_t> unwinds;
		for (const std::uint64_t entry : image_.pdata) {
			for (unsigned k = 0; k < 3; ++k) {
				absolute(entry + (std::uint64_t{4} * k), 4, Kind::kPdata, 0);
			}
			unwinds.push_back(le(entry + 8, 4) & ~std::uint64_t{1});
		}
		std::ranges::sort(unwinds);
		const auto [first, last] = std::ranges::unique(unwinds);
		unwinds.erase(first, last);
		for (const std::uint64_t rva : unwinds) {
			const std::optional<std::uint64_t> o = to_offset(image_, rva);
			if (!o || !fits(*o, 4)) {
				continue;
			}
			const std::uint64_t flags = le(*o, 1) >> 3U;
			const std::uint64_t codes = le(*o + 2, 1);
			const std::uint64_t after = *o + 4 + (2 * ((codes + 1) & ~std::uint64_t{1}));
			if ((flags & kUnwindChained) != 0) {
				for (unsigned k = 0; k < 3; ++k) {
					absolute(after + (std::uint64_t{4} * k), 4, Kind::kUnwind, 0);
				}
			} else if ((flags & kUnwindHandlers) != 0) {
				absolute(after, 4, Kind::kUnwind, 0);
				absolute(after + 4, 4, Kind::kUnwind, 0);
			}
		}
	}

	void elf_tables()
	{
		for (const std::uint64_t place : image_.relocated) {
			absolute(place, 8, Kind::kAbs64, 0);
		}
		for (const std::uint64_t r : image_.rela) {
			absolute(r, 8, Kind::kRela, 0);
			absolute(r + 16, 8, Kind::kRela, 0);
		}
		const Range hdr = image_.eh_frame_hdr;
		if (hdr.size >= 12 && le(hdr.offset, 1) == 1 && le(hdr.offset + 1, 1) == kPcRelSdata4 &&
		    le(hdr.offset + 2, 1) == kUdata4 && le(hdr.offset + 3, 1) == kDataRelSdata4) {
			pc_relative(hdr.offset + 4, Kind::kEhHdr, false);
			const std::optional<std::uint64_t> base = to_address(image_, hdr.offset);
			const std::uint64_t count = le(hdr.offset + 8, 4);
			for (std::uint64_t i = 0; base && i < count && 12 + (8 * i) + 8 <= hdr.size; ++i) {
				for (unsigned k = 0; k < 2; ++k) {
					const std::uint64_t at = hdr.offset + 12 + (8 * i) + (std::uint64_t{4} * k);
					const std::uint64_t target =
						*base + static_cast<std::uint64_t>(sign_extend32(le(at, 4)));
					if (is_target(image_, target)) {
						keep({.location = at,
						      .target = target,
						      .bias = *base,
						      .kind = Kind::kEhHdr});
					}
				}
			}
		}
	}

	// CIE pointers, pc_begin when it is pc-relative sdata4 (the usual form), and LSDA pointers in that form or
	// udata4.
	void eh_frame()
	{
		const Range eh = image_.eh_frame;
		std::vector<Cie> cies;
		std::uint64_t o = eh.offset;
		const std::uint64_t end = eh.offset + eh.size;
		while (o + 8 <= end) {
			const std::uint64_t length = le(o, 4);
			if (length == 0 || length == 0xFFFFFFFF || length > end - o - 4) {
				break;
			}
			const std::uint64_t body = o + 4;
			const std::uint64_t next = body + length;
			const std::uint64_t id = le(body, 4);
			if (id == 0) {
				cies.push_back(cie(o, body, next));
			} else if (id <= body - eh.offset) {
				pc_relative(body, Kind::kEhFrame, true);
				const std::uint64_t cie_at = body - id;
				const auto c = std::ranges::find(cies, cie_at, &Cie::offset);
				if (c != cies.end() && c->fde == kPcRelSdata4 && body + 12 <= next) {
					if (const std::optional<std::uint64_t> address = to_address(image_, body + 4)) {
						fde_starts_.push_back(
							*address +
							static_cast<std::uint64_t>(sign_extend32(le(body + 4, 4))));
					}
					pc_relative(body + 4, Kind::kEhFrame, false);
					const std::uint64_t p = skip_leb(body + 12, next);
					if (c->augmented && p + 4 <= next && le(p, 4) != 0) {
						if (c->lsda == kPcRelSdata4) {
							pc_relative(p, Kind::kEhFrame, false);
						} else if (c->lsda == kUdata4) {
							absolute(p, 4, Kind::kEhFrame, 0);
						}
					}
				}
			}
			o = next;
		}
	}

	void code()
	{
		const std::vector<std::uint64_t> starts = function_starts();
		for (const Section &s : image_.sections) {
			if (!s.code || s.size == 0) {
				continue;
			}
			const std::uint64_t end = s.offset + s.size;
			auto next = std::ranges::upper_bound(starts, s.offset);
			std::uint64_t pos = s.offset;
			while (pos < end) {
				while (next != starts.end() && *next <= pos) {
					++next;
				}
				const std::uint64_t limit = next != starts.end() ? std::min(end, *next) : end;
				const Instruction insn = decode_instruction(file_.subspan(pos, limit - pos));
				if (insn.length == 0) {
					++pos;
					continue;
				}
				const std::uint64_t address = s.address + (pos - s.offset);
				if (insn.field != 0) {
					const std::uint64_t target =
						address + insn.length +
						static_cast<std::uint64_t>(sign_extend32(le(pos + insn.field, 4)));
					if (code_target(target)) {
						keep({.location = pos + insn.field,
						      .target = target,
						      .pc_offset = static_cast<std::uint8_t>(insn.length - insn.field),
						      .kind = insn.branch ? Kind::kRel32 : Kind::kRip32,
						      .pc_relative = true});
					}
				}
				if (image_.fixed_address) {
					if (insn.immediate_size == 4) {
						absolute(pos + insn.immediate, 4, Kind::kAbs32, 0);
					}
					if (insn.displacement32 != 0) {
						absolute(pos + insn.displacement32, 4, Kind::kAbs32, 0);
					}
				}
				pos += insn.length;
			}
		}
	}

	// Aligned 8-byte words of data whose value is an address.
	void data_words()
	{
		constexpr unsigned kWidth = 8;
		for (const Section &s : image_.sections) {
			if (!s.allocated || s.code || s.size < kWidth || s.name.starts_with(".eh_frame") ||
			    s.name.starts_with(".rela")) {
				continue;
			}
			const std::uint64_t first = (s.offset + kWidth - 1) / kWidth * kWidth;
			for (std::uint64_t at = first; at + kWidth <= s.offset + s.size; at += kWidth) {
				absolute(at, kWidth, Kind::kData64, 0);
			}
		}
	}

private:
	struct Cie {
		std::uint64_t offset = 0;
		std::uint8_t fde = 0;
		std::uint8_t lsda = 0xFF;
		bool augmented = false;
	};

	// The rules find the kinds in rank order (tables, then code, then value-based words), so a field that overlaps
	// one found before it loses to it.
	void keep(const Reference &r)
	{
		for (unsigned i = 0; i < r.width; ++i) {
			if (taken_[r.location + i]) {
				return;
			}
		}
		for (unsigned i = 0; i < r.width; ++i) {
			taken_[r.location + i] = true;
		}
		found_(r);
	}

	bool fits(std::uint64_t offset, std::uint64_t size) const noexcept
	{
		return offset <= file_.size() && size <= file_.size() - offset;
	}
	std::uint64_t le(std::uint64_t offset, unsigned width) const noexcept { return load_le(file_, offset, width); }

	void absolute(std::uint64_t location, unsigned width, Kind kind, std::uint64_t bias)
	{
		if (!fits(location, width)) {
			return;
		}
		const std::uint64_t target = le(location, width) + bias;
		if (is_target(image_, target)) {
			keep({.location = location,
			      .target = target,
			      .bias = bias,
			      .width = static_cast<std::uint8_t>(width),
			      .kind = kind});
		}
	}

	// A pc-relative sdata4 field: target = its own address + value.
	void pc_relative(std::uint64_t location, Kind kind, bool negated)
	{
		const std::optional<std::uint64_t> address = to_address(image_, location);
		if (!address || !fits(location, 4)) {
			return;
		}
		const std::int64_t value = sign_extend32(le(location, 4));
		const std::uint64_t target = *address + static_cast<std::uint64_t>(negated ? -value : value);
		if (is_target(image_, target)) {
			keep({.location = location,
			      .target = target,
			      .kind = kind,
			      .pc_relative = true,
			      .negated = negated});
		}
	}

	bool code_target(std::uint64_t target) const noexcept
	{
		return image_.format == ExeFormat::kPe ? target < image_.image_size : is_target(image_, target);
	}

	std::vector<std::uint64_t> function_starts() const
	{
		std::vector<std::uint64_t> starts;
		for (const std::uint64_t entry : image_.pdata) {
			if (const std::optional<std::uint64_t> o = to_offset(image_, le(entry, 4))) {
				starts.push_back(*o);
			}
		}
		for (const std::uint64_t fde : fde_starts_) {
			if (const std::optional<std::uint64_t> o = to_offset(image_, fde)) {
				starts.push_back(*o);
			}
		}
		std::ranges::sort(starts);
		const auto [first, last] = std::ranges::unique(starts);
		starts.erase(first, last);
		return starts;
	}

	Cie cie(std::uint64_t o, std::uint64_t body, std::uint64_t next) const noexcept
	{
		Cie c{.offset = o};
		std::uint64_t p = body + 5;
		const std::uint64_t aug = p;
		while (p < next && file_[p] != std::byte{0}) {
			++p;
		}
		const std::uint64_t aug_end = p++;
		p = skip_leb(p, next);
		p = skip_leb(p, next);
		++p;
		c.augmented = aug < aug_end && file_[aug] == std::byte{'z'};
		if (!c.augmented) {
			return c;
		}
		p = skip_leb(p, next);
		for (std::uint64_t at = aug + 1; at < aug_end && p < next; ++at) {
			const auto letter = std::to_integer<char>(file_[at]);
			if (letter == 'R') {
				c.fde = std::to_integer<std::uint8_t>(file_[p++]);
			} else if (letter == 'L') {
				c.lsda = std::to_integer<std::uint8_t>(file_[p++]);
			} else if (letter == 'P') {
				const auto enc = std::to_integer<std::uint8_t>(file_[p++]);
				p += (enc & 0x0FU) == 0x03 || (enc & 0x0FU) == 0x0B ? 4 : 8;
			} else {
				break;
			}
		}
		return c;
	}

	std::uint64_t skip_leb(std::uint64_t p, std::uint64_t end) const noexcept
	{
		while (p < end && (std::to_integer<std::uint8_t>(file_[p]) & 0x80U) != 0) {
			++p;
		}
		return p + 1;
	}

	const Image &image_;
	std::span<const std::byte> file_;
	const ReferenceSink &found_;
	std::vector<bool> taken_;
	std::vector<std::uint64_t> fde_starts_;
};

} // namespace

void for_each_reference(const Image &image, std::span<const std::byte> file, const ReferenceSink &found)
{
	Finder finder(image, file, found);
	if (image.format == ExeFormat::kPe) {
		finder.pe_tables();
	} else {
		finder.eh_frame();
		finder.elf_tables();
	}
	finder.code();
	if (image.format == ExeFormat::kElf && image.fixed_address) {
		finder.data_words();
	}
}

std::vector<Reference> find_references(const Image &image, std::span<const std::byte> file)
{
	std::vector<Reference> refs;
	for_each_reference(image, file, [&](const Reference &r) { refs.push_back(r); });
	std::ranges::sort(refs, {}, &Reference::location);
	return refs;
}

} // namespace weld::detail
