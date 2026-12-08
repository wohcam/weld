#include <zstd.h>

#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "format/encoder.hpp"
#include "format/format.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

template<class T> void release(std::vector<T> &values) noexcept
{
	std::vector<T>{}.swap(values);
}

std::uint64_t load_word(const std::uint8_t *bytes) noexcept
{
	std::uint64_t word = 0;
	std::memcpy(&word, bytes, sizeof word);
	return word;
}

// The top bit of each byte of word that is zero, with the first byte in memory as the lowest byte.
std::uint64_t zero_bytes(std::uint64_t word) noexcept
{
	constexpr std::uint64_t kLow = 0x7F7F7F7F7F7F7F7F;
	const std::uint64_t mask = ~(((word & kLow) + kLow) | word | kLow);
	if constexpr (std::endian::native == std::endian::big) {
		return std::byteswap(mask);
	}
	return mask;
}

// Each byte of a minus the same byte of b, modulo 256.
std::uint64_t subtract_bytes(std::uint64_t a, std::uint64_t b) noexcept
{
	constexpr std::uint64_t kHigh = 0x8080808080808080;
	return ((a | kHigh) - (b & ~kHigh)) ^ ((a ^ ~b) & kHigh);
}

// Steps through the differences of the pairs, taken in order as one sequence. No pair is empty.
class Differences {
public:
	explicit Differences(std::span<const DifferencePair> pairs) noexcept : pairs_(pairs) {}

	bool at_end() const noexcept { return index_ == pairs_.size(); }

	// Steps over the zero run here and returns its length.
	std::size_t skip_zeros() noexcept
	{
		std::size_t count = 0;
		while (index_ < pairs_.size()) {
			const DifferencePair &pair = pairs_[index_];
			const std::size_t same =
				common_prefix(pair.new_bytes.subspan(offset_), pair.old_bytes.subspan(offset_));
			count += same;
			offset_ += same;
			if (offset_ < pair.new_bytes.size()) {
				break;
			}
			next_pair();
		}
		return count;
	}

	// Appends the run of other bytes here to others and returns its length. The run ends before two zeros in a
	// row or a zero that is the last byte, so a lone zero between other bytes stays in it.
	std::size_t take_others(std::vector<std::byte> &others)
	{
		std::size_t count = 0;
		while (index_ < pairs_.size()) {
			const DifferencePair &pair = pairs_[index_];
			const auto *new_bytes = reinterpret_cast<const std::uint8_t *>(pair.new_bytes.data());
			const auto *old_bytes = reinterpret_cast<const std::uint8_t *>(pair.old_bytes.data());
			const std::size_t length = pair.new_bytes.size();
			std::size_t at = offset_;
			while (at + sizeof(std::uint64_t) < length) {
				const std::uint64_t a = load_word(new_bytes + at);
				const std::uint64_t b = load_word(old_bytes + at);
				const std::uint64_t zeros = zero_bytes(a ^ b);
				const std::uint64_t ninth =
					new_bytes[at + 8] == old_bytes[at + 8] ? std::uint64_t{1} << 63 : 0;
				const std::uint64_t stops = zeros & ((zeros >> 8) | ninth);
				const std::size_t take =
					stops == 0 ? 8 : static_cast<std::size_t>(std::countr_zero(stops)) / 8;
				if (take > 0) {
					const std::uint64_t differences = subtract_bytes(a, b);
					const std::size_t end = others.size();
					others.resize(end + take);
					std::memcpy(&others[end], &differences, take);
				}
				at += take;
				if (take < 8) {
					return count + finish_at(at);
				}
			}
			for (; at < length; ++at) {
				if (new_bytes[at] == old_bytes[at] && zero_follows(at)) {
					return count + finish_at(at);
				}
				others.push_back(static_cast<std::byte>(new_bytes[at] - old_bytes[at]));
			}
			count += length - offset_;
			next_pair();
		}
		return count;
	}

private:
	void next_pair() noexcept
	{
		++index_;
		offset_ = 0;
	}

	std::size_t finish_at(std::size_t at) noexcept
	{
		const std::size_t taken = at - offset_;
		offset_ = at;
		return taken;
	}

