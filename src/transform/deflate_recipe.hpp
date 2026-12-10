#pragma once

#include "transform/deflate.hpp"
#include "transform/deflate_codes.hpp"

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <optional>
#include <vector>
#endif

namespace weld::detail::deflate::recipe {

constexpr std::uint64_t kPlainLimit = std::uint64_t{1} << 31U;
enum class Boundary : std::uint8_t { kNatural, kTokens, kBytes, kFinal };
enum class Method : std::uint8_t { kPredicted, kFixed, kDynamic, kStored };

struct Override {
	Boundary boundary = Boundary::kNatural;
	Method method = Method::kPredicted;
	std::uint64_t count = 0;
	coding::Header header;

	bool counted() const noexcept { return boundary == Boundary::kTokens || boundary == Boundary::kBytes; }
};

struct Checkpoint {
	std::uint32_t position = 0;
	std::uint32_t block_start = 0;
	std::uint32_t inserted = 0;
	bool pending = false;
	unsigned length = 2;
	std::uint32_t source = 0;
	std::uint64_t base = 0;
	unsigned bit = 0;
	std::uint64_t emissions = 0;
	std::uint64_t blocks = 0;
	friend bool operator==(const Checkpoint &, const Checkpoint &) = default;
};

template<class Value> struct Change {
	std::uint64_t at;
	Value value;
};

struct Recipe {
	int level = 0;
	std::vector<Change<Token>> tokens;
	std::vector<Change<Override>> blocks;
	unsigned tail = 0;
	std::vector<Checkpoint> checkpoints;
};

std::vector<std::byte> encode(const Recipe &recipe);
std::optional<Recipe> decode(coding::Bytes bytes, std::uint64_t size, bool &reserved);

} // namespace weld::detail::deflate::recipe
