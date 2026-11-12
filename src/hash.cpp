#include <xxhash.h>

#include "hash.hpp"

#if WELD_HASH_AVX2
#include "hash_avx2.hpp"

#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <array>
#include <cstddef>
#include <cstdint>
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

#if WELD_HASH_AVX2
struct Registers {
	std::uint32_t eax = 0;
	std::uint32_t ebx = 0;
	std::uint32_t ecx = 0;
	std::uint32_t edx = 0;
};

Registers cpuid(std::uint32_t leaf) noexcept
{
	Registers registers;
#ifdef _MSC_VER
	std::array<int, 4> info{};
	__cpuidex(info.data(), static_cast<int>(leaf), 0);
	registers = {static_cast<std::uint32_t>(info[0]), static_cast<std::uint32_t>(info[1]),
		     static_cast<std::uint32_t>(info[2]), static_cast<std::uint32_t>(info[3])};
#else
	__cpuid_count(leaf, 0, registers.eax, registers.ebx, registers.ecx, registers.edx);
#endif
	return registers;
}

std::uint64_t xcr0() noexcept
{
#if defined(_MSC_VER) && !defined(__clang__)
	return _xgetbv(0);
#else
	std::uint32_t low = 0;
	std::uint32_t high = 0;
	__asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
	return (std::uint64_t{high} << 32U) | low;
#endif
}

// AVX2 needs the CPU's flag and a system that saves the YMM registers (XCR0 bits 1 and 2).
bool cpu_has_avx2() noexcept
{
	constexpr std::uint32_t kOsxsave = 1U << 27U;
	constexpr std::uint32_t kAvx = 1U << 28U;
	constexpr std::uint32_t kAvx2 = 1U << 5U;
	constexpr std::uint64_t kYmmState = 6;
	if (cpuid(0).eax < 7) {
		return false;
	}
	const std::uint32_t features = cpuid(1).ecx;
	if ((features & kOsxsave) == 0 || (features & kAvx) == 0 || (xcr0() & kYmmState) != kYmmState) {
		return false;
	}
	return (cpuid(7).ebx & kAvx2) != 0;
}
#endif

} // namespace

bool hash_uses_avx2() noexcept
{
#if WELD_HASH_AVX2
	static const bool kAvx2 = cpu_has_avx2();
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
