// Prints the reference fields weld finds in a PE or ELF file, per kind, and the time the parse and the search took.
// usage: weld_refs_count [--threads N] <file>...

#include "exe/exe_image.hpp"
#include "exe/exe_references.hpp"
#include "core/parallel.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <expected>
#include <fstream>
#include <ios>
#include <iterator>
#include <print>
#include <ratio>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

std::vector<std::byte> read_file(const char *path)
{
	std::ifstream in(path, std::ios::binary);
	const std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	std::vector<std::byte> out(bytes.size());
	for (std::size_t i = 0; i < bytes.size(); ++i) {
		out[i] = static_cast<std::byte>(bytes[i]);
	}
	return out;
}

int run(int argc, char **argv)
{
	int first = 1;
	unsigned threads = 1;
	if (argc > 2 && std::string_view(argv[1]) == "--threads") {
		const std::string_view text = argv[2];
		if (std::from_chars(text.data(), text.data() + text.size(), threads).ec != std::errc{}) {
			threads = 0;
		}
		first = 3;
	}
	if (argc <= first || threads == 0) {
		std::fputs("usage: weld_refs_count [--threads N] <file>...\n", stderr);
		return 2;
	}
	weld::detail::Workers workers(threads);
	int status = 0;
	for (int i = first; i < argc; ++i) {
		const std::vector<std::byte> file = read_file(argv[i]);
		const auto start = std::chrono::steady_clock::now();
		const std::expected<weld::detail::Image, weld::detail::ImageError> image =
			weld::detail::parse_image(file);
		if (!image) {
			std::println("{}: not a PE32+ x86-64 or ELF64 x86-64 file ({})", argv[i],
				     static_cast<int>(image.error()));
			status = 1;
			continue;
		}
		const std::vector<weld::detail::Reference> refs = weld::detail::find_references(*image, file, &workers);
		const auto ms =
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		std::array<std::size_t, weld::detail::kKindNames.size()> counts{};
		for (const weld::detail::Reference &r : refs) {
			++counts[static_cast<std::size_t>(r.kind)];
		}
		std::print("{}:", argv[i]);
		for (std::size_t k = 0; k < counts.size(); ++k) {
			if (counts[k] != 0) {
				std::print(" {} {}", weld::detail::kKindNames[k], counts[k]);
			}
		}
		std::println(" total {} in {:.1f} ms", refs.size(), ms);
	}
	return status;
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