	// Whether the byte after the one at in the current pair is a zero difference or there is none.
	bool zero_follows(std::size_t at) const noexcept
	{
		const DifferencePair &pair = pairs_[index_];
		if (at + 1 < pair.new_bytes.size()) {
			return pair.new_bytes[at + 1] == pair.old_bytes[at + 1];
		}
		return index_ + 1 == pairs_.size() ||
		       pairs_[index_ + 1].new_bytes[0] == pairs_[index_ + 1].old_bytes[0];
	}

	std::span<const DifferencePair> pairs_;
	std::size_t index_ = 0;
	std::size_t offset_ = 0;
};

class BodyBuilder {
public:
	BodyBuilder(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::uint64_t chunk_size)
		: old_(old_data), new_(new_data), chunk_size_(chunk_size)
	{
	}

	void copy(const Copy &copy)
	{
		for (std::uint64_t done = 0; done < copy.length;) {
			const std::uint64_t length = std::min(copy.length - done, chunk_size_ - produced_);
			start_entry(static_cast<std::int64_t>(copy.old_pos + done) -
				    static_cast<std::int64_t>(old_pos_));
			copy_ = length;
			pairs_.push_back(
				{new_.subspan(copy.new_pos + done, length), old_.subspan(copy.old_pos + done, length)});
			old_pos_ = copy.old_pos + done + length;
			done += length;
			advance(length);
		}
	}

	void literal(std::uint64_t new_pos, std::uint64_t length)
	{
		for (std::uint64_t done = 0; done < length;) {
			const std::uint64_t part = std::min(length - done, chunk_size_ - produced_);
			if (!open_) {
				start_entry(0);
			}
			literal_ += part;
			const auto from = new_.subspan(new_pos + done, part);
			literals_.insert(literals_.end(), from.begin(), from.end());
			done += part;
			advance(part);
		}
	}

	// Closes the last chunk and frees what only building the body needed.
	void finish()
	{
		close_chunk();
		release(control_);
		release(pairs_);
		release(runs_);
		release(others_);
		release(literals_);
	}

	std::vector<std::byte> &body() { return body_; }
	std::vector<std::size_t> &chunk_ends() { return chunk_ends_; }
	std::uint64_t max_control() const { return max_control_; }
	std::uint64_t max_runs() const { return max_runs_; }

private:
	void start_entry(std::int64_t delta)
	{
		flush_entry();
		delta_ = delta;
		copy_ = 0;
		literal_ = 0;
		open_ = true;
	}

	void flush_entry()
	{
		if (open_) {
			put_uleb(control_, zigzag(delta_));
			put_uleb(control_, copy_);
			put_uleb(control_, literal_);
			open_ = false;
		}
	}

	void advance(std::uint64_t length)
	{
		produced_ += length;
		if (produced_ == chunk_size_) {
			close_chunk();
		}
	}

	void close_chunk()
	{
		flush_entry();
		if (produced_ == 0) {
			return;
		}
		runs_.clear();
		others_.clear();
		split_zero_runs(pairs_, runs_, others_);
		put_uleb(body_, control_.size());
		put_uleb(body_, runs_.size());
		put_uleb(body_, others_.size());
		for (const std::vector<std::byte> *section : {&control_, &runs_, &others_, &literals_}) {
			body_.insert(body_.end(), section->begin(), section->end());
		}
		chunk_ends_.push_back(body_.size());
		max_control_ = std::max<std::uint64_t>(max_control_, control_.size());
		max_runs_ = std::max<std::uint64_t>(max_runs_, runs_.size());
		control_.clear();
		pairs_.clear();
		literals_.clear();
		produced_ = 0;
		old_pos_ = 0;
	}

	std::span<const std::byte> old_;
	std::span<const std::byte> new_;
	std::uint64_t chunk_size_;
	std::vector<std::byte> body_;
	std::vector<std::size_t> chunk_ends_;
	std::vector<std::byte> control_;
	std::vector<DifferencePair> pairs_;
	std::vector<std::byte> runs_;
	std::vector<std::byte> others_;
	std::vector<std::byte> literals_;
	std::uint64_t produced_ = 0;
	std::uint64_t old_pos_ = 0;
	std::int64_t delta_ = 0;
	std::uint64_t copy_ = 0;
	std::uint64_t literal_ = 0;
	bool open_ = false;
	std::uint64_t max_control_ = 0;
	std::uint64_t max_runs_ = 0;
};

