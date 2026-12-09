#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/patch.hpp>

#include "core/types.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#endif

namespace weld::detail {

class Workers;

// A file is hashed in leaves of this many bytes.
inline constexpr std::size_t kLeafSize = std::size_t{1} << 20;

// The digest of the leaf at index: BLAKE3 keyed for leaves over the index as 8 little-endian bytes and the leaf.
Hash leaf_digest(std::uint64_t index, std::span<const std::byte> leaf) noexcept;

// A chunk's hash: the first 16 bytes of BLAKE3 keyed for chunks over the chunk's index as 8 little-endian bytes and
// the bytes it produces.
using ChunkHash = std::array<std::byte, 16>;

class ChunkHasher {
public:
	explicit ChunkHasher(std::uint64_t index = 0) noexcept;
	void update(std::span<const std::byte> data) noexcept;
	ChunkHash digest() const noexcept;

private:
	alignas(64) std::array<std::byte, 1984> state_{};
};

ChunkHash chunk_hash(std::uint64_t index, std::span<const std::byte> chunk) noexcept;

// Folds the digests of a file's leaves, pushed in order, into the file's hash.
class HashTree {
public:
	void push(const Hash &leaf) noexcept;
	// The hash of a file of total bytes whose leaves were all pushed.
	Hash root(std::uint64_t total) const noexcept;

private:
	static constexpr std::size_t kMaxDepth = 64;
	std::array<Hash, kMaxDepth> subtrees_{};
	std::uint64_t mask_ = 0;
};

// The hash of a file given front to back in pieces of any size.
class Hasher {
public:
	Hasher() noexcept;
	void update(std::span<const std::byte> data) noexcept;
	Hash digest() const noexcept;

private:
	void start_leaf() noexcept;

	alignas(64) std::array<std::byte, 1984> leaf_{};
	HashTree tree_;
	std::uint64_t leaf_index_ = 0;
	std::size_t leaf_fill_ = 0;
	std::uint64_t total_ = 0;
};

// The hash of data, its leaves hashed on workers when there are any and more than one leaf. release, when given, gets
// each leaf once it is hashed.
Hash hash_of(std::span<const std::byte> data, Workers *workers = nullptr, Release release = nullptr);

} // namespace weld::detail
