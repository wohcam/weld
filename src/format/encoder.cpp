#include <zstd.h>

#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "format/codecs.hpp"
#include "format/encoder.hpp"
#include "format/format.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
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

	std::array<std::vector<std::byte>, kSections> &sections() { return sections_; }
	std::vector<Sections> &chunk_sizes() { return chunk_sizes_; }
	std::uint64_t max_control() const { return max_control_; }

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
		const std::array<std::vector<std::byte> *, kSections> parts{&control_, &runs_, &others_, &literals_};
		Sections sizes{};
		max_control_ = std::max<std::uint64_t>(max_control_, control_.size());
		for (std::size_t s = 0; s < kSections; ++s) {
			sizes[s] = parts[s]->size();
			if (sections_[s].empty()) {
				sections_[s].swap(*parts[s]);
			} else {
				sections_[s].insert(sections_[s].end(), parts[s]->begin(), parts[s]->end());
			}
		}
		chunk_sizes_.push_back(sizes);
		control_.clear();
		pairs_.clear();
		literals_.clear();
		produced_ = 0;
		old_pos_ = 0;
	}

	std::span<const std::byte> old_;
	std::span<const std::byte> new_;
	std::uint64_t chunk_size_;
	std::array<std::vector<std::byte>, kSections> sections_;
	std::vector<Sections> chunk_sizes_;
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

// How many in a hundred of the places sampled in content look random.
std::size_t random_share(std::span<const std::byte> content) noexcept
{
	constexpr std::size_t kSpacing = std::size_t{16} << 10;
	constexpr std::size_t kSample = 1024;
	std::size_t samples = 0;
	std::size_t random = 0;
	for (std::size_t at = 0; at + kSample <= content.size(); at += kSpacing) {
		++samples;
		random += static_cast<std::size_t>(looks_random(content.subspan(at, kSample)));
	}
	return samples == 0 ? 0 : random * 100 / samples;
}

bool mostly_random(std::span<const std::byte> content) noexcept
{
	return random_share(content) >= 90;
}

// Whether the end of content, from begin on, repeats something of the window before each byte. It looks at the strings
// of eight bytes whose hash picks them, one in 64.
bool repeats(std::span<const std::byte> content, std::size_t begin, std::size_t window)
{
	constexpr unsigned kTableLog = 18;
	std::vector<std::uint32_t> last(std::size_t{1} << kTableLog);
	const std::size_t from = begin - std::min(begin, window);
	for (std::size_t at = from; at + sizeof(std::uint64_t) <= content.size(); ++at) {
		std::uint64_t word = 0;
		std::memcpy(&word, &content[at], sizeof(word));
		const std::uint64_t hash = word * 0x9E3779B97F4A7C15ULL;
		if ((hash >> 58U) != 0) {
			continue;
		}
		std::uint32_t &before =
			last[static_cast<std::size_t>((hash >> (58U - kTableLog)) & ((1U << kTableLog) - 1))];
		if (before != 0 && at >= begin &&
		    std::memcmp(&content[from + before - 1], &content[at], sizeof(word)) == 0) {
			return true;
		}
		before = static_cast<std::uint32_t>(at - from + 1);
	}
	return false;
}

// Sets how zstd searches the next jobs. In noise it hardly looks for matches, which take most of the time there and
// save nothing but where noise repeats, which the search for distant matches finds. The strategy stays the slowest one,
// which still codes a block that shrinks by less than a 64th.
std::size_t set_search(ZSTD_CCtx *context, bool noise) noexcept
{
	// Zero leaves a parameter to the level.
	constexpr std::array<std::pair<ZSTD_cParameter, int>, 6> kNoise{{{ZSTD_c_strategy, ZSTD_btultra2},
									 {ZSTD_c_searchLog, 1},
									 {ZSTD_c_hashLog, 14},
									 {ZSTD_c_chainLog, 14},
									 {ZSTD_c_minMatch, 6},
									 {ZSTD_c_targetLength, 8}}};
	std::size_t result = 0;
	for (const auto &[parameter, value] : kNoise) {
		if (ZSTD_isError(result) == 0) {
			result = ZSTD_CCtx_setParameter(context, parameter, noise ? value : 0);
		}
	}
	return result;
}