struct FreeCctx {
	void operator()(ZSTD_CCtx *context) const noexcept { ZSTD_freeCCtx(context); }
};

// The body is compressed as zstd jobs of a fixed size with a fixed overlap, so the frame does not depend on how
// many workers ran them. A 1 MiB floor keeps sub-MiB bodies in one job without splitting 2-4 MiB bodies into too few
// parallel jobs.
constexpr std::size_t kJobSize = std::size_t{1} << 20;
// libzstd runs single-threaded without allocating MT buffers for inputs up to ZSTDMT_JOBSIZE_MIN (512 KiB).
constexpr std::size_t kMtMinSize = std::size_t{512} << 10;
constexpr int kOverlapLog = 7;
constexpr unsigned kMaxWorkers = 32;

// The frame parameters zstd derives from the options for a body of this size.
ZSTD_compressionParameters frame_parameters(std::size_t body, const EncodeOptions &options) noexcept
{
	ZSTD_compressionParameters parameters = ZSTD_getCParams(options.level, body, 0);
	parameters.windowLog = static_cast<unsigned>(options.window_log);
	return ZSTD_adjustCParams(parameters, body, 0);
}

std::uint64_t job_size(const ZSTD_compressionParameters &parameters) noexcept
{
	return std::max<std::uint64_t>(kJobSize, std::uint64_t{1} << (parameters.windowLog - (9 - kOverlapLog)));
}

std::expected<std::vector<std::byte>, Error> compress(std::span<const std::byte> body, const EncodeOptions &options,
						      std::uint64_t held, std::uint64_t &window_log)
{
	const std::unique_ptr<ZSTD_CCtx, FreeCctx> context(ZSTD_createCCtx());
	if (!context) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
	std::vector<std::byte> frame(ZSTD_compressBound(body.size()));
	std::size_t result = configure(context.get(), options, zstd_workers(body.size(), options, held + frame.size()));
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_compress2(context.get(), frame.data(), frame.size(), body.data(), body.size());
	}
	if (ZSTD_isError(result) != 0) {
		const ErrorCode code = ZSTD_getErrorCode(result) == ZSTD_error_memory_allocation
					       ? ErrorCode::kOutOfMemory
					       : ErrorCode::kInvalidArgument;
		return std::unexpected(make_error(code, 0, ZSTD_getErrorName(result)));
	}
	frame.resize(result);

	ZSTD_frameHeader header{};
	if (ZSTD_getFrameHeader(&header, frame.data(), frame.size()) != 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "zstd wrote an unreadable frame"));
	}
	const std::uint64_t window = std::max<std::uint64_t>(header.windowSize, 1);
	window_log = std::max(kMinWindowLog, static_cast<std::uint64_t>(std::bit_width(window - 1)));
	return frame;
}

} // namespace

void split_zero_runs(std::span<const DifferencePair> pairs, std::vector<std::byte> &runs,
		     std::vector<std::byte> &others)
{
	Differences differences(pairs);
	while (!differences.at_end()) {
		const std::size_t zeros = differences.skip_zeros();
		const std::size_t other = differences.take_others(others);
		put_uleb(runs, zeros);
		put_uleb(runs, other);
	}
}

std::size_t configure(ZSTD_CCtx *context, const EncodeOptions &options, unsigned workers) noexcept
{
	std::size_t result = ZSTD_CCtx_setParameter(context, ZSTD_c_compressionLevel, options.level);
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_windowLog, options.window_log);
	}
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
	}
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_nbWorkers, static_cast<int>(workers));
	}
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_jobSize, static_cast<int>(kJobSize));
	}
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_overlapLog, kOverlapLog);
	}
	return result;
}

