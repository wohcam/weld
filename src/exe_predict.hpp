#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "exe_image.hpp"
#include "exe_references.hpp"
#include "format.hpp"
#include "matcher.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {

// Old addresses [old_address, old_address + size) move to [new_address, new_address + size).
struct Block {
	std::uint64_t old_address = 0;
	std::uint64_t new_address = 0;
	std::uint64_t size = 0;

	friend bool operator==(const Block &, const Block &) = default;
};

// Appends the map as a patch holds it: per block, the gap from the previous block's end (from 0 before the first),
// the size, and the change of new - old from the previous block's (from 0), as uleb, uleb and sleb.
void encode_map(std::span<const Block> map, std::vector<std::byte> &out);

// Reads a patch's map one block at a time.
class MapDecoder {
public:
	// The next block, its bytes taken from next, a callable returning std::optional<std::byte>. No value when a
	// value is malformed or missing, the size is 0, or the block would end past 2^64.
	template<class Next> std::optional<Block> next(const Next &next) noexcept
	{
		constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
		const std::optional<std::uint64_t> gap = get_uleb(next);
		const std::optional<std::uint64_t> size = gap ? get_uleb(next) : std::nullopt;
		const std::optional<std::uint64_t> change = size ? get_uleb(next) : std::nullopt;
		if (!change || *size == 0) {
			return std::nullopt;
		}
		std::uint64_t start = *gap;
		if (started_) {
			if (last_ == kMax || *gap > kMax - (last_ + 1)) {
				return std::nullopt;
			}
			start = last_ + 1 + *gap;
		}
		if (*size - 1 > kMax - start) {
			return std::nullopt;
		}
		started_ = true;
		last_ = start + (*size - 1);
		shift_ += static_cast<std::uint64_t>(unzigzag(*change));
		return Block{.old_address = start, .new_address = start + shift_, .size = *size};
	}

private:
	std::uint64_t last_ = 0;
	std::uint64_t shift_ = 0;
	bool started_ = false;
};

// The copies as a patch's control entries hold them: cut where new crosses a multiple of chunk_size.
std::vector<Copy> entry_copies(std::span<const Copy> copies, std::uint64_t chunk_size);

// The differ's address map. Inside each copy, a reference field of old and the bytes at the same place in new, read
// as the same kind of field, name an old and a new target. Each old target moves to the new target named most often
// (the lower on a tie), and old targets in a row that move by the same amount form one block; a block whose targets
// are named fewer than twice in all is left out. old_refs is in location order. The blocks are sorted and do not
// overlap.
std::vector<Block> vote_map(const Image &new_image, std::span<const std::byte> new_file,
			    std::span<const Reference> old_refs, std::span<const Copy> copies);

// The new address of an old one: moved as the block that holds it, else as the block before it, else as the first.
std::uint64_t project(std::span<const Block> map, std::uint64_t address) noexcept;

// A reference field of old whose predicted bytes differ from old's.
struct OverlayField {
	// The field's file offset times 2, plus 1 for an 8-byte field.
	std::uint64_t place = 0;
	std::uint64_t value = 0;

	std::uint64_t location() const noexcept { return place >> 1U; }
	unsigned width() const noexcept { return (place & 1U) != 0 ? 8 : 4; }
};

// Rewrites each reference field of old to the value it takes when its target and its own address move as the map
// says, and puts the fields whose bytes change in overlay, which starts empty, in location order. A field whose new
// value does not fit its width keeps its bytes. The differ and the applier compute old' with this one function.
// taken holds taken_bytes(old.size()) bytes. Returns false when the finder's tables need more than the budget or the
// overlay would hold more than max_fields fields.
bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::uint64_t max_fields, std::vector<OverlayField> &overlay);
std::vector<OverlayField> predict(const Image &old_image, std::span<const std::byte> old, std::span<const Block> map);

// Writes the overlay's fields over bytes, which hold old from offset at.
void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes) noexcept;

} // namespace weld::detail
