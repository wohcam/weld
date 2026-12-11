// Applies a patch as it arrives, read front to back from a file or from standard input (a pipe, a download), to an
// old file, writing the new file in order and reporting how far it has come.
// Usage: weld_example_stream_apply OLD PATCH|- NEW
#include <weld/weld.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <ios>
#include <iostream>
#include <istream>
#include <optional>
#include <print>
#include <span>
#include <string_view>

namespace {

class OldFile {
public:
	explicit OldFile(const char *path) : file_(path, std::ios::binary | std::ios::ate)
	{
		size_ = file_ ? static_cast<std::uint64_t>(file_.tellg()) : 0;
	}

	std::uint64_t size() const { return size_; }

	bool read(std::uint64_t offset, std::span<std::byte> buffer)
	{
		file_.seekg(static_cast<std::streamoff>(offset));
		file_.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
		return file_.good();
	}

private:
	std::ifstream file_;
	std::uint64_t size_ = 0;
};

int run(int argc, char **argv)
{
	if (argc != 4) {
		std::println(stderr, "usage: weld_example_stream_apply OLD PATCH|- NEW");
		return 2;
	}
	OldFile old_file(argv[1]);
	std::ifstream patch_file;
	std::istream *patch = &std::cin;
	if (std::string_view(argv[2]) != "-") {
		patch_file.open(argv[2], std::ios::binary);
		patch = &patch_file;
	}
	std::ofstream new_file(argv[3], std::ios::binary);

	auto read_patch = [&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
		patch->read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
		if (patch->bad()) {
			return std::nullopt;
		}
		return static_cast<std::size_t>(patch->gcount());
	};
	auto write_new = [&](std::span<const std::byte> data) {
		new_file.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
		return new_file.good();
	};
	const weld::ApplyOptions options{.progress = [](const weld::Progress &progress) {
		std::println(stderr, "{} of {} bytes", progress.done, progress.total);
	}};

	// The new file's hash is checked as it is written; on an error, what was written is to be discarded.
	const auto applied = weld::apply(old_file, read_patch, write_new, options);
	if (!applied) {
		std::println(stderr, "apply failed at patch byte {}: {}", applied.error().offset,
			     applied.error().detail);
		return 1;
	}
	new_file.close();
	return new_file.good() ? 0 : 1;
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
