#include <zstd.h>

#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "engine/chunk_reader.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "format/format.hpp"
#include "format/zstd_decoder.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// A frame's decoder publishes its progress at least this often, so that the chunks it holds can be rebuilt while it
// goes on.
constexpr std::size_t kSlice = std::size_t{1} << 20;
// Leaves of old one task hashes.
constexpr std::size_t kOldLeavesPerTask = 4;
// What the applier holds per chunk besides the index: its group, where its sections start, and its error.
constexpr std::uint64_t kChunkStateBytes = 96;
constexpr std::uint64_t kFailed = ~std::uint64_t{0};

std::uint64_t add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

std::uint64_t times(std::uint64_t count, std::uint64_t size) noexcept
{
	return size != 0 && count > std::numeric_limits<std::uint64_t>::max() / size
		       ? std::numeric_limits<std::uint64_t>::max()
		       : count * size;
}

std::uint64_t leaves_of(std::uint64_t size) noexcept
{
	return std::max<std::uint64_t>(1, (size / kLeafSize) + (size % kLeafSize != 0 ? 1 : 0));
}

Error invalid(std::uint64_t offset, const char *what) noexcept
{
	return make_error(ErrorCode::kInvalidPatch, offset, what);
}

// What the applier knows from the header and the index before it starts: where every frame is in the patch, where
// the content of each zstd frame goes, and where each chunk's sections are in its group's streams. Frame f is section
// f % kSections of group f / kSections.
struct Plan {
	Header header;
	std::vector<GroupEntry> groups;
	std::vector<ChunkEntry> chunks;
	std::size_t map_at = 0;
	std::vector<std::size_t> frame_at;
	std::vector<std::uint64_t> content_at;
	std::vector<std::uint64_t> content_size;
	std::vector<Sections> chunk_at;
	std::vector<std::uint32_t> chunk_group;
	std::uint64_t content_total = 0;
	unsigned workers = 1;

	const Frame &frame(std::size_t f) const noexcept { return groups[f / kSections].frames[f % kSections]; }
};

std::optional<Plan> make_plan(std::span<const std::byte> patch, const ApplyOptions &options, unsigned threads,
			      std::uint64_t max_new)
{
	if (threads < 2) {
		return std::nullopt;
	}
	SpanSource source{patch};
	std::array<std::byte, kHeaderBufferSize> buffer{};
	PatchInput input(patch_reader(source), buffer);
	std::expected<Header, Error> header = decode_header(input);
	const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit : default_apply_memory_limit();
	if (!header || header->chunk_count() < 2 || header->new_size > max_new || memory_needed(*header) > limit) {
		return std::nullopt;
	}
	Plan plan;
	plan.header = *header;
	const auto count = static_cast<std::size_t>(header->chunk_count());
	plan.groups.resize(count);
	plan.chunks.resize(count);
	const std::expected<std::size_t, Error> groups = decode_index(input, *header, plan.groups, plan.chunks);
	if (!groups) {
		return std::nullopt;
	}
	plan.groups.resize(*groups);
	std::uint64_t at = input.offset();
	const auto skip = [&](std::uint64_t size) {
		at = add(at, size);
		return at <= patch.size();
	};
	if (header->executable_aware()) {
		plan.map_at = static_cast<std::size_t>(at);
		if (!skip(header->exe.map_frame.size)) {
			return std::nullopt;
		}
	}
	const std::vector<Sections> sections = group_sections(plan.groups, plan.chunks);
	const std::size_t frames = plan.groups.size() * kSections;
	plan.frame_at.resize(frames);
	plan.content_at.resize(frames);
	plan.content_size.resize(frames);
	plan.chunk_at.resize(count);
	plan.chunk_group.resize(count);
	std::uint64_t zstd_frames = 0;
	for (std::size_t f = 0; f < frames; ++f) {
		plan.frame_at[f] = static_cast<std::size_t>(at);
		if (!skip(plan.frame(f).size)) {
			return std::nullopt;
		}
		plan.content_size[f] = sections[f / kSections][f % kSections];
		if (plan.frame(f).codec == Codec::kZstd) {
			plan.content_at[f] = plan.content_total;
			plan.content_total = add(plan.content_total, plan.content_size[f]);
			++zstd_frames;
		}
	}
	if (at != patch.size()) {
		return std::nullopt;
	}
	std::size_t chunk = 0;
	for (std::size_t g = 0; g < plan.groups.size(); ++g) {
		Sections offset{};
		for (std::uint64_t i = 0; i < plan.groups[g].chunks; ++i, ++chunk) {
			plan.chunk_at[chunk] = offset;
			plan.chunk_group[chunk] = static_cast<std::uint32_t>(g);
			for (std::size_t s = 0; s < kSections; ++s) {
				offset[s] += plan.chunks[chunk].sizes[s];
			}
		}
	}
	std::uint64_t memory = plan.content_total;
	memory = add(memory, times(zstd_frames, zstd_stream_size(std::size_t{1} << header->window_log)));
	memory = add(memory, times(add(leaves_of(header->old_size), leaves_of(header->new_size)), sizeof(Hash)));
	memory = add(memory, times(count, add(kEntryBytes, kChunkStateBytes)));
	if (header->executable_aware()) {
		memory = add(memory, header->exe.map_size);
		memory = add(memory, times(header->exe.map_blocks, kMapBlockBytes));
		memory = add(memory, times(header->exe.overlay_fields, kOverlayFieldBytes));
		memory = add(memory, times(header->exe.table_entries, kTableUnitBytes));
		memory = add(memory, add(taken_bytes(header->old_size), ExeFile::kSmallLoad));
	}
	const std::uint64_t old_tasks = (leaves_of(header->old_size) + kOldLeavesPerTask - 1) / kOldLeavesPerTask;
	plan.workers = static_cast<unsigned>(
		std::min<std::uint64_t>(threads, add(add(zstd_frames, count), options.verify_old ? old_tasks : 0)));
	memory = add(memory, times(plan.workers, kThreadAllowance));
	if (memory > limit) {
		return std::nullopt;
	}
	return plan;
}

