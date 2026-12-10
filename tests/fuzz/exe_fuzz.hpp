#pragma once

#include "exe/exe_image.hpp"
#include "exe/exe_references.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

// Parses and searches any bytes that start with the format's magic; the fields must lie inside the input, in
// order, their own bytes without overlapping.
inline int fuzz_executable(const std::uint8_t *data, std::size_t size, std::string_view magic)
{
	const std::span<const std::byte> file = std::as_bytes(std::span(data, size));
	if (size < magic.size() || std::string_view(reinterpret_cast<const char *>(data), magic.size()) != magic) {
		return -1;
	}
	const std::expected<weld::detail::Image, weld::detail::ImageError> image = weld::detail::parse_image(file);
	if (!image) {
		return 0;
	}
	const std::vector<weld::detail::Reference> refs = weld::detail::find_references(*image, file);
	std::uint64_t end = 0;
	for (const weld::detail::Reference &r : refs) {
		if ((r.width != 4 && r.width != 8) || r.location < end || r.location + r.width > size) {
			std::abort();
		}
		end = r.location + weld::detail::field_bytes(r.kind, r.width, r.bits);
	}
	return 0;
}
