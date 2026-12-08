#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "test_data.hpp"

#include <weld/patch.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <string_view>
#include <utility>

namespace {

weld::Hash from_hex(std::string_view text)
{
	weld::Hash hash{};
	for (std::size_t i = 0; i < hash.size(); ++i) {
		const auto digit = [&](std::size_t at) {
			const char c = text[at];
			return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
		};
		hash[i] = static_cast<std::byte>((digit(2 * i) << 4U) | digit((2 * i) + 1));
	}
	return hash;
}

weld_test::Bytes pattern(std::size_t size)
{
	weld_test::Bytes data(size);
	for (std::size_t i = 0; i < size; ++i) {
		data[i] = static_cast<std::byte>(((i * 7) + (i >> 11)) & 0xFF);
	}
	return data;
}

// Worked out by a separate implementation of the construction from the BLAKE3 reference library.
TEST(Hash, MatchesTheReferenceConstruction)
{
	const std::pair<std::size_t, std::string_view> answers[] = {
		{0, "b1e63380c339ed839cbcb76cb9d5d0a99c3cee7f5d3836a462b619654ef25cc4"},
		{1, "ef9109ea3571f2ed6fec1ede3cfc47d00d325eadc1cda32e3dc41873401ce16b"},
		{1048576, "ceb425e222013fe9e1b08dfa1f0b58900f14793c72804e99a7bc65ca683e2bf3"},
		{1048577, "43172d2ae158ed20142d403d419ac89fa6082ff22ecbcc14cf7f911371948fc3"},
		{3145765, "6942900b255c188a8507399d0f274ce7234739d4124c7e3808958062eac4fe6a"},
		{5242880, "9b0e017cb07cd7e473e840d2bc825acc9acc9ea0273120db94d1a448414c3436"},
		{7340032, "2b7b1bcb164822f110ae9fc9fb4d81eb56a2049b8b5bec1157efd1b699187266"},
	};
	const weld_test::Bytes data = pattern(7340032);
	for (const auto &[size, hex] : answers) {
		const std::span<const std::byte> part(data.data(), size);
		EXPECT_EQ(weld::detail::hash_of(part), from_hex(hex)) << size;
		weld::detail::Hasher hasher;
		hasher.update(part);
		EXPECT_EQ(hasher.digest(), from_hex(hex)) << size;
	}
}

TEST(Hash, StreamingAndThreadsGiveTheSameHash)
{
	constexpr std::size_t kLeaf = weld::detail::kLeafSize;
	const weld_test::Bytes data = weld_test::random_bytes((17 * kLeaf) + 3, 9);
	for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{4096}, kLeaf, kLeaf + 1, 8 * kLeaf,
				       17 * kLeaf, data.size()}) {
		const std::span<const std::byte> part(data.data(), size);
		const weld::Hash expected = weld::detail::hash_of(part);
		for (const unsigned threads : {1U, 2U, 3U, 4U, 8U, 20U}) {
			weld::detail::Workers workers(threads);
			EXPECT_EQ(weld::detail::hash_of(part, &workers), expected) << size << " " << threads;
		}
		weld::detail::Hasher primes;
		for (std::size_t at = 0; at < size;) {
			const std::size_t piece = std::min<std::size_t>(size - at, 4093);
			primes.update(part.subspan(at, piece));
			at += piece;
		}
		EXPECT_EQ(primes.digest(), expected) << size;
		if (size <= kLeaf + 1) {
			weld::detail::Hasher bytes;
			for (std::size_t at = 0; at < size; ++at) {
				bytes.update(part.subspan(at, 1));
			}
			EXPECT_EQ(bytes.digest(), expected) << size;
		}
		weld::detail::Hasher varied;
		for (std::size_t at = 0; at < size;) {
			const std::size_t piece =
				std::min<std::size_t>(size - at, 1 + (((at * 7919) + size) % 3'000'000));
			varied.update(part.subspan(at, piece));
			at += piece;
		}
		EXPECT_EQ(varied.digest(), expected) << size;
	}
}

} // namespace
