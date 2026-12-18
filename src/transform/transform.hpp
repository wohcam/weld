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
#include <limits>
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
// Reads the plan after a transformed patch's header and checks that its streams lie inside old and new in order. Each
// stream is checked as it is read, and the plan is refused with kLimits before it holds more streams than limit allows
// besides old and new.
std::expected<TransformPlan, Error>
decode_plan(PatchInput &input, const Header &header,
	    std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) noexcept;

// The most threads that rebuild new's streams at once.
inline constexpr unsigned kRebuildThreads = 32;

// What apply holds for a transformed patch besides the inner patch's own needs: shared throughout, inner on top while
// the inner patch runs, and rebuild on top once it ended, while new's streams are rebuilt.
struct TransformMemory {
	std::uint64_t shared = 0;
	std::uint64_t inner = 0;
	std::uint64_t rebuild = 0;

	// The most held at once with an inner patch that needs inner_patch.
	std::uint64_t total(std::uint64_t inner_patch) const noexcept;
};
TransformMemory transform_memory(const Header &header, const TransformPlan &plan) noexcept;

// Bytes of each new stream's plaintext followed by deflate::kPadding zero bytes.
std::uint64_t window_size(const TransformPlan &plan) noexcept;

// Takes new' as the inner patch writes it, putting each new stream's plaintext into windows, in order and each
// followed by deflate::kPadding bytes it leaves alone, and what lies between the streams into new_data where new
// holds it.
class Spread {
public:
	Spread(const TransformPlan &plan, std::span<std::byte> windows, std::span<std::byte> new_data) noexcept
		: plan_(plan), windows_(windows), new_data_(new_data)
	{
	}
	// The next bytes of new'; false past its end.
	bool write(std::span<const std::byte> data) noexcept;
	// Whether all of new' came.
	bool done() const noexcept { return taken_ == plan_.new_plain_size; }

private:
	const TransformPlan &plan_;
	std::span<std::byte> windows_;
	std::span<std::byte> new_data_;
	std::uint64_t taken_ = 0;
	// The stream next or being written, its window's start and bytes written, and where new's next byte goes.
	std::size_t stream_ = 0;
	std::uint64_t window_ = 0;
	std::uint64_t in_stream_ = 0;
	std::uint64_t in_new_ = 0;
};

// Writes old with each old stream inflated in place into old_plain; false when a stream does not inflate to exactly
// its plain size from exactly its compressed bytes, or when stop is requested.
bool expand(std::span<const std::byte> old_data, const TransformPlan &plan, std::span<std::byte> old_plain,
	    Workers *workers = nullptr, const std::stop_token &stop = {});

// Reads each new stream's recipe, in order: fails with kUnsupported at the first that names a baseline this reader does
// not know, or with kInvalidPatch at a malformed one before it.
std::expected<void, ErrorCode> check_recipes(const TransformPlan &plan, std::span<const std::byte> recipes);

// Deflates each new stream's plaintext in windows, as a Spread leaves them, by its recipe into its place in new_data.
// Fails with kUnsupported at the first stream whose recipe names a baseline this reader does not know, else with
// kInvalidPatch when a recipe does not make exactly the stream's compressed size, or with kCancelled when stop is
// requested.
std::expected<void, ErrorCode> contract(std::span<const std::byte> windows, const TransformPlan &plan,
					std::span<const std::byte> recipes, std::span<std::byte> new_data,
					Workers *workers = nullptr, const std::stop_token &stop = {});

// A raw DEFLATE stream that a zip member or a gzip member holds: where it starts, its bytes, and the bytes it inflates
// to.
struct FoundStream {
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
	std::uint64_t plain = 0;
};

// Where the DEFLATE stream of each zip or gzip member header inside data would start, in order.
std::vector<std::uint64_t> stream_starts(std::span<const std::byte> data, Workers *workers = nullptr);

// The streams of the zip and gzip members inside data, in order, none inside another, each of at most max_plain
// bytes. Each stream is let go once it is parsed. Once stop is requested, it inflates no more streams and the list is
// incomplete.
std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::uint64_t max_plain,
				      Workers *workers = nullptr, const std::stop_token &stop = {});

// As above, using the result of stream_starts for this file.
std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::span<const std::uint64_t> starts,
				      std::uint64_t max_plain, Workers *workers, const std::stop_token &stop);

} // namespace weld::detail
