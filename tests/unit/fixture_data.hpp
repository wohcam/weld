#pragma once

#include <weld/weld.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string_view>
#include <vector>

namespace weld_test {

// What a fixture's patch holds besides chunks: the executable it reads in old, the executables it lists inside old,
// and whether it codes new's compressed streams inflated.
struct Fixture {
	std::string_view patch;
	std::string_view old_file;
	std::string_view new_file;
	bool chunked = false;
	weld::Codec codec = weld::Codec::kZstd;
	weld::ExecutableFormat format = weld::ExecutableFormat::kNone;
	weld::InstructionSet instruction_set = weld::InstructionSet::kNone;
	bool elements = false;
	bool streams = false;
};

using Codec = weld::Codec;
using Format = weld::ExecutableFormat;
using Isa = weld::InstructionSet;

inline constexpr Fixture kFixtures[] = {
	{"random.weld", "random.old", "random.new"},
	{"random.chunked.weld", "random.old", "random.new", true},
	{"sparse.weld", "sparse.old", "sparse.new"},
	{"sparse.chunked.weld", "sparse.old", "sparse.new", true},
	{"table.weld", "table.old", "table.new"},
	{"table.chunked.weld", "table.old", "table.new", true},
	{"text.weld", "text.old", "text.new"},
	{"text.chunked.weld", "text.old", "text.new", true},
	{"noise.chunked.weld", "noise.old", "noise.new", true},
	{"text.lzma2.weld", "text.old", "text.new", true, Codec::kLzma2},
	{"text.lz4.weld", "text.old", "text.new", true, Codec::kLz4},
	{"empty.weld", "text.old", "empty.new"},
	{"exe/pe-shifted.weld", "exe/pe-base.exe", "exe/pe-shifted.exe", false, Codec::kZstd, Format::kPe, Isa::kX64},
	{"exe/elf-pie-shifted.weld", "exe/elf-pie-base.elf", "exe/elf-pie-shifted.elf", false, Codec::kZstd,
	 Format::kElf, Isa::kX64},
	{"exe/elf-exec-shifted.weld", "exe/elf-exec-base.elf", "exe/elf-exec-shifted.elf", false, Codec::kZstd,
	 Format::kElf, Isa::kX64},
	{"exe/arm64-pe-shifted.weld", "exe/arm64-pe-base.exe", "exe/arm64-pe-shifted.exe", false, Codec::kZstd,
	 Format::kPe, Isa::kArm64},
	{"exe/arm64-elf-pie-shifted.weld", "exe/arm64-elf-pie-base.elf", "exe/arm64-elf-pie-shifted.elf", false,
	 Codec::kZstd, Format::kElf, Isa::kArm64},
	{"exe/arm64-macho-chained-shifted.weld", "exe/arm64-macho-chained-base.macho",
	 "exe/arm64-macho-chained-shifted.macho", false, Codec::kZstd, Format::kMachO, Isa::kArm64},
	{"exe/macho-shifted.weld", "exe/macho-base.macho", "exe/macho-shifted.macho", false, Codec::kZstd,
	 Format::kMachO, Isa::kX64},
	{"exe/universal-shifted.weld", "exe/universal-base.macho", "exe/universal-shifted.macho", false, Codec::kZstd,
	 Format::kMachO, Isa::kArm64},
	{"exe/x86-pe-shifted.weld", "exe/x86-pe-base.exe", "exe/x86-pe-shifted.exe", false, Codec::kZstd, Format::kPe,
	 Isa::kX86},
	{"exe/x86-elf-pie-shifted.weld", "exe/x86-elf-pie-base.elf", "exe/x86-elf-pie-shifted.elf", false, Codec::kZstd,
	 Format::kElf, Isa::kX86},
	{"exe/arm-elf-pie-shifted.weld", "exe/arm-elf-pie-base.elf", "exe/arm-elf-pie-shifted.elf", false, Codec::kZstd,
	 Format::kElf, Isa::kArm},
	{"exe/riscv64-elf-pie-shifted.weld", "exe/riscv64-elf-pie-base.elf", "exe/riscv64-elf-pie-shifted.elf", false,
	 Codec::kZstd, Format::kElf, Isa::kRiscV64},
	{"exe/wasm-inserted.weld", "exe/wasm-base.wasm", "exe/wasm-inserted.wasm", false, Codec::kZstd, Format::kWasm,
	 Isa::kWasm},
	{"exe/dex-shifted.weld", "exe/dex-base.dex", "exe/dex-shifted.dex", false, Codec::kZstd, Format::kDex,
	 Isa::kDalvik},
	{"exe/cil-shifted.weld", "exe/cil-base.dll", "exe/cil-shifted.dll", false, Codec::kZstd, Format::kPe,
	 Isa::kX86},
	{"bundle.weld", "bundle.old", "bundle.new", false, Codec::kZstd, Format::kPe, Isa::kX64, true},
	{"archive.weld", "archive.old", "archive.new", false, Codec::kZstd, Format::kPe, Isa::kX64, false, true},
	{"recipes.weld", "recipes.old", "recipes.new", false, Codec::kZstd, Format::kNone, Isa::kNone, false, true},
};

// A tree patch, from tree/old to tree/new; it states the file attributes of the system it was made on, so it is not
// among the writer's checks.
inline constexpr std::string_view kTreeFixture = "tree.weld";

inline std::vector<std::byte> read_fixture(const std::filesystem::path &name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / name, std::ios::binary);
	file.exceptions(std::ios::badbit | std::ios::failbit);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	std::vector<std::byte> bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

} // namespace weld_test
