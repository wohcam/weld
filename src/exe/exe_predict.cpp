#include "exe/exe_predict.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "exe/arm64.hpp"
#include "exe/cil.hpp"
#include "exe/dex.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_references.hpp"
#include "exe/leb.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"
#include "exe/wasm.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::size_t kMinBlockVotes = 2;

std::uint64_t shift(const Block &b) noexcept
{
	return b.new_address - b.old_address;
}

std::uint64_t sign_extend32(std::uint64_t v) noexcept
{
	return static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(v)));
}

std::uint64_t sign_extend31(std::uint64_t v) noexcept
{
	return (v & 0x3FFFFFFFU) - (v & 0x40000000U);
}

// An instruction field's word with its immediate coding target, for an instruction at address, or for a RISC-V
// AUIPC and its low instructions at the AUIPC's address.
std::optional<std::uint32_t> recode(Kind kind, std::uint32_t w, std::uint64_t address, std::uint64_t target) noexcept
{
	if (is_riscv(kind)) {
		return riscv::recode(kind, w, address, target);
	}
	if (is_thumb(kind)) {
		return thumb::recode(kind, w, address, target);
	}
	return arm64::recode(kind, w, address, target);
}

// to_address(image, place), trying first section, the section that held the previous place, and setting it to the one
// that holds this place when no two sections share file bytes.
std::optional<std::uint64_t> address_near(const Image &image, std::uint64_t place, const Section *&section) noexcept
{
	if (image.by_offset.count == 0) {
		return to_address(image, place);
	}
	if (section == nullptr || place - section->offset >= section->size) {
		section = indexed_section(image, image.by_offset, place, [](const Section &x) { return x.offset; });
	}
	return section != nullptr ? std::optional(section->address + (place - section->offset)) : std::nullopt;
}

struct Vote {
	std::uint64_t old_target = 0;
	std::uint64_t new_target = 0;
	auto operator<=>(const Vote &) const = default;
};

// The new target a RISC-V instruction field of old names through new's instruction at the same place in a copy,
// as new_instruction_target.
std::optional<std::uint64_t> new_riscv_target(const Image &new_image, std::span<const std::byte> new_file,
					      const Reference &r, const Copy &c, std::uint64_t at,
					      const Section *&section) noexcept
{
	const auto w = static_cast<std::uint32_t>(load_le(new_file, at, 4));
	if (r.kind == Kind::kRvAuipc || !riscv::matches(r.kind, w)) {
		return std::nullopt;
	}
	if (r.kind == Kind::kRvJal || r.kind == Kind::kRvBranch || is_narrow(r.kind)) {
		const std::optional<std::uint64_t> address = address_near(new_image, at, section);
		return address ? std::optional(riscv::target_of(r.kind, w, *address)) : std::nullopt;
	}
	const std::uint64_t back = std::uint64_t{2} * static_cast<std::uint64_t>(-std::int64_t{r.pair});
	if (back > r.location - c.old_pos) {
		return std::nullopt;
	}
	const auto auipc = static_cast<std::uint32_t>(load_le(new_file, at - back, 4));
	if (!riscv::is_auipc(auipc) || riscv::rd(auipc) != riscv::rs1(w)) {
		return std::nullopt;
	}
	const Section *auipc_section = section;
	const std::optional<std::uint64_t> address = address_near(new_image, at - back, auipc_section);
	if (!address) {
		return std::nullopt;
	}
	return riscv::target_of(Kind::kRvAuipc, auipc, *address) + riscv::target_of(r.kind, w, 0);
}

// The new target an instruction field of old names through new's instruction at the same place in a copy, when new
// has one of its kind there; an ARM64 low-12 instruction names it with new's ADRP at its pair's place, and a RISC-V
// one with new's AUIPC.
std::optional<std::uint64_t> new_instruction_target(const Image &new_image, std::span<const std::byte> new_file,
						    const Reference &r, const Copy &c, std::uint64_t at,
						    const Section *&section) noexcept
{
	const auto w = static_cast<std::uint32_t>(load_le(new_file, at, 4));
	if (is_riscv(r.kind)) {
		return new_riscv_target(new_image, new_file, r, c, at, section);
	}
	if (is_thumb(r.kind)) {
		if (!thumb::matches(r.kind, w)) {
			return std::nullopt;
		}
		const std::optional<std::uint64_t> address = address_near(new_image, at, section);
		return address ? std::optional(thumb::target_of(r.kind, w, *address)) : std::nullopt;
	}
	if (r.kind == Kind::kAdrp || !arm64::matches(r.kind, w)) {
		return std::nullopt;
	}
	if (r.kind != Kind::kAddLow12 && r.kind != Kind::kLoadLow12) {
		const std::optional<std::uint64_t> address = address_near(new_image, at, section);
		return address ? std::optional(arm64::target_of(r.kind, w, *address)) : std::nullopt;
	}
	const std::uint64_t back = std::uint64_t{4} * static_cast<std::uint64_t>(-std::int64_t{r.pair});
	if (back > r.location - c.old_pos) {
		return std::nullopt;
	}
	const auto adrp = static_cast<std::uint32_t>(load_le(new_file, at - back, 4));
	if (!arm64::is_adrp(adrp) || arm64::rd(adrp) != arm64::rn(w)) {
		return std::nullopt;
	}
	const Section *adrp_section = section;
	const std::optional<std::uint64_t> address = address_near(new_image, at - back, adrp_section);
	if (!address) {
		return std::nullopt;
	}
	return arm64::target_of(Kind::kAdrp, adrp, *address) + arm64::target_of(r.kind, w, 0);
}

