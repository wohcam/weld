#pragma once

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string_view>
#include <vector>

namespace weld_test {

struct Fixture {
	std::string_view patch;
	std::string_view old_file;
	std::string_view new_file;
	bool chunked = false;
};

inline constexpr Fixture kFixtures[] = {
	{"random.weld", "random.old", "random.new"},
	{"random.chunked.weld", "random.old", "random.new", true},
	{"sparse.weld", "sparse.old", "sparse.new"},
	{"sparse.chunked.weld", "sparse.old", "sparse.new", true},
	{"table.weld", "table.old", "table.new"},
	{"table.chunked.weld", "table.old", "table.new", true},
	{"text.weld", "text.old", "text.new"},
	{"text.chunked.weld", "text.old", "text.new", true},
	{"exe/pe-shifted.weld", "exe/pe-base.exe", "exe/pe-shifted.exe"},
	{"exe/elf-pie-shifted.weld", "exe/elf-pie-base.elf", "exe/elf-pie-shifted.elf"},
	{"exe/elf-exec-shifted.weld", "exe/elf-exec-base.elf", "exe/elf-exec-shifted.elf"},
};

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
