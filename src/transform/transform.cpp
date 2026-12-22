#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "transform/transform.hpp"

#include "core/error.hpp"
#include "core/parallel.hpp"
#include "core/varint.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"
#include "transform/deflate.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
// What apply holds for each stream of old and new besides its bytes.
constexpr std::uint64_t kStreamBytes = 64;

// A stream's offset and size in old or new, and in the same file with every stream inflated.
struct Place {
	std::uint64_t from = 0;
	std::uint64_t to = 0;
};

template<class Stream> std::vector<Place> places(std::span<const Stream> streams)
{
	std::vector<Place> out;
	out.reserve(streams.size());
	std::uint64_t shift_in = 0;
	std::uint64_t shift_out = 0;
	for (const Stream &s : streams) {
		out.push_back({.from = s.offset, .to = s.offset - shift_in + shift_out});
		shift_in += s.compressed;
		shift_out += s.plain;
	}
	return out;
}

std::uint64_t le(std::span<const std::byte> data, std::uint64_t at, unsigned width) noexcept
{
	std::uint64_t value = 0;
	for (unsigned i = 0; i < width; ++i) {
		value |= static_cast<std::uint64_t>(data[static_cast<std::size_t>(at + i)]) << (8 * i);
	}
	return value;
}

// Where the DEFLATE stream of a zip member or gzip member at at starts, or nothing.
std::optional<std::uint64_t> stream_start(std::span<const std::byte> data, std::uint64_t at) noexcept
{
	const std::uint64_t left = data.size() - at;
	if (left >= 30 && le(data, at, 4) == 0x04034B50) {
		const std::uint64_t flags = le(data, at + 6, 2);
		if (le(data, at + 8, 2) != 8 || (flags & 1U) != 0) {
			return std::nullopt;
		}
		const std::uint64_t start = at + 30 + le(data, at + 26, 2) + le(data, at + 28, 2);
		return start < data.size() ? std::optional(start) : std::nullopt;
	}
	if (left >= 18 && le(data, at, 3) == 0x088B1F) {
		const std::uint64_t flags = le(data, at + 3, 1);
		if ((flags & 0xE0U) != 0) {
			return std::nullopt;
		}
		std::uint64_t start = at + 10;
		if ((flags & 4U) != 0) {
			if (start + 2 > data.size()) {
				return std::nullopt;
			}
			start += 2 + le(data, start, 2);
		}
		for (const unsigned bit : {8U, 16U}) {
			if ((flags & bit) != 0) {
				while (start < data.size() && data[static_cast<std::size_t>(start)] != std::byte{0}) {
					++start;
				}
				++start;
			}
		}
		if ((flags & 2U) != 0) {
			start += 2;
		}
		return start < data.size() ? std::optional(start) : std::nullopt;
	}
	return std::nullopt;
}

} // namespace

void encode_plan(const TransformPlan &plan, std::vector<std::byte> &out)
{
	put_uleb(out, plan.rules);
	put_uleb(out, plan.window_log);
	put_uleb(out, plan.olds.size());
	std::uint64_t end = 0;
	for (const OldStream &s : plan.olds) {
		put_uleb(out, s.offset - end);
		put_uleb(out, s.compressed);
		put_uleb(out, s.plain);
		end = s.offset + s.compressed;
	}
	put_uleb(out, plan.news.size());
	end = 0;
	for (const NewStream &s : plan.news) {
		put_uleb(out, s.offset - end);
		put_uleb(out, s.compressed);
		put_uleb(out, s.plain);
		put_uleb(out, s.recipe);
		end = s.offset + s.compressed;
	}
	put_frame(out, plan.recipe_frame);
}

