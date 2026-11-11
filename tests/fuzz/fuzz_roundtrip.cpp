#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

// Input: a level byte, the old file's size as two little-endian bytes, the old file, then the new file.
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
	constexpr std::array kLevels{1, 3, 9, 19};
	const int level = kLevels[static_cast<std::size_t>(input[0]) % kLevels.size()];
	const std::span<const std::byte> old_data = input.subspan(3, old_size);
	const std::span<const std::byte> new_data = input.subspan(3 + old_size);
	const auto patch = weld::diff(old_data, new_data, {.level = level});
	if (!patch) {
		__builtin_trap();
	}
	const auto rebuilt = weld::apply(old_data, *patch);
	if (!rebuilt || !std::ranges::equal(*rebuilt, new_data)) {
		__builtin_trap();
	}
	return 0;
}
