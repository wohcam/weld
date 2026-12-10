#include "exe/elements.hpp"

#include "core/parallel.hpp"
#include "exe/exe_image.hpp"
#include "exe/leb.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();

// The end of count bytes from offset, or kMax when that wraps.
constexpr std::uint64_t end_of(std::uint64_t offset, std::uint64_t count) noexcept
{
	return count > kMax - offset ? kMax : offset + count;
}

class Bytes {
public:
	explicit Bytes(std::span<const std::byte> data) noexcept : data_(data) {}

	bool fits(std::uint64_t offset, std::uint64_t count) const noexcept
	{
		return offset <= data_.size() && count <= data_.size() - offset;
	}
	std::uint64_t le(std::uint64_t offset, unsigned width) const noexcept
	{
		return fits(offset, width) ? load_le(data_, offset, width) : 0;
	}
	std::uint64_t be32(std::uint64_t offset) const noexcept
	{
		if (!fits(offset, 4)) {
			return 0;
		}
		std::uint64_t value = 0;
		for (unsigned i = 0; i < 4; ++i) {
			value = (value << 8U) | static_cast<std::uint64_t>(data_[static_cast<std::size_t>(offset) + i]);
		}
		return value;
	}
	std::byte at(std::uint64_t offset) const noexcept { return data_[static_cast<std::size_t>(offset)]; }
	std::uint64_t size() const noexcept { return data_.size(); }

private:
	std::span<const std::byte> data_;
};

std::uint64_t within(const Bytes &d, std::uint64_t end) noexcept
{
	return end <= d.size() ? end : 0;
}

std::uint64_t pe_extent(const Bytes &d) noexcept
{
	const std::uint64_t pe = d.le(0x3C, 4);
	if (!d.fits(0x40, 0) || !d.fits(pe, 24) || d.le(pe, 4) != 0x00004550) {
		return 0;
	}
	const std::uint64_t sections = d.le(pe + 6, 2);
	const std::uint64_t optional_size = d.le(pe + 20, 2);
	const std::uint64_t optional = pe + 24;
	const std::uint64_t magic = d.le(optional, 2);
	if ((magic != 0x10B && magic != 0x20B) || !d.fits(optional, optional_size)) {
		return 0;
	}
	const bool pe32 = magic == 0x10B;
	const std::uint64_t directories = optional + (pe32 ? 96 : 112);
	if (optional_size < (pe32 ? 96U : 112U)) {
		return 0;
	}
	std::uint64_t end = d.le(optional + 60, 4);
	const std::uint64_t directory_count = d.le(optional + (pe32 ? 92 : 108), 4);
	// The certificate directory names a file offset, not an address.
	if (directory_count > 4 && directories + 40 <= optional + optional_size) {
		const std::uint64_t certificates = d.le(directories + 32, 4);
		const std::uint64_t size = d.le(directories + 36, 4);
		if (size != 0) {
			end = std::max(end, end_of(certificates, size));
		}
	}
	const std::uint64_t table = optional + optional_size;
	if (!d.fits(table, sections * 40)) {
		return 0;
	}
	end = std::max(end, table + (sections * 40));
	for (std::uint64_t i = 0; i < sections; ++i) {
		const std::uint64_t raw_size = d.le(table + (i * 40) + 16, 4);
		if (raw_size != 0) {
			end = std::max(end, end_of(d.le(table + (i * 40) + 20, 4), raw_size));
		}
	}
	return within(d, end);
}