// Overlay fields in storage that the finder's threads fill, without zeroing it first.
class Overlay {
public:
	explicit Overlay(std::size_t capacity)
		: data_(capacity != 0 ? std::allocator<OverlayField>{}.allocate(capacity) : nullptr),
		  capacity_(capacity)
	{
	}
	Overlay(const Overlay &) = delete;
	Overlay(Overlay &&) = delete;
	Overlay &operator=(const Overlay &) = delete;
	Overlay &operator=(Overlay &&) = delete;
	~Overlay()
	{
		if (data_ != nullptr) {
			std::allocator<OverlayField>{}.deallocate(data_, capacity_);
		}
	}

	std::span<OverlayField> room() noexcept { return {data_, capacity_}; }
	std::span<const OverlayField> fields() const noexcept { return {data_, count_}; }
	void set_count(std::size_t count) noexcept { count_ = count; }

private:
	OverlayField *data_;
	std::size_t capacity_;
	std::size_t count_ = 0;
};

// A zstd frame's checks before it is decompressed: a magicless frame in a window the header allows.
bool zstd_frame_fits(std::span<const std::byte> frame, std::uint64_t window_log) noexcept
{
	ZSTD_frameHeader header{};
	return ZSTD_getFrameHeader_advanced(&header, frame.data(), frame.size(), ZSTD_f_zstd1_magicless) == 0 &&
	       header.frameType == ZSTD_frame && header.windowSize <= (std::uint64_t{1} << window_log);
}

// A magicless zstd stream in workspace for a window of 2^window_log, or none when zstd cannot start one.
ZSTD_DStream *start_stream(const ZstdDecoder &zstd, std::span<std::byte> workspace, std::uint64_t window_log) noexcept
{
	ZSTD_DStream *stream = zstd.init_static(workspace.data(), workspace.size());
	if (stream == nullptr ||
	    ZSTD_isError(zstd.set_parameter(stream, ZSTD_d_windowLogMax, static_cast<int>(window_log))) != 0 ||
	    ZSTD_isError(zstd.set_parameter(stream, ZSTD_d_format, ZSTD_f_zstd1_magicless)) != 0) {
		return nullptr;
	}
	return stream;
}