std::expected<TransformPlan, Error> decode_plan(PatchInput &input, const Header &header, std::uint64_t limit) noexcept
{
	const auto next = [&] {
		return input.next();
	};
	TransformPlan plan;
	const auto field = [&](std::uint64_t &value) {
		const std::optional<std::uint64_t> read = get_uleb(next);
		if (read) {
			value = *read;
		}
		return read.has_value();
	};
	const auto malformed = [&](const char *what) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(), what));
	};
	if (!field(plan.rules)) {
		return std::unexpected(input_error(input, "the transform is truncated or malformed"));
	}
	if (plan.rules != kTransformRules) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, input.offset(), "unknown rules for streams"));
	}
	std::uint64_t old_count = 0;
	if (!field(plan.window_log) || !field(old_count)) {
		return std::unexpected(input_error(input, "the transform is truncated or malformed"));
	}
	if (plan.window_log < kMinWindowLog || plan.window_log > kMaxWindowLog) {
		return malformed("the window size is out of range");
	}
	if (old_count > header.old_size) {
		return malformed("old has more streams than bytes");
	}
	// What apply holds throughout, kStreamBytes per stream and old's streams inflated, may not pass the limit while
	// streams are read.
	std::uint64_t held = 0;
	const auto room_for = [&](std::uint64_t more) {
		held = held > kMax - more ? kMax : held + more;
		return held <= limit;
	};
	try {
		std::uint64_t end = 0;
		std::uint64_t compressed_total = 0;
		std::uint64_t plain_total = 0;
		for (std::uint64_t i = 0; i < old_count; ++i) {
			if (!room_for(kStreamBytes)) {
				return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
								  "the patch needs more memory than allowed"));
			}
			OldStream s;
			std::uint64_t gap = 0;
			if (!field(gap) || !field(s.compressed) || !field(s.plain)) {
				return std::unexpected(input_error(input, "the transform is truncated or malformed"));
			}
			if (gap > header.old_size - end || s.compressed == 0 ||
			    s.compressed > header.old_size - end - gap || s.plain > kMax - plain_total) {
				return malformed("a stream of old does not lie inside old");
			}
			if (!room_for(s.plain)) {
				return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
								  "the patch needs more memory than allowed"));
			}
			s.offset = end + gap;
			end = s.offset + s.compressed;
			compressed_total += s.compressed;
			plain_total += s.plain;
			plan.olds.push_back(s);
		}
		if (plain_total > kMax - (header.old_size - compressed_total)) {
			return malformed("old's streams are too large");
		}
		plan.old_plain_size = header.old_size - compressed_total + plain_total;
		std::uint64_t new_count = 0;
		if (!field(new_count)) {
			return std::unexpected(input_error(input, "the transform is truncated or malformed"));
		}
		if (new_count > header.new_size) {
			return malformed("new has more streams than bytes");
		}
		end = 0;
		compressed_total = 0;
		plain_total = 0;
		for (std::uint64_t i = 0; i < new_count; ++i) {
			if (!room_for(kStreamBytes)) {
				return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
								  "the patch needs more memory than allowed"));
			}
			NewStream s;
			std::uint64_t gap = 0;
			if (!field(gap) || !field(s.compressed) || !field(s.plain) || !field(s.recipe)) {
				return std::unexpected(input_error(input, "the transform is truncated or malformed"));
			}
			if (gap > header.new_size - end || s.compressed == 0 ||
			    s.compressed > header.new_size - end - gap || s.recipe == 0 ||
			    s.recipe > kMax - plan.recipe_size || s.plain > kMax - plain_total) {
				return malformed("a stream of new does not lie inside new");
			}
			s.offset = end + gap;
			end = s.offset + s.compressed;
			compressed_total += s.compressed;
			plain_total += s.plain;
			plan.recipe_size += s.recipe;
			plan.news.push_back(s);
		}
		if (plain_total > kMax - (header.new_size - compressed_total)) {
			return malformed("new's streams are too large");
		}
		plan.new_plain_size = header.new_size - compressed_total + plain_total;
	} catch (...) {
		return std::unexpected(caught_error(input.offset()));
	}
	std::expected<Frame, Error> frame = get_frame(input, header.flags);
	if (!frame) {
		return std::unexpected(std::move(frame.error()));
	}
	plan.recipe_frame = *frame;
	if (plan.recipe_frame.codec == Codec::kRaw && plan.recipe_frame.size != plan.recipe_size) {
		return malformed("the recipes' frame does not hold the recipes");
	}
	return plan;
}

std::uint64_t TransformMemory::total(std::uint64_t inner_patch) const noexcept
{
	const std::uint64_t during_inner = inner > kMax - inner_patch ? kMax : inner + inner_patch;
	const std::uint64_t most = std::max(during_inner, setup);
	return shared > kMax - most ? kMax : shared + most;
}

namespace {

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > kMax - b ? kMax : a + b;
}

// What a Contractor holds for a new stream until its pieces ran: its plaintext with deflate::kPadding bytes and its
// parsed recipe.
std::uint64_t input_size(const NewStream &s) noexcept
{
	return saturating_add(saturating_add(s.plain, deflate::kPadding), s.recipe > kMax / 32 ? kMax : s.recipe * 32);
}

// What it holds until the stream is written: the rebuilt bytes, in chunks a 1024th larger, and 512 bytes besides.
std::uint64_t output_size(const NewStream &s) noexcept
{
	return saturating_add(saturating_add(s.compressed, s.compressed / 1024), 512);
}

} // namespace

std::uint64_t pending_size(const NewStream &s) noexcept
{
	return saturating_add(input_size(s), output_size(s));
}

