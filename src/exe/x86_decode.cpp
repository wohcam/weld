#include "exe/x86_decode.hpp"

#if !WELD_IMPORT_STD
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#endif

namespace weld::detail {
namespace {

// Operand forms, one letter per opcode: n none, m ModRM, b imm8, z imm16/32, B ModRM imm8, Z ModRM imm16/32,
// w imm16, e imm16 imm8, v imm16/32/64 (B8+r), o 64-bit moffs, r rel8, R rel32, 6 and 7 the F6 and F7 groups,
// x invalid, p legacy prefix, X REX, V VEX or EVEX, f the 0F escape, T and U the 0F 38 and 0F 3A maps, D 3DNow!.
// The tables and the decoder are part of the patch format: a change to either changes the old file that
// executable-aware patches were made against.
constexpr std::string_view kOneByte = "mmmmbzxxmmmmbzxf"
				      "mmmmbzxxmmmmbzxx"
				      "mmmmbzpxmmmmbzpx"
				      "mmmmbzpxmmmmbzpx"
				      "XXXXXXXXXXXXXXXX"
				      "nnnnnnnnnnnnnnnn"
				      "xxVmppppzZbBnnnn"
				      "rrrrrrrrrrrrrrrr"
				      "BZxBmmmmmmmmmmmm"
				      "nnnnnnnnnnxnnnnn"
				      "oooonnnnbznnnnnn"
				      "bbbbbbbbvvvvvvvv"
				      "BBwnVVBZenwnnbxn"
				      "mmmmxxxnmmmmmmmm"
				      "rrrrbbbbRRxrnnnn"
				      "pnppnn67nnnnnnmm";

constexpr std::string_view kTwoByte = "mmmmxnnnnnxnxmnD"
				      "mmmmmmmmmmmmmmmm"
				      "mmmmxxxxmmmmmmmm"
				      "nnnnnnxnTxUxxxxx"
				      "mmmmmmmmmmmmmmmm"
				      "mmmmmmmmmmmmmmmm"
				      "mmmmmmmmmmmmmmmm"
				      "BBBBmmmnmmxxmmmm"
				      "RRRRRRRRRRRRRRRR"
				      "mmmmmmmmmmmmmmmm"
				      "nnnmBmmmnnnmBmmm"
				      "mmmmmmmmmmBmmmmm"
				      "mmBmBBBmnnnnnnnn"
				      "mmmmmmmmmmmmmmmm"
				      "mmmmmmmmmmmmmmmm"
				      "mmmmmmmmmmmmmmmm";

static_assert(kOneByte.size() == 256 && kTwoByte.size() == 256);

constexpr std::size_t kMaxLength = 15;

// Map 1 (0F) opcodes that take an imm8 in their VEX and EVEX forms.
constexpr bool vex_map1_immediate(std::uint8_t op) noexcept
{
	return (op >= 0x70 && op <= 0x73) || op == 0xC2 || (op >= 0xC4 && op <= 0xC6);
}

class Reader {
public:
	explicit Reader(std::span<const std::byte> code) noexcept : code_(code) {}

