#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <span>
#endif

namespace weld::detail {

// Whether XXH3 runs its AVX2 build, which the CPU decides at run time. Both builds give the same hashes.
bool hash_uses_avx2() noexcept;

// Streaming XXH3-128.
class Hasher {
public:
	Hasher() noexcept;
	void update(std::span<const std::byte> data) noexcept;
	Hash digest() const noexcept;

private:
	alignas(64) std::array<std::byte, 640> state_{};
};

Hash hash_of(std::span<const std::byte> data) noexcept;
// hash_of through the build for any x86-64 CPU, whatever the CPU has.
Hash hash_of_portable(std::span<const std::byte> data) noexcept;

} // namespace weld::detail
