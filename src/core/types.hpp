#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {

// New bytes [new_pos, new_pos + length) are old bytes [old_pos, old_pos + length) plus a difference.
struct Copy {
	std::uint64_t new_pos = 0;
	std::uint64_t old_pos = 0;
	std::uint64_t length = 0;

	friend bool operator==(const Copy &, const Copy &) = default;
};

// Stretches of a file, from the first byte to the one after the last.
using Ranges = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

// Called with a stretch of an input that a pass is done with, so that a caller who mapped the input can drop the
// stretch's pages.
using Release = void (*)(std::span<const std::byte> done) noexcept;

// What holds an executable's code and tables.
enum class Container : std::uint8_t { kPe, kElf, kMachO, kWasm, kDex };
// The instruction set of an executable's code.
// ARM code is read as Thumb-2.
enum class Isa : std::uint8_t { kX64, kArm64, kX86, kArm, kRiscV64, kWasm, kDalvik };

// The values are the patch header's exe_format.
enum class ExeFormat : std::uint8_t {
	kPe = 1,
	kElf = 2,
	kPeArm64 = 3,
	kElfArm64 = 4,
	kMachOArm64 = 5,
	kMachO = 6,
	kPeX86 = 7,
	kElfX86 = 8,
	kElfArm = 9,
	kElfRiscV64 = 10,
	kWasm = 11,
	kDex = 12,
};

// Each exe_format names one container and one instruction set, which the file states as machine: PE Machine, ELF
// e_machine, Mach-O cputype, the WebAssembly version or 0 for DEX. relative is the type of an ELF RELATIVE relocation, and pointer the bytes of an
// address in the file's tables and data.
struct FormatTraits {
	ExeFormat format = ExeFormat::kPe;
	Container container = Container::kPe;
	Isa isa = Isa::kX64;
	std::uint32_t machine = 0;
	std::uint32_t relative = 0;
	std::uint8_t pointer = 8;
};

inline constexpr std::array<FormatTraits, 12> kFormats = {{
	{.format = ExeFormat::kPe, .container = Container::kPe, .isa = Isa::kX64, .machine = 0x8664},
	{.format = ExeFormat::kElf, .container = Container::kElf, .isa = Isa::kX64, .machine = 62, .relative = 8},
	{.format = ExeFormat::kPeArm64, .container = Container::kPe, .isa = Isa::kArm64, .machine = 0xAA64},
	{.format = ExeFormat::kElfArm64,
	 .container = Container::kElf,
	 .isa = Isa::kArm64,
	 .machine = 183,
	 .relative = 1027},
	{.format = ExeFormat::kMachOArm64, .container = Container::kMachO, .isa = Isa::kArm64, .machine = 0x0100000C},
	{.format = ExeFormat::kMachO, .container = Container::kMachO, .isa = Isa::kX64, .machine = 0x01000007},
	{.format = ExeFormat::kPeX86, .container = Container::kPe, .isa = Isa::kX86, .machine = 0x14C, .pointer = 4},
	{.format = ExeFormat::kElfX86,
	 .container = Container::kElf,
	 .isa = Isa::kX86,
	 .machine = 3,
	 .relative = 8,
	 .pointer = 4},
	{.format = ExeFormat::kElfArm,
	 .container = Container::kElf,
	 .isa = Isa::kArm,
	 .machine = 40,
	 .relative = 23,
	 .pointer = 4},
	{.format = ExeFormat::kElfRiscV64,
	 .container = Container::kElf,
	 .isa = Isa::kRiscV64,
	 .machine = 243,
	 .relative = 3},
	{.format = ExeFormat::kWasm, .container = Container::kWasm, .isa = Isa::kWasm, .machine = 1, .pointer = 4},
	{.format = ExeFormat::kDex, .container = Container::kDex, .isa = Isa::kDalvik, .pointer = 4},
}};

// The format with this exe_format value, if any.
constexpr const FormatTraits *format_traits(std::uint64_t value) noexcept
{
	for (const FormatTraits &t : kFormats) {
		if (static_cast<std::uint64_t>(t.format) == value) {
			return &t;
		}
	}
	return nullptr;
}

// The format of a container whose files state this machine, if weld reads it.
constexpr const FormatTraits *format_traits(Container container, std::uint32_t machine) noexcept
{
	for (const FormatTraits &t : kFormats) {
		if (t.container == container && t.machine == machine) {
			return &t;
		}
	}
	return nullptr;
}

constexpr Container container_of(ExeFormat format) noexcept
{
	return format_traits(static_cast<std::uint64_t>(format))->container;
}

constexpr Isa isa_of(ExeFormat format) noexcept
{
	return format_traits(static_cast<std::uint64_t>(format))->isa;
}

constexpr unsigned pointer_of(ExeFormat format) noexcept
{
	return format_traits(static_cast<std::uint64_t>(format))->pointer;
}

// Runs read(context) and returns false instead of ending the process when read touches a page of mapped, a mapped
// file, that cannot be read.
using ReadGuard = bool (*)(std::span<const std::byte> mapped, void (*read)(void *context), void *context) noexcept;

// Index i of an index space s of a WebAssembly module, a DEX file or .NET metadata is the target (s << kSpaceShift) + i;
// space 0 holds addresses.
inline constexpr unsigned kSpaceShift = 40;

// Bytes of the bitmap for_each_reference marks the taken bytes of a file of this size in.
constexpr std::uint64_t taken_bytes(std::uint64_t file_size) noexcept
{
	return (file_size / 8) + (file_size % 8 != 0 ? 1U : 0U);
}

// How many leading bytes a and b share, at most the shorter length.
inline std::size_t common_prefix(std::span<const std::byte> a, std::span<const std::byte> b) noexcept
{
	const std::size_t limit = std::min(a.size(), b.size());
	std::size_t i = 0;
	while (i + sizeof(std::uint64_t) <= limit) {
		std::uint64_t x = 0;
		std::uint64_t y = 0;
		std::memcpy(&x, &a[i], sizeof x);
		std::memcpy(&y, &b[i], sizeof y);
		if (x != y) {
			const int bits = std::endian::native == std::endian::little ? std::countr_zero(x ^ y)
										    : std::countl_zero(x ^ y);
			return i + (static_cast<std::size_t>(bits) / 8);
		}
		i += sizeof(std::uint64_t);
	}
	while (i < limit && a[i] == b[i]) {
		++i;
	}
	return i;
}

// Whether bytes look random: at least 1 KiB whose byte histogram is about as flat as random bytes', a chi-square below
// 400 over 255 degrees of freedom.
inline bool looks_random(std::span<const std::byte> bytes) noexcept
{
	constexpr std::uint64_t kLeast = 1024;
	constexpr std::uint64_t kChiSquare = 400;
	if (bytes.size() < kLeast) {
		return false;
	}
	std::array<std::uint32_t, 256> counts{};
	for (const std::byte b : bytes) {
		++counts[std::to_integer<std::size_t>(b)];
	}
	std::uint64_t squares = 0;
	for (const std::uint32_t count : counts) {
		squares += std::uint64_t{count} * count;
	}
	const std::uint64_t n = bytes.size();
	return squares * counts.size() <= n * (n + kChiSquare);
}

} // namespace weld::detail