void collect_votes(const Image &new_image, std::span<const std::byte> new_file, std::span<const Reference> old_refs,
		   std::span<const Copy> copies, std::vector<Vote> &votes)
{
	const Section *section = nullptr;
	const bool pe = container_of(new_image.format) == Container::kPe;
	const FileView view(new_file, 0);
	for (const Copy &c : copies) {
		auto r = std::ranges::lower_bound(old_refs, c.old_pos, {}, &Reference::location);
		for (; r != old_refs.end() && r->location < c.old_pos + c.length; ++r) {
			const unsigned bytes = field_bytes(r->kind, r->width, r->bits);
			if (bytes > c.old_pos + c.length - r->location) {
				continue;
			}
			const std::uint64_t at = c.new_pos + (r->location - c.old_pos);
			const unsigned read = is_leb(r->kind) ? bytes : r->width;
			if (read > new_file.size() || at > new_file.size() - read || r->kind == Kind::kLebDelta) {
				continue;
			}
			if (is_leb(r->kind)) {
				const std::optional<leb::Number> n =
					r->kind == Kind::kLeb ? leb::read_unsigned(view, at, new_file.size(), 10)
							      : leb::read_signed(view, at, new_file.size(), 10);
				if (n && (n->value >> kSpaceShift) == 0 && is_target(new_image, r->bias + n->value)) {
					votes.push_back({.old_target = r->target, .new_target = r->bias + n->value});
				}
				continue;
			}
			if (r->kind == Kind::kCoded) {
				const std::uint64_t tags = (std::uint64_t{1} << r->pair) - 1;
				const std::uint64_t value = load_le(new_file, at, r->bits / 8U);
				const std::uint64_t target = r->bias + (value >> r->pair);
				if ((value & tags) == (r->value & tags) && is_target(new_image, target)) {
					votes.push_back({.old_target = r->target, .new_target = target});
				}
				continue;
			}
			if (is_instruction(r->kind)) {
				// C.J is predicted but does not vote: in small programs its votes split the map into more blocks
				// than its own predictions save.
				if (r->kind == Kind::kRvJump11) {
					continue;
				}
				const std::optional<std::uint64_t> target =
					new_instruction_target(new_image, new_file, *r, c, at, section);
				if (target && (pe ? *target < new_image.image_size : is_target(new_image, *target))) {
					votes.push_back({.old_target = r->target, .new_target = *target});
				}
				continue;
			}
			// A copy of a symbol table may pair two different symbols: an ELF symbol votes only when new's entry
			// has its type, section and size, and a Mach-O one, which has no size, never does.
			if (r->kind == Kind::kSymbol) {
				const unsigned width = r->width;
				if (container_of(new_image.format) != Container::kElf || at < 4 ||
				    new_file.size() - at < 2 * std::uint64_t{width} ||
				    symbol_check(load_le(new_file, at - 4, 4), load_le(new_file, at + width, width)) !=
					    r->pair) {
					continue;
				}
			}
			std::uint64_t value = load_le(new_file, at, r->width);
			std::uint64_t anchor = r->bias;
			if (r->bits != 0) {
				// A chained pointer's bind and authentication bits must be the same in new.
				const unsigned control = r->bits == 36 ? 63 : 62;
				if (r->kind == Kind::kChained && ((value ^ r->value) >> control) != 0) {
					continue;
				}
				value &= (std::uint64_t{1} << r->bits) - 1;
			}
			if (r->kind == Kind::kPrel31) {
				value = sign_extend31(value);
			} else if (r->pc_relative || r->kind == Kind::kEhHdr) {
				value = sign_extend32(value);
			}
			if (r->pc_relative) {
				const std::optional<std::uint64_t> address = address_near(new_image, at, section);
				if (!address) {
					continue;
				}
				anchor = *address + r->pc_offset;
			} else if (r->kind == Kind::kGotOff) {
				if (new_image.got == 0) {
					continue;
				}
				value = sign_extend32(value);
				anchor = new_image.got;
			} else if (r->kind == Kind::kEhHdr || r->kind == Kind::kUnwind24 ||
				   r->kind == Kind::kArmLiteral || r->kind == Kind::kGotPc) {
				continue;
			} else if ((r->kind == Kind::kAbs64 || r->kind == Kind::kAbs32) && pe) {
				anchor = std::uint64_t{0} - new_image.base;
			}
			const std::uint64_t target = r->negated ? anchor - value : value + anchor;
			const bool valid = pe && r->kind != Kind::kIndex ? target < new_image.image_size
									 : is_target(new_image, target);
			if (valid) {
				votes.push_back({.old_target = r->target, .new_target = target});
			}
		}
	}
}

