#include <xxhash.h>

#include "hash.hpp"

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

Hasher::Hasher() noexcept
{
	static_assert(sizeof(XXH3_state_t) <= sizeof(state_) && alignof(XXH3_state_t) <= alignof(Hasher));
	XXH3_128bits_reset(reinterpret_cast<XXH3_state_t *>(state_.data()));
}

void Hasher::update(std::span<const std::byte> data) noexcept
{
	XXH3_128bits_update(reinterpret_cast<XXH3_state_t *>(state_.data()), data.data(), data.size());
}

Hash Hasher::digest() const noexcept
{
	return canonical(XXH3_128bits_digest(reinterpret_cast<const XXH3_state_t *>(state_.data())));
}

Hash hash_of(std::span<const std::byte> data) noexcept
{
	return canonical(XXH3_128bits(data.data(), data.size()));
}

} // namespace weld::detail
