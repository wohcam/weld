#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe_image.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {

enum class Kind : std::uint8_t {
	kRel32,
	kRip32,
	kAbs32,
	kAbs64,
	kPdata,
	kUnwind,
	kRela,
	kEhHdr,
	kEhFrame,
	kData64,
};

inline constexpr std::array<std::string_view, 10> kKindNames = {"rel32",  "rip32", "abs32", "abs64",   "pdata",
								"unwind", "rela",  "ehhdr", "ehframe", "data64"};

// A field whose value is sign * (target - anchor), little-endian, width bytes at location, modulo 2^64. The anchor
// is the field's own address plus pc_offset when pc_relative is set, otherwise bias: 0, minus the PE ImageBase, or
// the address of .eh_frame_hdr.
struct Reference {
	std::uint64_t location = 0;
	std::uint64_t target = 0;
	std::uint64_t bias = 0;
	std::uint8_t pc_offset = 0;
	std::uint8_t width = 4;
	Kind kind = Kind::kRel32;
	bool pc_relative = false;
	bool negated = false;
};

// Borrows a callable that takes each reference; nothing is allocated.
class ReferenceSink {
public:
	template<class F>
	explicit ReferenceSink(const F &found) noexcept
		: context_(&found),
		  call_([](const void *context, const Reference &r) { (*static_cast<const F *>(context))(r); })
	{
	}
	void operator()(const Reference &r) const { call_(context_, r); }

private:
	const void *context_;
	void (*call_)(const void *context, const Reference &r);
};

// Bytes of the bitmap for_each_reference marks the taken bytes of a file of this size in.
constexpr std::uint64_t taken_bytes(std::uint64_t file_size) noexcept
{
	return (file_size / 8) + (file_size % 8 != 0 ? 1U : 0U);
}

// Calls found for each reference field of the image, in the order the rules find them. The fields lie inside the
// file and do not overlap. taken holds taken_bytes(file.size()) bytes. Returns false when the finder's tables need
// more memory than the budget allows.
bool for_each_reference(const Image &image, ExeFile &file, std::span<std::byte> taken, TableBudget &budget,
			const ReferenceSink &found);

// The references of an image in location order.
std::vector<Reference> find_references(const Image &image, std::span<const std::byte> file);

} // namespace weld::detail