// The first target of each index space after the lowest, in order.
std::vector<std::uint64_t> space_starts(const Image &image)
{
	if (container_of(image.format) == Container::kWasm) {
		return {wasm::base(wasm::Space::kFunction), wasm::base(wasm::Space::kType),
			wasm::base(wasm::Space::kGlobal)};
	}
	if (image.cli.present) {
		std::vector<std::uint64_t> starts;
		starts.reserve(cil::kTables + 3);
		for (unsigned t = 0; t < cil::kTables; ++t) {
			starts.push_back(cil::base(cil::Space::kToken) + (std::uint64_t{t} << 24U));
		}
		starts.push_back(cil::base(cil::Space::kToken) + (std::uint64_t{cil::kUserStrings} << 24U));
		starts.push_back(cil::base(cil::Space::kStrings));
		starts.push_back(cil::base(cil::Space::kBlob));
		return starts;
	}
	if (container_of(image.format) == Container::kDex) {
		return {dex::base(dex::Space::kString),      dex::base(dex::Space::kType),
			dex::base(dex::Space::kProto),       dex::base(dex::Space::kField),
			dex::base(dex::Space::kMethod),      dex::base(dex::Space::kCallSite),
			dex::base(dex::Space::kMethodHandle)};
	}
	return {};
}

} // namespace

void encode_map(std::span<const Block> map, std::vector<std::byte> &out)
{
	std::uint64_t start = 0;
	std::uint64_t moved = 0;
	for (const Block &b : map) {
		put_uleb(out, b.old_address - start);
		put_uleb(out, zigzag(static_cast<std::int64_t>(shift(b) - moved)));
		start = b.old_address;
		moved = shift(b);
	}
}

std::vector<Copy> entry_copies(std::span<const Copy> copies, std::uint64_t chunk_size)
{
	std::vector<Copy> out;
	out.reserve(copies.size());
	for (const Copy &c : copies) {
		for (std::uint64_t done = 0; done < c.length;) {
			const std::uint64_t at = c.new_pos + done;
			const std::uint64_t part = std::min(c.length - done, chunk_size - (at % chunk_size));
			out.push_back({.new_pos = at, .old_pos = c.old_pos + done, .length = part});
			done += part;
		}
	}
	return out;
}

