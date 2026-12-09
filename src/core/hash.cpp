#include <blake3.h>

#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"

#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#endif

namespace weld::detail {
namespace {

struct Keys {
	blake3_hasher leaf{};
	blake3_hasher node{};
	blake3_hasher root{};
	blake3_hasher chunk{};

	Keys() noexcept
	{
		blake3_hasher_init_derive_key(&chunk, "weld v1 blake3 chunk");
		blake3_hasher_init_derive_key(&leaf, "weld v1 blake3 leaf");
		blake3_hasher_init_derive_key(&node, "weld v1 blake3 node");
		blake3_hasher_init_derive_key(&root, "weld v1 blake3 root");
	}
};

const Keys &keys() noexcept
{
	static const Keys kKeys;
	return kKeys;
}

std::array<std::byte, 8> le64(std::uint64_t value) noexcept
{
	std::array<std::byte, 8> bytes{};
	for (std::size_t i = 0; i < bytes.size(); ++i) {
		bytes[i] = static_cast<std::byte>(value >> (8 * i));
	}
	return bytes;
}

Hash finish(const blake3_hasher &hasher) noexcept
{
	Hash out{};
	blake3_hasher_finalize(&hasher, reinterpret_cast<std::uint8_t *>(out.data()), out.size());
	return out;
}

Hash node(const Hash &left, const Hash &right) noexcept
{
	blake3_hasher hasher = keys().node;
	blake3_hasher_update(&hasher, left.data(), left.size());
	blake3_hasher_update(&hasher, right.data(), right.size());
	return finish(hasher);
}

blake3_hasher &state(std::array<std::byte, 1984> &storage) noexcept
{
	static_assert(sizeof(blake3_hasher) <= 1984 && alignof(blake3_hasher) <= 64);
	return *reinterpret_cast<blake3_hasher *>(storage.data());
}

const blake3_hasher &state(const std::array<std::byte, 1984> &storage) noexcept
{
	return *reinterpret_cast<const blake3_hasher *>(storage.data());
}

} // namespace

Hash leaf_digest(std::uint64_t index, std::span<const std::byte> leaf) noexcept
{
	blake3_hasher hasher = keys().leaf;
	const std::array<std::byte, 8> prefix = le64(index);
	blake3_hasher_update(&hasher, prefix.data(), prefix.size());
	blake3_hasher_update(&hasher, leaf.data(), leaf.size());
	return finish(hasher);
}

ChunkHasher::ChunkHasher(std::uint64_t index) noexcept
{
	state(state_) = keys().chunk;
	const std::array<std::byte, 8> prefix = le64(index);
	blake3_hasher_update(&state(state_), prefix.data(), prefix.size());
}

void ChunkHasher::update(std::span<const std::byte> data) noexcept
{
	blake3_hasher_update(&state(state_), data.data(), data.size());
}

ChunkHash ChunkHasher::digest() const noexcept
{
	ChunkHash out{};
	blake3_hasher_finalize(&state(state_), reinterpret_cast<std::uint8_t *>(out.data()), out.size());
	return out;
}

ChunkHash chunk_hash(std::uint64_t index, std::span<const std::byte> chunk) noexcept
{
	ChunkHasher hasher(index);
	hasher.update(chunk);
	return hasher.digest();
}

void HashTree::push(const Hash &leaf) noexcept
{
	Hash carry = leaf;
	std::size_t depth = 0;
	for (; (mask_ & (std::uint64_t{1} << depth)) != 0; ++depth) {
		carry = node(subtrees_[depth], carry);
		mask_ &= ~(std::uint64_t{1} << depth);
	}
	subtrees_[depth] = carry;
	mask_ |= std::uint64_t{1} << depth;
}

Hash HashTree::root(std::uint64_t total) const noexcept
{
	if (mask_ == 1) {
		return subtrees_[0];
	}
	std::uint64_t remaining = mask_;
	Hash top = subtrees_[static_cast<std::size_t>(std::countr_zero(remaining))];
	remaining &= remaining - 1;
	for (; remaining != 0; remaining &= remaining - 1) {
		top = node(subtrees_[static_cast<std::size_t>(std::countr_zero(remaining))], top);
	}
	blake3_hasher hasher = keys().root;
	blake3_hasher_update(&hasher, top.data(), top.size());
	const std::array<std::byte, 8> suffix = le64(total);
	blake3_hasher_update(&hasher, suffix.data(), suffix.size());
	return finish(hasher);
}

Hasher::Hasher() noexcept
{
	start_leaf();
}

void Hasher::start_leaf() noexcept
{
	state(leaf_) = keys().leaf;
	const std::array<std::byte, 8> prefix = le64(leaf_index_);
	blake3_hasher_update(&state(leaf_), prefix.data(), prefix.size());
	leaf_fill_ = 0;
}

// A full leaf is pushed only once a byte past it arrives, so a file of exactly one leaf stays one leaf.
void Hasher::update(std::span<const std::byte> data) noexcept
{
	while (!data.empty()) {
		if (leaf_fill_ == kLeafSize) {
			tree_.push(finish(state(leaf_)));
			++leaf_index_;
			start_leaf();
		}
		const std::size_t take = std::min(kLeafSize - leaf_fill_, data.size());
		blake3_hasher_update(&state(leaf_), data.data(), take);
		leaf_fill_ += take;
		total_ += take;
		data = data.subspan(take);
	}
}

Hash Hasher::digest() const noexcept
{
	HashTree tree = tree_;
	tree.push(finish(state(leaf_)));
	return tree.root(total_);
}

Hash hash_of(std::span<const std::byte> data, Workers *workers, Release release)
{
	const std::size_t leaves = std::max<std::size_t>(1, (data.size() + kLeafSize - 1) / kLeafSize);
	const auto leaf = [&](std::size_t i) {
		const std::size_t at = i * kLeafSize;
		const std::span<const std::byte> bytes = data.subspan(at, std::min(kLeafSize, data.size() - at));
		const Hash digest = leaf_digest(i, bytes);
		if (release != nullptr) {
			release(bytes);
		}
		return digest;
	};
	HashTree tree;
	if (workers == nullptr || workers->count() == 1 || leaves == 1) {
		for (std::size_t i = 0; i < leaves; ++i) {
			tree.push(leaf(i));
		}
		return tree.root(data.size());
	}
	std::vector<Hash> digests(leaves);
	workers->run(leaves, [&](std::size_t i) { digests[i] = leaf(i); });
	for (const Hash &digest : digests) {
		tree.push(digest);
	}
	return tree.root(data.size());
}

} // namespace weld::detail