TransformMemory transform_memory(const Header &header, const TransformPlan &plan) noexcept
{
	const auto add = [](std::uint64_t a, std::uint64_t b) {
		return a > kMax - b ? kMax : a + b;
	};
	const auto times = [](std::uint64_t a, std::uint64_t b) {
		return b != 0 && a > kMax / b ? kMax : a * b;
	};
	TransformMemory memory;
	std::uint64_t old_plain = 0;
	std::uint64_t old_compressed = 0;
	for (const OldStream &s : plan.olds) {
		old_plain = add(old_plain, s.plain);
		old_compressed = add(old_compressed, s.compressed);
	}
	memory.shared = add(times(add(plan.olds.size(), plan.news.size()), kStreamBytes), plan.recipe_size);
	memory.shared = add(memory.shared, old_plain);
	// The recipes' frame and its decoder; then old's streams' bytes, and a piece of old to check its hash.
	memory.setup = std::max(add(plan.recipe_frame.size, decoder_memory(plan.recipe_frame.codec, plan.window_log)),
				add(old_compressed, kOldPiece));
	// What a Contractor holds of streams and of the bytes between them, and per thread that rebuilds: a dictionary of
	// 384 KiB, an output chunk and the copy it is cut to, 4 KiB besides, and 4 bytes per token of a block. A stream's
	// pieces are at most 1 and its checkpoints, each of at least 8 bytes of recipe.
	std::uint64_t most = 0;
	std::uint64_t all = 0;
	std::uint64_t compressed = 0;
	std::uint64_t largest = 0;
	for (const NewStream &s : plan.news) {
		const std::uint64_t size = pending_size(s);
		most = std::max(most, size);
		all = add(all, size);
		compressed = add(compressed, s.compressed);
		largest = std::max(largest, s.plain);
	}
	const std::uint64_t between = header.new_size - std::min(compressed, header.new_size);
	const std::uint64_t pending =
		add(std::min(std::max(kPendingBytes, most), all), std::min(kBetweenBytes, between));
	const std::uint64_t threads =
		plan.news.empty()
			? 0
			: std::min<std::uint64_t>(kRebuildThreads, add(plan.news.size(), plan.recipe_size / 8));
	const std::uint64_t tokens = std::min(deflate::kMaxBlockTokens, add(largest, 1));
	const std::uint64_t thread = (std::uint64_t{384 + 4} << 10U) + (2 * deflate::kOutputChunk) + (4 * tokens);
	memory.inner = add(pending, times(threads, thread));
	return memory;
}

bool expand(std::span<const std::byte> old_data, const TransformPlan &plan, std::span<std::byte> old_plain,
	    Workers *workers, const std::stop_token &stop)
{
	if (old_plain.size() != plan.old_plain_size) {
		return false;
	}
	const std::vector<Place> at = places<OldStream>(plan.olds);
	std::vector<char> ok(plan.olds.size() + 1, 0);
	// Job i copies what lies before stream i, then inflates it; the last job copies the rest.
	const auto job = [&](std::size_t i) {
		const std::uint64_t from = i == 0 ? 0 : plan.olds[i - 1].offset + plan.olds[i - 1].compressed;
		const std::uint64_t to = i == 0 ? 0 : at[i - 1].to + plan.olds[i - 1].plain;
		const std::uint64_t until = i < plan.olds.size() ? plan.olds[i].offset : old_data.size();
		if (until != from) {
			std::memcpy(old_plain.data() + to, old_data.data() + from,
				    static_cast<std::size_t>(until - from));
		}
		if (i == plan.olds.size()) {
			ok[i] = 1;
			return;
		}
		if (stop.stop_requested()) {
			return;
		}
		const OldStream &s = plan.olds[i];
		ok[i] = deflate::inflate(old_data.subspan(static_cast<std::size_t>(s.offset),
							  static_cast<std::size_t>(s.compressed)),
					 old_plain.subspan(static_cast<std::size_t>(at[i].to),
							   static_cast<std::size_t>(s.plain)))
				? 1
				: 0;
	};
	if (workers != nullptr && workers->count() > 1 && plan.olds.size() > 1) {
		workers->run(plan.olds.size() + 1, job);
	} else {
		for (std::size_t i = 0; i <= plan.olds.size(); ++i) {
			job(i);
		}
	}
	return std::ranges::all_of(ok, [](char v) { return v != 0; });
}