std::vector<Block> vote_map(const Image &new_image, std::span<const std::byte> new_file,
			    std::span<const Reference> old_refs, std::span<const Copy> copies, Workers *workers)
{
	std::vector<Vote> collected;
	// Not cleared before the pieces' votes are copied there.
	std::unique_ptr<Vote[]> joined;
	std::span<Vote> votes;
	if (workers != nullptr && workers->count() > 1 && copies.size() >= 2 && !old_refs.empty()) {
		std::uint64_t total_bytes = 0;
		for (const Copy &c : copies) {
			total_bytes += c.length;
		}
		const std::uint64_t target = std::max<std::uint64_t>(
			std::uint64_t{64} << 10, total_bytes / (std::uint64_t{4} * workers->count()));
		std::vector<std::size_t> cuts;
		cuts.push_back(0);
		std::uint64_t acc = 0;
		for (std::size_t i = 0; i < copies.size(); ++i) {
			acc += copies[i].length;
			if (acc >= target && i + 1 < copies.size()) {
				cuts.push_back(i + 1);
				acc = 0;
			}
		}
		cuts.push_back(copies.size());
		const std::size_t pieces = cuts.size() - 1;
		if (pieces > 1) {
			std::vector<std::vector<Vote>> local(pieces);
			workers->run(pieces, [&](std::size_t p) {
				collect_votes(new_image, new_file, old_refs,
					      copies.subspan(cuts[p], cuts[p + 1] - cuts[p]), local[p]);
			});
			std::vector<std::size_t> offsets(pieces + 1, 0);
			for (std::size_t p = 0; p < pieces; ++p) {
				offsets[p + 1] = offsets[p] + local[p].size();
			}
			joined = std::make_unique_for_overwrite<Vote[]>(offsets[pieces]);
			const std::span<Vote> all(joined.get(), offsets[pieces]);
			workers->run(pieces, [&](std::size_t p) {
				std::ranges::copy(local[p], all.subspan(offsets[p]).begin());
				std::vector<Vote>{}.swap(local[p]);
			});
			const std::size_t spare_size = all.size_bytes() + kSortCountBytes<Vote>;
			const auto spare = std::make_unique_for_overwrite<std::byte[]>(spare_size);
			sort_through(workers, all, {spare.get(), spare_size}, &Vote::old_target);
			votes = all;
		}
	}
	if (joined == nullptr) {
		collect_votes(new_image, new_file, old_refs, copies, collected);
		std::ranges::sort(collected, {}, &Vote::old_target);
		votes = collected;
	}
	struct Target {
		std::uint64_t old_target;
		std::uint64_t new_target;
		std::size_t count;
	};
	// The new target with the most votes for each old one in a part of the votes, the lowest on a tie.
	const auto tally = [](std::span<Vote> part) {
		std::vector<Target> out;
		for (std::size_t i = 0; i < part.size();) {
			const std::uint64_t old_target = part[i].old_target;
			std::size_t end = i + 1;
			while (end < part.size() && part[end].old_target == old_target) {
				++end;
			}
			std::ranges::sort(part.subspan(i, end - i), {}, &Vote::new_target);
			std::uint64_t best = 0;
			std::size_t best_count = 0;
			while (i < end) {
				std::size_t j = i;
				while (j < end && part[j].new_target == part[i].new_target) {
					++j;
				}
				if (j - i > best_count) {
					best_count = j - i;
					best = part[i].new_target;
				}
				i = j;
			}
			out.push_back({.old_target = old_target, .new_target = best, .count = best_count});
		}
		return out;
	};
	constexpr std::size_t kLeastPart = std::size_t{1} << 16;
	const std::size_t parts = workers == nullptr ? 1
						     : std::clamp<std::size_t>(votes.size() / kLeastPart, 1,
									       std::size_t{4} * workers->count());
	std::vector<std::vector<Target>> counted(parts);
	const auto part_start = [&](std::size_t p) {
		std::size_t at = p * votes.size() / parts;
		while (at != 0 && at < votes.size() && votes[at].old_target == votes[at - 1].old_target) {
			++at;
		}
		return at;
	};
	const auto count_part = [&](std::size_t p) {
		const std::size_t begin = part_start(p);
		counted[p] = tally(votes.subspan(begin, part_start(p + 1) - begin));
	};
	if (parts == 1) {
		count_part(0);
	} else {
		workers->run(parts, count_part);
	}
	std::vector<Target> targets = std::move(counted.front());
	for (const std::vector<Target> &part : std::span(counted).subspan(1)) {
		targets.insert(targets.end(), part.begin(), part.end());
	}
	const std::vector<std::uint64_t> starts = space_starts(new_image);
	std::size_t next_start = 0;
	std::vector<Block> out;
	for (std::size_t run = 0; run < targets.size();) {
		const std::uint64_t first = targets[run].old_target;
		// An index space's targets before its first block move by 0, as its start does.
		for (; next_start < starts.size() && starts[next_start] <= first; ++next_start) {
			if (!out.empty() && shift(out.back()) != 0) {
				out.push_back({.old_address = starts[next_start], .new_address = starts[next_start]});
			}
		}
		const std::uint64_t moved = targets[run].new_target - first;
		std::size_t end = run;
		std::size_t count = 0;
		while (end < targets.size() && targets[end].new_target - targets[end].old_target == moved) {
			count += targets[end].count;
			++end;
		}
		if (count >= kMinBlockVotes && (out.empty() || shift(out.back()) != moved)) {
			if (!out.empty() && out.back().old_address == first) {
				out.pop_back();
			}
			if (out.empty() || shift(out.back()) != moved) {
				out.push_back({.old_address = first, .new_address = first + moved});
			}
		}
		run = end;
	}
	return out;
}

namespace {

// The last block of a non-empty map that starts at or before address, or the first when none does. The applier looks
// one up for nearly every field it finds, at addresses in no order a branch predictor could learn, so the halving
// picks a side without a branch.
std::size_t block_of(std::span<const Block> map, std::uint64_t address) noexcept
{
	std::size_t first = 0;
	for (std::size_t count = map.size(); count > 1;) {
		const std::size_t half = count / 2;
		first = map[first + half].old_address <= address ? first + half : first;
		count -= half;
	}
	return first;
}

} // namespace

std::uint64_t project(std::span<const Block> map, std::uint64_t address) noexcept
{
	return map.empty() ? address : address + shift(map[block_of(map, address)]);
}