	bool has(std::size_t n) const noexcept { return at_ + n <= code_.size() && at_ + n <= kMaxLength; }
	std::uint8_t peek(std::size_t ahead = 0) const noexcept
	{
		return std::to_integer<std::uint8_t>(code_[at_ + ahead]);
	}
	std::uint8_t take() noexcept { return std::to_integer<std::uint8_t>(code_[at_++]); }
	bool skip(std::size_t n) noexcept
	{
		if (!has(n)) {
			return false;
		}
		at_ += n;
		return true;
	}
	std::size_t at() const noexcept { return at_; }

private:
	std::span<const std::byte> code_;
	std::size_t at_ = 0;
};

struct Prefixes {
	bool operand_size = false;
	bool address_size = false;
	bool rex_w = false;
	bool rex = false;
};

// Reads ModRM, SIB and displacement. Returns false when the bytes run out.
bool modrm(Reader &r, const Prefixes &prefixes, Instruction &out) noexcept
{
	if (!r.has(1)) {
		return false;
	}
	const std::uint8_t b = r.take();
	const unsigned mod = b >> 6U;
	const unsigned rm = b & 7U;
	if (mod == 3) {
		return true;
	}
	bool no_base = false;
	if (rm == 4) {
		if (!r.has(1)) {
			return false;
		}
		const unsigned base = r.take() & 7U;
		no_base = mod == 0 && base == 5;
	}
	if (mod == 0 && rm == 5) {
		const auto at = static_cast<std::uint8_t>(r.at());
		if (!prefixes.address_size) {
			out.field = at;
		}
		return r.skip(4);
	}
	if (mod == 1) {
		return r.skip(1);
	}
	if (mod == 2 || no_base) {
		out.displacement32 = static_cast<std::uint8_t>(r.at());
		return r.skip(4);
	}
	return true;
}

bool immediate(Reader &r, std::size_t size, Instruction &out) noexcept
{
	out.immediate = static_cast<std::uint8_t>(r.at());
	out.immediate_size = static_cast<std::uint8_t>(size);
	return r.skip(size);
}

// VEX (C4, C5), EVEX (62) and XOP (8F) forms: the prefix is at the reader's position.
bool extended(Reader &r, const Prefixes &prefixes, Instruction &out) noexcept
{
	const std::uint8_t escape = r.take();
	unsigned map = 1;
	if (escape == 0xC5) {
		if (!r.skip(1)) {
			return false;
		}
	} else if (escape == 0xC4 || escape == 0x8F) {
		if (!r.has(2)) {
			return false;
		}
		map = r.take() & 0x1FU;
		r.take();
	} else {
		if (!r.has(3)) {
			return false;
		}
		map = r.take() & 7U;
		r.take();
		r.take();
	}
	if (!r.has(1)) {
		return false;
	}
	const std::uint8_t op = r.take();
	if (escape == 0x8F) {
		if (map < 8 || map > 10) {
			return false;
		}
		return modrm(r, prefixes, out) && (map == 9 || immediate(r, map == 8 ? 1 : 4, out));
	}
	if (map == 0 || map == 4 || map > 6 || (escape != 0x62 && map > 3)) {
		return false;
	}
	if (map == 1 && op == 0x77 && escape != 0x62) {
		return true;
	}
	if (!modrm(r, prefixes, out)) {
		return false;
	}
	if (map == 3 || (map == 1 && vex_map1_immediate(op))) {
		return immediate(r, 1, out);
	}
	return true;
}

bool two_byte(Reader &r, const Prefixes &prefixes, Instruction &out) noexcept
{
	if (!r.has(1)) {
		return false;
	}
	const std::uint8_t op = r.take();
	switch (kTwoByte[op]) {
	case 'n':
		return true;
	case 'm':
		return modrm(r, prefixes, out);
	case 'B':
	case 'D':
		return modrm(r, prefixes, out) && immediate(r, 1, out);
	case 'R':
		out.field = static_cast<std::uint8_t>(r.at());
		out.branch = true;
		return r.skip(4);
	case 'T':
		return r.skip(1) && modrm(r, prefixes, out);
	case 'U':
		return r.skip(1) && modrm(r, prefixes, out) && immediate(r, 1, out);
	default:
		return false;
	}
}

} // namespace

Instruction decode_instruction(std::span<const std::byte> code) noexcept
{
	Reader r(code);
	Prefixes prefixes;
	Instruction out;
	while (r.has(1)) {
		const std::uint8_t b = r.peek();
		const char form = kOneByte[b];
		if (form == 'p') {
			prefixes.operand_size = prefixes.operand_size || b == 0x66;
			prefixes.address_size = prefixes.address_size || b == 0x67;
			r.take();
			continue;
		}
		if (form == 'X') {
			prefixes.rex = true;
			prefixes.rex_w = (b & 8U) != 0;
			r.take();
			if (!r.has(1) || kOneByte[r.peek()] == 'p' || kOneByte[r.peek()] == 'X') {
				return {};
			}
			continue;
		}
		break;
	}
	if (!r.has(1)) {
		return {};
	}
	const std::uint8_t op = r.peek();
	const std::size_t z = prefixes.operand_size ? 2 : 4;
	bool ok = false;
	switch (kOneByte[op]) {
	case 'n':
		r.take();
		ok = true;
		break;
	case 'm':
		if (op == 0x8F && r.has(2) && (r.peek(1) & 0x1FU) >= 8) {
			ok = !prefixes.rex && !prefixes.operand_size && extended(r, prefixes, out);
			break;
		}
		r.take();
		ok = modrm(r, prefixes, out);
		break;
	case 'b':
		r.take();
		ok = immediate(r, 1, out);
		break;
	case 'z':
		r.take();
		ok = immediate(r, z, out);
		break;
	case 'B':
		r.take();
		ok = modrm(r, prefixes, out) && immediate(r, 1, out);
		break;
	case 'Z':
		r.take();
		ok = modrm(r, prefixes, out) && immediate(r, z, out);
		break;
	case 'w':
		r.take();
		ok = immediate(r, 2, out);
		break;
	case 'e':
		r.take();
		ok = immediate(r, 3, out);
		break;
	case 'v':
		r.take();
		ok = immediate(r, prefixes.rex_w ? 8 : z, out);
		break;
	case 'o':
		r.take();
		ok = immediate(r, prefixes.address_size ? 4 : 8, out);
		break;
	case 'r':
		r.take();
		ok = immediate(r, 1, out);
		out.branch = ok;
		break;
	case 'R':
		r.take();
		out.field = static_cast<std::uint8_t>(r.at());
		out.branch = true;
		ok = r.skip(4);
		break;
	case '6':
	case '7': {
		r.take();
		const bool test = r.has(1) && ((r.peek() >> 3U) & 7U) < 2;
		ok = modrm(r, prefixes, out) && (!test || immediate(r, op == 0xF6 ? 1 : z, out));
		break;
	}
	case 'V':
		ok = !prefixes.rex && !prefixes.operand_size && extended(r, prefixes, out);
		break;
	case 'f':
		r.take();
		ok = two_byte(r, prefixes, out);
		break;
	default:
		ok = false;
		break;
	}
	if (!ok) {
		return {};
	}
	out.length = static_cast<std::uint8_t>(r.at());
	return out;
}

} // namespace weld::detail
