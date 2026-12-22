#pragma once

#include "core/parallel.hpp"

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <span>
#endif

namespace weld::detail {

// Each parallel lane queues at most this many bucket/suffix pairs between barriers.
inline constexpr std::size_t kSuffixBatch = 49152;
// Each parallel lane splits groups of at most this many equal substrings, with two indexes and 8 bytes for each member.
inline constexpr std::size_t kMaxTies = std::size_t{1} << 18U;

// sa.size() must equal text.size(), which must not exceed the largest signed value of Index's width.
template<class Index> void build_suffix_array(std::span<const std::byte> text, std::span<Index> sa);

extern template void build_suffix_array<std::uint32_t>(std::span<const std::byte>, std::span<std::uint32_t>);
extern template void build_suffix_array<std::uint64_t>(std::span<const std::byte>, std::span<std::uint64_t>);

// The same suffix array, built on the workers' threads (capped by max_threads when non-zero).
template<class Index>
void build_suffix_array(std::span<const std::byte> text, std::span<Index> sa, Workers &workers,
			unsigned max_threads = 0);

extern template void build_suffix_array<std::uint32_t>(std::span<const std::byte>, std::span<std::uint32_t>, Workers &,
						       unsigned);
extern template void build_suffix_array<std::uint64_t>(std::span<const std::byte>, std::span<std::uint64_t>, Workers &,
						       unsigned);

} // namespace weld::detail
