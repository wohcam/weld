// Compares weld's x86-64 decoder, or its 32-bit mode for a file objdump names i386, with llvm-objdump's instruction
// boundaries and rel32 or RIP-relative fields.
// usage: llvm-objdump -d -z <file> | weld_decode_check [shown]
// The code bytes come from the raw bytes objdump prints, so the file itself is not read. A prefix objdump prints on
// its own line joins the instruction after it; bytes objdump cannot decode are left out.

#include "exe/x86_decode.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <iostream>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr std::array<std::string_view, 20> kPrefixes = {"lock",  "rep",     "repe",     "repne",    "repz",
							"repnz", "data16",  "data32",   "addr16",   "addr32",
							"cs",    "ds",      "es",       "fs",       "gs",
							"ss",    "notrack", "xacquire", "xrelease", "bnd"};

struct Line {
	std::uint64_t address = 0;
	std::size_t start = 0;
	std::size_t length = 0;
	std::string mnemonic;
	std::string operands;
};

struct Totals {
	std::size_t instructions = 0;
	std::size_t length_mismatches = 0;
	std::size_t rejected = 0;
	std::size_t field_mismatches = 0;
};

bool parse_hex(std::string_view text, std::uint64_t &value)
{
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
	return error == std::errc{} && end == text.data() + text.size();
}

std::int32_t load_i32(std::span<const std::byte> bytes, std::size_t at)
{
	std::uint32_t v = 0;
	for (std::size_t i = 0; i < 4; ++i) {
		v |= std::to_integer<std::uint32_t>(bytes[at + i]) << (8 * i);
	}
	return static_cast<std::int32_t>(v);
}

// The field objdump's text implies: a direct rel32 branch's displacement, or the disp32 of a RIP-relative operand,
// which is followed by nothing or by an immediate of 1, 2 or 4 bytes.
std::size_t expected_field(const Line &line, std::span<const std::byte> insn)
{
	const std::string_view ops = std::string_view(line.operands).substr(0, line.operands.find('#'));
	const bool branch = line.mnemonic.starts_with('j') || line.mnemonic.starts_with("call");
	if (branch && ops.starts_with("0x")) {
		const std::uint64_t next = line.address + line.length;
		std::uint64_t target = 0;
		const std::string_view digits = ops.substr(2, ops.find_first_not_of("0123456789abcdef", 2) - 2);
		if (line.length >= 5 && parse_hex(digits, target) &&
		    load_i32(insn, line.length - 4) == static_cast<std::int32_t>(target - next)) {
			return line.length - 4;
		}
		return 0;
	}
	const std::size_t rip = ops.find("(%rip)");
	if (rip == std::string_view::npos) {
		return 0;
	}
	const std::size_t from = ops.find_last_not_of("-0123456789abcdefx", rip - 1) + 1;
	const std::string_view text = ops.substr(from, rip - from);
	const bool negative = text.starts_with('-');
	std::uint64_t magnitude = 0;
	if (!text.empty() && !parse_hex(text.substr(negative ? 3 : 2), magnitude)) {
		return 0;
	}
	const auto want = static_cast<std::int32_t>(negative ? 0 - magnitude : magnitude);
	// Without a "$" operand the disp32 ends the instruction, except where objdump folds an imm8 into the mnemonic
	// (vpcmpltuw, cmplesd) or a 3DNow! opcode follows it.
	const std::array<std::size_t, 2> folded = {0, 1};
	const std::array<std::size_t, 3> immediates = {1, 2, 4};
	for (const std::size_t size : ops.contains('$') ? std::span<const std::size_t>(immediates) : folded) {
		if (line.length >= 5 + size && load_i32(insn, line.length - 4 - size) == want) {
			return line.length - 4 - size;
		}
	}
	return 0;
}

class Checker {
public:
	explicit Checker(std::size_t shown) : shown_(shown) {}

