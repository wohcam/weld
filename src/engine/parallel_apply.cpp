#include "core/array.hpp"
#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/progress.hpp"
#include "core/types.hpp"
#include "engine/chunk_reader.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"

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
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// A frame's decoder publishes its progress at least this often, so that the chunks it holds can be rebuilt while it
// goes on.
constexpr std::size_t kSlice = std::size_t{1} << 20;
// touch_output asks for this much of the output at a time, so that it stops soon when asked to.
constexpr std::size_t kPopulateStep = std::size_t{2} << 20;
// The pages that touch_output and touch_old fault in, at most as large as the system's.
constexpr std::size_t kPage = 4096;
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
// the content of each compressed frame goes, and where each chunk's sections are in its group's streams. Frame f is section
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
	// What the applier holds for the plan, without the new file.
	std::uint64_t memory = 0;

	const Frame &frame(std::size_t f) const noexcept { return groups[f / kSections].frames[f % kSections]; }
};

// The bytes the finder marks as taken, and room to sort the overlay through once it is done.
std::uint64_t finder_room(const Header &header) noexcept
{
	return std::max(taken_bytes(header.old_size),
			add(times(header.exe.overlay_fields, sizeof(OverlayField)), kSortCountBytes<OverlayField>));
}

Error over_limit() noexcept
{
	return make_error(ErrorCode::kLimits, 0, "the patch needs more memory than the limit allows");
}