std::expected<void, ErrorCode> check_recipes(const TransformPlan &plan, std::span<const std::byte> recipes)
{
	if (recipes.size() != plan.recipe_size) {
		return std::unexpected(ErrorCode::kInvalidPatch);
	}
	std::uint64_t at = 0;
	for (const NewStream &s : plan.news) {
		switch (deflate::check_recipe(
			recipes.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(s.recipe)), s.plain)) {
		case deflate::RecipeKind::kValid:
			break;
		case deflate::RecipeKind::kReserved:
			return std::unexpected(ErrorCode::kUnsupported);
		case deflate::RecipeKind::kMalformed:
			return std::unexpected(ErrorCode::kInvalidPatch);
		}
		at += s.recipe;
	}
	return {};
}

std::expected<void, ErrorCode> inflate_olds(const TransformPlan &plan, OldReader old_file,
					    const std::span<const std::byte> *memory, std::span<std::byte> plains,
					    Workers *workers, const std::stop_token &stop)
{
	std::vector<std::byte> compressed;
	std::vector<std::uint64_t> compressed_at;
	if (memory == nullptr) {
		std::uint64_t total = 0;
		for (const OldStream &s : plan.olds) {
			compressed_at.push_back(total);
			total += s.compressed;
		}
		compressed.resize(static_cast<std::size_t>(total));
		for (std::size_t i = 0; i < plan.olds.size(); ++i) {
			if (stop.stop_requested()) {
				return std::unexpected(ErrorCode::kCancelled);
			}
			const OldStream &s = plan.olds[i];
			if (!old_file.read(old_file.context, s.offset,
					   std::span(compressed)
						   .subspan(static_cast<std::size_t>(compressed_at[i]),
							    static_cast<std::size_t>(s.compressed)))) {
				return std::unexpected(ErrorCode::kIo);
			}
		}
	}
	std::vector<std::uint64_t> plain_at;
	std::uint64_t at = 0;
	for (const OldStream &s : plan.olds) {
		plain_at.push_back(at);
		at += s.plain;
	}
	std::vector<char> ok(plan.olds.size(), 0);
	const auto job = [&](std::size_t i) {
		if (stop.stop_requested()) {
			return;
		}
		const OldStream &s = plan.olds[i];
		const std::span<const std::byte> bytes =
			memory != nullptr ? memory->subspan(static_cast<std::size_t>(s.offset),
							    static_cast<std::size_t>(s.compressed))
					  : std::span<const std::byte>(compressed)
						    .subspan(static_cast<std::size_t>(compressed_at[i]),
							     static_cast<std::size_t>(s.compressed));
		ok[i] = deflate::inflate(bytes, plains.subspan(static_cast<std::size_t>(plain_at[i]),
							       static_cast<std::size_t>(s.plain)))
				? 1
				: 0;
	};
	if (workers != nullptr && workers->count() > 1 && plan.olds.size() > 1) {
		workers->run(plan.olds.size(), job);
	} else {
		for (std::size_t i = 0; i < plan.olds.size(); ++i) {
			job(i);
		}
	}
	if (stop.stop_requested()) {
		return std::unexpected(ErrorCode::kCancelled);
	}
	if (!std::ranges::all_of(ok, [](char v) { return v != 0; })) {
		return std::unexpected(ErrorCode::kOldMismatch);
	}
	return {};
}

InflatedOld::InflatedOld(const TransformPlan &plan, OldReader old_file, std::span<const std::byte> plains)
	: plan_(plan), old_file_(old_file), plains_(plains)
{
	const std::vector<Place> at = places<OldStream>(plan.olds);
	starts_.reserve(at.size());
	plain_at_.reserve(at.size());
	std::uint64_t plain = 0;
	for (std::size_t i = 0; i < at.size(); ++i) {
		starts_.push_back(at[i].to);
		plain_at_.push_back(plain);
		plain += plan.olds[i].plain;
	}
}

bool InflatedOld::read(std::uint64_t offset, std::span<std::byte> buffer) const noexcept
{
	if (offset > size() || buffer.size() > size() - offset) {
		return false;
	}
	while (!buffer.empty()) {
		// The streams up to i start at or before offset.
		const auto i = static_cast<std::size_t>(std::ranges::upper_bound(starts_, offset) - starts_.begin());
		std::uint64_t count = 0;
		if (i > 0 && offset - starts_[i - 1] < plan_.olds[i - 1].plain) {
			const std::uint64_t in = offset - starts_[i - 1];
			count = std::min<std::uint64_t>(buffer.size(), plan_.olds[i - 1].plain - in);
			std::memcpy(buffer.data(), plains_.data() + plain_at_[i - 1] + in,
				    static_cast<std::size_t>(count));
		} else {
			const std::uint64_t from = i == 0 ? offset
							  : plan_.olds[i - 1].offset + plan_.olds[i - 1].compressed +
								    (offset - starts_[i - 1] - plan_.olds[i - 1].plain);
			const std::uint64_t until = i < starts_.size() ? starts_[i] : size();
			count = std::min<std::uint64_t>(buffer.size(), until - offset);
			if (!old_file_.read(old_file_.context, from, buffer.first(static_cast<std::size_t>(count)))) {
				return false;
			}
		}
		offset += count;
		buffer = buffer.subspan(static_cast<std::size_t>(count));
	}
	return true;
}

