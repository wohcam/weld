#include "engine/memory_io.hpp"
#include "format/zstd_decoder.hpp"

#ifdef __linux__
#include "core/file_system.hpp"

#include <sys/mman.h>
#include <unistd.h>
#endif

#include <weld/weld.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

// Input: a flags byte, the old file's size as two little-endian bytes, the old file, then the patch.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> input = std::as_bytes(std::span(data, size));
	if (input.size() < 3) {
		return 0;
	}
	const auto old_size = static_cast<std::size_t>(input[1]) | (static_cast<std::size_t>(input[2]) << 8);
	if (input.size() - 3 < old_size) {
		return 0;
	}
	const std::span<const std::byte> old_data = input.subspan(3, old_size);
	const std::span<const std::byte> patch = input.subspan(3 + old_size);

	struct Old {
		std::span<const std::byte> data;
		std::uint64_t size() const { return data.size(); }
		bool read(std::uint64_t offset, std::span<std::byte> buffer) const
		{
			if (offset > data.size() || buffer.size() > data.size() - offset) {
				__builtin_trap();
			}
			std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(offset), buffer.size(), buffer.begin());
			return true;
		}
	};
	const auto reader = [](std::span<const std::byte> &unread) {
		return [&unread](std::span<std::byte> buffer) -> std::optional<std::size_t> {
			const std::size_t count = std::min(buffer.size(), unread.size());
			std::copy_n(unread.begin(), count, buffer.begin());
			unread = unread.subspan(count);
			return count;
		};
	};
	constexpr std::uint64_t kFuzzMemoryCap = std::uint64_t{64} << 20;
	std::span<const std::byte> unread = patch;
	const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(patch);
	const std::uint64_t new_size = info ? info->new_size : 0;
	const bool compare = new_size <= (std::uint64_t{1} << 20);
	std::vector<std::byte> streamed;
	std::uint64_t written = 0;
	const bool default_limit = (static_cast<unsigned>(input[0]) & 2U) != 0 && info &&
				   info->memory <= kFuzzMemoryCap;
	const weld::ApplyOptions options{
		.memory_limit = default_limit ? 0 : kFuzzMemoryCap,
		.verify_old = (static_cast<unsigned>(input[0]) & 1U) != 0,
	};
	const auto result = weld::apply(
		Old{old_data}, reader(unread),
		[&](std::span<const std::byte> out) {
			written += out.size();
			if (written > new_size) {
				__builtin_trap();
			}
			if (compare) {
				streamed.insert(streamed.end(), out.begin(), out.end());
			}
			return true;
		},
		options);
	if (result && written != new_size) {
		__builtin_trap();
	}
	// The in-memory apply reads old in place instead of through buffers, it and the pipelined apply decompress on a
	// second thread, small buffers make small inputs cross the boundaries of the windows and slices, a chunk's copies
	// are gathered or streamed, and zstd's decoder has a portable build and a BMI2 one; all must come to the same
	// result.
	if (compare) {
		const auto in_memory = weld::apply(old_data, patch, options);
		if (in_memory.has_value() != result.has_value() || (in_memory && *in_memory != streamed) ||
		    (!in_memory && in_memory.error().code != result.error().code)) {
			__builtin_trap();
		}
		const auto buffered = [&](const weld::detail::ApplyThreads &threads,
					  const weld::detail::BufferSizes &sizes) {
			Old old_file{old_data};
			std::span<const std::byte> again = patch;
			auto read = reader(again);
			std::vector<std::byte> output;
			auto sink = [&](std::span<const std::byte> out) {
				output.insert(output.end(), out.begin(), out.end());
				return output.size() <= new_size;
			};
			const auto applied = weld::detail::apply_buffered(weld::detail::old_reader(old_file),
									  weld::detail::patch_reader(read),
									  weld::detail::writer(sink), options, threads,
									  sizes);
			if (applied.has_value() != result.has_value() || (applied && output != streamed) ||
			    (!applied && applied.error().code != result.error().code)) {
				__builtin_trap();
			}
		};
		buffered({.decompress = true, .write_from = std::nullopt}, {});
		buffered({.decompress = false, .write_from = std::nullopt}, weld::detail::kSmallBuffers);
		buffered({.decompress = true, .write_from = std::nullopt}, weld::detail::kSmallBuffers);
		buffered({.decompress = true, .write_from = 0}, weld::detail::kSmallBuffers);
		buffered({.decompress = false, .write_from = 0}, {});
		buffered({.decompress = false, .write_from = std::nullopt}, weld::detail::kSmallGathered);
		buffered({.decompress = true, .write_from = 0}, weld::detail::kSmallStreamed);
		buffered({.decompress = false, .write_from = std::nullopt},
			 {.stream_percent = weld::detail::kSmallStreamed.stream_percent});
		for (const auto build : {weld::detail::ZstdBuild::kPortable, weld::detail::ZstdBuild::kBmi2}) {
			if (weld::detail::use_zstd_build(build)) {
				buffered({.decompress = true, .write_from = std::nullopt}, {});
				buffered({.decompress = false, .write_from = std::nullopt},
					 weld::detail::kSmallBuffers);
			}
		}
		weld::detail::use_zstd_build(std::nullopt);
#ifdef __linux__
		// apply_file's mapped old file: old in a mapping of a memory file, every read of it under the guard.
		static const int kOldFile = memfd_create("fuzz_apply_old", 0);
		if (!old_data.empty() && kOldFile >= 0 && weld::detail::install_read_guard() &&
		    ftruncate(kOldFile, static_cast<off_t>(old_data.size())) == 0 &&
		    pwrite(kOldFile, old_data.data(), old_data.size(), 0) == static_cast<ssize_t>(old_data.size())) {
			void *view = mmap(nullptr, old_data.size(), PROT_READ, MAP_PRIVATE, kOldFile, 0);
			if (view == MAP_FAILED) {
				__builtin_trap();
			}
			std::span<const std::byte> mapped_patch = patch;
			auto mapped_read = reader(mapped_patch);
			std::vector<std::byte> mapped_out;
			auto mapped_sink = [&](std::span<const std::byte> out) {
				mapped_out.insert(mapped_out.end(), out.begin(), out.end());
				return mapped_out.size() <= new_size;
			};
			const auto mapped = weld::detail::apply_in_memory(
				{static_cast<const std::byte *>(view), old_data.size()},
				weld::detail::patch_reader(mapped_read), weld::detail::writer(mapped_sink), options,
				{.decompress = patch.size() >= weld::detail::kPipelinedPatch, .write_from = 0},
				weld::detail::guard_mapped_read);
			munmap(view, old_data.size());
			if (mapped.has_value() != result.has_value() || (mapped && mapped_out != streamed) ||
			    (!mapped && mapped.error().code != result.error().code)) {
				__builtin_trap();
			}
		}
#endif
	}
	return 0;
}