namespace {

// project(map, address), trying first block, the block that held the previous address, and the one after it, and
// setting block to the one that holds this address.
std::uint64_t project_near(std::span<const Block> map, std::uint64_t address, std::size_t &block) noexcept
{
	if (map.empty()) {
		return address;
	}
	const auto holds = [&](std::size_t b) {
		return map[b].old_address <= address && (b + 1 == map.size() || address < map[b + 1].old_address);
	};
	if (!holds(block)) {
		block = block + 1 < map.size() && holds(block + 1) ? block + 1 : block_of(map, address);
	}
	return address + shift(map[block]);
}

// project(map, address), searching from block, the block that held the previous address, and setting it to the block
// that holds this one: forwards one block at a time, which costs the map's length in all when the addresses rise.
std::uint64_t project_from(std::span<const Block> map, std::uint64_t address, std::size_t &block) noexcept
{
	if (map.empty()) {
		return address;
	}
	if (address < map[block].old_address) {
		const std::span<const Block> before = map.first(block);
		const auto next = std::ranges::upper_bound(before, address, {}, &Block::old_address);
		block = next == before.begin() ? 0 : static_cast<std::size_t>(next - before.begin()) - 1;
	}
	while (block + 1 < map.size() && map[block + 1].old_address <= address) {
		++block;
	}
	return address + shift(map[block]);
}

bool taken_any(std::span<const std::byte> taken, std::uint64_t at, unsigned width) noexcept
{
	const auto i = static_cast<std::size_t>(at >> 3U);
	const unsigned mask = ((1U << width) - 1U) << (at & 7U);
	const unsigned high = mask >> 8U;
	return (std::to_integer<unsigned>(taken[i]) & mask & 0xFFU) != 0 ||
	       (high != 0 && (std::to_integer<unsigned>(taken[i + 1]) & high) != 0);
}

// Sorts values that the map has left mostly in order: each goes back among those before it when it has at most kReach
// to pass, and otherwise aside into spare, which is sorted and merged in at the end. So no order costs much more than
// a sort, and an order with a few values far out of place costs little more than reading them.
void sort_moved(std::vector<std::uint32_t> &values, std::vector<std::uint32_t> &spare)
{
	constexpr std::size_t kReach = 16;
	if (std::ranges::is_sorted(values)) {
		return;
	}
	std::size_t kept = 0;
	for (std::size_t i = 0; i < values.size(); ++i) {
		const std::uint32_t v = values[i];
		std::size_t j = kept;
		while (j > 0 && kept - j < kReach && values[j - 1] > v) {
			--j;
		}
		if (j > 0 && values[j - 1] > v) {
			if (spare.capacity() == 0) {
				spare.reserve(values.size());
			}
			spare.push_back(v);
			continue;
		}
		const auto at = values.begin() + static_cast<std::ptrdiff_t>(j);
		std::move_backward(at, values.begin() + static_cast<std::ptrdiff_t>(kept),
				   values.begin() + static_cast<std::ptrdiff_t>(kept + 1));
		*at = v;
		++kept;
	}
	std::ranges::sort(spare);
	for (std::size_t a = kept, b = spare.size(), out = values.size(); b > 0;) {
		values[--out] = a > 0 && values[a - 1] > spare[b - 1] ? values[--a] : spare[--b];
	}
}

// Rebuilds a PE file's base relocation directory as the map predicts it: the relocated places, moved and sorted, as
// DIR64 blocks, or HIGHLOW blocks for PE32, from the directory's start. Each 4-byte word inside both the directory and the blocks that no kept
// field touches takes the blocks' bytes, and those that change go through emit. Returns false when the budget or
// capacity would be exceeded.
template<class Emit>
bool rebuild_relocations(const Image &image, ExeFile &old, std::span<const Block> map, std::span<const std::byte> taken,
			 TableBudget &budget, const Emit &emit)
{
	const Range table = image.base_relocations;
	if (table.size == 0) {
		return true;
	}
	if (!budget.take(image.relocated.size(), TableBudget::kEntry)) {
		return false;
	}
	// moved and the sort's spare hold up to 4 bytes per place each, the unit each place takes.
	std::vector<std::uint32_t> moved;
	moved.reserve(image.relocated.size());
	std::size_t block = 0;
	// Places come in offset order, so one lookup serves a run of them in one section when no two share file bytes.
	const Section *section = nullptr;
	for (const std::uint64_t place : image.relocated) {
		if (section == nullptr || place - section->offset >= section->size) {
			section = image.by_offset.count == 0
					  ? nullptr
					  : indexed_section(image, image.by_offset, place,
							    [](const Section &x) { return x.offset; });
		}
		std::optional<std::uint64_t> at;
		if (section != nullptr) {
			at = section->address + (place - section->offset);
		} else if (image.by_offset.count == 0) {
			at = to_address(image, place);
		}
		if (at) {
			moved.push_back(static_cast<std::uint32_t>(project_from(map, *at, block)));
		}
	}
	std::vector<std::uint32_t> spare;
	sort_moved(moved, spare);
	const std::uint32_t type = pointer_of(image.format) == 8 ? 0xA000U : 0x3000U;
	bool clear = true;
	for (std::uint64_t at = table.offset; at < table.offset + table.size && clear; at += 8) {
		clear = !taken_any(taken, at,
				   static_cast<unsigned>(std::min<std::uint64_t>(8, table.offset + table.size - at)));
	}
	// Every block is a whole number of words: 8 bytes, then entries padded to an even count.
	const std::uint64_t room = table.size / 4;
	std::uint64_t words = 0;
	bool full = false;
	FileView view = old.guarded() ? FileView{} : old.view(table.offset, table.size);
	const auto put = [&](std::uint32_t value) {
		const std::uint64_t at = table.offset + (4 * words++);
		if (!clear && taken_any(taken, at, 4)) {
			return;
		}
		std::uint64_t existing = 0;
		if (old.guarded()) {
			existing = old.le(at, 4);
		} else {
			if (!view.holds(at, 4)) {
				view = old.view(at, table.offset + table.size - at);
				if (!view.holds(at, 4)) {
					// The view came from a read ahead for another view.
					view = old.view(at, table.offset + table.size - at);
				}
			}
			existing = view.le(at, 4);
		}
		if (existing == value) {
			return;
		}
		if (!full && !emit(OverlayField{.place = at << 1U, .value = value})) {
			full = true;
		}
	};
	for (std::size_t i = 0; i < moved.size() && words < room && !full;) {
		const std::uint32_t page = moved[i] & ~std::uint32_t{0xFFF};
		std::size_t j = i;
		while (j < moved.size() && (moved[j] & ~std::uint32_t{0xFFF}) == page) {
			++j;
		}
		const std::uint64_t entries = (j - i + 1) & ~std::size_t{1};
		put(page);
		if (words < room) {
			put(static_cast<std::uint32_t>(8 + (2 * entries)));
		}
		for (std::size_t k = i; k < j && words < room; k += 2) {
			const std::uint32_t low = type | (moved[k] & 0xFFFU);
			put(k + 1 < j ? low | ((type | (moved[k + 1] & 0xFFFU)) << 16U) : low);
		}
		i = j;
	}
	return !full;
}

// Coarse 1024-bucket shift index over a sorted address map, narrowing random target lookups from log2(|map|)
// cache-missing steps to a handful of branchless steps inside one L1 cache line.
class MapIndex {
public:
	explicit MapIndex(std::span<const Block> map) noexcept : map_(map)
	{
		if (map.size() <= 16 || map.size() >= std::numeric_limits<std::uint32_t>::max()) {
			return;
		}
		lo_ = map.front().old_address;
		hi_ = map.back().old_address;
		const std::uint64_t span = hi_ - lo_;
		if (span == 0) {
			return;
		}
		const auto bits = static_cast<unsigned>(std::bit_width(span));
		shift_ = bits > kBucketBits ? bits - kBucketBits : 0U;
		std::size_t idx = 0;
		for (std::size_t b = 0; b < kBuckets; ++b) {
			while (idx < map.size() && ((map[idx].old_address - lo_) >> shift_) < b) {
				++idx;
			}
			first_[b] = static_cast<std::uint32_t>(idx);
		}
		first_[kBuckets] = static_cast<std::uint32_t>(map.size());
		indexed_ = true;
	}