std::uint64_t elf_extent(const Bytes &d) noexcept
{
	if (!d.fits(0, 52) || d.le(5, 1) != 1) {
		return 0;
	}
	const bool wide = d.le(4, 1) == 2;
	if (!wide && d.le(4, 1) != 1) {
		return 0;
	}
	const unsigned word = wide ? 8 : 4;
	const std::uint64_t header = wide ? 64 : 52;
	const std::uint64_t ph_offset = d.le(wide ? 0x20 : 0x1C, word);
	const std::uint64_t sh_offset = d.le(wide ? 0x28 : 0x20, word);
	const std::uint64_t ph_size = d.le(wide ? 0x36 : 0x2A, 2);
	const std::uint64_t ph_count = d.le(wide ? 0x38 : 0x2C, 2);
	const std::uint64_t sh_size = d.le(wide ? 0x3A : 0x2E, 2);
	const std::uint64_t sh_count = d.le(wide ? 0x3C : 0x30, 2);
	if (!d.fits(0, header)) {
		return 0;
	}
	std::uint64_t end = header;
	if (ph_count != 0) {
		if (ph_size < (wide ? 56U : 32U) || !d.fits(ph_offset, ph_count * ph_size)) {
			return 0;
		}
		end = std::max(end, ph_offset + (ph_count * ph_size));
		for (std::uint64_t i = 0; i < ph_count; ++i) {
			const std::uint64_t at = ph_offset + (i * ph_size);
			end = std::max(end, end_of(d.le(at + (wide ? 8 : 4), word), d.le(at + (wide ? 32 : 16), word)));
		}
	}
	if (sh_count != 0) {
		if (sh_size < (wide ? 64U : 40U) || !d.fits(sh_offset, sh_count * sh_size)) {
			return 0;
		}
		end = std::max(end, sh_offset + (sh_count * sh_size));
		for (std::uint64_t i = 0; i < sh_count; ++i) {
			const std::uint64_t at = sh_offset + (i * sh_size);
			if (d.le(at + 4, 4) != 8) {
				end = std::max(end, end_of(d.le(at + (wide ? 24 : 16), word),
							   d.le(at + (wide ? 32 : 20), word)));
			}
		}
	}
	return within(d, end);
}

std::uint64_t macho_extent(const Bytes &d) noexcept
{
	const std::uint64_t commands = d.le(16, 4);
	const std::uint64_t commands_size = d.le(20, 4);
	if (!d.fits(32, commands_size)) {
		return 0;
	}
	const std::uint64_t commands_end = 32 + commands_size;
	std::uint64_t end = commands_end;
	std::uint64_t at = 32;
	for (std::uint64_t i = 0; i < commands && at + 8 <= commands_end; ++i) {
		const std::uint64_t command = d.le(at, 4);
		const std::uint64_t size = d.le(at + 4, 4);
		if (size < 8 || size > commands_end - at) {
			return 0;
		}
		if (command == 0x19 && size >= 72) {
			end = std::max(end, end_of(d.le(at + 40, 8), d.le(at + 48, 8)));
		}
		at += size;
	}
	return within(d, end);
}

std::uint64_t universal_extent(const Bytes &d) noexcept
{
	constexpr std::uint64_t kMaxSlices = 64;
	const std::uint64_t slices = d.be32(4);
	if (slices == 0 || slices > kMaxSlices || !d.fits(8, slices * 20)) {
		return 0;
	}
	std::uint64_t end = 8 + (slices * 20);
	for (std::uint64_t i = 0; i < slices; ++i) {
		end = std::max(end, end_of(d.be32(8 + (i * 20) + 8), d.be32(8 + (i * 20) + 12)));
	}
	return within(d, end);
}

std::uint64_t wasm_extent(const Bytes &d) noexcept
{
	constexpr std::uint64_t kLastSection = 13;
	if (d.le(4, 4) != 1) {
		return 0;
	}
	std::uint64_t at = 8;
	while (at < d.size()) {
		const auto id = static_cast<std::uint64_t>(d.at(at));
		const std::optional<leb::Number> size = leb::read_unsigned(d, at + 1, d.size(), 5);
		if (id > kLastSection || !size || !d.fits(at + 1 + size->bytes, size->value)) {
			break;
		}
		const std::uint64_t body = at + 1 + size->bytes;
		// A custom section starts with its name, which it holds; neither zero bytes nor the start of another
		// module after a module is one.
		if (id == 0) {
			const std::optional<leb::Number> name = leb::read_unsigned(d, body, body + size->value, 5);
			if (!name || name->value > size->value - name->bytes) {
				break;
			}
		}
		at = body + size->value;
	}
	return at > 8 ? at : 0;
}

std::uint64_t dex_extent(const Bytes &d) noexcept
{
	constexpr std::uint64_t kHeader = 0x70;
	const std::uint64_t size = d.le(0x20, 4);
	if (!d.fits(0, kHeader) || d.le(0x24, 4) < kHeader || size < kHeader) {
		return 0;
	}
	return within(d, size);
}

// The first 4 bytes of each format's file, little-endian; "MZ" is only 2.
constexpr std::uint32_t kElf = 0x464C457F;
constexpr std::uint32_t kMachO = 0xFEEDFACF;
constexpr std::uint32_t kUniversal = 0xBEBAFECA;
constexpr std::uint32_t kWasm = 0x6D736100;
constexpr std::uint32_t kDex = 0x0A786564;
constexpr std::uint32_t kMz = 0x5A4D;

constexpr std::array<bool, 256> kFirstBytes = [] {
	std::array<bool, 256> first{};
	for (const std::uint32_t magic : {kElf, kMachO, kUniversal, kWasm, kDex, kMz}) {
		first[magic & 0xFFU] = true;
	}
	return first;
}();