std::expected<Plan, Error> make_plan(std::span<const std::byte> patch, const ApplyOptions &options, unsigned threads,
				     std::uint64_t max_new)
{
	SpanSource source{patch};
	std::array<std::byte, kHeaderBufferSize> buffer{};
	PatchInput input(patch_reader(source), buffer);
	std::expected<Header, Error> header = decode_header(input);
	if (!header) {
		return std::unexpected(std::move(header.error()));
	}
	const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit : default_apply_memory_limit();
	if (header->new_size > max_new || memory_needed(*header) > limit) {
		return std::unexpected(over_limit());
	}
	Plan plan;
	plan.header = *header;
	const auto count = static_cast<std::size_t>(header->chunk_count());
	plan.groups.resize(count);
	plan.chunks.resize(count);
	std::expected<std::size_t, Error> groups = decode_index(input, *header, plan.groups, plan.chunks);
	if (!groups) {
		return std::unexpected(std::move(groups.error()));
	}
	plan.groups.resize(*groups);
	std::uint64_t at = input.offset();
	const auto skip = [&](std::uint64_t size) {
		at = add(at, size);
		return at <= patch.size();
	};
	const auto cut_short = [&] {
		return std::unexpected(invalid(patch.size(), "the patch ends early"));
	};
	if (header->executable_aware()) {
		plan.map_at = static_cast<std::size_t>(at);
		if (!skip(header->exe.map_frame.size)) {
			return cut_short();
		}
	}
	const std::vector<Sections> sections = group_sections(plan.groups, plan.chunks);
	const std::size_t frames = plan.groups.size() * kSections;
	plan.frame_at.resize(frames);
	plan.content_at.resize(frames);
	plan.content_size.resize(frames);
	plan.chunk_at.resize(count);
	plan.chunk_group.resize(count);
	std::uint64_t coded_frames = 0;
	// Every compressed frame's decoder can be live at once.
	std::uint64_t decoders = 0;
	if (header->executable_aware() && header->exe.map_frame.codec != Codec::kRaw) {
		decoders = decoder_memory(header->exe.map_frame.codec, header->window_log);
	}
	for (std::size_t f = 0; f < frames; ++f) {
		plan.frame_at[f] = static_cast<std::size_t>(at);
		if (!skip(plan.frame(f).size)) {
			return cut_short();
		}
		plan.content_size[f] = sections[f / kSections][f % kSections];
		if (plan.frame(f).codec != Codec::kRaw) {
			plan.content_at[f] = plan.content_total;
			plan.content_total = add(plan.content_total, plan.content_size[f]);
			++coded_frames;
			decoders = add(decoders, decoder_memory(plan.frame(f).codec, header->window_log));
		}
	}
	if (at != patch.size()) {
		return std::unexpected(invalid(at, "the patch goes on after its last frame"));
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
	std::uint64_t memory = add(plan.content_total, decoders);
	memory = add(memory, times(add(leaves_of(header->old_size), leaves_of(header->new_size)), sizeof(Hash)));
	memory = add(memory, times(count, add(kEntryBytes, kChunkStateBytes)));
	if (header->executable_aware()) {
		memory = add(memory, header->exe.map_size);
		memory = add(memory, times(header->exe.map_blocks, kMapBlockBytes));
		memory = add(memory, times(header->exe.overlay_fields, kOverlayFieldBytes));
		memory = add(memory, times(header->exe.table_entries, kTableUnitBytes));
		if (header->exe.listed != nullptr) {
			memory = add(memory, times(header->exe.listed->size(), kElementBytes));
		}
		memory = add(memory, add(finder_room(*header), ExeFile::kSmallLoad));
	}
	const std::uint64_t old_tasks = (leaves_of(header->old_size) + kOldLeavesPerTask - 1) / kOldLeavesPerTask;
	plan.workers = static_cast<unsigned>(
		std::min<std::uint64_t>(threads, add(add(coded_frames, count), options.verify_old ? old_tasks : 0)));
	memory = add(memory, times(add(plan.workers, header->executable_aware() ? 2 : 0), kThreadAllowance));
	if (memory > limit) {
		return std::unexpected(over_limit());
	}
	plan.memory = memory;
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

// A thread that runs body until asked to stop, or none when the system cannot start one.
template<class Body> std::jthread thread_of(Body body) noexcept
{
	try {
		return std::jthread(std::move(body));
	} catch (const std::exception &) {
		return {};
	}
}

// Why a frame failed to decode, and where in the frame.
struct FrameFault {
	ErrorCode code = ErrorCode::kInvalidPatch;
	const char *what = "";
	std::size_t at = 0;
};

// Decodes a compressed frame into out, which it must fill exactly, kSlice bytes at a time. After each slice, it
// passes the bytes produced so far to progress, which returns false to stop it.
template<class Progress>
std::optional<FrameFault> decode_frame_into(Codec codec, std::span<const std::byte> frame, std::span<std::byte> out,
					    std::uint64_t window_log, const Progress &progress)
{
	const std::size_t workspace_size =
		codec == Codec::kZstd ? static_cast<std::size_t>(decoder_memory(codec, window_log)) : 0;
	const std::unique_ptr<std::byte[]> workspace = std::make_unique_for_overwrite<std::byte[]>(workspace_size);
	FrameDecoder decoder(window_log, {workspace.get(), workspace_size});
	switch (decoder.start(codec, frame.first(std::min(frame.size(), FrameDecoder::kStartBytes)))) {
	case FrameStart::kReady:
		break;
	case FrameStart::kOutOfMemory:
		return FrameFault{.code = ErrorCode::kOutOfMemory, .what = "a decoder could not start", .at = 0};
	case FrameStart::kBadStart:
		return FrameFault{.code = ErrorCode::kInvalidPatch,
				  .what = "a frame does not start as its codec's frames do in the stated window",
				  .at = 0};
	}
	std::size_t taken = 0;
	std::size_t produced = 0;
	StepStatus status = StepStatus::kMore;
	std::byte extra{};
	while (status != StepStatus::kEnded) {
		const bool full = produced == out.size();
		const DecodeStep step = decoder.decode(
			frame.subspan(taken),
			full ? std::span(&extra, 1) : out.subspan(produced, std::min(kSlice, out.size() - produced)));
		taken += step.taken;
		const char *what = nullptr;
		if (step.status == StepStatus::kOutOfMemory) {
			return FrameFault{.code = ErrorCode::kOutOfMemory, .what = "out of memory", .at = taken};
		}
		if (step.status == StepStatus::kCorrupt) {
			what = "a compressed frame is corrupt";
		} else if (full && step.given != 0) {
			what = "a frame holds more than its chunks";
		} else if (step.status == StepStatus::kMore && step.given == 0 && step.taken == 0) {
			what = full ? "a compressed frame is cut short" : "a frame ends early";
		}
		if (what != nullptr) {
			return FrameFault{.code = ErrorCode::kInvalidPatch, .what = what, .at = taken};
		}
		if (!full) {
			produced += step.given;
			if (!progress(produced)) {
				return std::nullopt;
			}
		}
		status = step.status;
	}
	if (produced != out.size()) {
		return FrameFault{.code = ErrorCode::kInvalidPatch, .what = "a frame ends early", .at = taken};
	}
	if (taken != frame.size()) {
		return FrameFault{.code = ErrorCode::kInvalidPatch,
				  .what = "a frame ends before its stated size",
				  .at = taken};
	}
	return std::nullopt;
}

// Works old' out of old with the plan's maps: the fields where it differs from old, in location order.
std::expected<void, Error> predict_fields(const Plan &plan, std::span<const std::byte> patch,
					  std::span<const std::byte> old, ReadGuard guard, Workers &workers,
					  Overlay &overlay)
{
	const ExeGroup &exe = plan.header.exe;
	const auto failed = [&](ErrorCode code, const char *what) {
		return std::unexpected(make_error(code, plan.map_at, what));
	};
	const std::span<const std::byte> frame =
		patch.subspan(plan.map_at, static_cast<std::size_t>(exe.map_frame.size));
	std::vector<std::byte> decoded;
	std::span<const std::byte> map_bytes = frame;
	if (exe.map_frame.codec != Codec::kRaw) {
		decoded.resize(static_cast<std::size_t>(exe.map_size));
		const std::optional<FrameFault> fault =
			decode_frame_into(exe.map_frame.codec, frame, decoded, plan.header.window_log,
					  [](std::size_t /*produced*/) { return true; });
		if (fault) {
			return failed(fault->code, fault->code == ErrorCode::kOutOfMemory
							   ? fault->what
							   : "the map's frame does not hold the map");
		}
		map_bytes = decoded;
	} else if (frame.size() != exe.map_size) {
		return failed(ErrorCode::kInvalidPatch, "the map's frame does not hold the map");
	}
	const std::vector<ExeElement> elements = exe_elements(plan.header);
	std::vector<std::vector<Block>> maps(elements.size());
	std::size_t at = 0;
	for (std::size_t e = 0; e < elements.size(); ++e) {
		const std::size_t end = at + static_cast<std::size_t>(elements[e].map_size);
		const auto next = [&]() -> std::optional<std::byte> {
			if (at == end) {
				return std::nullopt;
			}
			return map_bytes[at++];
		};
		maps[e].reserve(static_cast<std::size_t>(elements[e].map_blocks));
		MapDecoder blocks;
		for (std::uint64_t i = 0; i < elements[e].map_blocks; ++i) {
			const std::optional<Block> block = blocks.next(next);
			if (!block) {
				return failed(ErrorCode::kInvalidPatch,
					      "the map has a malformed block or one that ends past 2^64");
			}
			maps[e].push_back(*block);
		}
		if (at != end) {
			return failed(ErrorCode::kInvalidPatch, "the map's blocks do not take up its size");
		}
	}
	const auto taken_size = static_cast<std::size_t>(taken_bytes(old.size()));
	Buffer room;
	if (!room.allocate(finder_room(plan.header), BufferSizes{}.map_from, taken_size)) {
		throw std::bad_alloc();
	}
	std::vector<std::byte> window(guard != nullptr ? ExeFile::kSmallLoad : 0);
	std::size_t found_total = 0;
	for (std::size_t e = 0; e < elements.size(); ++e) {
		const ExeElement &element = elements[e];
		const std::span<const std::byte> bytes =
			old.subspan(static_cast<std::size_t>(element.offset), static_cast<std::size_t>(element.length));
		std::optional<ExeFile> old_view;
		if (guard == nullptr) {
			old_view.emplace(bytes);
		} else {
			old_view.emplace(bytes, guard, window);
		}
		TableBudget budget(element.table_entries);
		const std::expected<Image, ImageError> image = parse_image(*old_view, budget);
		if (old_view->failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!image || static_cast<std::uint64_t>(image->format) != element.format) {
			return failed(ErrorCode::kOldMismatch,
				      image || image.error() != ImageError::kBudget
					      ? "the old file is not the kind of executable the patch is for"
					      : "the old file's tables need more memory than the patch states");
		}
		const std::span<std::byte> taken =
			room.span().first(static_cast<std::size_t>(taken_bytes(element.length)));
		if (e != 0) {
			std::ranges::fill(taken, std::byte{0});
		}
		const std::span<OverlayField> slots =
			overlay.room().subspan(found_total, static_cast<std::size_t>(element.overlay_fields));
		std::size_t found_count = 0;
		const bool found =
			predict(*image, *old_view, maps[e], taken, budget, slots, found_count, &workers, room.span());
		if (old_view->failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!found) {
			return failed(ErrorCode::kOldMismatch,
				      "the old file has more changed fields or table entries than the patch states");
		}
		for (OverlayField &field : slots.first(found_count)) {
			field.place += element.offset << 1U;
		}
		found_total += found_count;
	}
	overlay.set_count(found_total);
	return {};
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
			if (plan_.frame(f).codec != Codec::kRaw) {
				coded_frames_.push_back(f);
			}
		}
		content_ = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(plan_.content_total));
		progress_ = std::make_unique<std::atomic<std::uint64_t>[]>(frames);
		frame_errors_.resize(frames);
		Workers workers(plan_.workers, Workers::Wait::kSpin);
		std::expected<std::span<std::byte>, Error> made = target.make(target.context, header_.new_size);
		if (!made) {
			return std::unexpected(std::move(made.error()));
		}
		out_ = *made;
		reuse_ = target.reuse && header_.chunk_hashes();
		report(options_.progress, Phase::kRebuild, 0, header_.new_size);
		std::optional<Overlay> overlay;
		if (header_.executable_aware()) {
			// The frames do not depend on old as the map predicts it, so they decode on threads of their own
			// meanwhile, and two more threads fault the output's and old's pages in: faulted in by all the workers
			// at once later, they cost them several times as much.
			while (threaded_ < coded_frames_.size() && start_decoder(coded_frames_[threaded_])) {
				++threaded_;
			}
			const std::jthread output_pages =
				thread_of([this](const std::stop_token &stop) { touch_output(stop); });
			const std::jthread old_pages =
				thread_of([this](const std::stop_token &stop) { touch_old(stop); });
			overlay.emplace(static_cast<std::size_t>(header_.exe.overlay_fields));
			if (std::expected<void, Error> predicted = predict_old(workers, *overlay); !predicted) {
				failed_.store(true, std::memory_order_relaxed);
				return predicted;
			}
			overlay_ = overlay->fields();
		}
		return rebuild(workers);
	}

