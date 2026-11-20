// Writes an executable-aware patch for a given address map, then applies it through a reader and with old in
// memory, checks the output and counts what each apply allocates against the patch's memory figure.
// usage: weld_exe_patch <old> <new> <map> <patch> [threads]
// The map is little-endian int64 triples (old address, new address, size).

#include "exe_image.hpp"
#include "exe_predict.hpp"
#include "format.hpp"
#include "memory_io.hpp"

#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <new>
#include <print>
#include <ratio>
#include <span>
#include <string>
#include <vector>

namespace {

std::atomic<bool> &counting() noexcept
{
	static std::atomic<bool> flag{false};
	return flag;
}

std::atomic<std::uint64_t> &allocated() noexcept
{
	static std::atomic<std::uint64_t> total{0};
	return total;
}

void *allocate(std::size_t size) noexcept
{
	if (counting()) {
		allocated() += size;
	}
	// NOLINTNEXTLINE(cppcoreguidelines-no-malloc): a replaced operator new cannot allocate with new.
	return std::malloc(size == 0 ? 1 : size);
}

} // namespace

void *operator new(std::size_t size)
{
	void *memory = allocate(size);
	if (memory == nullptr) {
		throw std::bad_alloc();
	}
	return memory;
}

void *operator new[](std::size_t size)
{
	return operator new(size);
}

void *operator new(std::size_t size, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	return allocate(size);
}

void *operator new[](std::size_t size, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	return allocate(size);
}

// NOLINTBEGIN(cppcoreguidelines-no-malloc): frees what allocate took from malloc.
void operator delete(void *block) noexcept
{
	std::free(block);
}

void operator delete[](void *block) noexcept
{
	std::free(block);
}

void operator delete(void *block, [[maybe_unused]] std::size_t size) noexcept
{
	std::free(block);
}

void operator delete[](void *block, [[maybe_unused]] std::size_t size) noexcept
{
	std::free(block);
}

void operator delete(void *block, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	std::free(block);
}

void operator delete[](void *block, [[maybe_unused]] const std::nothrow_t &tag) noexcept
{
	std::free(block);
}
// NOLINTEND(cppcoreguidelines-no-malloc)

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

int run(int argc, char **argv)
{
	if (argc != 5 && argc != 6) {
		std::fputs("usage: weld_exe_patch <old> <new> <map> <patch> [threads]\n", stderr);
		return 2;
	}
	const std::vector<std::byte> old_file = read_file(argv[1]);
	const std::vector<std::byte> new_file = read_file(argv[2]);
	const std::vector<std::byte> triples = read_file(argv[3]);
	std::vector<weld::detail::Block> map;
	for (std::size_t i = 0; i + 24 <= triples.size(); i += 24) {
		map.push_back({.old_address = weld::detail::load_le(triples, i, 8),
			       .new_address = weld::detail::load_le(triples, i + 8, 8),
			       .size = weld::detail::load_le(triples, i + 16, 8)});
	}
	const int threads = argc == 6 ? std::stoi(argv[5]) : 0;
	const auto patch = weld::detail::diff_executable(old_file, new_file, map, {.threads = threads});
	if (!patch) {
		std::println("diff failed: {}", patch.error().detail);
		return 1;
	}
	write_file(argv[4], *patch);
	const auto info = weld::inspect(*patch);
	std::array<std::byte, weld::detail::kHeaderBufferSize> buffer{};
	weld::detail::SpanSource header_source{*patch};
	weld::detail::PatchInput input(weld::detail::patch_reader(header_source), buffer);
	const weld::detail::Header header = *weld::detail::decode_header(input);
	std::print("patch {} map_size {} blocks {} fields {} table_entries {} memory {}", patch->size(),
		   header.exe.map_size, header.exe.map_blocks, header.exe.overlay_fields, header.exe.table_entries,
		   info->memory);
	int status = 0;
	for (const bool in_memory : {false, true}) {
		std::uint64_t written = 0;
		bool same = true;
		auto sink = [&](std::span<const std::byte> data) {
			same = same && written + data.size() <= new_file.size() &&
			       std::equal(data.begin(), data.end(),
					  new_file.begin() + static_cast<std::ptrdiff_t>(written));
			written += data.size();
			return true;
		};
		weld::detail::SpanOld old_reader{old_file};
		weld::detail::SpanSource source{*patch};
		const weld::detail::ApplyThreads apply_threads = weld::detail::apply_threads(patch->size());
		const weld::detail::BufferSizes sizes{.map_from = std::numeric_limits<std::size_t>::max()};
		const auto start = std::chrono::steady_clock::now();
		allocated() = 0;
		counting() = true;
		const auto result =
			in_memory ? weld::detail::apply_in_memory(old_file, weld::detail::patch_reader(source),
								  weld::detail::writer(sink), {}, apply_threads,
								  nullptr, sizes)
				  : weld::detail::apply_buffered(weld::detail::old_reader(old_reader),
								 weld::detail::patch_reader(source),
								 weld::detail::writer(sink), {}, apply_threads, sizes);
		counting() = false;
		const auto ms =
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		const bool ok = result && same && written == new_file.size();
		std::print(" | {} {} allocated {} {:.0f} ms", in_memory ? "memory" : "reader", ok ? "ok" : "FAILED",
			   allocated().load(), ms);
		if (!ok || allocated().load() > info->memory) {
			status = 1;
		}
	}
	std::println("");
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