struct Candidate {
	std::uint64_t offset = 0;
	std::uint64_t length = 0;
};

void scan(std::span<const std::byte> data, std::uint64_t begin, std::uint64_t end, std::vector<Candidate> &out)
{
	const std::uint64_t last = std::min<std::uint64_t>(end, data.size() >= 4 ? data.size() - 3 : 0);
	for (std::uint64_t at = begin; at < last; ++at) {
		if (!kFirstBytes[static_cast<std::size_t>(data[static_cast<std::size_t>(at)])]) {
			continue;
		}
		const auto magic = static_cast<std::uint32_t>(load_le(data, at, 4));
		if ((magic & 0xFFFFU) != kMz && magic != kElf && magic != kMachO && magic != kUniversal &&
		    magic != kWasm && magic != kDex) {
			continue;
		}
		const std::uint64_t length = executable_extent(data.subspan(static_cast<std::size_t>(at)));
		if (length != 0) {
			out.push_back({.offset = at, .length = length});
		}
	}
}

} // namespace

std::uint64_t executable_extent(std::span<const std::byte> data) noexcept
{
	const Bytes d(data);
	if (!d.fits(0, 4)) {
		return 0;
	}
	const auto magic = static_cast<std::uint32_t>(d.le(0, 4));
	if ((magic & 0xFFFFU) == kMz) {
		return pe_extent(d);
	}
	switch (magic) {
	case kElf:
		return elf_extent(d);
	case kMachO:
		return macho_extent(d);
	case kUniversal:
		return universal_extent(d);
	case kWasm:
		return wasm_extent(d);
	case kDex:
		return dex_extent(d);
	default:
		return 0;
	}
}

std::vector<Element> find_elements(std::span<const std::byte> data, Workers *workers)
{
	constexpr std::uint64_t kPiece = std::uint64_t{256} << 10;
	const std::uint64_t pieces =
		workers == nullptr || workers->count() < 2
			? 1
			: std::clamp<std::uint64_t>(data.size() / kPiece, 1, std::uint64_t{4} * workers->count());
	std::vector<std::vector<Candidate>> found(static_cast<std::size_t>(pieces));
	const auto scan_piece = [&](std::size_t p) {
		scan(data, p * data.size() / pieces, (p + 1) * data.size() / pieces, found[p]);
	};
	if (pieces == 1) {
		scan_piece(0);
	} else {
		workers->run(static_cast<std::size_t>(pieces), scan_piece);
	}
	std::vector<Candidate> candidates;
	for (const std::vector<Candidate> &part : found) {
		candidates.insert(candidates.end(), part.begin(), part.end());
	}
	// Candidates that do not parse are dropped and the rest chosen again, so that one found inside a candidate that
	// does not parse can take its place.
	std::vector<std::optional<ExeFormat>> formats(candidates.size());
	std::vector<bool> parsed(candidates.size(), false);
	std::vector<Element> out;
	for (;;) {
		out.clear();
		std::vector<std::size_t> chosen;
		std::uint64_t end = 0;
		for (std::size_t i = 0; i < candidates.size(); ++i) {
			if (candidates[i].offset < end || (parsed[i] && !formats[i])) {
				continue;
			}
			chosen.push_back(i);
			end = candidates[i].offset + candidates[i].length;
		}
		std::vector<std::size_t> pending;
		for (const std::size_t i : chosen) {
			if (!parsed[i]) {
				pending.push_back(i);
			}
		}
		if (pending.empty()) {
			for (const std::size_t i : chosen) {
				out.push_back(
					{.offset = candidates[i].offset,
					 .length = candidates[i].length,
					 // NOLINTNEXTLINE(bugprone-unchecked-optional-access): chosen ones parsed.
					 .format = *formats[i]});
			}
			return out;
		}
		const auto parse_one = [&](std::size_t k) {
			const Candidate &c = candidates[pending[k]];
			const std::expected<Image, ImageError> image = parse_image(
				data.subspan(static_cast<std::size_t>(c.offset), static_cast<std::size_t>(c.length)));
			if (image) {
				formats[pending[k]] = image->format;
			}
		};
		if (workers == nullptr || pending.size() == 1) {
			for (std::size_t k = 0; k < pending.size(); ++k) {
				parse_one(k);
			}
		} else {
			workers->run(pending.size(), parse_one);
		}
		for (const std::size_t i : pending) {
			parsed[i] = true;
		}
	}
}

} // namespace weld::detail
