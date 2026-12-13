#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>

#include "format/format.hpp"
#include "transform/deflate.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <stop_token>
#include <vector>
#endif

namespace weld::detail {

class Workers;

// The rules a transformed patch's recipes are written for.
inline constexpr std::uint64_t kTransformRules = 1;

// A raw DEFLATE stream of compressed bytes at offset in old, inflated to plain bytes in place before the copies read
// old.
struct OldStream {
	std::uint64_t offset = 0;
	std::uint64_t compressed = 0;
	std::uint64_t plain = 0;

	friend bool operator==(const OldStream &, const OldStream &) = default;
};

// A raw DEFLATE stream of compressed bytes at offset in new, which the inner patch rebuilds as plain bytes and a
// recipe of recipe bytes deflates.
struct NewStream {
	std::uint64_t offset = 0;
	std::uint64_t compressed = 0;
	std::uint64_t plain = 0;
	std::uint64_t recipe = 0;

	friend bool operator==(const NewStream &, const NewStream &) = default;
};

struct TransformPlan {
	std::uint64_t rules = kTransformRules;
	std::uint64_t window_log = kMinWindowLog;
	std::vector<OldStream> olds;
	std::vector<NewStream> news;
	Frame recipe_frame;
	// Derived when decoded: the recipes' bytes, and old and new with their streams inflated.
	std::uint64_t recipe_size = 0;
	std::uint64_t old_plain_size = 0;
	std::uint64_t new_plain_size = 0;
};

// Appends the plan, up to the recipe frame's bytes.
void encode_plan(const TransformPlan &plan, std::vector<std::byte> &out);
// Reads the plan after a transformed patch's header and checks that its streams lie inside old and new in order.
std::expected<TransformPlan, Error> decode_plan(PatchInput &input, const Header &header) noexcept;

// What apply holds for a transformed patch besides the inner patch's own needs.
std::uint64_t transform_memory(const Header &header, const TransformPlan &plan) noexcept;

// Writes old with each old stream inflated in place into old_plain; false when a stream does not inflate to exactly
// its plain size from exactly its compressed bytes, or when stop is requested.
bool expand(std::span<const std::byte> old_data, const TransformPlan &plan, std::span<std::byte> old_plain,
	    Workers *workers = nullptr, const std::stop_token &stop = {});

// Writes new_plain with each new stream deflated in place by its recipe into new_data. Fails with kUnsupported at
// the first stream whose recipe names a baseline this reader does not know, else with kInvalidPatch when a recipe does
// not make exactly the stream's compressed size, or with kCancelled when stop is requested.
std::expected<void, ErrorCode> contract(std::span<const std::byte> new_plain, const TransformPlan &plan,
					std::span<const std::byte> recipes, std::span<std::byte> new_data,
					Workers *workers = nullptr, const std::stop_token &stop = {});

// A raw DEFLATE stream that a zip member or a gzip member holds, taken apart.
struct FoundStream {
	std::uint64_t offset = 0;
	deflate::Stream stream;
};

// Where the DEFLATE stream of each zip or gzip member header inside data would start, in order.
std::vector<std::uint64_t> stream_starts(std::span<const std::byte> data, Workers *workers = nullptr);

// The streams of the zip and gzip members inside data, in order, none inside another, each of at most max_plain
// bytes. Once stop is requested, it inflates no more streams and the list is incomplete.
std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::uint64_t max_plain,
				      Workers *workers = nullptr, const std::stop_token &stop = {});

} // namespace weld::detail
