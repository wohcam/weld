// Writes the deterministic writer samples to a caller-selected directory.
#include "fixture_data.hpp"
#include "engine/memory_io.hpp"

#include <weld/weld.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <print>
#include <string>

int main(int argc, char **argv)
{
	if (argc != 3) {
		std::fputs("usage: weld_fixture_writer OUTPUT_DIRECTORY THREADS\n", stderr);
		return 2;
	}
	try {
		const int threads = std::stoi(argv[2]);
		for (const auto &fixture : weld_test::kFixtures) {
			const auto old_data = weld_test::read_fixture(fixture.old_file);
			const auto new_data = weld_test::read_fixture(fixture.new_file);
			const weld::DiffOptions options{.codec = fixture.codec, .threads = threads};
			const auto patch =
				fixture.chunked
					? weld::detail::diff(old_data, new_data, options,
							     {.chunk_size = 1024, .check_buffers = std::nullopt})
					: weld::diff(old_data, new_data, options);
			if (!patch) {
				std::println(stderr, "{}: {}", fixture.patch, patch.error().detail);
				return 1;
			}
			const auto path = std::filesystem::path(argv[1]) / fixture.patch;
			std::filesystem::create_directories(path.parent_path());
			std::ofstream output(path, std::ios::binary);
			output.exceptions(std::ios::badbit | std::ios::failbit);
			output.write(reinterpret_cast<const char *>(patch->data()),
				     static_cast<std::streamsize>(patch->size()));
			output.close();
		}
	} catch (const std::exception &error) {
		std::fputs(error.what(), stderr);
		std::fputc('\n', stderr);
		return 1;
	}
	return 0;
}