// A stream not yet written, with its plaintext and its rebuild, or bytes of new between streams.
struct Contractor::Entry {
	// A stream of the plan, or bytes between streams when none.
	std::optional<std::size_t> stream;
	std::unique_ptr<std::byte[]> window;
	std::unique_ptr<deflate::Rebuild> rebuild;
	// The first piece not handed over yet.
	std::size_t next = 0;
	// Pieces not run yet, and whether all ran and the window and the recipe are gone, under mutex.
	std::size_t left = 0;
	bool rebuilt = false;
	// Where bytes between streams lie in between.
	std::uint64_t at = 0;
	std::uint64_t size = 0;
};

// The streams not yet written and the bytes of new between them, in order, and the threads that run the streams'
// pieces.
struct Contractor::Pending {
	std::deque<Entry> entries;
	// What the streams among entries hold, input_size and output_size until they are rebuilt and output_size until they
	// are written, under mutex.
	std::uint64_t streams = 0;
	bool open = false;
	// A ring the bytes between streams are held in, entries using them in order from head.
	std::unique_ptr<std::byte[]> between;
	std::uint64_t limit = 0;
	std::uint64_t head = 0;
	std::uint64_t used = 0;

	std::mutex mutex;
	std::condition_variable work;
	std::condition_variable done;
	std::deque<std::pair<Entry *, std::size_t>> queue;
	bool closing = false;
	// What the pieces may still write: each stream's bytes once it is handed to them, and a chunk per thread that its
	// piece has not filled yet.
	std::atomic<std::uint64_t> budget{0};
	std::atomic<bool> out_of_memory{false};
	std::jthread rebuilders;
};

Contractor::Contractor(const TransformPlan &plan, std::span<const std::byte> recipes, Writer out, Workers *workers,
		       std::stop_token stop, std::uint64_t pending, std::uint64_t between)
	: plan_(plan),
	  recipes_(recipes),
	  out_(out),
	  workers_(workers),
	  stop_(std::move(stop)),
	  budget_(pending),
	  pending_(std::make_unique<Pending>())
{
	const std::vector<Place> at = places<NewStream>(plan.news);
	starts_.reserve(at.size());
	recipe_at_.reserve(at.size());
	std::uint64_t recipe = 0;
	std::uint64_t plain = 0;
	for (std::size_t i = 0; i < at.size(); ++i) {
		starts_.push_back(at[i].to);
		recipe_at_.push_back(recipe);
		recipe += plan.news[i].recipe;
		plain += plan.news[i].plain;
	}
	Pending &p = *pending_;
	p.limit = std::min(between, plan.new_plain_size - plain);
	const unsigned threads = workers_ != nullptr ? workers_->count() : 1;
	p.budget = threads * deflate::kOutputChunk;
	if (threads > 1) {
		p.rebuilders = std::jthread([this, threads] {
			Pending &q = *pending_;
			const auto rebuild = [&](std::size_t) {
				for (;;) {
					std::pair<Entry *, std::size_t> job;
					{
						std::unique_lock lock(q.mutex);
						q.work.wait(lock, [&] { return !q.queue.empty() || q.closing; });
						if (q.queue.empty()) {
							return;
						}
						job = q.queue.front();
						q.queue.pop_front();
					}
					if (!stop_.stop_requested()) {
						try {
							job.first->rebuild->run(job.second, &q.budget);
						} catch (...) {
							q.out_of_memory = true;
						}
					}
					bool last = false;
					{
						const std::scoped_lock lock(q.mutex);
						last = --job.first->left == 0;
					}
					if (last) {
						rebuilt(*job.first);
					}
				}
			};
			workers_->run(threads, rebuild);
		});
	}
}

Contractor::~Contractor()
{
	Pending &p = *pending_;
	if (p.rebuilders.joinable()) {
		{
			const std::scoped_lock lock(p.mutex);
			p.closing = true;
			p.queue.clear();
		}
		p.work.notify_all();
		p.rebuilders.join();
	}
}

bool Contractor::fail(ErrorCode code, const char *detail) noexcept
{
	if (detail_ == nullptr) {
		error_ = code;
		detail_ = detail;
	}
	return false;
}

