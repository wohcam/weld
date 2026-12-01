// Builds weld's vote map from a differ's copies, and writes old' as the overlay predicts it.
// usage: weld_exe_predict [--threads N] map <old> <new> <copies> <map>
//        weld_exe_predict [--threads N] apply <old> <map> <old'>
// Copies are little-endian int64 triples (new offset, old offset, size), already cut at chunk boundaries; maps are
// pairs (old address, new address).

#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "match/matcher.hpp"
#include "core/parallel.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <expected>
#include <fstream>
#include <ios>
#include <iterator>
#include <print>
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

void write_file(const char *path, const std::vector<std::byte> &bytes)
{
	std::ofstream out(path, std::ios::binary);
	for (const std::byte b : bytes) {
		out.put(static_cast<char>(b));
	}
}

template<std::size_t N> std::vector<std::array<std::uint64_t, N>> read_records(const char *path)
{
	const std::vector<std::byte> bytes = read_file(path);
	std::vector<std::array<std::uint64_t, N>> out(bytes.size() / (8 * N));
	for (std::size_t i = 0; i < out.size(); ++i) {
		for (std::size_t k = 0; k < N; ++k) {
			out[i][k] = weld::detail::load_le(bytes, (8 * N * i) + (8 * k), 8);
		}
	}
	return out;
}

int make_map(char **argv, weld::detail::Workers &workers)
{
	const std::vector<std::byte> old_file = read_file(argv[2]);
	const std::vector<std::byte> new_file = read_file(argv[3]);
	const auto old_image = weld::detail::parse_image(old_file);
	const auto new_image = weld::detail::parse_image(new_file);
	if (!old_image || !new_image || old_image->format != new_image->format) {
		std::println("old and new are not executables of one format");
		return 1;
	}
	std::vector<weld::detail::Copy> copies;
	for (const auto &t : read_records<3>(argv[4])) {
		copies.push_back({.new_pos = t[0], .old_pos = t[1], .length = t[2]});
	}
	const std::vector<weld::detail::Block> map = weld::detail::vote_map(
		*new_image, new_file, weld::detail::find_references(*old_image, old_file, &workers), copies);
	std::vector<std::byte> bytes;
	for (const weld::detail::Block &b : map) {
		for (const std::uint64_t v : {b.old_address, b.new_address}) {
			for (unsigned i = 0; i < 8; ++i) {
				bytes.push_back(static_cast<std::byte>((v >> (8U * i)) & 0xFFU));
			}
		}
	}
	write_file(argv[5], bytes);
	std::println("copies {} blocks {}", copies.size(), map.size());
	return 0;
}

int apply(char **argv, weld::detail::Workers &workers)
{
	std::vector<std::byte> old_file = read_file(argv[2]);
	const auto image = weld::detail::parse_image(old_file);
	if (!image) {
		std::println("old is not an executable");
		return 1;
	}
	std::vector<weld::detail::Block> map;
	for (const auto &t : read_records<2>(argv[3])) {
		map.push_back({.old_address = t[0], .new_address = t[1]});
	}
	const std::vector<weld::detail::OverlayField> overlay = weld::detail::predict(*image, old_file, map, &workers);
	weld::detail::apply_overlay(overlay, 0, old_file);
	write_file(argv[4], old_file);
	std::println("fields {}", overlay.size());
	return 0;
}

int run(int argc, char **argv)
{
	unsigned threads = 1;
	if (argc > 2 && std::string_view(argv[1]) == "--threads") {
		const std::string_view text = argv[2];
		if (std::from_chars(text.data(), text.data() + text.size(), threads).ec != std::errc{}) {
			threads = 0;
		}
		argc -= 2;
		argv += 2;
	}
	const std::string_view command = argc > 1 ? argv[1] : "";
	if (threads != 0 && command == "map" && argc == 6) {
		weld::detail::Workers workers(threads);
		return make_map(argv, workers);
	}
	if (threads != 0 && command == "apply" && argc == 5) {
		weld::detail::Workers workers(threads);
		return apply(argv, workers);
	}
	std::fputs("usage: weld_exe_predict [--threads N] map <old> <new> <copies> <map>\n"
		   "       weld_exe_predict [--threads N] apply <old> <map> <old'>\n",
		   stderr);
	return 2;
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