	void add(std::string_view text)
	{
		if (text.contains("file format")) {
			mode32_ = text.contains("i386");
			return;
		}
		if (text.starts_with("Disassembly of section ")) {
			flush();
			section_ = text.substr(23, text.size() - 24);
			return;
		}
		const std::size_t colon = text.find(": ");
		const std::size_t first = text.find_first_not_of(' ');
		if (first == std::string_view::npos) {
			return;
		}
		if (text[first] == '#' && !lines_.empty()) {
			lines_.back().operands += ' ';
			lines_.back().operands += text.substr(first);
			return;
		}
		std::uint64_t address = 0;
		if (colon == std::string_view::npos || !parse_hex(text.substr(first, colon - first), address)) {
			return;
		}
		const std::size_t tab = text.find('\t', colon);
		if (tab == std::string_view::npos) {
			return;
		}
		raw_.clear();
		for (std::size_t at = colon + 2; at + 2 <= tab && text[at] != ' '; at += 3) {
			std::uint64_t b = 0;
			if (!parse_hex(text.substr(at, 2), b)) {
				return;
			}
			raw_.push_back(static_cast<std::byte>(b));
		}
		if (!lines_.empty() && address != lines_.back().address + lines_.back().length) {
			flush();
		}
		const std::string_view rest = text.substr(tab + 1);
		const std::size_t split = rest.find('\t');
		Line line{address, bytes_.size(), raw_.size(), std::string(rest.substr(0, split)), {}};
		if (split != std::string_view::npos) {
			line.operands = rest.substr(split + 1);
		}
		bytes_.insert(bytes_.end(), raw_.begin(), raw_.end());
		lines_.push_back(std::move(line));
	}

	void flush()
	{
		const std::span<const std::byte> code(bytes_);
		for (std::size_t i = 0; i < lines_.size(); ++i) {
			Line line = lines_[i];
			while (std::ranges::contains(kPrefixes, line.mnemonic)) {
				if (!line.operands.empty()) {
					const std::size_t from = line.operands.find_first_not_of('\t');
					if (from == std::string::npos) {
						line.operands.clear();
						continue;
					}
					const std::size_t tab = line.operands.find('\t', from);
					line.mnemonic = line.operands.substr(from, tab - from);
					line.operands = tab == std::string::npos ? "" : line.operands.substr(tab + 1);
					continue;
				}
				if (i + 1 == lines_.size()) {
					break;
				}
				++i;
				line.length += lines_[i].length;
				line.mnemonic = lines_[i].mnemonic;
				line.operands = lines_[i].operands;
			}
			if (line.mnemonic == "<unknown>" || line.length == 0 || line.length > 15) {
				continue;
			}
			check(line, code);
		}
		lines_.clear();
		bytes_.clear();
	}

	const Totals &totals() const { return totals_; }

private:
	void check(const Line &line, std::span<const std::byte> code)
	{
		++totals_.instructions;
		const std::span<const std::byte> insn = code.subspan(line.start, line.length);
		const weld::detail::Instruction got =
			mode32_ ? weld::detail::decode_instruction32(code.subspan(line.start))
				: weld::detail::decode_instruction(code.subspan(line.start));
		const std::size_t field = expected_field(line, insn);
		const bool bad_length = got.length != line.length;
		const bool bad_field = !bad_length && got.field != field;
		totals_.length_mismatches += bad_length ? 1U : 0U;
		totals_.rejected += got.length == 0 ? 1U : 0U;
		totals_.field_mismatches += bad_field ? 1U : 0U;
		if ((bad_length || bad_field) && shown_ > 0) {
			--shown_;
			std::print("{} {:#x}: objdump length {} field {}, decoder length {} field {}:", section_,
				   line.address, line.length, field, got.length, got.field);
			const std::span<const std::byte> around =
				code.subspan(line.start, std::min<std::size_t>(15, code.size() - line.start));
			for (const std::byte b : around) {
				std::print(" {:02x}", std::to_integer<unsigned>(b));
			}
			std::println("  ({} {})", line.mnemonic, line.operands);
		}
	}

	std::size_t shown_;
	bool mode32_ = false;
	std::string section_;
	std::vector<std::byte> bytes_;
	std::vector<std::byte> raw_;
	std::vector<Line> lines_;
	Totals totals_;
};

int run(int argc, char **argv)
{
	if (argc > 2) {
		std::fputs("usage: llvm-objdump -d -z <file> | weld_decode_check [shown]\n", stderr);
		return 2;
	}
	std::size_t shown = 40;
	if (argc == 2) {
		const std::string_view arg = argv[1];
		std::from_chars(arg.data(), arg.data() + arg.size(), shown);
	}
	std::ios::sync_with_stdio(false);
	Checker checker(shown);
	std::string text;
	while (std::getline(std::cin, text)) {
		if (text.ends_with('\r')) {
			text.pop_back();
		}
		checker.add(text);
	}
	checker.flush();
	const Totals &t = checker.totals();
	std::println("instructions {}, length disagreements {} (decoder rejects {}), field disagreements {}",
		     t.instructions, t.length_mismatches, t.rejected, t.field_mismatches);
	return 0;
}

} // namespace

int main(int argc, char **argv)
{
	try {
		return run(argc, argv);
	} catch (const std::exception &error) {
		std::fputs(error.what(), stderr);
		std::fputs("\n", stderr);
		return 1;
	}
}