	std::uint64_t project(std::uint64_t address) const noexcept
	{
		if (map_.empty()) {
			return address;
		}
		if (!indexed_) {
			return address + shift(map_[block_of(map_, address)]);
		}
		if (address < lo_) {
			return address + shift(map_.front());
		}
		if (address >= hi_) {
			return address + shift(map_.back());
		}
		const auto bucket = static_cast<std::size_t>((address - lo_) >> shift_);
		const std::size_t lo = first_[bucket] > 0 ? first_[bucket] - 1 : 0;
		const std::size_t hi = first_[bucket + 1];
		const std::span<const Block> slice = map_.subspan(lo, hi - lo);
		return address + shift(slice[block_of(slice, address)]);
	}

private:
	static constexpr unsigned kBucketBits = 10;
	static constexpr std::size_t kBuckets = std::size_t{1} << kBucketBits;

	std::span<const Block> map_;
	std::uint64_t lo_ = 0;
	std::uint64_t hi_ = 0;
	unsigned shift_ = 0;
	bool indexed_ = false;
	std::array<std::uint32_t, kBuckets + 1> first_{};
};

template<class Sink>
void rewrite_batch(const Image &old_image, std::span<const Block> map, const MapIndex &index,
		   std::span<const Reference> batch, const Sink &sink)
{
	std::array<OverlayField, kReferenceBatch> changed{};
	std::size_t count = 0;
	// A batch holds fields of one piece in location order, so a field's own address mostly lies in the section
	// and the block of the one before it.
	const Section *section = nullptr;
	std::size_t block = 0;
	for (const Reference &r : batch) {
		if (is_leb(r.kind)) {
			const std::uint64_t anchor = r.kind == Kind::kLebDelta ? index.project(r.bias) : r.bias;
			const std::optional<std::uint64_t> number =
				leb::encode(index.project(r.target) - anchor, r.bits / 8U, r.kind == Kind::kSleb);
			if (!number) {
				continue;
			}
			const std::uint64_t mask = r.bits == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << r.bits) - 1;
			const std::uint64_t value = (r.value & ~mask) | *number;
			if (value != r.value) {
				changed[count++] = {.place = (r.location << 1U) | (r.width == 8 ? 1U : 0U),
						    .value = value};
			}
			continue;
		}
		if (r.kind == Kind::kCoded) {
			const std::uint64_t row = index.project(r.target) - r.bias;
			const std::uint64_t tags = (std::uint64_t{1} << r.pair) - 1;
			const std::uint64_t mask = (std::uint64_t{1} << r.bits) - 1;
			const std::uint64_t coded = (row << r.pair) | (r.value & tags);
			if (row == 0 || (row >> 24U) != 0 || coded > mask) {
				continue;
			}
			const std::uint64_t value = (r.value & ~mask) | coded;
			if (value != r.value) {
				changed[count++] = {.place = r.location << 1U, .value = value};
			}
			continue;
		}
		if (is_instruction(r.kind)) {
			std::uint64_t address = 0;
			if (r.pc_relative) {
				const std::optional<std::uint64_t> at = address_near(old_image, r.location, section);
				if (!at) {
					continue;
				}
				// A RISC-V low instruction is coded from its AUIPC's address.
				const std::uint64_t back =
					r.kind == Kind::kRvLowI || r.kind == Kind::kRvLowS
						? std::uint64_t{2} * static_cast<std::uint64_t>(-std::int64_t{r.pair})
						: 0;
				address = project_near(map, *at - back, block);
			}
			const std::optional<std::uint32_t> word =
				recode(r.kind, static_cast<std::uint32_t>(r.value), address, index.project(r.target));
			if (word && *word != r.value) {
				changed[count++] = {.place = r.location << 1U, .value = *word};
			}
			continue;
		}
		std::uint64_t anchor = r.bias;
		if (r.pc_relative) {
			const std::optional<std::uint64_t> at = address_near(old_image, r.location, section);
			if (!at) {
				continue;
			}
			anchor = project_near(map, *at, block) + r.pc_offset;
		} else if (r.kind == Kind::kEhHdr || r.kind == Kind::kUnwind24 || r.kind == Kind::kArmLiteral ||
			   r.kind == Kind::kGotOff || r.kind == Kind::kGotPc) {
			anchor = index.project(r.bias);
		}
		const std::uint64_t target = index.project(r.target);
		std::uint64_t value = r.negated ? anchor - target : target - anchor;
		if (r.kind == Kind::kPrel31) {
			const auto offset = static_cast<std::int64_t>(value);
			if (offset < -(std::int64_t{1} << 30) || offset >= (std::int64_t{1} << 30)) {
				continue;
			}
			value = (value & 0x7FFFFFFFU) | (r.value & 0x80000000U);
		} else if (r.bits != 0) {
			const std::uint64_t mask = (std::uint64_t{1} << r.bits) - 1;
			if (value > mask) {
				continue;
			}
			value |= r.value & ~mask;
		} else if (r.width == 4) {
			const bool is_signed = r.pc_relative || r.kind == Kind::kEhHdr || r.kind == Kind::kArmLiteral ||
					       r.kind == Kind::kGotOff || r.kind == Kind::kGotPc;
			const auto as_signed = static_cast<std::int64_t>(value);
			const bool fits = is_signed ? as_signed >= std::numeric_limits<std::int32_t>::min() &&
							      as_signed <= std::numeric_limits<std::int32_t>::max()
						    : value <= std::numeric_limits<std::uint32_t>::max();
			if (!fits) {
				continue;
			}
			value &= std::numeric_limits<std::uint32_t>::max();
		}
		if (value != r.value) {
			changed[count++] = {.place = (r.location << 1U) | (r.width == 8 ? 1U : 0U), .value = value};
		}
	}
	if (count != 0) {
		sink(std::span<const OverlayField>(changed).first(count));
	}
}

