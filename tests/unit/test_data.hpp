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
	std::uniform_int_distribution<unsigned> dist(0, alphabet - 1);
	Bytes bytes(size);
	for (std::byte &b : bytes) {
		b = static_cast<std::byte>(dist(rng));
	}
	return bytes;
}

} // namespace weld_test