void Contractor::rebuilt(Entry &entry) noexcept
{
	Pending &p = *pending_;
	entry.rebuild->release_recipe();
	entry.window.reset();
	{
		const std::scoped_lock lock(p.mutex);
		entry.rebuilt = true;
		// NOLINTNEXTLINE(bugprone-unchecked-optional-access): only the entry of a stream is rebuilt.
		p.streams -= input_size(plan_.news[*entry.stream]);
	}
	p.done.notify_all();
}

bool Contractor::emit(std::span<const std::byte> data) noexcept
{
	if (!data.empty() && !out_.write(out_.context, data)) {
		return fail(ErrorCode::kIo, "writing the new file failed");
	}
	return true;
}

bool Contractor::write(std::span<const std::byte> data) noexcept
{
	if (failed()) {
		return false;
	}
	if (data.size() > plan_.new_plain_size - taken_) {
		return fail(ErrorCode::kInvalidPatch, "the inner patch makes more than new with its streams inflated");
	}
	try {
		Pending &p = *pending_;
		for (;;) {
			if (stream_ < starts_.size() && taken_ >= starts_[stream_]) {
				const NewStream &s = plan_.news[stream_];
				if (!p.open && !open(stream_)) {
					return false;
				}
				const auto count = static_cast<std::size_t>(
					std::min<std::uint64_t>(data.size(), s.plain - in_stream_));
				if (count != 0) {
					std::memcpy(p.entries.back().window.get() + in_stream_, data.data(), count);
				}
				in_stream_ += count;
				taken_ += count;
				data = data.subspan(count);
				offer();
				if (in_stream_ < s.plain) {
					return true;
				}
				p.open = false;
				in_stream_ = 0;
				++stream_;
				if (!submit()) {
					return false;
				}
				continue;
			}
			if (data.empty()) {
				return true;
			}
			const std::uint64_t until = stream_ < starts_.size() ? starts_[stream_] : plan_.new_plain_size;
			const auto count =
				static_cast<std::size_t>(std::min<std::uint64_t>(data.size(), until - taken_));
			if (!between(data.first(count))) {
				return false;
			}
			taken_ += count;
			data = data.subspan(count);
		}
	} catch (...) {
		return fail(ErrorCode::kOutOfMemory, "out of memory");
	}
}

bool Contractor::open(std::size_t stream)
{
	Pending &p = *pending_;
	const NewStream &s = plan_.news[stream];
	if (!room(pending_size(s))) {
		return false;
	}
	Entry &entry = p.entries.emplace_back();
	entry.stream = stream;
	const auto size = static_cast<std::size_t>(s.plain);
	entry.window = std::make_unique_for_overwrite<std::byte[]>(size + deflate::kPadding);
	std::memset(entry.window.get() + size, 0, deflate::kPadding);
	p.open = true;
	entry.rebuild = std::make_unique<deflate::Rebuild>(
		std::span<const std::byte>(entry.window.get(), size + deflate::kPadding),
		recipes_.subspan(static_cast<std::size_t>(recipe_at_[stream]), static_cast<std::size_t>(s.recipe)));
	if (!entry.rebuild->valid()) {
		return entry.rebuild->reserved()
			       ? fail(ErrorCode::kUnsupported, "a recipe names an unknown baseline")
			       : fail(ErrorCode::kInvalidPatch, "a recipe does not rebuild its stream of the new file");
	}
	p.budget += s.compressed;
	entry.left = entry.rebuild->pieces();
	return true;
}

void Contractor::offer()
{
	Pending &p = *pending_;
	Entry &entry = p.entries.back();
	if (!p.rebuilders.joinable()) {
		return;
	}
	std::size_t end = entry.next;
	while (end < entry.rebuild->pieces() && entry.rebuild->needs(end) <= in_stream_) {
		++end;
	}
	if (end == entry.next) {
		return;
	}
	{
		const std::scoped_lock lock(p.mutex);
		for (; entry.next < end; ++entry.next) {
			p.queue.emplace_back(&entry, entry.next);
		}
	}
	p.work.notify_all();
}

bool Contractor::submit()
{
	Pending &p = *pending_;
	if (!p.rebuilders.joinable()) {
		Entry &entry = p.entries.back();
		for (std::size_t piece = 0; piece < entry.rebuild->pieces() && !stop_.stop_requested(); ++piece) {
			entry.rebuild->run(piece, &p.budget);
		}
		rebuilt(entry);
	}
	return drain(false);
}

