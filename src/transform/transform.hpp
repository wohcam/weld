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
#include <memory>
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
// stream is checked as it is read, and the plan is refused with kLimits before it holds more streams and old streams'
// plaintext than limit allows.
std::expected<TransformPlan, Error>
decode_plan(PatchInput &input, const Header &header,
	    std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) noexcept;

// The most threads that rebuild new's streams at once.
inline constexpr unsigned kRebuildThreads = 32;
// The most a Contractor holds for the streams it has yet to write, unless one stream takes more, and for the bytes of
// new between them. Streams waiting behind a long one keep the threads busy, so the first is larger.
inline constexpr std::uint64_t kPendingBytes = std::uint64_t{256} << 20;
inline constexpr std::uint64_t kBetweenBytes = std::uint64_t{64} << 20;
// The pieces apply reads old in to check its hash.
inline constexpr std::size_t kOldPiece = std::size_t{1} << 20;

// What apply holds for a transformed patch besides the inner patch's own needs: shared throughout, setup on top while
// it reads the recipes and inflates old's streams, and inner on top while the inner patch runs and new's streams are
// rebuilt.
struct TransformMemory {
	std::uint64_t shared = 0;
	std::uint64_t setup = 0;
	std::uint64_t inner = 0;

	// The most held at once with an inner patch that needs inner_patch.
	std::uint64_t total(std::uint64_t inner_patch) const noexcept;
};
TransformMemory transform_memory(const Header &header, const TransformPlan &plan) noexcept;

// What a Contractor holds for a new stream until it is written: its plaintext with deflate::kPadding bytes, the bytes
// rebuilt from it and its parsed recipe.
std::uint64_t pending_size(const NewStream &s) noexcept;

// Writes old with each old stream inflated in place into old_plain; false when a stream does not inflate to exactly
// its plain size from exactly its compressed bytes, or when stop is requested.
bool expand(std::span<const std::byte> old_data, const TransformPlan &plan, std::span<std::byte> old_plain,
	    Workers *workers = nullptr, const std::stop_token &stop = {});

// Inflates each old stream into plains, one after another: from memory when it holds old, else read through
// old_file. Fails with kIo when a read fails, kOldMismatch when a stream does not inflate to exactly its plain size
// from exactly its compressed bytes, and kCancelled when stop is requested.
std::expected<void, ErrorCode> inflate_olds(const TransformPlan &plan, OldReader old_file,
					    const std::span<const std::byte> *memory, std::span<std::byte> plains,
					    Workers *workers = nullptr, const std::stop_token &stop = {});

// old' as an inner patch reads it: the bytes between old's streams read through old_file, and each stream's
// plaintext from plains, where inflate_olds put it.
class InflatedOld {
public:
	InflatedOld(const TransformPlan &plan, OldReader old_file, std::span<const std::byte> plains);
	std::uint64_t size() const noexcept { return plan_.old_plain_size; }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const noexcept;

private:
	const TransformPlan &plan_;
	OldReader old_file_;
	std::span<const std::byte> plains_;
	// Where each stream starts in old' and its plaintext in plains.
	std::vector<std::uint64_t> starts_;
	std::vector<std::uint64_t> plain_at_;
};

// Reads each new stream's recipe, in order: fails with kUnsupported at the first that names a baseline this reader does
// not know, or with kInvalidPatch at a malformed one before it.
std::expected<void, ErrorCode> check_recipes(const TransformPlan &plan, std::span<const std::byte> recipes);

// Takes new' as an inner patch writes it and writes new to out in order: the bytes between new's streams, and each
// new stream once its recipe has rebuilt it from its plaintext. The streams' pieces are rebuilt on the workers while
// new' keeps coming. A stream counts its pending_size until its pieces ran and the bytes it rebuilt until it is
// written; the streams not yet written stay within pending bytes, or one stream's pending_size when that is more, and
// the bytes between streams held meanwhile within between bytes.
class Contractor {
public:
	Contractor(const TransformPlan &plan, std::span<const std::byte> recipes, Writer out,
		   Workers *workers = nullptr, std::stop_token stop = {}, std::uint64_t pending = kPendingBytes,
		   std::uint64_t between = kBetweenBytes);
	Contractor(const Contractor &) = delete;
	Contractor &operator=(const Contractor &) = delete;
	~Contractor();