// Compresses body with a search for each job. The frame does not depend on the thread count, as each job is made
// before the parameters of the next one are set.
std::size_t compress_jobs(ZSTD_CCtx *context, std::span<std::byte> frame, std::span<const std::byte> body,
			  std::span<const char> noise, std::size_t job)
{
	std::size_t result = ZSTD_CCtx_setParameter(context, ZSTD_c_enableLongDistanceMatching, ZSTD_ps_enable);
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setPledgedSrcSize(context, body.size());
	}
	ZSTD_outBuffer out{.dst = frame.data(), .size = frame.size(), .pos = 0};
	for (std::size_t i = 0; i < noise.size() && ZSTD_isError(result) == 0; ++i) {
		const auto part = body.subspan(i * job, std::min(job, body.size() - (i * job)));
		const bool last = i + 1 == noise.size();
		const unsigned made = ZSTD_getFrameProgression(context).currentJobID;
		ZSTD_inBuffer in{.src = part.data(), .size = part.size(), .pos = 0};
		result = set_search(context, noise[i] != 0);
		while (ZSTD_isError(result) == 0) {
			result = ZSTD_compressStream2(context, &out, &in, last ? ZSTD_e_end : ZSTD_e_continue);
			if (last ? result == 0
				 : in.pos == in.size && ZSTD_getFrameProgression(context).currentJobID != made) {
				break;
			}
		}
	}
	return ZSTD_isError(result) != 0 ? result : out.pos;
}

std::expected<std::vector<std::byte>, Error> compress(std::span<const std::byte> body, const EncodeOptions &options,
						      std::uint64_t held, std::uint64_t &window_log)
{
	const std::unique_ptr<ZSTD_CCtx, FreeCctx> context(
		ZSTD_createCCtx_advanced({.customAlloc = allocate_bytes, .customFree = free_bytes, .opaque = nullptr}));
	if (!context) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
	std::vector<std::byte> frame(ZSTD_compressBound(body.size()));
	std::size_t result = configure(context.get(), options, zstd_workers(body.size(), options, held + frame.size()));
	// Lower levels give up on noise soon enough.
	constexpr int kSlowLevel = 13;
	std::vector<char> noise;
	const auto job = static_cast<std::size_t>(job_size(frame_parameters(body.size(), options)));
	for (std::size_t at = 0; options.level >= kSlowLevel && at < body.size(); at += job) {
		noise.push_back(mostly_random(body.subspan(at, std::min(job, body.size() - at))) ? 1 : 0);
	}
	if (ZSTD_isError(result) == 0) {
		result = std::ranges::contains(noise, 1)
				 ? compress_jobs(context.get(), frame, body, noise, job)
				 : ZSTD_compress2(context.get(), frame.data(), frame.size(), body.data(), body.size());
	}
	if (ZSTD_isError(result) != 0) {
		const ErrorCode code = ZSTD_getErrorCode(result) == ZSTD_error_memory_allocation
					       ? ErrorCode::kOutOfMemory
					       : ErrorCode::kInvalidArgument;
		return std::unexpected(make_error(code, 0, ZSTD_getErrorName(result)));
	}
	frame.resize(result);

	ZSTD_frameHeader header{};
	if (ZSTD_getFrameHeader_advanced(&header, frame.data(), frame.size(), ZSTD_f_zstd1_magicless) != 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "zstd wrote an unreadable frame"));
	}
	const std::uint64_t window = std::max<std::uint64_t>(header.windowSize, 1);
	window_log = std::max(kMinWindowLog, static_cast<std::uint64_t>(std::bit_width(window - 1)));
	return frame;
}