bool Contractor::room(std::uint64_t size)
{
	Pending &p = *pending_;
	for (;;) {
		{
			std::unique_lock lock(p.mutex);
			const auto ready = [&] {
				return p.streams == 0 || p.streams + size <= budget_ ||
				       (!p.entries.empty() && (!p.entries.front().stream || p.entries.front().rebuilt));
			};
			p.done.wait(lock, ready);
			if (p.streams == 0 || p.streams + size <= budget_) {
				p.streams += size;
				return true;
			}
		}
		if (!drain(false)) {
			return false;
		}
	}
}

bool Contractor::between(std::span<const std::byte> data)
{
	Pending &p = *pending_;
	if (!drain(false)) {
		return false;
	}
	while (!data.empty()) {
		if (p.entries.empty()) {
			return emit(data);
		}
		if (p.used == p.limit) {
			if (!drain(true)) {
				return false;
			}
			continue;
		}
		if (p.between == nullptr) {
			p.between = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(p.limit));
		}
		const std::uint64_t tail = (p.head + p.used) % p.limit;
		const std::uint64_t count = std::min({std::uint64_t{data.size()}, p.limit - p.used, p.limit - tail});
		std::memcpy(p.between.get() + tail, data.data(), static_cast<std::size_t>(count));
		Entry &last = p.entries.back();
		if (!last.stream && last.at + last.size == tail) {
			last.size += count;
		} else {
			Entry &entry = p.entries.emplace_back();
			entry.at = tail;
			entry.size = count;
		}
		p.used += count;
		data = data.subspan(static_cast<std::size_t>(count));
	}
	return true;
}

bool Contractor::drain(bool wait)
{
	Pending &p = *pending_;
	const Writer sink{.context = this, .write = [](void *context, std::span<const std::byte> data) noexcept {
				  return static_cast<Contractor *>(context)->emit(data);
			  }};
	while (!p.entries.empty()) {
		Entry &entry = p.entries.front();
		if (!entry.stream) {
			if (!emit({p.between.get() + entry.at, static_cast<std::size_t>(entry.size)})) {
				return false;
			}
			p.head = (p.head + entry.size) % p.limit;
			p.used -= entry.size;
		} else {
			if (p.open && &entry == &p.entries.back()) {
				return true;
			}
			{
				std::unique_lock lock(p.mutex);
				if (!entry.rebuilt && !wait) {
					return true;
				}
				p.done.wait(lock, [&] { return entry.rebuilt; });
			}
			if (stop_.stop_requested()) {
				return fail(ErrorCode::kCancelled, "cancelled");
			}
			const NewStream &s = plan_.news[*entry.stream];
			if (!entry.rebuild->join(sink, s.compressed)) {
				if (failed()) {
					return false;
				}
				return p.out_of_memory ? fail(ErrorCode::kOutOfMemory, "out of memory")
						       : fail(ErrorCode::kInvalidPatch,
							      "a recipe does not rebuild its stream of the new file");
			}
			const std::scoped_lock lock(p.mutex);
			p.streams -= output_size(s);
		}
		wait = false;
		p.entries.pop_front();
	}
	return true;
}

bool Contractor::finish() noexcept
{
	if (!write({})) {
		return false;
	}
	if (taken_ != plan_.new_plain_size || stream_ != starts_.size()) {
		return fail(ErrorCode::kInvalidPatch, "the inner patch does not make new with its streams inflated");
	}
	if (stop_.stop_requested()) {
		return fail(ErrorCode::kCancelled, "cancelled");
	}
	try {
		while (!pending_->entries.empty()) {
			if (!drain(true)) {
				return false;
			}
		}
		return true;
	} catch (...) {
		return fail(ErrorCode::kOutOfMemory, "out of memory");
	}
}

std::vector<std::uint64_t> stream_starts(std::span<const std::byte> data, Workers *workers)
{
	constexpr std::uint64_t kPiece = std::uint64_t{1} << 20;
	const std::uint64_t pieces =
		workers == nullptr || workers->count() < 2
			? 1
			: std::clamp<std::uint64_t>(data.size() / kPiece, 1, std::uint64_t{4} * workers->count());
	std::vector<std::vector<std::uint64_t>> found(static_cast<std::size_t>(pieces));
	const auto scan = [&](std::size_t p) {
		const std::uint64_t begin = p * data.size() / pieces;
		const std::uint64_t end = (p + 1) * data.size() / pieces;
		auto first_byte = static_cast<std::size_t>(begin);
#if defined(__x86_64__) || defined(_M_X64)
		// A header starts with PK or with 1F 8B: look for both pairs at 16 offsets at once.
		for (; first_byte + 17 <= end; first_byte += 16) {
			const auto here = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&data[first_byte]));
			const auto next = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&data[first_byte + 1]));
			const auto zip = _mm_and_si128(_mm_cmpeq_epi8(here, _mm_set1_epi8(0x50)),
						       _mm_cmpeq_epi8(next, _mm_set1_epi8(0x4B)));
			const auto gzip = _mm_and_si128(_mm_cmpeq_epi8(here, _mm_set1_epi8(0x1F)),
							_mm_cmpeq_epi8(next, _mm_set1_epi8(static_cast<char>(0x8B))));
			for (auto mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(zip, gzip))); mask != 0;
			     mask &= mask - 1) {
				if (const std::optional<std::uint64_t> start = stream_start(
					    data, first_byte + static_cast<unsigned>(std::countr_zero(mask)))) {
					found[p].push_back(*start);
				}
			}
		}
