#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>
#endif

namespace weld::detail {

// The values are the patch header's exe_format.
enum class ExeFormat : std::uint8_t { kPe = 1, kElf = 2 };

struct Section {
	std::string name;
	std::uint64_t offset = 0;
	// Bytes of the section in the file; 0 for ELF SHT_NOBITS.
	std::uint64_t size = 0;
	// RVA for PE, virtual address for ELF.
	std::uint64_t address = 0;
	std::uint64_t memory_size = 0;
	bool code = false;
	bool allocated = false;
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
	// File offsets of PE RUNTIME_FUNCTION entries and of ELF Elf64_Rela entries.
	std::vector<std::uint64_t> pdata;
	std::vector<std::uint64_t> rela;
	Range eh_frame;
	Range eh_frame_hdr;
};

enum class ImageError : std::uint8_t {
	// Not a PE32+ x86-64 or ELF64 x86-64 file.
	kUnknownFormat,
	// A header or section lies outside the file.
	kOutsideFile,
};

// Parses the headers and the tables the finder reads. A table that points outside the file is left out.
std::expected<Image, ImageError> parse_image(std::span<const std::byte> file);

// The file offset of an address inside a section's file bytes.
std::optional<std::uint64_t> to_offset(const Image &image, std::uint64_t address) noexcept;
// The address of a file offset inside an allocated section's file bytes.
std::optional<std::uint64_t> to_address(const Image &image, std::uint64_t offset) noexcept;
bool is_target(const Image &image, std::uint64_t address) noexcept;

// width bytes at offset, little-endian; the caller has checked that they lie inside file.
std::uint64_t load_le(std::span<const std::byte> file, std::uint64_t offset, unsigned width) noexcept;

} // namespace weld::detail