private:
	std::expected<void, Error> rebuild(Workers &workers)
	{
		const std::size_t chunks = plan_.chunks.size();
		const std::span<const std::size_t> pooled = std::span(coded_frames_).subspan(threaded_);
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

	// Faults the output's pages in for writing, until stopped: in one call per step where the system can, else by
	// writing each page with what it holds.
	void touch_output(const std::stop_token &stop) const noexcept
	{
		std::size_t at = 0;
		for (; at < out_.size() && !stop.stop_requested(); at += kPopulateStep) {
			if (!populate_for_write(out_.subspan(at, std::min(kPopulateStep, out_.size() - at)))) {
				break;
			}
		}
		for (; at < out_.size() && !stop.stop_requested(); at += kPage) {
			volatile std::byte *page = out_.data() + at;
			*page = *page;
		}
	}

	// Reads a byte of each page of old, until stopped.
	void touch_old(const std::stop_token &stop) const noexcept
	{
		struct Job {
			std::span<const std::byte> old;
			const std::stop_token *stop = nullptr;
		} job{old_, &stop};
		guarded(
			[](void *context) {
				const auto *j = static_cast<const Job *>(context);
				for (std::size_t at = 0; at < j->old.size() && !j->stop->stop_requested();
				     at += kPage) {
					const volatile std::byte *page = j->old.data() + at;
					static_cast<void>(*page);
				}
			},
			&job);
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
		} catch (...) {
			fail_frame(f, caught_error(plan_.frame_at[f]));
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
		bool stopped = false;
		const std::optional<FrameFault> fault = decode_frame_into(
			plan_.frame(f).codec, frame, content, header_.window_log, [&](std::size_t produced) {
				if (options_.stop.stop_requested()) {
					cancelled_.store(true, std::memory_order_relaxed);
					failed_.store(true, std::memory_order_relaxed);
				}
				stopped = failed_.load(std::memory_order_relaxed);
				if (!stopped) {
					publish(f, produced);
				}
				return !stopped;
			});
		if (fault) {
			fail_frame(f, make_error(fault->code, plan_.frame_at[f] + fault->at, fault->what));
		} else if (stopped) {
			abandon(f);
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
		// A chunk kept from an earlier apply is checked as the patch codes it, so that resuming refuses what a fresh
		// apply refuses.
		if (std::optional<Error> error = check_content(c, *parts)) {
			chunk_errors_[c] = std::move(error);
			failed_.store(true, std::memory_order_relaxed);
			return;
		}
		if (reuse_ && chunk_hash(c, chunk_bytes(c)) == plan_.chunks[c].hash) {
			hash_leaves(c);
			rebuilt(c);
			return;
		}
		if (std::optional<Error> error = rebuild_content(c, *parts)) {
			chunk_errors_[c] = std::move(error);
			failed_.store(true, std::memory_order_relaxed);
			return;
		}
		rebuilt(c);
	}

	void rebuilt(std::size_t c)
	{
		if (!options_.progress) {
			return;
		}
		const std::scoped_lock lock(progress_lock_);
		rebuilt_ += header_.chunk_length(c);
		report(options_.progress, Phase::kRebuild, rebuilt_, header_.new_size);
	}

	std::optional<Error> check_content(std::size_t c,
					   const std::array<std::span<const std::byte>, kSections> &parts) const
	{
		if (const char *wrong = check_sections(parts[kControl], parts[kRuns], parts[kOthers], parts[kLiterals],
						       header_.old_size, header_.chunk_length(c), header_.control_size);
		    wrong != nullptr) {
			return invalid(plan_.frame_at[plan_.chunk_group[c] * kSections], wrong);
		}
		return std::nullopt;
	}

	std::optional<Error> rebuild_content(std::size_t c,
					     const std::array<std::span<const std::byte>, kSections> &parts)
	{
		const std::uint64_t offset = plan_.frame_at[plan_.chunk_group[c] * kSections];
		const std::span<const std::byte> control = parts[kControl];
		const std::span<const std::byte> runs_bytes = parts[kRuns];
		const std::span<const std::byte> others = parts[kOthers];
		const std::span<const std::byte> literals = parts[kLiterals];
		Runs runs(runs_bytes);
		const std::span<std::byte> target = chunk_bytes(c);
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
		hash_leaves(c);
		return std::nullopt;
	}

	std::span<std::byte> chunk_bytes(std::size_t c) const noexcept
	{
		return out_.subspan(static_cast<std::size_t>(c * header_.chunk_size),
				    static_cast<std::size_t>(header_.chunk_length(c)));
	}

	// Hashes the leaves of the new file that end in chunk c, which is complete.
	void hash_leaves(std::size_t c) noexcept
	{
		const std::uint64_t start = c * header_.chunk_size;
		const std::uint64_t end = start + header_.chunk_length(c);
		for (std::uint64_t i = (start + kLeafSize - 1) / kLeafSize; i < new_leaves_.size(); ++i) {
			const std::uint64_t leaf_end = std::min<std::uint64_t>((i + 1) * kLeafSize, header_.new_size);
			if (leaf_end > end) {
				break;
			}
			const auto at = static_cast<std::size_t>(i * kLeafSize);
			new_leaves_[i] = leaf_digest(i, out_.subspan(at, static_cast<std::size_t>(leaf_end) - at));
			new_leaf_done_[i] = 1;
		}
	}

	std::expected<void, Error> predict_old(Workers &workers, Overlay &overlay)
	{
		return predict_fields(plan_, patch_, old_, guard_, workers, overlay);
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
	std::mutex progress_lock_;
	std::uint64_t rebuilt_ = 0;
	bool reuse_ = false;
	std::vector<std::size_t> coded_frames_;
	// How many of coded_frames_, from the first, decode on threads of their own. They join before the members they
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
		if (threads < 2) {
			return false;
		}
		const std::expected<Plan, Error> plan = make_plan(patch, options, threads, max_new);
		if (!plan || plan->chunks.size() < 2) {
			return false;
		}
		Applier applier(*plan, old_data, guard, patch, options);
		if (std::expected<void, Error> applied = applier.run(out); !applied) {
			return std::unexpected(std::move(applied.error()));
		}
		return true;
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

std::expected<DecodedPatch, Error> decode_patch(std::span<const std::byte> old_data, ReadGuard guard,
						std::span<const std::byte> patch, const ApplyOptions &options,
						unsigned threads, bool read_old) noexcept
{
	try {
		std::expected<Plan, Error> plan =
			make_plan(patch, options, threads, std::numeric_limits<std::uint64_t>::max());
		if (!plan) {
			return std::unexpected(std::move(plan.error()));
		}
		const Header &header = plan->header;
		if (read_old && old_data.size() != header.old_size) {
			return std::unexpected(
				make_error(ErrorCode::kOldMismatch, 0, "the old file's size does not match the patch"));
		}
		const bool verify_old = read_old && options.verify_old;
		const auto guarded = [&](void (*read)(void *context), void *context) {
			if (guard == nullptr) {
				read(context);
				return true;
			}
			return guard(old_data, read, context);
		};
		DecodedPatch decoded;
		decoded.content =
			std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(plan->content_total));
		std::vector<std::size_t> coded;
		for (std::size_t f = 0; f < plan->frame_at.size(); ++f) {
			if (plan->frame(f).codec != Codec::kRaw) {
				coded.push_back(f);
			}
		}
		std::vector<std::optional<Error>> frame_errors(coded.size());
		std::vector<Hash> old_leaves(verify_old ? static_cast<std::size_t>(leaves_of(old_data.size())) : 0);
		const std::size_t old_tasks = (old_leaves.size() + kOldLeavesPerTask - 1) / kOldLeavesPerTask;
		std::atomic<bool> old_failed{false};
		Workers workers(std::max(1U, plan->workers), Workers::Wait::kSpin);
		if (read_old && header.executable_aware()) {
			Overlay overlay(static_cast<std::size_t>(header.exe.overlay_fields));
			if (std::expected<void, Error> predicted =
				    predict_fields(*plan, patch, old_data, guard, workers, overlay);
			    !predicted) {
				return std::unexpected(std::move(predicted.error()));
			}
			decoded.overlay.assign(overlay.fields().begin(), overlay.fields().end());
		}
		workers.run(coded.size() + old_tasks, [&](std::size_t task) {
			if (task >= coded.size()) {
				struct Job {
					std::span<const std::byte> old;
					std::span<Hash> leaves;
					std::size_t first = 0;
				} job{old_data, old_leaves, (task - coded.size()) * kOldLeavesPerTask};
				const auto read = [](void *context) {
					const auto *j = static_cast<const Job *>(context);
					const std::size_t last =
						std::min(j->first + kOldLeavesPerTask, j->leaves.size());
					for (std::size_t i = j->first; i < last; ++i) {
						const std::size_t at = i * kLeafSize;
						j->leaves[i] = leaf_digest(
							i, j->old.subspan(at, std::min(kLeafSize, j->old.size() - at)));
					}
				};
				if (!guarded(read, &job)) {
					old_failed.store(true, std::memory_order_relaxed);
				}
				return;
			}
			const std::size_t f = coded[task];
			const std::span<std::byte> content =
				std::span(decoded.content.get(), static_cast<std::size_t>(plan->content_total))
					.subspan(static_cast<std::size_t>(plan->content_at[f]),
						 static_cast<std::size_t>(plan->content_size[f]));
			try {
				const std::optional<FrameFault> fault = decode_frame_into(
					plan->frame(f).codec,
					patch.subspan(plan->frame_at[f], static_cast<std::size_t>(plan->frame(f).size)),
					content, header.window_log,
					[&](std::size_t /*produced*/) { return !options.stop.stop_requested(); });
				if (fault) {
					frame_errors[task] =
						make_error(fault->code, plan->frame_at[f] + fault->at, fault->what);
				}
			} catch (...) {
				frame_errors[task] = caught_error(plan->frame_at[f]);
			}
		});
		if (options.stop.stop_requested()) {
			return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
		}
		for (std::optional<Error> &error : frame_errors) {
			if (error) {
				return std::unexpected(std::move(*error));
			}
		}
		if (old_failed.load(std::memory_order_relaxed)) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the old file failed"));
		}
		if (verify_old) {
			HashTree tree;
			for (const Hash &leaf : old_leaves) {
				tree.push(leaf);
			}
			if (!header.matches(header.old_hash, tree.root(old_data.size()))) {
				return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
								  "the old file's hash does not match the patch"));
			}
		}
		decoded.sections.resize(plan->chunks.size());
		for (std::size_t c = 0; c < plan->chunks.size(); ++c) {
			for (std::size_t s = 0; s < kSections; ++s) {
				const std::size_t f = (plan->chunk_group[c] * kSections) + s;
				const auto at = static_cast<std::size_t>(plan->chunk_at[c][s]);
				const auto size = static_cast<std::size_t>(plan->chunks[c].sizes[s]);
				decoded.sections[c][s] =
					plan->frame(f).codec == Codec::kRaw
						? patch.subspan(plan->frame_at[f] + at, size)
						: std::span<const std::byte>(
							  decoded.content.get() + plan->content_at[f] + at, size);
			}
		}
		decoded.header = header;
		decoded.chunks = std::move(plan->chunks);
		decoded.chunk_offsets.resize(decoded.chunks.size());
		for (std::size_t c = 0; c < decoded.chunks.size(); ++c) {
			decoded.chunk_offsets[c] = plan->frame_at[plan->chunk_group[c] * kSections];
		}
		decoded.memory = add(plan->memory, times(decoded.overlay.size(), sizeof(OverlayField)));
		return decoded;
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

} // namespace weld::detail
