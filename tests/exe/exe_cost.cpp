// Times weld::apply_file of a pair's general patch and of its executable-aware patch in one process, in turn, and
// prints one JSON object of the median and best milliseconds of each and the median ratio.
// usage: weld_exe_cost [--runs N] <old> <new> <general patch> <executable-aware patch>

#include <weld/file.hpp>
#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <print>
#include <ratio>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

std::vector<std::byte> read_file(const std::filesystem::path &path)
{
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	const std::streamoff size = file.tellg();
	if (size < 0) {
		throw std::runtime_error("cannot read " + path.string());
	}
	std::vector<std::byte> bytes(static_cast<std::size_t>(size));
	if (!file.seekg(0) || !file.read(reinterpret_cast<char *>(bytes.data()), size)) {
		throw std::runtime_error("cannot read " + path.string());
	}
	return bytes;
}

double median(std::vector<double> values)
{
	std::ranges::sort(values);
	const std::size_t half = values.size() / 2;
	return values.size() % 2 != 0 ? values[half] : (values[half - 1] + values[half]) / 2;
}

int measure(int argc, char **argv)
{
	int runs = 11;
	std::vector<std::filesystem::path> paths;
	for (int i = 1; i < argc; ++i) {
		const std::string_view argument = argv[i];
		if (argument == "--runs" && i + 1 < argc) {
			const std::string_view text = argv[++i];
			const auto parsed = std::from_chars(text.data(), text.data() + text.size(), runs);
			if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
				runs = 0;
			}
		} else {
			paths.emplace_back(argument);
		}
	}
	if (paths.size() != 4 || runs < 1) {
		std::println(stderr,
			     "usage: weld_exe_cost [--runs N] <old> <new> <general patch> <executable-aware patch>");
		return 2;
	}
	const std::vector<std::byte> new_data = read_file(paths[1]);
	const std::filesystem::path out = paths[3].parent_path() / "weld_exe_cost.out";
	std::vector<double> general;
	std::vector<double> aware;
	std::vector<double> ratios;
	for (int run = 0; run < runs; ++run) {
		std::array<double, 2> ms{};
		for (std::size_t member = 0; member < 2; ++member) {
			const std::size_t which = run % 2 == 0 ? member : 1 - member;
			const std::filesystem::path &patch = paths[2 + which];
			const auto start = std::chrono::steady_clock::now();
			const std::expected<void, weld::Error> applied =
				weld::apply_file(paths[0], patch, out, {}, {.overwrite = true});
			ms.at(which) =
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
					.count();
			if (!applied || read_file(out) != new_data) {
				std::println(stderr, "{}: the apply failed or did not rebuild the new file",
					     patch.string());
				return 1;
			}
			std::filesystem::remove(out);
		}
		general.push_back(ms[0]);
		aware.push_back(ms[1]);
		ratios.push_back(ms[1] / ms[0]);
	}
	std::println(R"({{"runs": {}, "general_ms": [{:.3f}, {:.3f}], "aware_ms": [{:.3f}, {:.3f}], "ratio": {:.4f}}})",
		     runs, median(general), std::ranges::min(general), median(aware), std::ranges::min(aware),
		     median(ratios));
	return 0;
}

} // namespace

int main(int argc, char **argv)
{
	try {
		return measure(argc, argv);
	} catch (const std::exception &error) {
		std::fputs(error.what(), stderr);
		std::fputs("\n", stderr);
		return 1;
	}
}
