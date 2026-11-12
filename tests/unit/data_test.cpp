#include "memory_io.hpp"
#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace {

using weld_test::Bytes;

Bytes read_file(const std::filesystem::path &path)
{
	std::ifstream file(path, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

void write_file(const std::filesystem::path &path, const Bytes &bytes)
{
	std::ofstream file(path, std::ios::binary);
	for (const std::byte b : bytes) {
		file.put(static_cast<char>(b));
	}
}

class DataPairs : public testing::TestWithParam<const char *> {};

// The committed patches pin the exact bytes weld writes, so every compiler and system must agree. Delete a .weld file
// and run the test to write it again after a deliberate format change. The .chunked.weld patches have chunks of 1 KB,
// so that the fuzz corpus made from them crosses chunk boundaries.
TEST_P(DataPairs, PatchIsStableAndApplies)
{
	const std::filesystem::path folder = WELD_TEST_DATA_DIR;
	const std::string name = GetParam();
	const Bytes old_data = read_file(folder / (name + ".old"));
	const Bytes new_data = read_file(folder / (name + ".new"));
	ASSERT_FALSE(new_data.empty());

	for (const bool chunked : {false, true}) {
		const auto patch = chunked ? weld::detail::diff(old_data, new_data, {},
									 {.chunk_size = 1024, .check_buffers = std::nullopt})
					   : weld::diff(old_data, new_data);
		ASSERT_TRUE(patch.has_value()) << patch.error().detail;
		const std::filesystem::path committed = folder / (name + (chunked ? ".chunked.weld" : ".weld"));
		if (!std::filesystem::exists(committed)) {
			write_file(committed, *patch);
			ADD_FAILURE() << "wrote " << committed.string();
			continue;
		}
		EXPECT_EQ(*patch, read_file(committed));
		const auto rebuilt = weld::apply(old_data, read_file(committed));
		ASSERT_TRUE(rebuilt.has_value()) << rebuilt.error().detail;
		EXPECT_EQ(*rebuilt, new_data);
	}
}

INSTANTIATE_TEST_SUITE_P(Committed, DataPairs, testing::Values("random", "sparse", "table", "text"));

} // namespace