// How many threads may each make a part of the largest of contents at once while the encoder holds held bytes.
unsigned lzma2_threads(std::span<const std::span<const std::byte>> contents, const EncodeOptions &options,
		       std::uint64_t held) noexcept
{
	if (options.memory_budget == 0) {
		return options.threads;
	}
	std::size_t largest = 0;
	for (const std::span<const std::byte> content : contents) {
		largest = std::max(largest, content.size());
	}
	const std::uint64_t each =
		lzma2_part_memory(largest, options.level, static_cast<std::uint64_t>(options.window_log));
	const std::uint64_t fit = options.memory_budget > held ? (options.memory_budget - held) / each : 0;
	return static_cast<unsigned>(std::clamp<std::uint64_t>(fit, 1, std::max(1U, options.threads)));
}

// Contents as LZMA2 frames, whose parts are compressed side by side. The slow levels choose for each part what LZMA codes
// its literals and positions by: all of a small frame is tried, and samples of a larger one's parts. Noise is stored, or
// compressed at a fast level where it repeats something.
std::expected<std::vector<std::vector<std::byte>>, Error>
compress_lzma2(std::span<const std::span<const std::byte>> contents, const EncodeOptions &options, Workers &workers)
{
	// The first few differ the most, and are the ones to try on samples.
	constexpr std::array<LzmaModel, 14> kModels{{{3, 0, 0},
						     {3, 0, 2},
						     {0, 0, 0},
						     {1, 0, 0},
						     {4, 0, 0},
						     {2, 1, 0},
						     {4, 0, 2},
						     {3, 1, 2},
						     {2, 0, 0},
						     {0, 1, 0},
						     {0, 0, 1},
						     {1, 1, 1},
						     {1, 1, 2},
						     {3, 1, 0}}};
	constexpr std::size_t kSampledModels = 8;
	constexpr int kSlowLevel = 13;
	constexpr std::size_t kTryAll = std::size_t{1} << 20;
	// Small sections can take fewer bytes at xz's preset 9 than at its extreme variant.
	constexpr std::size_t kTryPlain = std::size_t{256} << 10;
	constexpr int kPlainLevel = 18;
	using Made = std::expected<std::vector<std::byte>, Error>;
	struct Job {
		std::size_t content = 0;
		std::size_t part = 0;
		std::size_t size = 0;
		int level = 0;
		LzmaModel model;
		// Whether other jobs make the same frame with other models or levels.
		bool rivals = false;
		// How many in a hundred of the part's samples look random.
		std::size_t noise = 0;
		Made made;
	};
	const auto window_log = static_cast<std::uint64_t>(options.window_log);
	const bool slow = options.level >= kSlowLevel;
	std::vector<Job> jobs;
	for (std::size_t c = 0; c < contents.size(); ++c) {
		const std::size_t size = contents[c].size();
		if (slow && size != 0 && size <= kTryAll && !mostly_random(contents[c])) {
			for (const LzmaModel &model : kModels) {
				Job job{.content = c,
					.size = size,
					.level = options.level,
					.model = model,
					.rivals = true,
					.made = {}};
				jobs.push_back(job);
				if (size <= kTryPlain && options.level > kPlainLevel) {
					job.level = kPlainLevel;
					jobs.push_back(std::move(job));
				}
			}
			continue;
		}
		const std::size_t length = lzma2_part(size);
		for (std::size_t p = 0; p * length < size; ++p) {
			const std::size_t part = std::min(length, size - (p * length));
			jobs.push_back({.content = c,
					.part = p,
					.size = part,
					.level = options.level,
					.model = {},
					.noise = random_share(contents[c].subspan(p * length, part)),
					.made = {}});
		}
	}
	const auto part_of = [&](const Job &job) {
		return contents[job.content].subspan(job.part * lzma2_part(contents[job.content].size()), job.size);
	};

	// The first few models on samples of the parts that take a slow level.
	struct Trial {
		std::size_t job = 0;
		std::size_t model = 0;
		std::expected<std::size_t, Error> size = 0;
	};
	std::vector<Trial> trials;
	for (std::size_t i = 0; i < jobs.size(); ++i) {
		for (std::size_t m = 0; slow && !jobs[i].rivals && jobs[i].noise < 50 && m < kSampledModels; ++m) {
			trials.push_back({.job = i, .model = m});
		}
	}
	workers.run(trials.size(), [&](std::size_t t) {
		constexpr std::size_t kSamples = 8;
		constexpr std::size_t kSample = std::size_t{32} << 10;
		constexpr int kSampleLevel = 8;
		const std::span<const std::byte> part = part_of(jobs[trials[t].job]);
		std::vector<std::byte> samples;
		for (std::size_t i = 0; i < kSamples && part.size() > kSamples * kSample; ++i) {
			// The models tell positions apart by up to their lowest 4 bits.
			const std::size_t at = (part.size() * ((2 * i) + 1) / (2 * kSamples)) & ~std::size_t{15};
			const auto sample = part.subspan(at, std::min(kSample, part.size() - at));
			samples.insert(samples.end(), sample.begin(), sample.end());
		}
		trials[t].size = compress_lzma2_part(samples.empty() ? part : samples, 0, kSampleLevel, window_log,
						     kModels[trials[t].model])
					 .transform([](const std::vector<std::byte> &tried) { return tried.size(); });
	});
	std::vector<std::size_t> least(jobs.size(), std::numeric_limits<std::size_t>::max());
	for (Trial &trial : trials) {
		if (!trial.size) {
			return std::unexpected(std::move(trial.size.error()));
		}
		if (*trial.size < least[trial.job]) {
			least[trial.job] = *trial.size;
			jobs[trial.job].model = kModels[trial.model];
		}
	}

	auto order = std::views::iota(std::size_t{0}, jobs.size()) | std::ranges::to<std::vector>();
	std::ranges::stable_sort(order, std::ranges::greater{}, [&](std::size_t i) { return jobs[i].size; });
	workers.run(jobs.size(), [&](std::size_t i) {
		// Noise takes the slow levels ages and gains nothing by them.
		constexpr int kNoiseLevel = 2;
		constexpr int kMixedLevel = 8;
		Job &job = jobs[order[i]];
		const std::span<const std::byte> content = contents[job.content];
		const std::size_t begin = job.part * lzma2_part(content.size());
		if (job.noise == 100 &&
		    !repeats(content.first(begin + job.size), begin, std::size_t{1} << window_log)) {
			job.made = store_lzma2_part(content, job.part);
			return;
		}
		if (job.noise >= 50) {
			job.level = std::min(job.level, job.noise >= 90 ? kNoiseLevel : kMixedLevel);
		}
		job.made = compress_lzma2_part(content, job.part, job.level, window_log, job.model);
	});
	std::vector<std::vector<std::byte>> frames(contents.size());
	for (Job &job : jobs) {
		if (!job.made) {
			return std::unexpected(std::move(job.made.error()));
		}
		std::vector<std::byte> &frame = frames[job.content];
		if (!job.rivals) {
			frame.insert(frame.end(), job.made->begin(), job.made->end());
		} else if (frame.empty() || job.made->size() < frame.size()) {
			frame = std::move(*job.made);
		}
	}
	return frames;
}

