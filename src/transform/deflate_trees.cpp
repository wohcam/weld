#include "transform/deflate_codes.hpp"

#include "transform/deflate.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#endif

namespace weld::detail::deflate::coding {
namespace {

// A heap ordered by frequency and then depth. The right child wins ties, but an equal parent stays
// put. This tie order affects the encoded lengths even when all candidate trees have the same cost.
class HuffmanTree {
public:
	std::span<const std::uint8_t> build(std::span<const std::uint16_t> weights, unsigned limit) noexcept
	{
		size_ = 0;
		used_ = 0;
		std::size_t extent = 0;
		for (unsigned i = 0; i < weights.size(); ++i) {
			lengths_[i] = 0;
			if (weights[i] != 0) {
				extent = i + 1;
				nodes_[i] = {weights[i], 0, 0};
				heap_[size_++] = i;
			}
		}
		while (size_ < 2) {
			const auto symbol = extent < 3 ? static_cast<unsigned>(extent++) : 0U;
			nodes_[symbol] = {1, 0, 0};
			heap_[size_++] = symbol;
		}
		for (unsigned i = size_ / 2; i > 0; --i) {
			sink(i - 1);
		}
		auto parent = static_cast<unsigned>(weights.size());
		while (size_ > 1) {
			const auto left = heap_[0];
			heap_[0] = heap_[--size_];
			sink(0);
			const auto right = heap_[0];
			order_[used_++] = left;
			order_[used_++] = right;
			nodes_[left].parent = parent;
			nodes_[right].parent = parent;
			nodes_[parent] = {static_cast<std::uint16_t>(nodes_[left].weight + nodes_[right].weight),
					  1 + std::max(nodes_[left].depth, nodes_[right].depth), 0};
			heap_[0] = parent++;
			sink(0);
		}
		lengths_[heap_[0]] = 0;
		assign(extent, limit);
		return std::span(lengths_).first(extent);
	}

private:
	struct Node {
		std::uint16_t weight;
		unsigned depth;
		unsigned parent;
		bool precedes(const Node &other) const noexcept
		{
			return weight < other.weight || (weight == other.weight && depth <= other.depth);
		}
	};

	void sink(unsigned pos) noexcept
	{
		const auto root = heap_[pos];
		while (pos < size_ / 2) {
			unsigned child = (2 * pos) + 1;
			if (child + 1 < size_ && nodes_[heap_[child + 1]].precedes(nodes_[heap_[child]])) {
				++child;
			}
			if (nodes_[root].precedes(nodes_[heap_[child]])) {
				break;
			}
			heap_[pos] = heap_[child];
			pos = child;
		}
		heap_[pos] = root;
	}

	void assign(std::size_t extent, unsigned limit) noexcept
	{
		std::array<unsigned, kMaxBits + 1> counts{};
		int excess = 0;
		for (unsigned i = used_; i > 0; --i) {
			const auto index = order_[i - 1];
			unsigned width = 1U + lengths_[nodes_[index].parent];
			if (width > limit) {
				width = limit;
				++excess;
			}
			lengths_[index] = static_cast<std::uint8_t>(width);
			if (index < extent) {
				++counts[width];
			}
		}
		if (excess == 0) {
			return;
		}
		// Split a shorter leaf into two and remove one at the limit. Reassign the new lengths
		// in heap removal order, longest first.
		while (excess > 0) {
			unsigned width = limit - 1;
			while (counts[width] == 0) {
				--width;
			}
			--counts[width];
			counts[width + 1] += 2;
			--counts[limit];
			excess -= 2;
		}
		unsigned width = limit;
		for (unsigned i = 0; i < used_; ++i) {
			const auto index = order_[i];
			if (index < extent) {
				while (counts[width] == 0) {
					--width;
				}
				lengths_[index] = static_cast<std::uint8_t>(width);
				--counts[width];
			}
		}
	}
	std::array<Node, std::size_t{2} * kLiterals> nodes_{};
	std::array<unsigned, kLiterals> heap_{};
	std::array<unsigned, std::size_t{2} * kLiterals> order_{};
	std::array<std::uint8_t, std::size_t{2} * kLiterals> lengths_{};
	unsigned size_ = 0;
	unsigned used_ = 0;
};

struct LengthRuns {
	std::array<std::uint16_t, kLengths> counts{};
	Header numbers;

