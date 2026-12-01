#include <xxhash.h>

#include "core/hash_avx2.hpp"

#include <cstring>

namespace weld::detail {

void xxh3_128_update_avx2(void *state, const void *data, decltype(sizeof(int)) size) noexcept
{
	XXH3_128bits_update(static_cast<XXH3_state_t *>(state), data, size);
}

void xxh3_128_avx2(const void *data, decltype(sizeof(int)) size, void *canonical) noexcept
{
	XXH128_canonical_t bytes{};
	XXH128_canonicalFromHash(&bytes, XXH3_128bits(data, size));
	std::memcpy(canonical, bytes.digest, sizeof bytes.digest);
}

} // namespace weld::detail