// The highest level that codes a frame in a time that does not show in a quick diff of the new file, or 0.
int spare_level(std::uint64_t frame, std::uint64_t new_size) noexcept
{
	constexpr std::array<int, 3> kLevels{12, 9, 6};
	std::uint64_t most = (std::uint64_t{8} << 10U) + (new_size >> 14U);
	for (const int level : kLevels) {
		if (frame <= most) {
			return level;
		}
		most *= 4;
	}
	return 0;
}

// Eight samples of 1 KiB spread over content all look random.
bool looks_like_noise(std::span<const std::byte> content) noexcept
{
	constexpr std::size_t kSamples = 8;
	constexpr std::size_t kSample = 1024;
	if (content.size() < kSamples * kSample) {
		return false;
	}
	for (std::size_t i = 0; i < kSamples; ++i) {
		if (!looks_random(content.subspan(i * ((content.size() - kSample) / (kSamples - 1)), kSample))) {
			return false;
		}
	}
	return true;
}

} // namespace

std::expected<std::vector<std::byte>, Error> compress_frame(std::span<const std::byte> content,
							    const EncodeOptions &options, std::uint64_t held,
							    std::uint64_t &window_log)
{
	switch (options.codec) {
	case Codec::kZstd:
		return compress(content, options, held, window_log);
	case Codec::kLzma2: {
		window_log = lzma2_dictionary_log(content.size(), static_cast<std::uint64_t>(options.window_log));
		const std::span contents(&content, 1);
		Workers workers(lzma2_threads(contents, options, held));
		std::expected<std::vector<std::vector<std::byte>>, Error> frames =
			compress_lzma2(contents, options, workers);
		if (!frames) {
			return std::unexpected(std::move(frames.error()));
		}
		return std::move(frames->front());
	}
	case Codec::kLz4:
		return compress_lz4(content, options.level);
	case Codec::kDefault:
	case Codec::kRaw:
		break;
	}
	return std::vector<std::byte>(content.begin(), content.end());
}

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
		result = ZSTD_CCtx_setParameter(context, ZSTD_c_format, ZSTD_f_zstd1_magicless);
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

