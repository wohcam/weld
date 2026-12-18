#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/types.hpp"
#include "core/varint.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_references.hpp"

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

// Old addresses from old_address up to the next block's start move by new_address - old_address.
struct Block {
	std::uint64_t old_address = 0;
	std::uint64_t new_address = 0;

	friend bool operator==(const Block &, const Block &) = default;
};

// Appends the map as a patch holds it: per block, the gap from the previous block's start (from 0 before the
// first) and the change of new - old from the previous block's (from 0), as uleb and sleb.
void encode_map(std::span<const Block> map, std::vector<std::byte> &out);

// Reads a patch's map one block at a time.
class MapDecoder {
public:
	// The next block, its bytes taken from next, a callable returning std::optional<std::byte>. No value when a
	// value is malformed or missing, or the block would start at or before the block before it, or at 2^64.
	template<class Next> std::optional<Block> next(const Next &next) noexcept
	{
		const std::optional<std::uint64_t> gap = get_uleb(next);
		const std::optional<std::uint64_t> change = gap ? get_uleb(next) : std::nullopt;
		if (!change || (started_ && (*gap == 0 || *gap > std::numeric_limits<std::uint64_t>::max() - start_))) {
			return std::nullopt;
		}
		start_ = started_ ? start_ + *gap : *gap;
		started_ = true;
		shift_ += static_cast<std::uint64_t>(unzigzag(*change));
		return Block{.old_address = start_, .new_address = start_ + shift_};
	}

private:
	std::uint64_t start_ = 0;
	std::uint64_t shift_ = 0;
	bool started_ = false;
};

// The copies as a patch's control entries hold them: cut where new crosses a multiple of chunk_size.
std::vector<Copy> entry_copies(std::span<const Copy> copies, std::uint64_t chunk_size);

// The differ's address map. Inside each copy, a reference field of old and the bytes at the same place in new, read
// as the same kind of field, name an old and a new target. Each old target moves to the new target named most often
// (the lower on a tie), and old targets in a row that move by the same amount form one block; a block whose targets
// are named fewer than twice in all is left out, and so is one that moves as the block before it. old_refs is in
// location order. The blocks are sorted by their starts.
std::vector<Block> vote_map(const Image &new_image, std::span<const std::byte> new_file,
			    std::span<const Reference> old_refs, std::span<const Copy> copies,
			    Workers *workers = nullptr);

// The new address of an old one: moved as the block that holds it, else as the block before it, else as the first.
std::uint64_t project(std::span<const Block> map, std::uint64_t address) noexcept;

// A reference field of old whose predicted bytes differ from old's.
struct OverlayField {
	// The field's file offset times 2, plus 1 for an 8-byte field.
	std::uint64_t place = 0;
	std::uint64_t value = 0;

	std::uint64_t location() const noexcept { return place >> 1U; }
	unsigned width() const noexcept { return (place & 1U) != 0 ? 8 : 4; }

	friend bool operator==(const OverlayField &, const OverlayField &) = default;
};

// Predict from the ordered references and finder state already used to vote on the map.
bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<const Reference> refs,
	     const ReferenceState &state, TableBudget &budget, std::vector<OverlayField> &overlay, Workers &workers);

// Rewrites each reference field of old to the value it takes when its target and its own address move as the map
// says, and puts the fields whose bytes change in overlay, which starts empty, in location order. A field whose new
// value does not fit its width keeps its bytes. The differ and the applier compute old' with this one function.
// taken holds taken_bytes(old.size()) zero bytes. Returns false when the finder's tables need more than the budget or
// the overlay would hold more than max_fields fields. The overlay does not depend on the workers. spare, which may
// hold taken and old's window, is free once the fields are found, and a large one sorts the overlay faster.
bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::uint64_t max_fields, std::vector<OverlayField> &overlay,
	     Workers *workers = nullptr, std::span<std::byte> spare = {});
// Writes directly into a caller-allocated buffer without a mutex across finder threads, returning the number of
// changed fields in out_count. Returns false when the budget or out.size() would be exceeded.
bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::span<OverlayField> out, std::size_t &out_count, Workers *workers = nullptr,
	     std::span<std::byte> spare = {});
std::vector<OverlayField> predict(const Image &old_image, std::span<const std::byte> old, std::span<const Block> map,
				  Workers *workers = nullptr);

// Writes the overlay's fields over bytes, which hold old from offset at.
void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes) noexcept;
// Same as apply_overlay, reusing and updating hint across nearby or sequential offsets.
void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes,
		   std::size_t &hint) noexcept;

} // namespace weld::detail