// zstd compresses a body of up to one minimum job on the calling thread. Otherwise each worker that gets a job
// holds a context, a job's output waits in a buffer until it is flushed, which can be after later jobs finish, and
// the input buffer has a job's room per worker and three more.
std::uint64_t zstd_memory(std::size_t body, const EncodeOptions &options, unsigned workers) noexcept
{
	constexpr std::uint64_t kOverhead = std::uint64_t{64} << 10;
	const ZSTD_compressionParameters parameters = frame_parameters(body, options);
	const std::uint64_t context = ZSTD_estimateCCtxSize_usingCParams(parameters);
	if (body <= kMtMinSize) {
		return context + kOverhead;
	}
	const std::uint64_t job = job_size(parameters);
	const std::uint64_t jobs = (body + job - 1) / job;
	const std::uint64_t outputs = std::min<std::uint64_t>(jobs, (2 * std::uint64_t{workers}) + 3);
	return (std::min<std::uint64_t>(workers, jobs) * context) + (outputs * ZSTD_compressBound(job)) +
	       ((workers + std::uint64_t{3}) * job) + kOverhead;
}

unsigned zstd_workers(std::size_t body, const EncodeOptions &options, std::uint64_t held) noexcept
{
	const std::uint64_t job = job_size(frame_parameters(body, options));
	const std::uint64_t jobs = std::max<std::uint64_t>(1, (body + job - 1) / job);
	auto workers =
		static_cast<unsigned>(std::min<std::uint64_t>({std::max(1U, options.threads), jobs, kMaxWorkers}));
	if (options.memory_budget != 0) {
		while (workers > 1 && held + zstd_memory(body, options, workers) > options.memory_budget) {
			--workers;
		}
	}
	return workers;
}

std::vector<ChunkHash> hash_chunks(std::span<const std::byte> new_data, std::uint64_t chunk_size, Workers *workers)
{
	if (chunk_size == 0 || new_data.size() <= chunk_size) {
		return {};
	}
	const auto size = static_cast<std::size_t>(chunk_size);
	std::vector<ChunkHash> hashes((new_data.size() + size - 1) / size);
	const auto one = [&](std::size_t c) {
		const std::size_t at = c * size;
		hashes[c] = chunk_hash(c, new_data.subspan(at, std::min(size, new_data.size() - at)));
	};
	if (workers != nullptr && workers->count() > 1) {
		workers->run(hashes.size(), one);
	} else {
		for (std::size_t c = 0; c < hashes.size(); ++c) {
			one(c);
		}
	}
	return hashes;
}

