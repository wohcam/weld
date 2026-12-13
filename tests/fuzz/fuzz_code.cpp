#include "core/types.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"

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
using weld::detail::Kind;
using weld::detail::OverlayField;
using weld::detail::Reference;

constexpr std::uint64_t kAddress = 0x40000000;
constexpr std::uint64_t kReach = std::uint64_t{1} << 28;

} // namespace

// Reads the input after its first byte as the code of an ELF file whose targets lie within 256 MiB of it: Thumb-2
// code when that byte is even, RISC-V 64 code when it is odd. Each instruction field must lie inside the code, in
// order, and code its target so that recoding the same target gives its own bytes back, and each literal must hold
// its target's distance from its anchor; then old' is predicted with a map taken from the input's first bytes.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	if (size == 0) {
		return -1;
	}
	const bool riscv = (data[0] & 1U) != 0;
	const std::span<const std::byte> file = std::as_bytes(std::span(data, size));
	Image image;
	image.format = riscv ? ExeFormat::kElfRiscV64 : ExeFormat::kElfArm;
	image.address_ranges.push_back({kAddress - kReach, (2 * kReach) + size});
	image.target_lo = kAddress - kReach;
	image.target_span = (2 * kReach) + size;
	image.sections.push_back({.offset = 1,
				  .size = size - 1,
				  .address = kAddress,
				  .memory_size = size - 1,
				  .code = true,
				  .allocated = true});
	const std::vector<Reference> refs = weld::detail::find_references(image, file);
	std::uint64_t end = 0;
	for (const Reference &r : refs) {
		if (r.width != 4 || r.location < std::max<std::uint64_t>(end, 1) || r.location + 4 > size) {
			std::abort();
		}
		end = r.location + weld::detail::field_bytes(r.kind, r.width, r.bits);
		const auto word = static_cast<std::uint32_t>(r.value);
		const std::uint64_t address = kAddress + (r.location - 1);
		if (r.kind == Kind::kArmLiteral) {
			if (r.target - r.bias !=
			    static_cast<std::uint64_t>(std::int64_t{static_cast<std::int32_t>(word)})) {
				std::abort();
			}
			continue;
		}
		if (!weld::detail::is_instruction(r.kind) || weld::detail::is_riscv(r.kind) != riscv) {
			std::abort();
		}
		if (riscv) {
			const bool low = r.kind == Kind::kRvLowI || r.kind == Kind::kRvLowS;
			const std::uint64_t from =
				address -
				(low ? std::uint64_t{2} * static_cast<std::uint64_t>(-std::int64_t{r.pair}) : 0);
			if (weld::detail::riscv::recode(r.kind, word, from, r.target) != word) {
				std::abort();
			}
		} else if (weld::detail::thumb::recode(r.kind, word, address, r.target) != word) {
			std::abort();
		}
	}
	std::vector<Block> map;
	for (std::size_t i = 1; i + 8 <= std::min<std::size_t>(size, 65); i += 8) {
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
		if (field.width() != 4 || field.location() < 1 || field.location() + 4 > size) {
			std::abort();
		}
	}
	return 0;
}
