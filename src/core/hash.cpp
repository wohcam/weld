#include <xxhash.h>

#include "core/hash.hpp"

#if WELD_HASH_AVX2
#include "core/cpu.hpp"
#include "core/hash_avx2.hpp"
#endif

#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <cstddef>
#include <cstring>
#include <span>
#endif

namespace weld::detail {
namespace {

Hash canonical(XXH128_hash_t value) noexcept
{
	XXH128_canonical_t bytes{};
	XXH128_canonicalFromHash(&bytes, value);
	Hash hash{};
	std::memcpy(hash.data(), bytes.digest, hash.size());
	return hash;
}

} // namespace

bool hash_uses_avx2() noexcept
{
#if WELD_HASH_AVX2
	static const bool kAvx2 = cpu_features().avx2;
	return kAvx2;
#else
	return false;
#endif
}

Hasher::Hasher() noexcept
{
	static_assert(sizeof(XXH3_state_t) <= sizeof(state_) && alignof(XXH3_state_t) <= alignof(Hasher));
	XXH3_128bits_reset(reinterpret_cast<XXH3_state_t *>(state_.data()));
}

void Hasher::update(std::span<const std::byte> data) noexcept
{
#if WELD_HASH_AVX2
	if (hash_uses_avx2()) {
		xxh3_128_update_avx2(state_.data(), data.data(), data.size());
		return;
	}
#endif
	XXH3_128bits_update(reinterpret_cast<XXH3_state_t *>(state_.data()), data.data(), data.size());
}

Hash Hasher::digest() const noexcept
{
	return canonical(XXH3_128bits_digest(reinterpret_cast<const XXH3_state_t *>(state_.data())));
}

Hash hash_of(std::span<const std::byte> data) noexcept
{
#if WELD_HASH_AVX2
	if (hash_uses_avx2()) {
		Hash hash{};
		xxh3_128_avx2(data.data(), data.size(), hash.data());
		return hash;
	}
#endif
	return hash_of_portable(data);
}

Hash hash_of_portable(std::span<const std::byte> data) noexcept
{
	return canonical(XXH3_128bits(data.data(), data.size()));
}

} // namespace weld::detail