PreparedPatch prepare_patch(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			    std::span<const Copy> copies, std::uint64_t chunk_size, Workers *workers)
{
	chunk_size = std::min<std::uint64_t>(chunk_size, new_data.size());
	struct ChunkResult {
		std::vector<std::byte> body;
		std::uint64_t max_control = 0;
		std::uint64_t max_runs = 0;
	};
	const auto result_of = [](BodyBuilder &builder) {
		return ChunkResult{.body = std::move(builder.body()),
				   .max_control = builder.max_control(),
				   .max_runs = builder.max_runs(),
		};
	};
	PreparedPatch out;
	out.chunk_size = chunk_size;
	if (workers != nullptr && workers->count() > 1 && chunk_size > 0 && new_data.size() > chunk_size) {
		// Every chunk starts at old position 0, so each is built on its own from the copies that reach it.
		const auto num_chunks = static_cast<std::size_t>((new_data.size() + chunk_size - 1) / chunk_size);
		std::vector<std::size_t> first_copy(num_chunks);
		std::size_t idx = 0;
		for (std::size_t c = 0; c < num_chunks; ++c) {
			const std::uint64_t begin = static_cast<std::uint64_t>(c) * chunk_size;
			while (idx < copies.size() &&
			       (copies[idx].length == 0 || copies[idx].new_pos + copies[idx].length <= begin)) {
				++idx;
			}
			first_copy[c] = idx;
		}
		std::vector<ChunkResult> results(num_chunks);
		workers->run(num_chunks, [&](std::size_t c) {
			const std::uint64_t begin = static_cast<std::uint64_t>(c) * chunk_size;
			const std::uint64_t end = std::min<std::uint64_t>(new_data.size(), begin + chunk_size);
			BodyBuilder builder(old_data, new_data, chunk_size);
			std::uint64_t at = begin;
			for (std::size_t k = first_copy[c]; k < copies.size() && copies[k].new_pos < end; ++k) {
				const Copy &copy = copies[k];
				if (copy.length == 0) {
					continue;
				}
				const std::uint64_t clip_begin = std::max(copy.new_pos, at);
				const std::uint64_t clip_end = std::min(copy.new_pos + copy.length, end);
				if (clip_begin > at) {
					builder.literal(at, clip_begin - at);
				}
				if (clip_end > clip_begin) {
					const std::uint64_t skip = clip_begin - copy.new_pos;
					builder.copy({.new_pos = clip_begin,
						      .old_pos = copy.old_pos + skip,
						      .length = clip_end - clip_begin});
				}
				at = clip_end;
			}
			if (end > at) {
				builder.literal(at, end - at);
			}
			builder.finish();
			results[c] = result_of(builder);
		});
		std::size_t total_body = 0;
		for (const ChunkResult &r : results) {
			total_body += r.body.size();
		}
		out.body.reserve(total_body);
		out.chunk_ends.reserve(num_chunks);
		for (ChunkResult &r : results) {
			out.body.insert(out.body.end(), r.body.begin(), r.body.end());
			out.chunk_ends.push_back(out.body.size());
			out.max_control = std::max(out.max_control, r.max_control);
			out.max_runs = std::max(out.max_runs, r.max_runs);
			release(r.body);
		}
		return out;
	}
	BodyBuilder builder(old_data, new_data, chunk_size);
	std::uint64_t at = 0;
	for (const Copy &copy : copies) {
		builder.literal(at, copy.new_pos - at);
		builder.copy(copy);
		at = copy.new_pos + copy.length;
	}
	builder.literal(at, new_data.size() - at);
	builder.finish();
	out.chunk_ends = std::move(builder.chunk_ends());
	ChunkResult result = result_of(builder);
	out.body = std::move(result.body);
	out.max_control = result.max_control;
	out.max_runs = result.max_runs;
	return out;
}

