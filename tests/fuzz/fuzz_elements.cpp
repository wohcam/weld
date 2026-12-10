#include "engine/memory_io.hpp"
#include "exe/elements.hpp"

#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

// Input: the old file's size as two little-endian bytes, the old file, then the new file, each holding executables
// among other bytes. Every executable found lies inside its file, after the one before it, as long as its headers
// say; the patch, checked through small buffers, rebuilds new.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> input = std::as_bytes(std::span(data, size));
	if (input.size() < 2) {
		return 0;
	}
	const auto old_size = static_cast<std::size_t>(input[0]) | (static_cast<std::size_t>(input[1]) << 8);
	if (input.size() - 2 < old_size) {
		return 0;
	}
	const std::span<const std::byte> old_data = input.subspan(2, old_size);
	const std::span<const std::byte> new_data = input.subspan(2 + old_size);
	for (const std::span<const std::byte> file : std::array{old_data, new_data}) {
		std::uint64_t end = 0;
		for (const weld::detail::Element &element : weld::detail::find_elements(file)) {
			if (element.offset < end || element.length == 0 ||
			    element.length > file.size() - element.offset ||
			    weld::detail::executable_extent(file.subspan(static_cast<std::size_t>(element.offset))) !=
				    element.length) {
				__builtin_trap();
			}
			end = element.offset + element.length;
		}
	}
	const weld::DiffOptions options{.threads = 1};
	const std::expected<std::vector<std::byte>, weld::Error> patch =
		weld::detail::diff(old_data, new_data, options, {.check_buffers = weld::detail::kSmallBuffers});
	if (!patch) {
		__builtin_trap();
	}
	const std::expected<std::vector<std::byte>, weld::Error> rebuilt = weld::apply(old_data, *patch);
	if (!rebuilt || !std::ranges::equal(*rebuilt, new_data)) {
		__builtin_trap();
	}
	return 0;
}
