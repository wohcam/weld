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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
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
	// What apply holds throughout, old and new and kStreamBytes per stream, may not pass the limit while streams are
	// read.
	const std::uint64_t files = header.old_size > kMax - header.new_size ? kMax : header.old_size + header.new_size;
	std::uint64_t streams = 0;
	const auto room_for_one_more = [&] {
		++streams;
		return files <= limit && streams <= (limit - files) / kStreamBytes;
	};
	try {
		std::uint64_t end = 0;
		std::uint64_t compressed_total = 0;
		std::uint64_t plain_total = 0;
		for (std::uint64_t i = 0; i < old_count; ++i) {
			if (!room_for_one_more()) {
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
			if (!room_for_one_more()) {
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
	const std::uint64_t most = std::max(during_inner, rebuild);
	return shared > kMax - most ? kMax : shared + most;
}

std::uint64_t window_size(const TransformPlan &plan) noexcept
{
	std::uint64_t total = 0;
	for (const NewStream &s : plan.news) {
		const std::uint64_t window = s.plain > kMax - deflate::kPadding ? kMax : s.plain + deflate::kPadding;
		total = total > kMax - window ? kMax : total + window;
	}
	return total;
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
	memory.shared = add(header.old_size, header.new_size);
	memory.shared = add(memory.shared, window_size(plan));
	memory.shared = add(memory.shared, add(plan.recipe_size, plan.recipe_frame.size));
	memory.shared = add(memory.shared, decoder_memory(plan.recipe_frame.codec, plan.window_log));
	memory.shared = add(memory.shared, times(add(plan.olds.size(), plan.news.size()), kStreamBytes));
	memory.inner = plan.old_plain_size;
	// Rebuilding holds the pieces' output (new's streams' bytes, plus 1/1024 for the chunks they are kept in), at most
	// 32 bytes per byte of recipe parsed and 512 per stream, and per thread: hash chains of 256 KiB, an output chunk
	// and the copy it is cut to, 4 KiB besides, and 4 bytes per token of a block. A stream's pieces are at most 1 and
	// its checkpoints, each of at least 8 bytes of recipe.
	std::uint64_t compressed = 0;
	std::uint64_t largest = 0;
	for (const NewStream &s : plan.news) {
		compressed = add(compressed, s.compressed);
		largest = std::max(largest, s.plain);
	}
	const std::uint64_t threads =
		plan.news.empty()
			? 0
			: std::min<std::uint64_t>(kRebuildThreads, add(plan.news.size(), plan.recipe_size / 8));
	const std::uint64_t tokens = std::min(deflate::kMaxBlockTokens, add(largest, 1));
	const std::uint64_t thread = (std::uint64_t{256 + 4} << 10U) + (2 * deflate::kOutputChunk) + (4 * tokens);
	memory.rebuild = add(compressed, compressed / 1024);
	memory.rebuild = add(memory.rebuild, times(plan.recipe_size, 32));
	memory.rebuild = add(memory.rebuild, times(plan.news.size(), 512));
	memory.rebuild = add(memory.rebuild, times(threads, thread));
	return memory;
}

bool Spread::write(std::span<const std::byte> data) noexcept
{
	if (data.size() > plan_.new_plain_size - taken_) {
		return false;
	}
	taken_ += data.size();
	while (!data.empty()) {
		std::span<std::byte> to;
		std::uint64_t *moved = &in_new_;
		if (stream_ < plan_.news.size()) {
			const NewStream &s = plan_.news[stream_];
			if (in_new_ < s.offset) {
				to = new_data_.subspan(static_cast<std::size_t>(in_new_),
						       static_cast<std::size_t>(s.offset - in_new_));
			} else if (in_stream_ < s.plain) {
				to = windows_.subspan(static_cast<std::size_t>(window_ + in_stream_),
						      static_cast<std::size_t>(s.plain - in_stream_));
				moved = &in_stream_;
			} else {
				window_ += s.plain + deflate::kPadding;
				in_stream_ = 0;
				in_new_ = s.offset + s.compressed;
				++stream_;
				continue;
			}
		} else {
			to = new_data_.subspan(static_cast<std::size_t>(in_new_));
		}
		const std::size_t count = std::min(to.size(), data.size());
		if (count == 0) {
			return false;
		}
		std::memcpy(to.data(), data.data(), count);
		*moved += count;
		data = data.subspan(count);
	}
	return true;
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

std::expected<void, ErrorCode> contract(std::span<const std::byte> windows, const TransformPlan &plan,
					std::span<const std::byte> recipes, std::span<std::byte> new_data,
					Workers *workers, const std::stop_token &stop)
{
	if (windows.size() != window_size(plan) || recipes.size() != plan.recipe_size ||
	    (!plan.news.empty() && plan.news.back().offset + plan.news.back().compressed > new_data.size())) {
		return std::unexpected(ErrorCode::kInvalidPatch);
	}
	// Each stream is rebuilt in pieces, every piece of every stream side by side.
	std::vector<deflate::Rebuild> rebuilds;
	rebuilds.reserve(plan.news.size());
	std::size_t piece_count = 0;
	std::uint64_t window_at = 0;
	std::uint64_t recipe_at = 0;
	std::uint64_t compressed = 0;
	for (const NewStream &s : plan.news) {
		rebuilds.emplace_back(windows.subspan(static_cast<std::size_t>(window_at),
						      static_cast<std::size_t>(s.plain + deflate::kPadding)),
				      recipes.subspan(static_cast<std::size_t>(recipe_at),
						      static_cast<std::size_t>(s.recipe)));
		if (!rebuilds.back().valid()) {
			return std::unexpected(rebuilds.back().reserved() ? ErrorCode::kUnsupported
									  : ErrorCode::kInvalidPatch);
		}
		piece_count += rebuilds.back().pieces();
		window_at += s.plain + deflate::kPadding;
		recipe_at += s.recipe;
		compressed += s.compressed;
	}
	std::vector<std::pair<std::size_t, std::size_t>> pieces;
	pieces.reserve(piece_count);
	for (std::size_t i = 0; i < rebuilds.size(); ++i) {
		for (std::size_t piece = 0; piece < rebuilds[i].pieces(); ++piece) {
			pieces.emplace_back(i, piece);
		}
	}
	const bool side_by_side = workers != nullptr && workers->count() > 1 && pieces.size() > 1;
	const std::size_t threads = side_by_side ? std::min<std::size_t>(workers->count(), pieces.size()) : 1;
	// What the pieces write: new's streams, and a chunk per thread that its piece has not filled yet.
	std::atomic<std::uint64_t> budget{compressed + (threads * deflate::kOutputChunk)};
	const auto run = [&](std::size_t k) {
		if (!stop.stop_requested()) {
			rebuilds[pieces[k].first].run(pieces[k].second, &budget);
		}
	};
	if (side_by_side) {
		workers->run(pieces.size(), run);
	} else {
		for (std::size_t k = 0; k < pieces.size(); ++k) {
			run(k);
		}
	}
	// A piece that did not run leaves its stream unfinished.
	if (stop.stop_requested()) {
		return std::unexpected(ErrorCode::kCancelled);
	}
	for (std::size_t i = 0; i < plan.news.size(); ++i) {
		const NewStream &s = plan.news[i];
		auto out = new_data.subspan(static_cast<std::size_t>(s.offset), static_cast<std::size_t>(s.compressed));
		auto write = [&](std::span<const std::byte> bytes) {
			if (bytes.size() > out.size()) {
				return false;
			}
			std::ranges::copy(bytes, out.begin());
			out = out.subspan(bytes.size());
			return true;
		};
		if (!rebuilds[i].join(writer(write), s.compressed)) {
			return std::unexpected(ErrorCode::kInvalidPatch);
		}
	}
	return {};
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

std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::uint64_t max_plain, Workers *workers,
				      const std::stop_token &stop)
{
	return find_streams(data, stream_starts(data, workers), max_plain, workers, stop);
}

std::vector<FoundStream> find_streams(std::span<const std::byte> data, std::span<const std::uint64_t> starts,
				      std::uint64_t max_plain, Workers *workers, const std::stop_token &stop)
{
	// A stream's size is 0 when it was not parsed.
	std::vector<FoundStream> parsed(starts.size());
	const auto parse_one = [&](std::size_t i) {
		if (stop.stop_requested()) {
			return;
		}
		if (const std::optional<deflate::Stream> stream =
			    deflate::parse(data.subspan(static_cast<std::size_t>(starts[i])), max_plain)) {
			parsed[i] = {.offset = starts[i], .size = stream->size, .plain = stream->plain.size()};
		}
	};
	if (workers != nullptr && workers->count() > 1 && starts.size() > 1) {
		workers->run(starts.size(), parse_one);
	} else {
		for (std::size_t i = 0; i < starts.size(); ++i) {
			parse_one(i);
		}
	}
	std::vector<FoundStream> out;
	std::uint64_t end = 0;
	for (const FoundStream &found : parsed) {
		if (found.size == 0 || found.offset < end) {
			continue;
		}
		end = found.offset + found.size;
		out.push_back(found);
	}
	return out;
}

} // namespace weld::detail
