#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "exe_fuzz.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <span>
#include <vector>

// Parses and searches the input as a .NET PE image; predicting old' with an empty map must change no field, so
// that each field codes its own target to its own bytes (the base relocation table, which is rebuilt in the form weld
// writes it, is left out of that check). Then old' is predicted with a map taken from the input's first bytes, whose
// blocks start among the addresses, the tables of tokens and the heaps.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	if (fuzz_executable(data, size, "MZ") != 0) {
		return 0;
	}
	const std::span<const std::byte> file = std::as_bytes(std::span(data, size));
	const std::expected<weld::detail::Image, weld::detail::ImageError> image = weld::detail::parse_image(file);
	if (!image || !image->cli.present) {
		return 0;
	}
	weld::detail::Image fields = *image;
	fields.base_relocations = {};
	if (!weld::detail::predict(fields, file, {}).empty()) {
		std::abort();
	}
	std::vector<weld::detail::Block> map;
	for (std::size_t i = 8; i + 8 <= std::min<std::size_t>(size, 72); i += 8) {
		std::uint32_t at = 0;
		std::int32_t move = 0;
		std::memcpy(&at, data + i, sizeof at);
		std::memcpy(&move, data + i + 4, sizeof move);
		const std::uint64_t old_address = (std::uint64_t{at & 3U} << weld::detail::kSpaceShift) + (at >> 2U);
		if (map.empty() || old_address > map.back().old_address) {
			map.push_back({.old_address = old_address,
				       .new_address = old_address + static_cast<std::uint64_t>(std::int64_t{move})});
		}
	}
	for (const weld::detail::OverlayField &field : weld::detail::predict(*image, file, map)) {
		if (field.location() + field.width() > size) {
			std::abort();
		}
	}
	return 0;
}
