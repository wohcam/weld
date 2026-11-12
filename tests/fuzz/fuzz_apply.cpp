#include "memory_io.hpp"

#include <weld/weld.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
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
	std::span<const std::byte> unread = patch;
	const std::uint64_t new_size = weld::inspect(patch) ? weld::inspect(patch)->new_size : 0;
	const bool compare = new_size <= (std::uint64_t{1} << 20);
	std::vector<std::byte> streamed;
	std::uint64_t written = 0;
	const weld::ApplyOptions options{.verify_old = (static_cast<unsigned>(input[0]) & 1U) != 0};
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
	// The in-memory apply reads old in place instead of through buffers, and it and the pipelined apply decompress on a
	// second thread; both must come to the same result.
	if (compare) {
		const auto in_memory = weld::apply(old_data, patch, options);
		if (in_memory.has_value() != result.has_value() || (in_memory && *in_memory != streamed) ||
		    (!in_memory && in_memory.error().code != result.error().code)) {
			__builtin_trap();
		}
		Old old_file{old_data};
		std::span<const std::byte> again = patch;
		auto read = reader(again);
		std::vector<std::byte> piped;
		auto sink = [&](std::span<const std::byte> out) {
			piped.insert(piped.end(), out.begin(), out.end());
			return piped.size() <= new_size;
		};
		const auto pipelined = weld::detail::apply_pipelined(weld::detail::old_reader(old_file),
								     weld::detail::patch_reader(read),
								     weld::detail::writer(sink), options);
		if (pipelined.has_value() != result.has_value() || (pipelined && piped != streamed) ||
		    (!pipelined && pipelined.error().code != result.error().code)) {
			__builtin_trap();
		}
	}
	return 0;
}
