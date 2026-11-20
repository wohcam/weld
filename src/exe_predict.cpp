#include "exe_predict.hpp"

#include "exe_image.hpp"
#include "exe_references.hpp"
#include "format.hpp"
#include "matcher.hpp"
#include "parallel.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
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
			    std::span<const Reference> old_refs, std::span<const Copy> copies)
{
	struct Vote {
		std::uint64_t old_target;
		std::uint64_t new_target;
		auto operator<=>(const Vote &) const = default;
	};
	std::vector<Vote> votes;
	for (const Copy &c : copies) {
		auto r = std::ranges::lower_bound(old_refs, c.old_pos, {}, &Reference::location);
		for (; r != old_refs.end() && r->location + r->width <= c.old_pos + c.length; ++r) {
			const std::uint64_t at = c.new_pos + (r->location - c.old_pos);
			if (r->width > new_file.size() || at > new_file.size() - r->width) {
				continue;
			}
			std::uint64_t value = load_le(new_file, at, r->width);
			std::uint64_t anchor = r->bias;
			if (r->pc_relative || r->kind == Kind::kEhHdr) {
				value = sign_extend32(value);
			}
			if (r->pc_relative) {
				const std::optional<std::uint64_t> address = to_address(new_image, at);
				if (!address) {
					continue;
				}
				anchor = *address + r->pc_offset;
			} else if (r->kind == Kind::kEhHdr) {
				continue;
			} else if (r->kind == Kind::kAbs64 && new_image.format == ExeFormat::kPe) {
				anchor = std::uint64_t{0} - new_image.base;
			}
			const std::uint64_t target = r->negated ? anchor - value : value + anchor;
			const bool valid = new_image.format == ExeFormat::kPe ? target < new_image.image_size
									      : is_target(new_image, target);
			if (valid) {
				votes.push_back({.old_target = r->target, .new_target = target});
			}
		}
	}
	std::ranges::sort(votes);
	struct Target {
		std::uint64_t old_target;
		std::uint64_t new_target;
		std::size_t count;
	};
	std::vector<Target> targets;
	for (std::size_t i = 0; i < votes.size();) {
		const std::uint64_t old_target = votes[i].old_target;
		std::uint64_t best = 0;
		std::size_t best_count = 0;
		while (i < votes.size() && votes[i].old_target == old_target) {
			std::size_t j = i;
			while (j < votes.size() && votes[j] == votes[i]) {
				++j;
			}
			if (j - i > best_count) {
				best_count = j - i;
				best = votes[i].new_target;
			}
			i = j;
		}
		targets.push_back({.old_target = old_target, .new_target = best, .count = best_count});
	}
	std::vector<Block> out;
	for (std::size_t run = 0; run < targets.size();) {
		const std::uint64_t moved = targets[run].new_target - targets[run].old_target;
		std::size_t end = run;
		std::size_t count = 0;
		while (end < targets.size() && targets[end].new_target - targets[end].old_target == moved) {
			count += targets[end].count;
			++end;
		}
		if (count >= kMinBlockVotes && (out.empty() || shift(out.back()) != moved)) {
			const std::uint64_t first = targets[run].old_target;
			out.push_back({.old_address = first, .new_address = first + moved});
		}
		run = end;
	}
	return out;
}

std::uint64_t project(std::span<const Block> map, std::uint64_t address) noexcept
{
	if (map.empty()) {
		return address;
	}
	const auto next = std::ranges::upper_bound(map, address, {}, &Block::old_address);
	return address + shift(next == map.begin() ? *next : *std::prev(next));
}

bool predict(const Image &old_image, ExeFile &old, std::span<const Block> map, std::span<std::byte> taken,
	     TableBudget &budget, std::uint64_t max_fields, std::vector<OverlayField> &overlay, Workers *workers,
	     std::span<std::byte> spare)
{
	std::mutex mutex;
	bool full = false;
	const auto rewrite = [&](std::span<const Reference> batch) {
		std::array<OverlayField, kReferenceBatch> changed{};
		std::size_t count = 0;
		for (const Reference &r : batch) {
			std::uint64_t anchor = r.bias;
			if (r.pc_relative) {
				const std::optional<std::uint64_t> at = to_address(old_image, r.location);
				if (!at) {
					continue;
				}
				anchor = project(map, *at) + r.pc_offset;
			} else if (r.kind == Kind::kEhHdr) {
				anchor = project(map, r.bias);
			}
			const std::uint64_t target = project(map, r.target);
			std::uint64_t value = r.negated ? anchor - target : target - anchor;
			if (r.width == 4) {
				const bool is_signed = r.pc_relative || r.kind == Kind::kEhHdr;
				const auto as_signed = static_cast<std::int64_t>(value);
				const bool fits = is_signed ? as_signed >= std::numeric_limits<std::int32_t>::min() &&
								      as_signed <=
									      std::numeric_limits<std::int32_t>::max()
							    : value <= std::numeric_limits<std::uint32_t>::max();
				if (!fits) {
					continue;
				}
				value &= std::numeric_limits<std::uint32_t>::max();
			}
			if (value != r.value) {
				changed.at(count++) = {.place = (r.location << 1U) | (r.width == 8 ? 1U : 0U),
						       .value = value};
			}
		}
		const std::scoped_lock lock(mutex);
		if (count > max_fields - std::min<std::uint64_t>(max_fields, overlay.size())) {
			full = true;
			return;
		}
		overlay.insert(overlay.end(), changed.begin(), changed.begin() + static_cast<std::ptrdiff_t>(count));
	};
	if (!for_each_reference(old_image, old, taken, budget, ReferenceSink(rewrite), workers) || full) {
		return false;
	}
	sort_through(workers, std::span(overlay), spare, &OverlayField::place);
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

void apply_overlay(std::span<const OverlayField> overlay, std::uint64_t at, std::span<std::byte> bytes) noexcept
{
	const std::uint64_t end = at + bytes.size();
	auto f = std::ranges::lower_bound(overlay, at < 7 ? 0 : at - 7, {}, &OverlayField::location);
	for (; f != overlay.end() && f->location() < end; ++f) {
		for (unsigned i = 0; i < f->width(); ++i) {
			const std::uint64_t place = f->location() + i;
			if (place >= at && place < end) {
				bytes[place - at] = static_cast<std::byte>((f->value >> (8U * i)) & 0xFFU);
			}
		}
	}
}

} // namespace weld::detail