std::size_t lower_bound_index(std::span<const OverlayField> overlay, std::uint64_t want) noexcept
{
	std::size_t first = 0;
	for (std::size_t count = overlay.size(); count > 0;) {
		const std::size_t half = count / 2;
		if (overlay[first + half].location() < want) {
			first += half + 1;
			count -= half + 1;
		} else {
			count = half;
		}
	}
	return first;
}

} // namespace

bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<const Reference> refs,
	     const ReferenceState &state, TableBudget &budget, std::vector<OverlayField> &overlay, Workers &workers)
{
	const MapIndex index(map);
	// Preserve the finder's order by concatenating contiguous ranges. Narrow fields
	// can share a word, so apply the sorted overlay only after the ranges are joined.
	const auto pieces = std::min<std::size_t>(workers.count(), 1 + (refs.size() / 4096));
	std::vector<std::vector<OverlayField>> parts(pieces);
	workers.run(pieces, [&](std::size_t i) {
		const auto end = (refs.size() * (i + 1)) / pieces;
		for (auto at = (refs.size() * i) / pieces; at < end; at += kReferenceBatch) {
			rewrite_batch(old_image, map, index, refs.subspan(at, std::min(kReferenceBatch, end - at)),
				      [&](std::span<const OverlayField> changed) {
					      parts[i].insert(parts[i].end(), changed.begin(), changed.end());
				      });
		}
	});
	budget = state.budget;
	std::vector<OverlayField> relocations;
	if (!rebuild_relocations(old_image, old, map, state.taken, budget, [&](const OverlayField &field) {
		    relocations.push_back(field);
		    return true;
	    })) {
		return false;
	}
	auto count = relocations.size();
	for (const auto &part : parts) {
		count += part.size();
	}
	overlay.reserve(count);
	auto next = relocations.begin();
	for (const auto &part : parts) {
		for (const auto &field : part) {
			while (next != relocations.end() && next->place < field.place) {
				overlay.push_back(*next++);
			}
			overlay.push_back(field);
		}
	}
	overlay.insert(overlay.end(), next, relocations.end());
	return true;
}

bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::uint64_t max_fields, std::vector<OverlayField> &overlay, Workers *workers,
	     std::span<std::byte> spare)
{
	const MapIndex index(map);
	std::mutex mutex;
	bool full = false;
	const auto rewrite = [&](std::span<const Reference> batch) {
		rewrite_batch(old_image, map, index, batch, [&](std::span<const OverlayField> changed) {
			const std::scoped_lock lock(mutex);
			if (changed.size() > max_fields - std::min<std::uint64_t>(max_fields, overlay.size())) {
				full = true;
				return;
			}
			overlay.insert(overlay.end(), changed.begin(), changed.end());
		});
	};
	const auto emit_one = [&](const OverlayField &field) {
		if (overlay.size() >= max_fields) {
			return false;
		}
		overlay.push_back(field);
		return true;
	};
	if (!for_each_reference(old_image, old, taken, budget, ReferenceSink(rewrite), workers) || full ||
	    !rebuild_relocations(old_image, old, map, taken, budget, emit_one)) {
		return false;
	}
	sort_through(workers, std::span(overlay), spare, &OverlayField::place);
	return true;
}

bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::span<OverlayField> out, std::size_t &out_count, Workers *workers,
	     std::span<std::byte> spare)
{
	const MapIndex index(map);
	std::atomic<std::size_t> written{0};
	std::atomic<bool> full{false};
	const std::size_t cap = out.size();
	const auto rewrite = [&](std::span<const Reference> batch) {
		rewrite_batch(old_image, map, index, batch, [&](std::span<const OverlayField> changed) {
			const std::size_t n = changed.size();
			const std::size_t at = written.fetch_add(n, std::memory_order_relaxed);
			if (at > cap || n > cap - at) {
				full.store(true, std::memory_order_relaxed);
				return;
			}
			std::memcpy(out.data() + at, changed.data(), n * sizeof(OverlayField));
		});
	};
	if (!for_each_reference(old_image, old, taken, budget, ReferenceSink(rewrite), workers) ||
	    full.load(std::memory_order_relaxed)) {
		out_count = 0;
		return false;
	}
	std::size_t count = written.load(std::memory_order_relaxed);
	const auto emit_one = [&](const OverlayField &field) {
		if (count >= cap) {
			return false;
		}
		std::construct_at(out.data() + count++, field);
		return true;
	};
	if (!rebuild_relocations(old_image, old, map, taken, budget, emit_one)) {
		out_count = 0;
		return false;
	}
	out_count = count;
	sort_through(workers, out.first(count), spare, &OverlayField::place);
	return true;
}

std::vector<OverlayField> predict(const Image &old_image, std::span<const std::byte> old, std::span<const Block> map,
				  Workers *workers)
{
	ExeFile view(old);
	std::vector<std::byte> taken(static_cast<std::size_t>(taken_bytes(old.size())));
	TableBudget budget;
	std::vector<OverlayField> overlay;
	predict(old_image, view, map, taken, budget, std::numeric_limits<std::uint64_t>::max(), overlay, workers);
	return overlay;
}

void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes,
		   std::size_t &hint) noexcept
{
	if (overlay.empty() || bytes.empty()) {
		return;
	}
	const std::uint64_t end = at + bytes.size();
	const std::uint64_t want = at < 7 ? 0 : at - 7;
	const std::size_t n = overlay.size();
	std::size_t i = hint < n ? hint : n;
	if (i > 0 && overlay[i - 1].location() >= want) {
		if (i > 4 && overlay[i - 4].location() >= want) {
			i = lower_bound_index(overlay.first(i), want);
		} else {
			while (i > 0 && overlay[i - 1].location() >= want) {
				--i;
			}
		}
	} else if (i < n && overlay[i].location() < want) {
		std::size_t step = 1;
		while (i + step < n && overlay[i + step].location() < want) {
			i += step;
			step <<= 1U;
		}
		const std::size_t hi = std::min(n, i + step);
		i += lower_bound_index(overlay.subspan(i, hi - i), want);
	}
	std::byte *const dst = bytes.data();
	for (; i < n && overlay[i].location() < end; ++i) {
		const OverlayField &field = overlay[i];
		const std::uint64_t loc = field.location();
		const unsigned width = field.width();
		if (loc >= at && loc + width <= end) [[likely]] {
			if (width == 4) {
				auto v = static_cast<std::uint32_t>(field.value);
				if constexpr (std::endian::native == std::endian::big) {
					v = std::byteswap(v);
				}
				std::memcpy(dst + static_cast<std::size_t>(loc - at), &v, sizeof v);
			} else {
				std::uint64_t v = field.value;
				if constexpr (std::endian::native == std::endian::big) {
					v = std::byteswap(v);
				}
				std::memcpy(dst + static_cast<std::size_t>(loc - at), &v, sizeof v);
			}
		} else {
			for (unsigned k = 0; k < width; ++k) {
				const std::uint64_t place = loc + k;
				if (place >= at && place < end) {
					dst[static_cast<std::size_t>(place - at)] =
						static_cast<std::byte>((field.value >> (8U * k)) & 0xFFU);
				}
			}
		}
	}
	hint = i;
}

void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes) noexcept
{
	std::size_t hint = 0;
	apply_overlay(overlay, at, bytes, hint);
}

} // namespace weld::detail
