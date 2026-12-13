#include "transform/transform.hpp"

#include "core/error.hpp"
#include "core/parallel.hpp"
#include "core/varint.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"
#include "transform/deflate.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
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

std::expected<TransformPlan, Error> decode_plan(PatchInput &input, const Header &header) noexcept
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
	try {
		std::uint64_t end = 0;
		std::uint64_t compressed_total = 0;
		std::uint64_t plain_total = 0;
		for (std::uint64_t i = 0; i < old_count; ++i) {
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
		end = 0;
		compressed_total = 0;
		plain_total = 0;
		for (std::uint64_t i = 0; i < new_count; ++i) {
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
	} catch (const std::exception &) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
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

std::uint64_t transform_memory(const Header &header, const TransformPlan &plan) noexcept
{
	const auto add = [](std::uint64_t a, std::uint64_t b) {
		return a > kMax - b ? kMax : a + b;
	};
	std::uint64_t total = add(header.old_size, plan.old_plain_size);
	total = add(total, add(plan.new_plain_size, header.new_size));
	total = add(total, add(plan.recipe_size, plan.recipe_frame.size));
	total = add(total, decoder_memory(plan.recipe_frame.codec, plan.window_log));
	const std::uint64_t streams = add(plan.olds.size(), plan.news.size());
	return add(total, streams > kMax / 64 ? kMax : streams * 64);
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

std::expected<void, ErrorCode> contract(std::span<const std::byte> new_plain, const TransformPlan &plan,
					std::span<const std::byte> recipes, std::span<std::byte> new_data,
					Workers *workers, const std::stop_token &stop)
{
	if (new_plain.size() != plan.new_plain_size || recipes.size() != plan.recipe_size) {
		return std::unexpected(ErrorCode::kInvalidPatch);
	}
	const std::vector<Place> at = places<NewStream>(plan.news);
	std::vector<std::uint64_t> recipe_at(plan.news.size() + 1, 0);
	for (std::size_t i = 0; i < plan.news.size(); ++i) {
		recipe_at[i + 1] = recipe_at[i] + plan.news[i].recipe;
	}
	// What lies between the streams is copied; each stream is rebuilt in pieces, every piece of every stream side by
	// side.
	for (std::size_t i = 0; i <= plan.news.size(); ++i) {
		const std::uint64_t from = i == 0 ? 0 : at[i - 1].to + plan.news[i - 1].plain;
		const std::uint64_t to = i == 0 ? 0 : plan.news[i - 1].offset + plan.news[i - 1].compressed;
		const std::uint64_t until = i < plan.news.size() ? plan.news[i].offset : new_data.size();
		if (until != to) {
			std::memcpy(new_data.data() + to, new_plain.data() + from,
				    static_cast<std::size_t>(until - to));
		}
	}
	std::vector<std::vector<std::byte>> windows(plan.news.size());
	std::vector<deflate::Rebuild> rebuilds;
	rebuilds.reserve(plan.news.size());
	std::vector<std::pair<std::size_t, std::size_t>> pieces;
	for (std::size_t i = 0; i < plan.news.size(); ++i) {
		const NewStream &s = plan.news[i];
		windows[i] = deflate::padded(
			new_plain.subspan(static_cast<std::size_t>(at[i].to), static_cast<std::size_t>(s.plain)));
		rebuilds.emplace_back(windows[i],
			recipes.subspan(static_cast<std::size_t>(recipe_at[i]), static_cast<std::size_t>(s.recipe)));
		if (!rebuilds.back().valid()) {
			return std::unexpected(rebuilds.back().reserved() ? ErrorCode::kUnsupported
									  : ErrorCode::kInvalidPatch);
		}
		for (std::size_t piece = 0; piece < rebuilds.back().pieces(); ++piece) {
			pieces.emplace_back(i, piece);
		}
	}
	const auto run = [&](std::size_t k) {
		if (!stop.stop_requested()) {
			rebuilds[pieces[k].first].run(pieces[k].second);
		}
	};
	if (workers != nullptr && workers->count() > 1 && pieces.size() > 1) {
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
		const std::optional<std::vector<std::byte>> rebuilt = rebuilds[i].join();
		if (!rebuilt || rebuilt->size() != plan.news[i].compressed) {
			return std::unexpected(ErrorCode::kInvalidPatch);
		}
		std::ranges::copy(*rebuilt, new_data.begin() + static_cast<std::ptrdiff_t>(plan.news[i].offset));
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
		// Each member header starts with one of these bytes.
		for (const int first : {0x50, 0x1F}) {
			const auto *at = data.data() + static_cast<std::size_t>(begin);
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
	const std::vector<std::uint64_t> starts = stream_starts(data, workers);
	std::vector<std::optional<deflate::Stream>> parsed(starts.size());
	const auto parse_one = [&](std::size_t i) {
		if (!stop.stop_requested()) {
			parsed[i] = deflate::parse(data.subspan(static_cast<std::size_t>(starts[i])), max_plain);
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
	for (std::size_t i = 0; i < starts.size(); ++i) {
		std::optional<deflate::Stream> &stream = parsed[i];
		if (!stream || starts[i] < end) {
			continue;
		}
		end = starts[i] + stream->size;
		out.push_back({.offset = starts[i], .stream = std::move(*stream)});
	}
	return out;
}

} // namespace weld::detail
