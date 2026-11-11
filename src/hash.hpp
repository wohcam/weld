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

} // namespace weld::detail
