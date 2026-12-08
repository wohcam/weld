#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/varint.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#endif

namespace weld::detail {

struct Entry {
	std::uint64_t old_pos = 0;
	std::uint64_t copy = 0;
	std::uint64_t literal = 0;
};

// Reads one canonical LEB128 value from [p, end), matching get_uleb() with a fast single-byte path.
inline bool read_uleb(const std::byte *&p, const std::byte *end, std::uint64_t &out) noexcept
{
	if (p == end) {
		return false;
	}
	const auto first = static_cast<std::uint64_t>(*p++);
	if (first < 0x80U) [[likely]] {
		out = first;
		return true;
	}
	std::uint64_t value = first & 0x7FU;
	for (unsigned shift = 7; shift < 64; shift += 7) {
		if (p == end) {
			return false;
		}
		const auto bits = static_cast<std::uint64_t>(*p++);
		if (shift == 63 && bits > 1) {
			return false;
		}
		value |= (bits & 0x7FU) << shift;
		if (bits < 0x80U) {
			if (bits == 0) {
				return false;
			}
			out = value;
			return true;
		}
	}
	return false;
}

// Steps through a chunk's control entries, checking each against the old file and the chunk.
class Control {
public:
	Control(std::span<const std::byte> bytes, std::uint64_t old_pos, std::uint64_t old_size,
		std::uint64_t chunk_size) noexcept
		: at_(bytes.data()),
		  end_(bytes.data() + bytes.size()),
		  old_pos_(old_pos),
		  old_size_(old_size),
		  room_(chunk_size)
	{
	}

	bool at_end() const noexcept { return at_ == end_; }

	std::optional<Entry> next() noexcept
	{
		std::uint64_t delta = 0;
		std::uint64_t copy = 0;
		std::uint64_t literal = 0;
		if (!read_uleb(at_, end_, delta) || !read_uleb(at_, end_, copy) || !read_uleb(at_, end_, literal) ||
		    (copy == 0 && literal == 0) || copy > room_ || literal > room_ - copy) {
			return std::nullopt;
		}
		const std::int64_t move = unzigzag(delta);
		const std::uint64_t distance = move < 0 ? 0 - static_cast<std::uint64_t>(move)
							: static_cast<std::uint64_t>(move);
		if (move < 0 ? distance > old_pos_ : distance > old_size_ - old_pos_) {
			return std::nullopt;
		}
		const std::uint64_t start = move < 0 ? old_pos_ - distance : old_pos_ + distance;
		if (copy > old_size_ - start) {
			return std::nullopt;
		}
		old_pos_ = start + copy;
		room_ -= copy + literal;
		return Entry{start, copy, literal};
	}

	std::uint64_t room() const noexcept { return room_; }

private:
	const std::byte *at_;
	const std::byte *end_;
	std::uint64_t old_pos_;
	std::uint64_t old_size_;
	std::uint64_t room_;
};

// Steps through a chunk's (zero run, other run) length pairs.
class Runs {
public:
	explicit Runs(std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}

	// Checks that the pairs cover exactly copied bytes, others of them other bytes, and use up every byte.
	bool check(std::uint64_t copied, std::uint64_t others) noexcept
	{
		const std::byte *p = bytes_.data();
		const std::byte *const end = p + bytes_.size();
		std::uint64_t covered = 0;
		std::uint64_t other = 0;
		while (p < end) {
			std::uint64_t z = 0;
			std::uint64_t o = 0;
			if (!read_uleb(p, end, z) || !read_uleb(p, end, o) || (z == 0 && o == 0) ||
			    z > copied - covered || o > copied - covered - z) {
				return false;
			}
			covered += z + o;
			other += o;
		}
		at_ = 0;
		zeros_ = 0;
		others_ = 0;
		return covered == copied && other == others;
	}

	// Adds the next differences to target. Only after check() succeeded, which also validated every run.
	void apply(std::span<std::byte> target, std::span<const std::byte> others, std::size_t &other_at) noexcept
	{
		auto *out = reinterpret_cast<std::uint8_t *>(target.data());
		const auto *add = reinterpret_cast<const std::uint8_t *>(others.data()) + other_at;
		const std::byte *const bytes = bytes_.data();
		std::size_t at = at_;
		std::uint64_t zeros = zeros_;
		std::uint64_t rem = others_;
		const std::size_t size = target.size();
		const auto take_fast = [&]() noexcept -> std::uint64_t {
			auto value = static_cast<std::uint64_t>(bytes[at++]);
			if (value < 0x80U) [[likely]] {
				return value;
			}
			value &= 0x7FU;
			for (unsigned shift = 7;; shift += 7) {
				const auto bits = static_cast<std::uint64_t>(bytes[at++]);
				value |= (bits & 0x7FU) << shift;
				if (bits < 0x80U) {
					return value;
				}
			}
		};
		for (std::size_t i = 0; i < size;) {
			if (zeros == 0 && rem == 0) {
				zeros = take_fast();
				rem = take_fast();
			}
			const std::size_t room = size - i;
			if (zeros > 0) {
				const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(zeros, room));
				zeros -= count;
				i += count;
				continue;
			}
			const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(rem, room));
			for (std::size_t k = 0; k < count; ++k) {
				out[i + k] = static_cast<std::uint8_t>(out[i + k] + add[k]);
			}
			add += count;
			rem -= count;
			i += count;
		}
		at_ = at;
		zeros_ = zeros;
		others_ = rem;
		other_at = static_cast<std::size_t>(add - reinterpret_cast<const std::uint8_t *>(others.data()));
	}

private:
	std::span<const std::byte> bytes_;
	std::size_t at_ = 0;
	std::uint64_t zeros_ = 0;
	std::uint64_t others_ = 0;
};

// What is wrong with a chunk of length bytes, as far as its sections tell without old's bytes, or nullptr.
inline const char *check_sections(std::span<const std::byte> control, std::span<const std::byte> runs,
				  std::span<const std::byte> others, std::span<const std::byte> literals,
				  std::uint64_t old_size, std::uint64_t length, std::uint64_t control_size) noexcept
{
	if (control.size() > control_size) {
		return "a chunk has more control bytes than the header allows";
	}
	Control entries(control, 0, old_size, length);
	std::uint64_t copied = 0;
	while (!entries.at_end()) {
		const std::optional<Entry> entry = entries.next();
		if (!entry) {
			return "a control entry is out of range";
		}
		copied += entry->copy;
	}
	if (entries.room() != 0) {
		return "a chunk's control entries do not add up to its size";
	}
	if (others.size() > copied) {
		return "a chunk has more difference bytes than copied bytes";
	}
	if (!Runs(runs).check(copied, others.size())) {
		return "a chunk's zero runs do not match its copies";
	}
	if (literals.size() != length - copied) {
		return "a chunk's literals do not fill it";
	}
	return nullptr;
}

} // namespace weld::detail