std::vector<ChunkHash> hash_chunks(std::span<const std::byte> new_data, std::uint64_t chunk_size, Workers *workers,
				   Release release)
{
	if (chunk_size == 0 || new_data.size() <= chunk_size) {
		return {};
	}
	const auto size = static_cast<std::size_t>(chunk_size);
	std::vector<ChunkHash> hashes((new_data.size() + size - 1) / size);
	const auto one = [&](std::size_t c) {
		const std::size_t at = c * size;
		const std::span<const std::byte> chunk = new_data.subspan(at, std::min(size, new_data.size() - at));
		hashes[c] = chunk_hash(c, chunk);
		if (release != nullptr) {
			release(chunk);
		}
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

HashJobs::HashJobs(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::uint64_t chunk_size)
	: old_(old_data),
	  new_(new_data),
	  chunk_size_(static_cast<std::size_t>(chunk_size)),
	  old_leaves_(std::max<std::size_t>(1, (old_data.size() + kLeafSize - 1) / kLeafSize)),
	  new_leaves_(std::max<std::size_t>(1, (new_data.size() + kLeafSize - 1) / kLeafSize)),
	  chunks_(chunk_size == 0 || new_data.size() <= chunk_size ? 0
								   : (new_data.size() + chunk_size_ - 1) / chunk_size_)
{
}

void HashJobs::run(std::size_t job) noexcept
{
	const auto leaf = [](std::span<const std::byte> data, std::size_t i) {
		const std::size_t at = i * kLeafSize;
		return leaf_digest(i, data.subspan(at, std::min(kLeafSize, data.size() - at)));
	};
	if (job < old_leaves_.size()) {
		old_leaves_[job] = leaf(old_, job);
		return;
	}
	job -= old_leaves_.size();
	if (job < new_leaves_.size()) {
		new_leaves_[job] = leaf(new_, job);
		return;
	}
	job -= new_leaves_.size();
	const std::size_t at = job * chunk_size_;
	chunks_[job] = chunk_hash(job, new_.subspan(at, std::min(chunk_size_, new_.size() - at)));
}

PatchHashes HashJobs::finish()
{
	const auto root = [](std::span<const Hash> leaves, std::uint64_t size) {
		HashTree tree;
		for (const Hash &digest : leaves) {
			tree.push(digest);
		}
		return tree.root(size);
	};
	return {.old_hash = root(old_leaves_, old_.size()),
		.new_hash = root(new_leaves_, new_.size()),
		.chunks = std::move(chunks_)};
}

namespace {

void allocate_sections(PreparedPatch &patch)
{
	for (std::size_t s = 0; s < kSections; ++s) {
		patch.sections[s] =
			std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(patch.sizes[s]));
	}
}

} // namespace

PreparedPatch prepare_patch(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			    std::span<const Copy> copies, std::uint64_t chunk_size, Workers *workers, Release release,
			    HashJobs *hashes)
{
	const std::size_t extra = hashes != nullptr ? hashes->count() : 0;
	chunk_size = std::min<std::uint64_t>(chunk_size, new_data.size());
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
		std::vector<std::optional<BodyBuilder>> builders(num_chunks);
		// The builders take longer than the hash jobs, so they go first.
		workers->run(num_chunks + extra, [&](std::size_t c) {
			if (c >= num_chunks) {
				hashes->run(c - num_chunks);
				return;
			}
			const std::uint64_t begin = static_cast<std::uint64_t>(c) * chunk_size;
			const std::uint64_t end = std::min<std::uint64_t>(new_data.size(), begin + chunk_size);
			BodyBuilder &builder = builders[c].emplace(old_data, new_data, chunk_size);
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
			if (release != nullptr) {
				release(new_data.subspan(begin, end - begin));
				for (std::size_t k = first_copy[c]; k < copies.size() && copies[k].new_pos < end; ++k) {
					release(old_data.subspan(copies[k].old_pos, copies[k].length));
				}
			}
		});
		std::vector<Sections> starts(num_chunks);
		for (std::size_t c = 0; c < num_chunks; ++c) {
			// NOLINTNEXTLINE(bugprone-unchecked-optional-access): workers->run emplaced every builder.
			BodyBuilder &builder = *builders[c];
			starts[c] = out.sizes;
			for (std::size_t s = 0; s < kSections; ++s) {
				out.sizes[s] += builder.sections()[s].size();
			}
			out.chunks.insert(out.chunks.end(), builder.chunk_sizes().begin(), builder.chunk_sizes().end());
			out.max_control = std::max(out.max_control, builder.max_control());
		}
		allocate_sections(out);
		workers->run(num_chunks, [&](std::size_t c) {
			for (std::size_t s = 0; s < kSections; ++s) {
				// NOLINTNEXTLINE(bugprone-unchecked-optional-access): workers->run emplaced every builder.
				std::ranges::copy(builders[c]->sections()[s], out.sections[s].get() + starts[c][s]);
			}
			builders[c].reset();
		});
		return out;
	}
	if (extra != 0) {
		if (workers != nullptr) {
			workers->run(extra, [&](std::size_t job) { hashes->run(job); });
		} else {
			for (std::size_t job = 0; job < extra; ++job) {
				hashes->run(job);
			}
		}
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
	for (std::size_t s = 0; s < kSections; ++s) {
		out.sizes[s] = builder.sections()[s].size();
	}
	allocate_sections(out);
	for (std::size_t s = 0; s < kSections; ++s) {
		std::ranges::copy(builder.sections()[s], out.sections[s].get());
	}
	out.chunks = std::move(builder.chunk_sizes());
	out.max_control = builder.max_control();
	return out;
}

std::uint64_t prepared_size(const PreparedPatch &prepared) noexcept
{
	return std::accumulate(prepared.sizes.begin(), prepared.sizes.end(), std::uint64_t{0});
}

std::uint64_t prepared_capacity(const PreparedPatch &prepared) noexcept
{
	return prepared_size(prepared) + (prepared.chunks.capacity() * sizeof(Sections));
}

void release(PreparedPatch &prepared) noexcept
{
	prepared.sections = {};
	prepared.sizes = {};
	release(prepared.chunks);
}

std::expected<std::vector<std::byte>, Error> finish_patch(const PreparedPatch &prepared, std::uint64_t old_size,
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
	std::vector<ChunkEntry> chunks(prepared.chunks.size());
	std::vector<GroupEntry> groups;
	// Where each group's part of each section stream starts, with the end after the last group.
	std::vector<Sections> starts{Sections{}};
	{
		std::uint64_t in_group = 0;
		Sections at{};
		for (std::size_t c = 0; c < chunks.size(); ++c) {
			chunks[c].sizes = prepared.chunks[c];
			if (chunks.size() > 1) {
				chunks[c].hash = hashes.chunks[c];
			}
			if (groups.size() < starts.size()) {
				groups.push_back({.chunks = 0, .frames = {}});
			}
			++groups.back().chunks;
			for (std::size_t s = 0; s < kSections; ++s) {
				at[s] += prepared.chunks[c][s];
				in_group += prepared.chunks[c][s];
			}
			if (in_group >= options.group_content || c + 1 == chunks.size()) {
				starts.push_back(at);
				header.group_size = std::max(header.group_size, in_group);
				in_group = 0;
			}
		}
	}
	const std::size_t count = groups.size() * kSections;
	const auto content = [&](std::size_t f) {
		const std::size_t g = f / kSections;
		const std::size_t s = f % kSections;
		const auto begin = static_cast<std::size_t>(starts[g][s]);
		return prepared.section(s).subspan(begin, static_cast<std::size_t>(starts[g + 1][s]) - begin);
	};
	std::vector<std::vector<std::byte>> compressed_frames(count);
	std::vector<std::uint64_t> window_logs(count, kMinWindowLog);
	std::vector<std::optional<Error>> failures(count);
	const auto kept_raw = [&](std::size_t f) {
		return content(f).empty() || options.codec == Codec::kRaw ||
		       (options.raw_noise && looks_like_noise(content(f)));
	};
	// A frame that is no smaller than its content is replaced by the content as it is.
	const auto place = [&](std::size_t f, std::vector<std::byte> compressed) {
		Frame &frame = groups[f / kSections].frames[f % kSections];
		if (!compressed.empty() && compressed.size() < content(f).size()) {
			frame = {.codec = options.codec, .size = compressed.size()};
			compressed_frames[f] = std::move(compressed);
		} else {
			frame = {.codec = Codec::kRaw, .size = content(f).size()};
		}
	};
	const auto code = [&](std::size_t f, const EncodeOptions &frame_options, std::uint64_t held) {
		if (kept_raw(f)) {
			place(f, {});
			return;
		}
		EncodeOptions chosen = frame_options;
		if (options.raise_level && options.codec == Codec::kZstd) {
			chosen.level = std::max(options.level, spare_level(content(f).size(), new_size));
		}
		std::expected<std::vector<std::byte>, Error> compressed =
			compress_frame(content(f), chosen, held, window_logs[f]);
		if (compressed) {
			place(f, std::move(*compressed));
		} else {
			failures[f] = std::move(compressed.error());
		}
	};
	if (options.codec == Codec::kLzma2) {
		std::vector<std::span<const std::byte>> contents(count);
		for (std::size_t f = 0; f < count; ++f) {
			if (!kept_raw(f)) {
				contents[f] = content(f);
				window_logs[f] = lzma2_dictionary_log(content(f).size(),
								      static_cast<std::uint64_t>(options.window_log));
			}
		}
		const unsigned threads = lzma2_threads(contents, options, options.held + prepared_capacity(prepared));
		std::optional<Workers> own;
		Workers *team = workers;
		if (team == nullptr || team->count() != threads) {
			team = &own.emplace(threads);
		}
		std::expected<std::vector<std::vector<std::byte>>, Error> frames =
			compress_lzma2(contents, options, *team);
		if (!frames) {
			return std::unexpected(std::move(frames.error()));
		}
		for (std::size_t f = 0; f < count; ++f) {
			place(f, std::move((*frames)[f]));
		}
	} else {
		if (count > 1 && options.threads > 1 && options.memory_budget == 0) {
			// A group's frames differ in size by orders of magnitude and zstd runs a frame of under a job on one
			// thread, so they are coded side by side, each with zstd workers by its share of the content.
			std::uint64_t total = 0;
			for (std::size_t f = 0; f < count; ++f) {
				total += content(f).size();
			}
			std::optional<Workers> own;
			if (workers == nullptr || workers->count() < 2) {
				own.emplace(static_cast<unsigned>(std::min<std::size_t>(count, options.threads)));
				workers = &*own;
			}
			workers->run(count, [&](std::size_t f) {
				EncodeOptions share = options;
				share.threads = static_cast<unsigned>(std::clamp<std::uint64_t>(
					((std::uint64_t{options.threads} * content(f).size()) + total - 1) /
						std::max<std::uint64_t>(total, 1),
					1, options.threads));
				code(f, share, 0);
			});
		} else {
			for (std::size_t f = 0; f < count; ++f) {
				code(f, options, options.held + prepared_capacity(prepared));
			}
		}
	}
	for (std::size_t f = 0; f < count; ++f) {
		if (std::optional<Error> &failure = failures[f]; failure) {
			return std::unexpected(std::move(*failure));
		}
		const Codec codec = groups[f / kSections].frames[f % kSections].codec;
		header.flags |= codec_flag(codec);
		if (codec != Codec::kRaw) {
			header.window_log = std::max(header.window_log, window_logs[f]);
		}
	}
	std::vector<std::byte> map_frame;
	if (exe != nullptr) {
		header.flags |= kExecutableAware | (exe->group.listed != nullptr ? kExeElements : 0);
		header.exe = exe->group;
		header.exe.map_size = exe->map.size();
		std::uint64_t map_window_log = 0;
		std::expected<std::vector<std::byte>, Error> compressed =
			std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, ""));
		{
			compressed = compress_frame(exe->map, options, options.held + prepared_capacity(prepared),
						    map_window_log);
		}
		if (!compressed) {
			return compressed;
		}
		if (options.codec != Codec::kRaw && compressed->size() < exe->map.size()) {
			header.exe.map_frame = {.codec = options.codec, .size = compressed->size()};
			header.flags |= codec_flag(options.codec);
			map_frame = std::move(*compressed);
			header.window_log = std::max(header.window_log, map_window_log);
		} else {
			header.exe.map_frame = {.codec = Codec::kRaw, .size = exe->map.size()};
			map_frame.assign(exe->map.begin(), exe->map.end());
		}
	}
	std::vector<std::byte> index;
	encode_index(groups, chunks, false, index);
	std::uint64_t frames_size = 0;
	for (const GroupEntry &group : groups) {
		for (const Frame &frame : group.frames) {
			frames_size += frame.size;
		}
	}
	header.flags |= kCompactHashes;
	std::vector<std::byte> patch = encode_header(header);
	if (patch.size() + index.size() + map_frame.size() + frames_size >= kCompactPatch) {
		header.flags &= ~kCompactHashes;
		patch = encode_header(header);
		index.clear();
		encode_index(groups, chunks, header.chunk_hashes(), index);
	}
	patch.reserve(patch.size() + index.size() + map_frame.size() + frames_size);
	patch.insert(patch.end(), index.begin(), index.end());
	patch.insert(patch.end(), map_frame.begin(), map_frame.end());
	for (std::size_t f = 0; f < count; ++f) {
		if (groups[f / kSections].frames[f % kSections].codec == Codec::kRaw) {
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
	const PreparedPatch prepared = prepare_patch(old_data, new_data, copies, options.chunk_size);
	PatchHashes hashes;
	{
		hashes.old_hash = exe != nullptr ? exe->old_hash : hash_of(old_data);
		hashes.new_hash = hash_of(new_data);
		hashes.chunks = hash_chunks(new_data, prepared.chunk_size);
	}
	EncodeOptions with_copies = options;
	with_copies.held += copies.size_bytes();
	return finish_patch(prepared, old_data.size(), new_data.size(), hashes, with_copies, exe);
}

} // namespace weld::detail
