#include "hash.hpp"
#include "test_data.hpp"

#include <weld/patch.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <span>

namespace {

// On a CPU with AVX2, hash_of and Hasher run the AVX2 build and hash_of_portable the other one.
TEST(Hash, EveryBuildGivesTheSameHash)
{
	RecordProperty("avx2", weld::detail::hash_uses_avx2() ? "yes" : "no");
	const weld_test::Bytes data = weld_test::random_bytes(3'000'000, 9);
	for (const std::size_t size : {0U, 1U, 16U, 17U, 128U, 129U, 240U, 241U, 1023U, 1024U, 1025U, 4096U, 65536U,
				       1'000'003U, 3'000'000U}) {
		const std::span<const std::byte> part(data.data(), size);
		const weld::Hash expected = weld::detail::hash_of_portable(part);
		EXPECT_EQ(weld::detail::hash_of(part), expected) << size;
		weld::detail::Hasher hasher;
		for (std::size_t at = 0; at < size;) {
			const std::size_t piece = std::min<std::size_t>(size - at, 1 + (((at * 7919) + size) % 70000));
			hasher.update(part.subspan(at, piece));
			at += piece;
		}
		EXPECT_EQ(hasher.digest(), expected) << size;
	}
}

} // namespace
