#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string_view>
#include <vector>

namespace weld_test {

using Bytes = std::vector<std::byte>;

inline Bytes from_string(std::string_view text)
{
	Bytes bytes(text.size());
	std::ranges::transform(text, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

inline Bytes random_bytes(std::size_t size, std::uint32_t seed, unsigned alphabet = 256)
{
	std::mt19937 rng(seed);
	// std::uniform_int_distribution draws differently in libc++, which would give its builds other data. This is the
	// multiply-and-reject draw that libstdc++ and the Microsoft STL make for it.
	const std::uint32_t threshold = (0U - alphabet) % alphabet;
	Bytes bytes(size);
	for (std::byte &b : bytes) {
		std::uint64_t product = 0;
		do {
			product = std::uint64_t{static_cast<std::uint32_t>(rng())} * alphabet;
		} while (static_cast<std::uint32_t>(product) < threshold);
		b = static_cast<std::byte>(product >> 32U);
	}
	return bytes;
}

// Applies random block edits to a copy of old: inserts, deletes, replaces, moves and sparse byte changes.
inline Bytes mutate(const Bytes &old_data, std::uint32_t seed, int edits = 8)
{
	std::mt19937 rng(seed);
	Bytes data = old_data;
	const auto pick = [&](std::size_t limit) {
		return limit == 0 ? std::size_t{0} : rng() % limit;
	};
	for (int edit = 0; edit < edits; ++edit) {
		const std::size_t at = pick(data.size() + 1);
		const std::size_t length = 1 + pick(std::max<std::size_t>(data.size() / 16, 1));
		const auto offset = [](std::size_t i) {
			return static_cast<std::ptrdiff_t>(i);
		};
		switch (rng() % 5) {
		case 0: {
			const Bytes block = random_bytes(length, static_cast<std::uint32_t>(rng()));
			data.insert(data.begin() + offset(at), block.begin(), block.end());
			break;
		}
		case 1: {
			const std::size_t end = std::min(data.size(), at + length);
			data.erase(data.begin() + offset(at), data.begin() + offset(end));
			break;
		}
		case 2: {
			const std::size_t end = std::min(data.size(), at + length);
			const Bytes block = random_bytes(end - at, static_cast<std::uint32_t>(rng()));
			std::ranges::copy(block, data.begin() + offset(at));
			break;
		}
		case 3: {
			const std::size_t end = std::min(data.size(), at + length);
			const Bytes block(data.begin() + offset(at), data.begin() + offset(end));
			data.erase(data.begin() + offset(at), data.begin() + offset(end));
			const std::size_t to = pick(data.size() + 1);
			data.insert(data.begin() + offset(to), block.begin(), block.end());
			break;
		}
		default:
			for (std::size_t i = at; i < data.size() && i < at + (length * 4); i += 1 + pick(16)) {
				data[i] = static_cast<std::byte>(static_cast<unsigned>(data[i]) + 1 + pick(3));
			}
			break;
		}
	}
	return data;
}

} // namespace weld_test