// Decompresses the whole of a zstd frame into out, which it must fill exactly.
bool decompress_whole(std::span<const std::byte> frame, std::span<std::byte> out, std::uint64_t window_log)
{
	const ZstdDecoder &zstd = zstd_decoder();
	const std::size_t workspace_size = zstd_stream_size(std::size_t{1} << window_log);
	const std::unique_ptr<std::byte[]> workspace = std::make_unique_for_overwrite<std::byte[]>(workspace_size);
	ZSTD_DStream *stream = start_stream(zstd, {workspace.get(), workspace_size}, window_log);
	if (stream == nullptr || !zstd_frame_fits(frame, window_log)) {
		return false;
	}
	ZSTD_inBuffer in{frame.data(), frame.size(), 0};
	ZSTD_outBuffer whole{out.data(), out.size(), 0};
	std::size_t result = zstd.decompress(stream, &whole, &in);
	if (ZSTD_isError(result) != 0 || whole.pos != out.size()) {
		return false;
	}
	std::byte extra{};
	ZSTD_outBuffer more{&extra, 1, 0};
	while (result != 0) {
		const std::size_t before = in.pos;
		result = zstd.decompress(stream, &more, &in);
		if (ZSTD_isError(result) != 0 || more.pos != 0 || (result != 0 && in.pos == before)) {
			return false;
		}
	}
	return in.pos == in.size;
}

class Applier {
public:
	Applier(const Plan &plan, std::span<const std::byte> old_data, ReadGuard guard,
		std::span<const std::byte> patch, const ApplyOptions &options) noexcept
		: plan_(plan), header_(plan.header), old_(old_data), guard_(guard), patch_(patch), options_(options)
	{
	}

	std::expected<void, Error> run(OutputTarget target)
	{
		if (old_.size() != header_.old_size) {
			return std::unexpected(
				make_error(ErrorCode::kOldMismatch, 0, "the old file's size does not match the patch"));
		}
		if (options_.stop.stop_requested()) {
			return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
		}
		const std::size_t frames = plan_.frame_at.size();
		for (std::size_t f = 0; f < frames; ++f) {
			if (plan_.frame(f).codec == Codec::kZstd) {
				zstd_frames_.push_back(f);
			}
		}
		content_ = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(plan_.content_total));
		progress_ = std::make_unique<std::atomic<std::uint64_t>[]>(frames);
		frame_errors_.resize(frames);
		Workers workers(plan_.workers, Workers::Wait::kSpin);
		std::optional<Overlay> overlay;
		if (header_.executable_aware()) {
			// The frames do not depend on old as the map predicts it, so they decode on threads of their own
			// meanwhile.
			while (threaded_ < zstd_frames_.size() && start_decoder(zstd_frames_[threaded_])) {
				++threaded_;
			}
			overlay.emplace(static_cast<std::size_t>(header_.exe.overlay_fields));
			if (std::expected<void, Error> predicted = predict_old(workers, *overlay); !predicted) {
				failed_.store(true, std::memory_order_relaxed);
				return predicted;
			}
			overlay_ = overlay->fields();
		}
		std::expected<std::span<std::byte>, Error> made = target.make(target.context, header_.new_size);
		if (!made) {
			return std::unexpected(std::move(made.error()));
		}
		out_ = *made;
		return rebuild(workers);
	}