#endif
		// Each member header starts with one of these bytes.
		for (const int first : {0x50, 0x1F}) {
			const auto *at = data.data() + first_byte;
			const auto *stop = data.data() + static_cast<std::size_t>(end);
			while (at < stop) {
				const void *hit = std::memchr(at, first, static_cast<std::size_t>(stop - at));
				if (hit == nullptr) {
					break;
				}
				at = static_cast<const std::byte *>(hit);
				if (const std::optional<std::uint64_t> start =
					    stream_start(data, static_cast<std::uint64_t>(at - data.data()))) {
					found[p].push_back(*start);
				}
				++at;
			}
		}
		std::ranges::sort(found[p]);
	};
	if (pieces == 1) {
		scan(0);
	} else {
		workers->run(static_cast<std::size_t>(pieces), scan);
	}
	std::vector<std::uint64_t> starts;
	for (const std::vector<std::uint64_t> &part : found) {
		starts.insert(starts.end(), part.begin(), part.end());
	}
	return starts;
}

StreamSearch::StreamSearch(std::span<const std::byte> data, std::vector<std::uint64_t> starts,
			   std::vector<Stretch> skipped, std::uint64_t max_plain, bool keep)
	: data_(data), starts_(std::move(starts)), max_plain_(max_plain), keep_(keep), found_(starts_.size())
{
	std::ranges::sort(skipped, {}, &Stretch::begin);
	auto stretch = skipped.begin();
	std::uint64_t reach = 0;
	for (std::size_t i = 0; i < starts_.size(); ++i) {
		for (; stretch != skipped.end() && stretch->begin <= starts_[i]; ++stretch) {
			reach = std::max(reach, stretch->end);
		}
		if (reach > starts_[i] && !groups_.empty() && groups_.back().end == reach) {
			groups_.back().last = i + 1;
		} else {
			groups_.push_back({.first = i, .last = i + 1, .end = reach > starts_[i] ? reach : 0});
		}
	}
}

std::uint64_t StreamSearch::size(std::size_t job) const noexcept
{
	const std::size_t last = groups_[job].last;
	return (last < starts_.size() ? starts_[last] : data_.size()) - starts_[last - 1];
}

void StreamSearch::run(std::size_t job, const std::stop_token &stop)
{
	// A stream's size is 0 when it was not parsed. Only the last stream that starts in a stretch can go on past it, and
	// any later start there is bytes of that stream that look like a header, so parse from the last start back to the
	// first that holds a stream.
	for (std::size_t i = groups_[job].last; i-- > groups_[job].first && !stop.stop_requested();) {
		FoundStream &found = found_[i];
		found.offset = starts_[i];
		const auto bytes = data_.subspan(static_cast<std::size_t>(starts_[i]));
		if (keep_) {
			const std::uint64_t next = i + 1 < starts_.size() ? starts_[i + 1] : data_.size();
			if (std::optional<deflate::Stream> stream =
				    deflate::parse(bytes, max_plain_, next - starts_[i])) {
				found.size = stream->size;
				found.plain = stream->plain.size();
				found.content = std::move(*stream);
			}
		} else {
			found.size = deflate::measure(bytes, max_plain_, found.plain);
		}
		if (found.size != 0) {
			return;
		}
	}
}

std::vector<FoundStream> StreamSearch::finish()
{
	std::uint64_t end = 0;
	std::erase_if(found_, [&](const FoundStream &found) {
		if (found.size == 0 || found.offset < end) {
			return true;
		}
		end = found.offset + found.size;
		return false;
	});
	return std::move(found_);
}

std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::uint64_t max_plain)
{
	StreamSearch search(data, stream_starts(data), {}, max_plain, false);
	for (std::size_t i = 0; i < search.jobs(); ++i) {
		search.run(i, {});
	}
	return search.finish();
}

} // namespace weld::detail
