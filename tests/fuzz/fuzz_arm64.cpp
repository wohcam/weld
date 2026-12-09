#include "core/types.hpp"
#include "exe/arm64.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

namespace {

using weld::detail::Block;
using weld::detail::ExeFormat;
using weld::detail::Image;
using weld::detail::OverlayField;
using weld::detail::Reference;

constexpr std::uint64_t kAddress = 0x40000000;
constexpr std::uint64_t kReach = std::uint64_t{1} << 28;

} // namespace

// Reads the input as the ARM64 code of an ELF file whose targets lie within 256 MiB of it. Each field must lie inside
// the input, in order, and code its target so that recoding the same target gives its own bytes back; then old' is
// predicted with a map taken from the input's first bytes.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> file = std::as_bytes(std::span(data, size));
	Image image;
	image.format = ExeFormat::kElfArm64;
	image.address_ranges.push_back({kAddress - kReach, (2 * kReach) + size});
	image.target_lo = kAddress - kReach;
	image.target_span = (2 * kReach) + size;
	image.sections.push_back(
		{.offset = 0, .size = size, .address = kAddress, .memory_size = size, .code = true, .allocated = true});
	const std::vector<Reference> refs = weld::detail::find_references(image, file);
	std::uint64_t end = 0;
	for (const Reference &r : refs) {
		if (r.width != 4 || r.location < end || r.location + 4 > size ||
		    !weld::detail::is_instruction(r.kind)) {
			std::abort();
		}
		end = r.location + 4;
		const auto word = static_cast<std::uint32_t>(r.value);
		const std::uint64_t address = kAddress + r.location;
		if (weld::detail::arm64::recode(r.kind, word, address, r.target) != word) {
			std::abort();
		}
	}
	std::vector<Block> map;
	for (std::size_t i = 0; i + 8 <= std::min<std::size_t>(size, 64); i += 8) {
		std::uint32_t at = 0;
		std::int32_t move = 0;
		std::memcpy(&at, data + i, sizeof at);
		std::memcpy(&move, data + i + 4, sizeof move);
		const std::uint64_t old_address = kAddress - kReach + (at % (2 * kReach));
		if (map.empty() || old_address > map.back().old_address) {
			map.push_back({.old_address = old_address,
				       .new_address = old_address + static_cast<std::uint64_t>(std::int64_t{move})});
		}
	}
	for (const OverlayField &field : weld::detail::predict(image, file, map)) {
		if (field.width() != 4 || field.location() + 4 > size) {
			std::abort();
		}
	}
	return 0;
}