private:
	std::expected<void, Error> rebuild(Workers &workers)
	{
		const std::size_t chunks = plan_.chunks.size();
		const std::span<const std::size_t> pooled = std::span(zstd_frames_).subspan(threaded_);
		chunk_errors_.resize(chunks);
		new_leaves_.resize(static_cast<std::size_t>(leaves_of(header_.new_size)));
		new_leaf_done_.resize(new_leaves_.size());
		const std::size_t old_leaves = options_.verify_old ? static_cast<std::size_t>(leaves_of(old_.size()))
								   : 0;
		old_leaves_.resize(old_leaves);
		const std::size_t old_tasks = (old_leaves + kOldLeavesPerTask - 1) / kOldLeavesPerTask;
		workers.run(pooled.size() + old_tasks + chunks, [&](std::size_t task) {
			if (task < pooled.size()) {
				decode_frame(pooled[task]);
			} else if (task < pooled.size() + old_tasks) {
				hash_old((task - pooled.size()) * kOldLeavesPerTask);
			} else {
				rebuild_chunk(task - pooled.size() - old_tasks);
			}
		});
		// A frame's own thread can still be checking the frame's end, or recording that it failed.
		for (std::jthread &decoder : decoders_) {
			decoder.join();
		}
		if (cancelled_.load(std::memory_order_relaxed)) {
			return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
		}
		std::optional<Error> first;
		for (std::size_t c = 0; c < chunks && !first; ++c) {
			for (std::size_t s = 0; s < kSections && !first; ++s) {
				first = frame_errors_[(plan_.chunk_group[c] * kSections) + s];
			}
			if (!first) {
				first = chunk_errors_[c];
			}
		}
		if (first && first->code != ErrorCode::kNewMismatch) {
			return std::unexpected(std::move(*first));
		}
		if (old_error_) {
			return std::unexpected(std::move(*old_error_));
		}
		if (options_.verify_old) {
			HashTree tree;
			for (const Hash &leaf : old_leaves_) {
				tree.push(leaf);
			}
			if (!header_.matches(header_.old_hash, tree.root(old_.size()))) {
				return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
								  "the old file's hash does not match the patch"));
			}
		}
		if (first) {
			return std::unexpected(std::move(*first));
		}
		HashTree tree;
		for (std::size_t i = 0; i < new_leaves_.size(); ++i) {
			if (new_leaf_done_[i] == 0) {
				const std::size_t at = i * kLeafSize;
				new_leaves_[i] =
					leaf_digest(i, out_.subspan(at, std::min(kLeafSize, out_.size() - at)));
			}
			tree.push(new_leaves_[i]);
		}
		if (!header_.matches(header_.new_hash, tree.root(out_.size()))) {
			return std::unexpected(make_error(ErrorCode::kNewMismatch, patch_.size(),
							  "the new file's hash does not match the patch"));
		}
		return {};
	}

	// Returns false when the system cannot start the thread; the workers then decode the frame.
	bool start_decoder(std::size_t frame) noexcept
	{
		try {
			decoders_.emplace_back([this, frame] { decode_frame(frame); });
			return true;
		} catch (const std::exception &) {
			return false;
		}
	}

	void fail_frame(std::size_t frame, Error error) noexcept
	{
		frame_errors_[frame] = std::move(error);
		failed_.store(true, std::memory_order_relaxed);
		progress_[frame].store(kFailed, std::memory_order_release);
		progress_[frame].notify_all();
	}

	// Lets the chunks that wait for the frame go on without an error of its own: another task failed first.
	void abandon(std::size_t frame) noexcept
	{
		progress_[frame].store(kFailed, std::memory_order_release);
		progress_[frame].notify_all();
	}

	void publish(std::size_t frame, std::uint64_t produced) noexcept
	{
		progress_[frame].store(produced, std::memory_order_release);
		progress_[frame].notify_all();
	}

	void decode_frame(std::size_t f) noexcept
	{
		try {
			decode(f);
		} catch (const std::exception &) {
			fail_frame(f, make_error(ErrorCode::kOutOfMemory, plan_.frame_at[f], "out of memory"));
		}
	}

	void decode(std::size_t f)
	{
		const std::span<const std::byte> frame =
			patch_.subspan(plan_.frame_at[f], static_cast<std::size_t>(plan_.frame(f).size));
		const std::span<std::byte> content =
			std::span(content_.get(), static_cast<std::size_t>(plan_.content_total))
				.subspan(static_cast<std::size_t>(plan_.content_at[f]),
					 static_cast<std::size_t>(plan_.content_size[f]));
		if (!zstd_frame_fits(frame, header_.window_log)) {
			fail_frame(f, invalid(plan_.frame_at[f],
					      "a frame is not a zstd frame that fits the stated window"));
			return;
		}
		const ZstdDecoder &zstd = zstd_decoder();
		const std::size_t workspace_size = zstd_stream_size(std::size_t{1} << header_.window_log);
		const std::unique_ptr<std::byte[]> workspace =
			std::make_unique_for_overwrite<std::byte[]>(workspace_size);
		ZSTD_DStream *stream = start_stream(zstd, {workspace.get(), workspace_size}, header_.window_log);
		if (stream == nullptr) {
			fail_frame(f, make_error(ErrorCode::kOutOfMemory, plan_.frame_at[f], "zstd could not start"));
			return;
		}
		ZSTD_inBuffer in{frame.data(), frame.size(), 0};
		std::size_t produced = 0;
		std::size_t result = 1;
		while (produced < content.size()) {
			if (options_.stop.stop_requested()) {
				cancelled_.store(true, std::memory_order_relaxed);
				failed_.store(true, std::memory_order_relaxed);
			}
			if (failed_.load(std::memory_order_relaxed)) {
				abandon(f);
				return;
			}
			ZSTD_outBuffer out{content.data() + produced, std::min(kSlice, content.size() - produced), 0};
			result = zstd.decompress(stream, &out, &in);
			if (ZSTD_isError(result) != 0) {
				fail_frame(f, invalid(plan_.frame_at[f] + in.pos, "a compressed frame is corrupt"));
				return;
			}
			produced += out.pos;
			publish(f, produced);
			if (produced < content.size() && (result == 0 || (out.pos == 0 && in.pos == in.size))) {
				fail_frame(f, invalid(plan_.frame_at[f] + in.pos, "a frame ends early"));
				return;
			}
		}
		std::byte extra{};
		while (result != 0) {
			ZSTD_outBuffer out{&extra, 1, 0};
			const std::size_t before = in.pos;
			result = zstd.decompress(stream, &out, &in);
			if (ZSTD_isError(result) != 0 || out.pos != 0 || (result != 0 && in.pos == before)) {
				fail_frame(f, invalid(plan_.frame_at[f] + in.pos,
						      out.pos != 0 ? "a frame holds more than its chunks"
								   : "a compressed frame is corrupt or cut short"));
				return;
			}
		}
		if (in.pos != in.size) {
			fail_frame(f, invalid(plan_.frame_at[f] + in.pos, "a frame ends before its stated size"));
		}
	}

	void hash_old(std::size_t first)
	{
		const std::size_t last = std::min(first + kOldLeavesPerTask, old_leaves_.size());
		struct Job {
			Applier *self = nullptr;
			std::size_t first = 0;
			std::size_t last = 0;
		} job{this, first, last};
		const auto read = [](void *context) {
			const auto *j = static_cast<Job *>(context);
			for (std::size_t i = j->first; i < j->last; ++i) {
				const std::size_t at = i * kLeafSize;
				j->self->old_leaves_[i] = leaf_digest(
					i, j->self->old_.subspan(at, std::min(kLeafSize, j->self->old_.size() - at)));
			}
		};
		if (!guarded(read, &job)) {
			old_error_ = make_error(ErrorCode::kIo, 0, "reading the old file failed");
		}
	}

	bool guarded(void (*read)(void *context), void *context) const noexcept
	{
		if (guard_ == nullptr) {
			read(context);
			return true;
		}
		return guard_(old_, read, context);
	}

	// The chunk's sections once their frames have decoded that far, or none when a frame failed.
	std::optional<std::array<std::span<const std::byte>, kSections>> chunk_parts(std::size_t c) const noexcept
	{
		std::array<std::span<const std::byte>, kSections> parts{};
		for (std::size_t s = 0; s < kSections; ++s) {
			const std::size_t f = (plan_.chunk_group[c] * kSections) + s;
			const std::uint64_t at = plan_.chunk_at[c][s];
			const auto size = static_cast<std::size_t>(plan_.chunks[c].sizes[s]);
			if (plan_.frame(f).codec == Codec::kRaw) {
				parts[s] = patch_.subspan(plan_.frame_at[f] + static_cast<std::size_t>(at), size);
				continue;
			}
			const std::uint64_t need = at + size;
			std::uint64_t seen = progress_[f].load(std::memory_order_acquire);
			for (int done = 0, step = 1; seen < need && done < kSpins;
			     done += step, step = std::min(step * 2, 16)) {
				spin_step(step);
				seen = progress_[f].load(std::memory_order_acquire);
			}
			while (seen < need) {
				progress_[f].wait(seen, std::memory_order_acquire);
				seen = progress_[f].load(std::memory_order_acquire);
			}
			if (seen == kFailed) {
				return std::nullopt;
			}
			parts[s] = std::span<const std::byte>(content_.get() + plan_.content_at[f] + at, size);
		}
		return parts;
	}

	void rebuild_chunk(std::size_t c)
	{
		if (options_.stop.stop_requested()) {
			cancelled_.store(true, std::memory_order_relaxed);
			failed_.store(true, std::memory_order_relaxed);
			return;
		}
		if (failed_.load(std::memory_order_relaxed)) {
			return;
		}
		const std::optional<std::array<std::span<const std::byte>, kSections>> parts = chunk_parts(c);
		if (!parts) {
			return;
		}
		if (std::optional<Error> error = rebuild_content(c, *parts)) {
			chunk_errors_[c] = std::move(error);
			failed_.store(true, std::memory_order_relaxed);
		}
	}

	std::optional<Error> rebuild_content(std::size_t c,
					     const std::array<std::span<const std::byte>, kSections> &parts)
	{
		const std::uint64_t offset = plan_.frame_at[plan_.chunk_group[c] * kSections];
		const std::uint64_t length = header_.chunk_length(c);
		const std::span<const std::byte> control = parts[kControl];
		const std::span<const std::byte> runs_bytes = parts[kRuns];
		const std::span<const std::byte> others = parts[kOthers];
		const std::span<const std::byte> literals = parts[kLiterals];
		const std::uint64_t others_length = others.size();
		if (control.size() > header_.control_size) {
			return invalid(offset, "a chunk has more control bytes than the header allows");
		}
		Control check(control, 0, header_.old_size, length);
		std::uint64_t copied = 0;
		while (!check.at_end()) {
			const std::optional<Entry> entry = check.next();
			if (!entry) {
				return invalid(offset, "a control entry is out of range");
			}
			copied += entry->copy;
		}
		if (check.room() != 0) {
			return invalid(offset, "a chunk's control entries do not add up to its size");
		}
		if (others_length > copied) {
			return invalid(offset, "a chunk has more difference bytes than copied bytes");
		}
		Runs runs(runs_bytes);
		if (!runs.check(copied, others_length)) {
			return invalid(offset, "a chunk's zero runs do not match its copies");
		}
		if (literals.size() != length - copied) {
			return invalid(offset, "a chunk's literals do not fill it");
		}
		const std::span<std::byte> target = out_.subspan(static_cast<std::size_t>(c * header_.chunk_size),
								 static_cast<std::size_t>(length));
		struct Job {
			const Applier *self = nullptr;
			std::span<const std::byte> control;
			Runs *runs = nullptr;
			std::span<const std::byte> others;
			std::span<const std::byte> literals;
			std::span<std::byte> target;
		} job{this, control, &runs, others, literals, target};
		const auto write = [](void *context) {
			auto *j = static_cast<Job *>(context);
			Control entries(j->control, 0, j->self->header_.old_size, j->target.size());
			std::size_t at = 0;
			std::size_t other_at = 0;
			std::size_t literal_at = 0;
			std::size_t hint = 0;
			while (!entries.at_end()) {
				const Entry entry = *entries.next();
				const auto copy = static_cast<std::size_t>(entry.copy);
				if (copy != 0) {
					const std::span<std::byte> piece = j->target.subspan(at, copy);
					std::memcpy(piece.data(), j->self->old_.data() + entry.old_pos, copy);
					if (!j->self->overlay_.empty()) {
						apply_overlay(j->self->overlay_, entry.old_pos, piece, hint);
					}
					j->runs->apply(piece, j->others, other_at);
					at += copy;
				}
				const auto literal = static_cast<std::size_t>(entry.literal);
				std::memcpy(j->target.data() + at, j->literals.data() + literal_at, literal);
				literal_at += literal;
				at += literal;
			}
		};
		if (!guarded(write, &job)) {
			return make_error(ErrorCode::kIo, offset, "reading the old file failed");
		}
		if (header_.chunk_hashes() && chunk_hash(c, target) != plan_.chunks[c].hash) {
			return make_error(ErrorCode::kNewMismatch, offset,
					  "a chunk of the new file does not match its hash in the patch");
		}
		const std::uint64_t start = c * header_.chunk_size;
		for (std::uint64_t i = (start + kLeafSize - 1) / kLeafSize; i < new_leaves_.size(); ++i) {
			const std::uint64_t leaf_end = std::min<std::uint64_t>((i + 1) * kLeafSize, header_.new_size);
			if (leaf_end > start + length) {
				break;
			}
			const auto at = static_cast<std::size_t>(i * kLeafSize);
			new_leaves_[i] = leaf_digest(i, out_.subspan(at, static_cast<std::size_t>(leaf_end) - at));
			new_leaf_done_[i] = 1;
		}
		return std::nullopt;
	}

	std::expected<void, Error> predict_old(Workers &workers, Overlay &overlay)
	{
		const ExeGroup &exe = header_.exe;
		const auto failed = [&](ErrorCode code, const char *what) {
			return std::unexpected(make_error(code, plan_.map_at, what));
		};
		const std::span<const std::byte> frame =
			patch_.subspan(plan_.map_at, static_cast<std::size_t>(exe.map_frame.size));
		std::vector<std::byte> decoded;
		std::span<const std::byte> map_bytes = frame;
		if (exe.map_frame.codec == Codec::kZstd) {
			decoded.resize(static_cast<std::size_t>(exe.map_size));
			if (!decompress_whole(frame, decoded, header_.window_log)) {
				return failed(ErrorCode::kInvalidPatch, "the map's frame does not hold the map");
			}
			map_bytes = decoded;
		} else if (frame.size() != exe.map_size) {
			return failed(ErrorCode::kInvalidPatch, "the map's frame does not hold the map");
		}
		std::vector<Block> map;
		map.reserve(static_cast<std::size_t>(exe.map_blocks));
		std::size_t at = 0;
		const auto next = [&]() -> std::optional<std::byte> {
			if (at == map_bytes.size()) {
				return std::nullopt;
			}
			return map_bytes[at++];
		};
		MapDecoder blocks;
		for (std::uint64_t i = 0; i < exe.map_blocks; ++i) {
			const std::optional<Block> block = blocks.next(next);
			if (!block) {
				return failed(ErrorCode::kInvalidPatch,
					      "the map has a malformed block or one that ends past 2^64");
			}
			map.push_back(*block);
		}
		if (at != map_bytes.size()) {
			return failed(ErrorCode::kInvalidPatch, "the map's blocks do not take up its size");
		}
		std::vector<std::byte> window(guard_ != nullptr ? ExeFile::kSmallLoad : 0);
		std::optional<ExeFile> old_view;
		if (guard_ == nullptr) {
			old_view.emplace(old_);
		} else {
			old_view.emplace(old_, guard_, window);
		}
		TableBudget budget(exe.table_entries);
		const std::expected<Image, ImageError> image = parse_image(*old_view, budget);
		if (old_view->failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!image || static_cast<std::uint64_t>(image->format) != exe.format) {
			return failed(ErrorCode::kOldMismatch,
				      image || image.error() != ImageError::kBudget
					      ? "the old file is not the kind of executable the patch is for"
					      : "the old file's tables need more memory than the patch states");
		}
		std::vector<std::byte> taken(static_cast<std::size_t>(taken_bytes(old_.size())));
		std::size_t found_count = 0;
		const bool found =
			predict(*image, *old_view, map, taken, budget, overlay.room(), found_count, &workers, taken);
		if (old_view->failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!found) {
			return failed(ErrorCode::kOldMismatch,
				      "the old file has more changed fields or table entries than the patch states");
		}
		overlay.set_count(found_count);
		return {};
	}

	const Plan &plan_;
	const Header &header_;
	std::span<const std::byte> old_;
	ReadGuard guard_;
	std::span<const std::byte> patch_;
	const ApplyOptions &options_;
	std::span<const OverlayField> overlay_;
	std::span<std::byte> out_;
	std::unique_ptr<std::byte[]> content_;
	std::unique_ptr<std::atomic<std::uint64_t>[]> progress_;
	std::vector<std::optional<Error>> frame_errors_;
	std::vector<std::optional<Error>> chunk_errors_;
	std::vector<Hash> new_leaves_;
	std::vector<std::uint8_t> new_leaf_done_;
	std::vector<Hash> old_leaves_;
	std::optional<Error> old_error_;
	std::atomic<bool> failed_{false};
	std::atomic<bool> cancelled_{false};
	std::vector<std::size_t> zstd_frames_;
	// How many of zstd_frames_, from the first, decode on threads of their own. They join before the members they
	// use go.
	std::size_t threaded_ = 0;
	std::vector<std::jthread> decoders_;
};

} // namespace

std::expected<bool, Error> apply_parallel(std::span<const std::byte> old_data, ReadGuard guard,
					  std::span<const std::byte> patch, OutputTarget out,
					  const ApplyOptions &options, unsigned threads, std::uint64_t max_new) noexcept
{
	try {
		const std::optional<Plan> plan = make_plan(patch, options, threads, max_new);
		if (!plan) {
			return false;
		}
		Applier applier(*plan, old_data, guard, patch, options);
		if (std::expected<void, Error> applied = applier.run(out); !applied) {
			return std::unexpected(std::move(applied.error()));
		}
		return true;
	} catch (const std::exception &) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
}

} // namespace weld::detail
