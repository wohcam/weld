#pragma once

#include "transform/deflate.hpp"

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#endif

namespace weld::detail::deflate::coding {

using Bytes = std::span<const std::byte>;
using Header = std::vector<std::uint8_t>;
using Chunks = std::vector<std::vector<std::byte>>;

constexpr unsigned kEnd = 256;
constexpr unsigned kLiterals = 286;
constexpr unsigned kDistances = 30;
constexpr unsigned kLengths = 19;
constexpr unsigned kMinMatch = 3;
constexpr unsigned kMaxMatch = 258;
constexpr unsigned kMaxBits = 15;
constexpr std::array<unsigned, kLengths> kOrder{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

constexpr unsigned repeat_bits(unsigned symbol) noexcept
{
	if (symbol < 16) {
		return 0;
	}
	if (symbol == 16) {
		return 2;
	}
	return symbol == 17 ? 3U : 7U;
}

constexpr auto kFixedLengths = [] {
	std::array<std::uint8_t, 288> lengths{};
	lengths.fill(8);
	for (unsigned i = 144; i < 256; ++i) {
		lengths[i] = 9;
	}
	for (unsigned i = 256; i < 280; ++i) {
		lengths[i] = 7;
	}
	return lengths;
}();

struct Range {
	unsigned base;
	unsigned bits;
};

template<unsigned Size, unsigned First, unsigned Group> constexpr auto ranges()
{
	std::array<Range, Size> table{};
	unsigned base = First;
	for (unsigned i = 0; i < Size; ++i) {
		const unsigned bits = i < Group ? 0 : (i / Group) - 1;
		table[i] = {base, bits};
		base += 1U << bits;
	}
	return table;
}

constexpr auto kLength = [] {
	auto table = ranges<29, kMinMatch, 4>();
	table.back() = {kMaxMatch, 0};
	return table;
}();
constexpr auto kDistance = ranges<kDistances, 1, 2>();

// The final length has its own symbol, even though it fits in the preceding range.
template<std::size_t Size, std::size_t Count, unsigned Scale = 1>
constexpr auto lookup(const std::array<Range, Count> &table)
{
	std::array<std::uint8_t, Size> result{};
	std::size_t symbol = 0;
	for (std::size_t i = 0; i < Size; ++i) {
		while (symbol + 1 < Count && table[symbol + 1].base <= table.front().base + (i * Scale)) {
			++symbol;
		}
		result[i] = static_cast<std::uint8_t>(symbol);
	}
	return result;
}
constexpr auto kLengthIndex = lookup<256>(kLength);
constexpr auto kNear = lookup<256>(kDistance);
constexpr auto kFar = lookup<256, kDistances, 128>(kDistance);

constexpr unsigned length_code(unsigned length) noexcept
{
	return kLengthIndex[length - kMinMatch];
}
constexpr unsigned distance_code(unsigned distance) noexcept
{
	const auto index = distance - 1;
	return index < 256 ? kNear[index] : kFar[index >> 7U];
}

struct Frequencies {
	std::array<std::uint16_t, kLiterals> literals{};
	std::array<std::uint16_t, kDistances> distances{};
	void add(Token token, std::byte first) noexcept
	{
		if (token.length == 0) {
			++literals[static_cast<unsigned>(first)];
		} else {
			++literals[257 + length_code(token.length)];
			++distances[distance_code(token.distance)];
		}
	}
};

struct Encoding {
	std::uint8_t type = kFixed;
	Header header;
};

Encoding predict(Frequencies &counts, std::size_t length, bool can_store);

struct Piece {
	Chunks chunks;
	unsigned offset = 0;
	unsigned pending = 0;
	unsigned tail = 0;
	bool complete = false;
};

class BitSink {
public:
	// Recording needs only the bit offset at each checkpoint. Replay retains the bytes as well.
	explicit BitSink(unsigned offset = 0) noexcept : pending_(offset) {}
	BitSink(std::atomic<std::uint64_t> *budget, unsigned offset) noexcept
		: budget_(budget), pending_(offset), measuring_(false)
	{
	}
	void put(unsigned value, unsigned width)
	{
		if (measuring_) {
			pending_ = (pending_ + width) % 8;
			return;
		}
		buffer_ |= value << pending_;
		pending_ += width;
		while (pending_ >= 8) {
			if (available_.empty() && !grow()) {
				return;
			}
			available_.front() = static_cast<std::byte>(buffer_ & 255U);
			available_ = available_.subspan(1);
			buffer_ >>= 8U;
			pending_ -= 8;
		}
	}
	bool align(unsigned padding);
	void append(Bytes data);
	bool failed() const noexcept { return failed_; }
	unsigned pending() const noexcept { return pending_; }
	void finish(Piece &piece);

private:
	bool grow();
	std::atomic<std::uint64_t> *budget_ = nullptr;
	Chunks chunks_;
	std::span<std::byte> available_;
	unsigned buffer_ = 0;
	unsigned pending_ = 0;
	bool measuring_ = true;
	bool failed_ = false;
};

bool write_block(BitSink &out, const Encoding &encoding, bool last, Bytes plain, std::span<const Token> tokens);

} // namespace weld::detail::deflate::coding
