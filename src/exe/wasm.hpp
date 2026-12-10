#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe/exe_references.hpp"
#include "exe/leb.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <optional>
#endif

// WebAssembly instructions: where each ends, and which of their immediates name a function, a type, a global or
// perhaps a memory address.
namespace weld::detail::wasm {

// The index spaces whose indexes the rules predict; a memory address is an index of kMemory.
enum class Space : std::uint8_t { kMemory, kFunction, kType, kGlobal };

constexpr std::uint64_t base(Space space) noexcept
{
	return std::uint64_t{static_cast<std::uint8_t>(space)} << kSpaceShift;
}

// Reads the instructions of a function body or a constant expression from at, up to end, or for an expression up
// to and with its first end instruction. Calls field(space, offset, number, is_signed) for each immediate that names
// an index of a space or may name a memory address: the function of call, return_call and ref.func, the type of
// call_indirect, return_call_indirect, call_ref, return_call_ref and of a block type, the global of global.get and
// global.set, the value of i32.const and i64.const, and a memory access's offset. Stops at the first byte that does not
// begin an instruction it knows, or whose immediates do not end before end. Returns where an expression ends.
template<class Src, class Field>
std::optional<std::uint64_t> instructions(Src &src, std::uint64_t at, std::uint64_t end, bool expression,
					  const Field &field)
{
	std::uint64_t p = at;
	bool ok = true;
	const auto u = [&](unsigned most) -> std::optional<leb::Number> {
		if (p < end && src.at(p) < std::byte{0x80}) {
			return leb::Number{.value = std::to_integer<std::uint64_t>(src.at(p++)), .bytes = 1};
		}
		const std::optional<leb::Number> n = leb::read_unsigned(src, p, end, most);
		if (!n) {
			ok = false;
			return std::nullopt;
		}
		p += n->bytes;
		return n;
	};
	const auto s = [&](unsigned most) -> std::optional<leb::Number> {
		if (p < end && src.at(p) < std::byte{0x80}) {
			const auto b = std::to_integer<std::uint64_t>(src.at(p++));
			return leb::Number{.value = b < 0x40 ? b : b | ~std::uint64_t{0x7F}, .bytes = 1};
		}
		const std::optional<leb::Number> n = leb::read_signed(src, p, end, most);
		if (!n) {
			ok = false;
			return std::nullopt;
		}
		p += n->bytes;
		return n;
	};
	const auto skip = [&](std::uint64_t bytes) {
		if (end - p < bytes) {
			ok = false;
			return;
		}
		p += bytes;
	};
	const auto index = [&](Space space) {
		const std::uint64_t place = p;
		if (const std::optional<leb::Number> n = u(5)) {
			field(space, place, *n, false);
		}
	};
	// A value type, a reference type with a heap type after 0x63 or 0x64.
	const auto value_type = [&] {
		if (p == end) {
			ok = false;
			return;
		}
		const auto b = std::to_integer<unsigned>(src.at(p++));
		if (b == 0x63 || b == 0x64) {
			s(5);
		}
	};
	const auto block_type = [&] {
		if (p == end) {
			ok = false;
			return;
		}
		const auto b = std::to_integer<unsigned>(src.at(p));
		if ((b & 0xC0U) == 0x40U) {
			value_type();
			return;
		}
		const std::uint64_t place = p;
		if (const std::optional<leb::Number> n = s(5)) {
			field(Space::kType, place, *n, true);
		}
	};
	const auto memory_access = [&] {
		const std::optional<leb::Number> align = u(5);
		if (align && (align->value & 0x40U) != 0) {
			u(5);
		}
		const std::uint64_t place = p;
		if (const std::optional<leb::Number> offset = u(10); offset && ok) {
			field(Space::kMemory, place, *offset, false);
		}
	};
	while (ok && p < end) {
		const auto op = std::to_integer<unsigned>(src.at(p++));
		switch (op) {
		case 0x00:
		case 0x01:
		case 0x05:
		case 0x0A:
		case 0x0F:
		case 0x19:
		case 0x1A:
		case 0x1B:
		case 0xD1:
		case 0xD3:
		case 0xD4:
			break;
		case 0x0B:
			if (expression) {
				return p;
			}
			break;
		case 0x02:
		case 0x03:
		case 0x04:
		case 0x06:
			block_type();
			break;
		case 0x07:
		case 0x08:
		case 0x09:
		case 0x0C:
		case 0x0D:
		case 0x18:
		case 0x20:
		case 0x21:
		case 0x22:
		case 0x25:
		case 0x26:
		case 0x3F:
		case 0x40:
		case 0xD5:
		case 0xD6:
			u(5);
			break;
		case 0x0E:
			if (const std::optional<leb::Number> n = u(5)) {
				for (std::uint64_t i = 0; i <= n->value && ok; ++i) {
					u(5);
				}
			}
			break;
		case 0x10:
		case 0x12:
		case 0xD2:
			index(Space::kFunction);
			break;
		case 0x11:
		case 0x13:
			index(Space::kType);
			u(5);
			break;
		case 0x14:
		case 0x15:
			index(Space::kType);
			break;
		case 0x1C:
			if (const std::optional<leb::Number> n = u(5)) {
				for (std::uint64_t i = 0; i < n->value && ok; ++i) {
					value_type();
				}
			}
			break;
		case 0x1F:
			block_type();
			if (const std::optional<leb::Number> n = u(5)) {
				for (std::uint64_t i = 0; i < n->value && ok; ++i) {
					if (p == end) {
						ok = false;
						break;
					}
					if (std::to_integer<unsigned>(src.at(p++)) < 2) {
						u(5);
					}
					u(5);
				}
			}
			break;
		case 0x23:
		case 0x24:
			index(Space::kGlobal);
			break;
		case 0x41:
		case 0x42: {
			const std::uint64_t place = p;
			if (const std::optional<leb::Number> n = s(op == 0x41 ? 5 : 10)) {
				field(Space::kMemory, place, *n, true);
			}
			break;
		}
		case 0x43:
			skip(4);
			break;
		case 0x44:
			skip(8);
			break;
		case 0xD0:
			s(5);
			break;
		case 0xFB:
			if (const std::optional<leb::Number> n = u(5)) {
				const std::uint64_t sub = n->value;
				if (sub <= 1 || (sub >= 6 && sub <= 7) || (sub >= 11 && sub <= 14) || sub == 16) {
					u(5);
				} else if ((sub >= 2 && sub <= 5) || (sub >= 8 && sub <= 10) ||
					   (sub >= 17 && sub <= 19)) {
					u(5);
					u(5);
				} else if (sub >= 20 && sub <= 23) {
					s(5);
				} else if (sub == 24 || sub == 25) {
					skip(1);
					u(5);
					s(5);
					s(5);
				} else if (sub > 30) {
					ok = false;
				}
			}
			break;
		case 0xFC:
			if (const std::optional<leb::Number> n = u(5)) {
				const std::uint64_t sub = n->value;
				if (sub == 8 || sub == 10 || sub == 12 || sub == 14) {
					u(5);
					u(5);
				} else if (sub == 9 || sub == 11 || sub == 13 || (sub >= 15 && sub <= 17)) {
					u(5);
				} else if (sub == 18 || sub > 22) {
					ok = false;
				}
			}
			break;
		case 0xFD:
			if (const std::optional<leb::Number> n = u(5)) {
				const std::uint64_t sub = n->value;
				if (sub <= 11 || sub == 92 || sub == 93) {
					memory_access();
				} else if (sub == 12 || sub == 13) {
					skip(16);
				} else if (sub >= 21 && sub <= 34) {
					skip(1);
				} else if (sub >= 84 && sub <= 91) {
					memory_access();
					skip(1);
				} else if (sub > 0x113) {
					ok = false;
				}
			}
			break;
		case 0xFE:
			if (const std::optional<leb::Number> n = u(5)) {
				const std::uint64_t sub = n->value;
				if (sub <= 2 || (sub >= 0x10 && sub <= 0x4E)) {
					memory_access();
				} else if (sub == 3) {
					skip(1);
				} else {
					ok = false;
				}
			}
			break;
		default:
			if (op >= 0x28 && op <= 0x3E) {
				memory_access();
			} else if (op < 0x45 || op > 0xC4) {
				ok = false;
			}
			break;
		}
	}
	return std::nullopt;
}

} // namespace weld::detail::wasm