	// The next bytes of new'; false at an error.
	bool write(std::span<const std::byte> data) noexcept;
	// Writes what is held; false at an error, which is kInvalidPatch when new' did not all come.
	bool finish() noexcept;
	// After a failure: kUnsupported for a recipe that names a baseline this reader does not know, kInvalidPatch for
	// one that does not rebuild its stream exactly or for new' that does not fit the plan, kIo when out fails,
	// kCancelled when stop is requested, or kOutOfMemory.
	bool failed() const noexcept { return detail_ != nullptr; }
	ErrorCode error() const noexcept { return error_; }
	const char *detail() const noexcept { return detail_; }

private:
	struct Entry;
	struct Pending;

	bool fail(ErrorCode code, const char *detail) noexcept;
	bool emit(std::span<const std::byte> data) noexcept;
	bool between(std::span<const std::byte> data);
	// Takes a stream on whose plaintext follows.
	bool open(std::size_t stream);
	// Hands over the pieces of the open stream whose plaintext is there.
	void offer();
	// Ends the open stream, all of whose plaintext is there.
	bool submit();
	// Lets go of a stream's window and recipe once its pieces ran.
	void rebuilt(Entry &entry) noexcept;
	// Waits until the streams not yet written leave size bytes, writing what it can meanwhile, and takes them.
	bool room(std::uint64_t size);
	// Writes the streams at the front that are rebuilt and the bytes after them; with wait, waits for the first.
	bool drain(bool wait);

	const TransformPlan &plan_;
	std::span<const std::byte> recipes_;
	Writer out_;
	Workers *workers_;
	std::stop_token stop_;
	std::uint64_t budget_;
	// Where each stream starts in new' and its recipe in recipes.
	std::vector<std::uint64_t> starts_;
	std::vector<std::uint64_t> recipe_at_;
	std::unique_ptr<Pending> pending_;
	std::uint64_t taken_ = 0;
	std::size_t stream_ = 0;
	std::uint64_t in_stream_ = 0;
	ErrorCode error_ = ErrorCode::kInternal;
	const char *detail_ = nullptr;
};

// A raw DEFLATE stream that a zip member or a gzip member holds: where it starts, its bytes, the bytes it inflates to
// and, when the search keeps it, what it holds.
struct FoundStream {
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
	std::uint64_t plain = 0;
	deflate::Stream content;
};

// Where the DEFLATE stream of each zip or gzip member header inside data would start, in order.
std::vector<std::uint64_t> stream_starts(std::span<const std::byte> data, Workers *workers = nullptr);

// The bytes from begin to end of a file.
struct Stretch {
	std::uint64_t begin = 0;
	std::uint64_t end = 0;
};

// Finds the streams of the zip and gzip members inside data that start at some of starts, the result of stream_starts
// for it, but not those that lie whole inside one of the skipped stretches. Finding that out does not inflate them, but
// for the last one inside each. The jobs may run side by side, each once.
class StreamSearch {
public:
	StreamSearch(std::span<const std::byte> data, std::vector<std::uint64_t> starts, std::vector<Stretch> skipped,
		     std::uint64_t max_plain, bool keep);

	std::size_t jobs() const noexcept { return groups_.size(); }
	// About how much work a job is.
	std::uint64_t size(std::size_t job) const noexcept;
	void run(std::size_t job, const std::stop_token &stop);
	// The streams once every job ran, in order, none inside another.
	std::vector<FoundStream> finish();

private:
	// Starts in one stretch, or one start outside them all.
	struct Group {
		std::size_t first = 0;
		std::size_t last = 0;
		std::uint64_t end = 0;
	};

	std::span<const std::byte> data_;
	std::vector<std::uint64_t> starts_;
	std::vector<Group> groups_;
	std::uint64_t max_plain_;
	bool keep_;
	std::vector<FoundStream> found_;
};

// The streams of the zip and gzip members inside data, in order, none inside another, each of at most max_plain
// bytes.
std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::uint64_t max_plain);

} // namespace weld::detail