	void emit(unsigned symbol, unsigned extra = 0)
	{
		++counts[symbol];
		numbers.push_back(static_cast<std::uint8_t>(symbol));
		if (symbol >= 16) {
			numbers.push_back(static_cast<std::uint8_t>(extra));
		}
	}

	void append(std::span<const std::uint8_t> lengths)
	{
		while (!lengths.empty()) {
			const auto value = lengths.front();
			unsigned count = 1;
			while (count < lengths.size() && lengths[count] == value) {
				++count;
			}
			lengths = lengths.subspan(count);
			if (value != 0) {
				emit(value);
				--count;
			}
			while (count >= 3) {
				const auto repeat = std::min(count, value == 0 ? 138U : 6U);
				if (value != 0) {
					emit(16, repeat - 3);
				} else if (repeat <= 10) {
					emit(17, repeat - 3);
				} else {
					emit(18, repeat - 11);
				}
				count -= repeat;
			}
			for (unsigned i = 0; i < count; ++i) {
				emit(value);
			}
		}
	}
};

} // namespace

Encoding predict(Frequencies &counts, std::size_t length, bool can_store)
{
	counts.literals[kEnd] = 1;
	HuffmanTree tree;
	LengthRuns runs;
	const auto literals = tree.build(counts.literals, kMaxBits);
	const auto literal_count = literals.size();
	runs.append(literals);
	std::uint64_t fixed = 0;
	std::uint64_t dynamic = 14;
	for (std::size_t i = 0; i < literal_count; ++i) {
		const auto extra = i > kEnd ? kLength[i - 257].bits : 0;
		fixed += std::uint64_t{counts.literals[i]} * (kFixedLengths[i] + extra);
		dynamic += std::uint64_t{counts.literals[i]} * (literals[i] + extra);
	}
	const auto distances = tree.build(counts.distances, kMaxBits);
	const auto distance_count = distances.size();
	runs.append(distances);
	for (std::size_t i = 0; i < distance_count; ++i) {
		fixed += std::uint64_t{counts.distances[i]} * (5 + kDistance[i].bits);
		dynamic += std::uint64_t{counts.distances[i]} * (distances[i] + kDistance[i].bits);
	}
	const auto meta = tree.build(runs.counts, 7);
	std::array<std::uint8_t, kLengths> ordered{};
	std::size_t used = 4;
	for (std::size_t i = 0; i < kLengths; ++i) {
		const auto symbol = kOrder[i];
		if (symbol < meta.size() && meta[symbol] != 0) {
			ordered[i] = meta[symbol];
			used = std::max(used, i + 1);
			dynamic += std::uint64_t{runs.counts[symbol]} * (meta[symbol] + repeat_bits(symbol));
		}
	}
	dynamic += 3 * used;
	// Include the three block bits and round each alternative up to whole bytes before comparing.
	const auto fixed_bytes = (fixed + 10) / 8;
	const auto dynamic_bytes = (dynamic + 10) / 8;
	if (can_store && length + 4 <= std::min(fixed_bytes, dynamic_bytes)) {
		return {kStored, {}};
	}
	if (fixed_bytes <= dynamic_bytes) {
		return {kFixed, {}};
	}
	Header header;
	header.reserve(3 + used + runs.numbers.size());
	header.push_back(static_cast<std::uint8_t>(literal_count - 257));
	header.push_back(static_cast<std::uint8_t>(distance_count - 1));
	header.push_back(static_cast<std::uint8_t>(used - 4));
	header.insert(header.end(), ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(used));
	header.insert(header.end(), runs.numbers.begin(), runs.numbers.end());
	return {kDynamic, std::move(header)};
}

} // namespace weld::detail::deflate::coding
