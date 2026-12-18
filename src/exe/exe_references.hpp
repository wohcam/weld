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
	kData32,
	// Mach-O: an nlist_64 symbol's value, a rebased pointer of a chain of fixups, and an __unwind_info compressed
	// entry's function offset from its page's first function.
	kSymbol,
	kChained,
	kUnwind24,
	// ARM: an .ARM.exidx word whose low 31 bits hold a signed offset from its own address, and a word of a literal pool
	// that an LDR (literal) loads and an ADD then adds the PC to, anchored at that PC.
	kPrel31,
	kArmLiteral,
	// 32-bit x86 position-independent code: a disp32 the GOT's address is added to, anchored at the GOT, and the imm32
	// that makes a code address the GOT's, anchored at that address.
	kGotOff,
	kGotPc,
	// A LEB128 number, unsigned or signed: an index or an address in the low bits bits, 8 per byte of the number, of
	// a word of 4 or 8 bytes whose other bytes are not part of the field; and an unsigned one that holds the distance
	// of its index from the index before it in its list, which is the field's anchor.
	kLeb,
	kSleb,
	kLebDelta,
	// A little-endian index of bits / 8 bytes in a word of 4 bytes whose other bytes are not part of the field; a .NET
	// coded index, the index shifted left by pair bits above a tag that names its table; and a .NET RVA, anchor 0.
	kIndex,
	kCoded,
	kRva,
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
	// Thumb-2 instructions of 4 bytes: BL and B.W; BLX; B<c>.W.
	kThumb24,
	kThumbBlx,
	kThumb20,
	// Thumb instructions of 2 bytes, each the low halfword of a 4-byte word whose other halfword is not part of the
	// field: B (T2); B<c> (T1); CBZ and CBNZ; LDR (literal, T1); ADR (T1).
	kThumb11,
	kThumb8,
	kThumbCb,
	kThumbLdr,
	kThumbAdr,
	// RISC-V instructions of 4 bytes: JAL; the conditional branches; AUIPC; and the I-type (ADDI, JALR, loads) and
	// S-type (stores) instructions that add the low 12 bits of the target to an AUIPC's register.
	kRvJal,
	kRvBranch,
	kRvAuipc,
	kRvLowI,
	kRvLowS,
	// RISC-V compressed instructions of 2 bytes, held as the Thumb ones of 2 bytes: C.J; C.BEQZ and C.BNEZ.
	kRvJump11,
	kRvBranch8,
};

inline constexpr std::array<std::string_view, 46> kKindNames = {
	"rel32",    "rip32",  "abs32",   "abs64",    "pdata",  "unwind",  "rela",   "ehhdr", "ehframe", "data64",
	"data32",   "symbol", "chained", "unwind24", "prel31", "literal", "gotoff", "gotpc", "leb",     "sleb",
	"lebdelta", "index",  "coded",   "rva",      "b26",    "b19",     "b14",    "adr",   "adrp",    "add12",
	"ldst12",   "t24",    "blx",     "t20",      "t11",    "t8",      "tcb",    "tldr",  "tadr",    "jal",
	"bcc",      "auipc",  "lo12i",   "lo12s",    "cj",     "cb"};

// Whether a field is an instruction, whose value is the whole instruction: of ARM64, Thumb-2 or RISC-V.
constexpr bool is_instruction(Kind kind) noexcept
{
	return kind >= Kind::kBranch26;
}

constexpr bool is_arm64(Kind kind) noexcept
{
	return kind >= Kind::kBranch26 && kind <= Kind::kLoadLow12;
}

constexpr bool is_thumb(Kind kind) noexcept
{
	return kind >= Kind::kThumb24 && kind <= Kind::kThumbAdr;
}

// Whether a field is an instruction of 2 bytes, the low halfword of its 4-byte word.
constexpr bool is_narrow(Kind kind) noexcept
{
	return (kind >= Kind::kThumb11 && kind <= Kind::kThumbAdr) || kind >= Kind::kRvJump11;
}

constexpr bool is_riscv(Kind kind) noexcept
{
	return kind >= Kind::kRvJal;
}

constexpr bool is_leb(Kind kind) noexcept
{
	return kind == Kind::kLeb || kind == Kind::kSleb || kind == Kind::kLebDelta;
}

// The bytes of old a field holds: for a LEB128 number or an index its own, which may be fewer than its word's.
constexpr unsigned field_bytes(Kind kind, unsigned width, unsigned bits) noexcept
{
	return is_leb(kind) || kind == Kind::kIndex || kind == Kind::kCoded || is_narrow(kind) ? bits / 8 : width;
}

// A field whose value is sign * (target - anchor), little-endian, width bytes at location, modulo 2^64. The anchor
// is the field's own address plus pc_offset when pc_relative is set, otherwise bias: 0, minus the PE ImageBase, the
// address of .eh_frame_hdr or of a Mach-O header, the first function of an __unwind_info page, or the PC an ARM
// literal is added to. When bits is not 0, only the field's low bits bits hold the value, the others staying as they
// are. An instruction field holds the instruction, its immediate coding the target as its kind says; pair is the
// distance from a low-12 field to its ADRP in instructions or to its AUIPC in 2-byte parcels, and for a symbol a check
// of its entry.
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

// The most references the finder hands a sink at once. Batches live on the stack, several in one frame where the
// finder's passes are inlined; a sanitizer, which keeps every one apart, overflows a 1 MB stack with larger ones.
inline constexpr std::size_t kReferenceBatch = 256;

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

// State needed to predict other maps without scanning the same image again.
// Only base relocations consult the occupancy bitmap after discovery.
struct ReferenceState {
	TableBudget budget;
	std::vector<std::byte> taken;
	bool complete = false;
};

// The references of an image in location order.
std::vector<Reference> find_references(const Image &image, std::span<const std::byte> file, Workers *workers = nullptr,
				       ReferenceState *state = nullptr);

} // namespace weld::detail
