#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/io.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {

// The values are the patch header's exe_format.
enum class ExeFormat : std::uint8_t { kPe = 1, kElf = 2 };

// What the rules need of a section's name.
enum class SectionName : std::uint8_t {
	kOther,
	kEhFrame,
	kEhFrameHdr,
	// Another name that starts with .eh_frame.
	kEhFrameOther,
	// A name that starts with .rela.
	kRela,
};

struct Section {
	std::uint64_t offset = 0;
	// Bytes of the section in the file; 0 for ELF SHT_NOBITS.
	std::uint64_t size = 0;
	// RVA for PE, virtual address for ELF.
	std::uint64_t address = 0;
	std::uint64_t memory_size = 0;
	SectionName name = SectionName::kOther;
	bool code = false;
	bool allocated = false;
	// ELF SHT_RELA with 24-byte entries, and SHT_RELR with 8-byte entries.
	bool rela = false;
	bool relr = false;
};

struct Range {
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
};

// What the reference finder needs of a PE32+ x86-64 or ELF64 x86-64 file. Every file offset and size in it lies
// inside the file, so a reader may use them without checking again.
struct Image {
	ExeFormat format = ExeFormat::kPe;
	// PE ImageBase; 0 for ELF.
	std::uint64_t base = 0;
	// Addresses a target may have: PE [SizeOfHeaders, SizeOfImage), ELF the PT_LOAD ranges.
	std::vector<Range> address_ranges;
	// PE SizeOfImage. Code may also point at the headers: MSVC's switch code loads __ImageBase, RVA 0.
	std::uint64_t image_size = 0;
	// ELF ET_EXEC: code and data hold absolute addresses that no relocation records.
	bool fixed_address = false;
	std::vector<Section> sections;
	// Sorted file offsets of 8-byte places the loader relocates: PE DIR64, ELF R_X86_64_RELATIVE and SHT_RELR.
	std::vector<std::uint64_t> relocated;
	// PE RUNTIME_FUNCTION entries, 12 bytes each.
	Range pdata;
	Range eh_frame;
	Range eh_frame_hdr;
};

enum class ImageError : std::uint8_t {
	// Not a PE32+ x86-64 or ELF64 x86-64 file.
	kUnknownFormat,
	// A header or section lies outside the file.
	kOutsideFile,
	// The headers and tables need more memory than the budget allows.
	kBudget,
};

// The memory the rules hold for a file's headers and tables, in 8-byte units that the rules fix per record, so that
// a differ and an applier on any system count the same. take() refuses to go past the limit.
class TableBudget {
public:
	static constexpr std::uint64_t kSection = 5;
	static constexpr std::uint64_t kRange = 2;
	static constexpr std::uint64_t kEntry = 1;
	static constexpr std::uint64_t kCie = 2;

	explicit TableBudget(std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) noexcept : limit_(limit)
	{
	}

	bool take(std::uint64_t count, std::uint64_t units) noexcept
	{
		if (count > (limit_ - used_) / units) {
			return false;
		}
		used_ += count * units;
		return true;
	}
	std::uint64_t used() const noexcept { return used_; }

private:
	std::uint64_t limit_;
	std::uint64_t used_ = 0;
};

// A file as the rules read it: whole in memory, or through a window that a reader refills. A failed read leaves
// zeros in the window and is reported by failed().
class ExeFile {
public:
	// The longest read the rules make at once: an instruction.
	static constexpr std::size_t kMaxRead = 15;

	explicit ExeFile(std::span<const std::byte> file) noexcept : size_(file.size()), view_(file) {}
	// window holds at least kMaxRead bytes.
	ExeFile(OldReader reader, std::uint64_t size, std::span<std::byte> window) noexcept
		: reader_(reader), size_(size), window_(window)
	{
	}

	std::uint64_t size() const noexcept { return size_; }
	bool fits(std::uint64_t offset, std::uint64_t count) const noexcept
	{
		return offset <= size_ && count <= size_ - offset;
	}
	bool failed() const noexcept { return failed_; }

	// count bytes at offset, at most kMaxRead of them; the caller has checked that they lie inside the file.
	std::span<const std::byte> bytes(std::uint64_t offset, std::size_t count) noexcept
	{
		if (offset < begin_ || offset - begin_ > view_.size() || count > view_.size() - (offset - begin_)) {
			load(offset);
		}
		return view_.subspan(static_cast<std::size_t>(offset - begin_), count);
	}
	std::byte at(std::uint64_t offset) noexcept { return bytes(offset, 1)[0]; }
	// width bytes at offset, little-endian; the caller has checked that they lie inside the file.
	std::uint64_t le(std::uint64_t offset, unsigned width) noexcept;

private:
	void load(std::uint64_t offset) noexcept;

	OldReader reader_{};
	std::uint64_t size_;
	std::span<std::byte> window_;
	std::span<const std::byte> view_;
	std::uint64_t begin_ = 0;
	bool failed_ = false;
};

// Parses the headers and the tables the finder reads. A table that points outside the file is left out.
std::expected<Image, ImageError> parse_image(ExeFile &file, TableBudget &budget);
std::expected<Image, ImageError> parse_image(std::span<const std::byte> file);

// The file offset of an address inside a section's file bytes.
std::optional<std::uint64_t> to_offset(const Image &image, std::uint64_t address) noexcept;
// The address of a file offset inside an allocated section's file bytes.
std::optional<std::uint64_t> to_address(const Image &image, std::uint64_t offset) noexcept;
bool is_target(const Image &image, std::uint64_t address) noexcept;

// width bytes at offset, little-endian; the caller has checked that they lie inside file.
std::uint64_t load_le(std::span<const std::byte> file, std::uint64_t offset, unsigned width) noexcept;

} // namespace weld::detail
