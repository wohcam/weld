#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/types.hpp" // IWYU pragma: export
#include "exe/exe_image.hpp"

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

class Workers;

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
	// Mach-O: an nlist_64 symbol's value, a rebased pointer of a chain of fixups, and an __unwind_info compressed
	// entry's function offset from its page's first function.
	kSymbol,
	kChained,
	kUnwind24,
	// ARM64 instructions, whose immediate holds the target: B and BL; B.cond, CBZ, CBNZ and LDR (literal); TBZ and
	// TBNZ; ADR; ADRP; and the ADD (immediate) and the load or store (unsigned offset) that take the low 12 bits of
	// the target from an ADRP.
	kBranch26,
	kBranch19,
	kBranch14,
	kAdr,
	kAdrp,
	kAddLow12,
	kLoadLow12,
};

inline constexpr std::array<std::string_view, 20> kKindNames = {"rel32",  "rip32",   "abs32",    "abs64",   "pdata",
								"unwind", "rela",    "ehhdr",    "ehframe", "data64",
								"symbol", "chained", "unwind24", "b26",     "b19",
								"b14",    "adr",     "adrp",     "add12",   "ldst12"};

// Whether a field is an ARM64 instruction, whose value is the whole instruction.
constexpr bool is_instruction(Kind kind) noexcept
{
	return kind >= Kind::kBranch26;
}

// A field whose value is sign * (target - anchor), little-endian, width bytes at location, modulo 2^64. The anchor
// is the field's own address plus pc_offset when pc_relative is set, otherwise bias: 0, minus the PE ImageBase, the
// address of .eh_frame_hdr or of a Mach-O header, or the first function of an __unwind_info page. When bits is not 0,
// only the field's low bits bits hold the value, the others staying as they are. An ARM64 instruction field holds the
// instruction, its immediate coding the target as its kind says; pair is the distance in instructions from a low-12
// field to its ADRP, and for a symbol a check of its entry.
struct Reference {
	std::uint64_t location = 0;
	std::uint64_t target = 0;
	std::uint64_t bias = 0;
	// The field's bytes in the file.
	std::uint64_t value = 0;
	std::uint8_t pc_offset = 0;
	std::uint8_t width = 4;
	Kind kind = Kind::kRel32;
	bool pc_relative = false;
	bool negated = false;
	std::uint8_t bits = 0;
	std::int16_t pair = 0;
};

// A 16-bit check of a symbol entry: the 4 bytes before its value and, for ELF, its size.
constexpr std::int16_t symbol_check(std::uint64_t before, std::uint64_t size) noexcept
{
	const std::uint64_t x = before ^ size;
	return static_cast<std::int16_t>((x ^ (x >> 16U) ^ (x >> 32U) ^ (x >> 48U)) & 0xFFFFU);
}

// The most references the finder hands a sink at once.
inline constexpr std::size_t kReferenceBatch = 1024;

// Borrows a callable that takes a batch of references; nothing is allocated.
class ReferenceSink {
public:
	template<class F>
	explicit ReferenceSink(const F &found) noexcept
		: context_(&found), call_([](const void *context, std::span<const Reference> batch) {
			  (*static_cast<const F *>(context))(batch);
		  })
	{
	}
	void operator()(std::span<const Reference> batch) const { call_(context_, batch); }

private:
	const void *context_;
	void (*call_)(const void *context, std::span<const Reference> batch);
};

// Hands found each reference field of the image once, in batches. The fields lie inside the file and do not
// overlap, and which they are does not depend on the workers; with workers, found is called from several threads at
// once, in no particular order, while file is read on the calling thread only. taken holds
// taken_bytes(file.size()) zero bytes. Returns false when the finder's tables need more memory than the budget allows.
bool for_each_reference(const Image &image, ExeFile &file, std::span<std::byte> taken, TableBudget &budget,
			const ReferenceSink &found, Workers *workers = nullptr);

// The references of an image in location order.
std::vector<Reference> find_references(const Image &image, std::span<const std::byte> file, Workers *workers = nullptr);

} // namespace weld::detail