std::expected<std::vector<std::byte>, Error> finish_patch(PreparedPatch prepared, std::uint64_t old_size,
							  std::uint64_t new_size, const PatchHashes &hashes,
							  const EncodeOptions &options, const ExeEncoding *exe,
							  Workers *workers)
{
	Header header;
	header.old_size = old_size;
	header.new_size = new_size;
	header.old_hash = hashes.old_hash;
	header.new_hash = hashes.new_hash;
	header.chunk_size = prepared.chunk_size;
	header.control_size = prepared.max_control;
	header.runs_size = prepared.max_runs;
	const std::span<const std::byte> body = prepared.body;
	std::vector<ChunkEntry> chunks(prepared.chunk_ends.size());
	std::vector<FrameEntry> frames;
	std::vector<std::size_t> frame_ends;
	{
		std::size_t begin = 0;
		std::uint64_t in_frame = 0;
		std::uint64_t held = 0;
		for (std::size_t c = 0; c < chunks.size(); ++c) {
			const std::size_t end = prepared.chunk_ends[c];
			chunks[c].content = end - begin;
			if (chunks.size() > 1) {
				chunks[c].hash = hashes.chunks[c];
			}
			in_frame += end - begin;
			++held;
			begin = end;
			if (in_frame >= options.frame_content || c + 1 == chunks.size()) {
				frames.push_back({.frame = {}, .chunks = held});
				frame_ends.push_back(end);
				in_frame = 0;
				held = 0;
			}
		}
	}
	const std::size_t count = frames.size();
	const auto content = [&](std::size_t f) {
		const std::size_t begin = f == 0 ? 0 : frame_ends[f - 1];
		return body.subspan(begin, frame_ends[f] - begin);
	};
	std::vector<std::vector<std::byte>> compressed_frames(count);
	std::vector<std::uint64_t> window_logs(count, kMinWindowLog);
	std::vector<std::optional<Error>> failures(count);
	// A frame that is no smaller than its content is replaced by the content as it is.
	const auto code = [&](std::size_t f, const EncodeOptions &frame_options, std::uint64_t held) {
		std::expected<std::vector<std::byte>, Error> frame =
			compress(content(f), frame_options, held, window_logs[f]);
		if (!frame) {
			failures[f] = std::move(frame.error());
		} else if (frame->size() < content(f).size()) {
			frames[f].frame = {.codec = Codec::kZstd, .size = frame->size()};
			compressed_frames[f] = std::move(*frame);
		} else {
			frames[f].frame = {.codec = Codec::kRaw, .size = content(f).size()};
		}
	};
	{
		if (workers != nullptr && workers->count() > 1 && count > 1 && options.memory_budget == 0) {
			EncodeOptions shared = options;
			shared.threads = std::max(1U, workers->count() / static_cast<unsigned>(std::min<std::size_t>(
										 count, workers->count())));
			workers->run(count, [&](std::size_t f) { code(f, shared, 0); });
		} else {
			for (std::size_t f = 0; f < count; ++f) {
				code(f, options, options.held + prepared.body.capacity());
			}
		}
	}
	for (std::size_t f = 0; f < count; ++f) {
		if (std::optional<Error> &failure = failures[f]; failure) {
			return std::unexpected(std::move(*failure));
		}
		if (frames[f].frame.codec == Codec::kZstd) {
			header.window_log = std::max(header.window_log, window_logs[f]);
		}
	}
	std::vector<std::byte> map_frame;
	if (exe != nullptr) {
		header.flags = kExecutableAware;
		header.exe = exe->group;
		header.exe.map_size = exe->map.size();
		std::uint64_t map_window_log = 0;
		std::expected<std::vector<std::byte>, Error> compressed =
			std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, ""));
		{
			compressed =
				compress(exe->map, options, options.held + prepared.body.capacity(), map_window_log);
		}
		if (!compressed) {
			return compressed;
		}
		if (compressed->size() < exe->map.size()) {
			header.exe.map_frame = {.codec = Codec::kZstd, .size = compressed->size()};
			map_frame = std::move(*compressed);
			header.window_log = std::max(header.window_log, map_window_log);
		} else {
			header.exe.map_frame = {.codec = Codec::kRaw, .size = exe->map.size()};
			map_frame.assign(exe->map.begin(), exe->map.end());
		}
	}
	std::vector<std::byte> index;
	encode_index(frames, chunks, false, index);
	std::uint64_t frames_size = 0;
	for (const FrameEntry &entry : frames) {
		frames_size += entry.frame.size;
	}
	header.flags |= kCompactHashes;
	std::vector<std::byte> patch = encode_header(header);
	if (patch.size() + index.size() + map_frame.size() + frames_size >= kCompactPatch) {
		header.flags &= ~kCompactHashes;
		patch = encode_header(header);
		index.clear();
		encode_index(frames, chunks, header.chunk_hashes(), index);
	}
	patch.reserve(patch.size() + index.size() + map_frame.size() + frames_size);
	patch.insert(patch.end(), index.begin(), index.end());
	patch.insert(patch.end(), map_frame.begin(), map_frame.end());
	for (std::size_t f = 0; f < count; ++f) {
		if (frames[f].frame.codec == Codec::kRaw) {
			const std::span<const std::byte> raw = content(f);
			patch.insert(patch.end(), raw.begin(), raw.end());
		} else {
			patch.insert(patch.end(), compressed_frames[f].begin(), compressed_frames[f].end());
			release(compressed_frames[f]);
		}
	}
	return patch;
}

std::expected<std::vector<std::byte>, Error> encode(std::span<const std::byte> old_data,
						    std::span<const std::byte> new_data, std::span<const Copy> copies,
						    const EncodeOptions &options, const ExeEncoding *exe)
{
	PreparedPatch prepared = prepare_patch(old_data, new_data, copies, options.chunk_size);
	PatchHashes hashes;
	{
		hashes.old_hash = exe != nullptr ? exe->old_hash : hash_of(old_data);
		hashes.new_hash = hash_of(new_data);
		hashes.chunks = hash_chunks(new_data, prepared.chunk_size);
	}
	EncodeOptions with_copies = options;
	with_copies.held += copies.size_bytes();
	return finish_patch(std::move(prepared), old_data.size(), new_data.size(), hashes, with_copies, exe);
}

} // namespace weld::detail
