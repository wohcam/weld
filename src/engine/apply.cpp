#include <zstd.h>

#ifdef __linux__
#include "core/file_system.hpp"
#endif
#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "format/format.hpp"
#include "format/zstd_decoder.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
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
#include <ranges>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#ifdef __linux__
#include <type_traits>
#endif
#endif

namespace weld::detail {
namespace {

template<class T> class Array {
public:
	Array() = default;
	Array(const Array &) = delete;
	Array(Array &&) = delete;
	Array &operator=(const Array &) = delete;
	Array &operator=(Array &&) = delete;
	~Array()
	{
#ifdef __linux__
		if constexpr (std::is_same_v<T, std::byte>) {
			if (mapped_ != nullptr) {
				unmap_huge(mapped_, size_);
			}
		}
#endif
	}

	// A byte array of map_from bytes or more is mapped on its own on Linux where it can be.
	bool allocate(std::uint64_t count, [[maybe_unused]] std::size_t map_from) noexcept
	{
		if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
			return false;
		}
		size_ = static_cast<std::size_t>(count);
#ifdef __linux__
		if constexpr (std::is_same_v<T, std::byte>) {
			if (size_ != 0 && size_ >= map_from) {
				mapped_ = map_huge(size_);
				if (mapped_ != nullptr) {
					return true;
				}
			}
		}
#endif
		data_.reset(size_ == 0 ? nullptr : new (std::nothrow) T[size_]);
		return size_ == 0 || data_ != nullptr;
	}
	std::span<T> span() const noexcept { return {mapped_ != nullptr ? mapped_ : data_.get(), size_}; }

private:
	std::unique_ptr<T[]> data_;
	T *mapped_ = nullptr;
	std::size_t size_ = 0;
};

using Buffer = Array<std::byte>;

// The contents of the patch's frames, read in order: the map's, then those of the frames that hold the chunks. A
// frame's content is read through its codec from exactly the frame's bytes in the patch, and each chunk's content is
// exactly the size the index states.
class Body {
public:
	Body(PatchInput &input, const ZstdDecoder &decoder, ZSTD_DStream *stream, const Header &header,
	     std::span<const FrameEntry> frames, std::span<const ChunkEntry> chunks) noexcept
		: input_(input), decoder_(decoder), stream_(stream), header_(header), frames_(frames), chunks_(chunks)
	{
	}

	std::expected<void, Error> start_map() noexcept
	{
		left_ = header_.exe.map_size;
		return start(header_.exe.map_frame);
	}

	// Starts the chunk at index, unless it is the one in progress; chunks start in order. What came before must be
	// used up.
	std::expected<void, Error> start_chunk(std::uint64_t index) noexcept
	{
		if (chunk_ == index) {
			return {};
		}
		if (left_ != 0) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "a frame holds more than what it is read for"));
		}
		if (frame_chunks_ == 0) {
			const FrameEntry &frame = frames_[frame_];
			if (std::expected<void, Error> started = start(frame.frame); !started) {
				return started;
			}
			frame_chunks_ = frame.chunks;
			++frame_;
		}
		--frame_chunks_;
		chunk_ = index;
		left_ = chunks_[static_cast<std::size_t>(index)].content;
		return {};
	}

	std::expected<void, Error> read(std::span<std::byte> out) noexcept
	{
		if (out.size() > left_) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidPatch, input_.offset(), "a chunk or the map ends early"));
		}
		left_ -= out.size();
		if (preloaded_at_ < preloaded_.size()) {
			const std::size_t take = std::min(out.size(), preloaded_.size() - preloaded_at_);
			std::memcpy(out.data(), preloaded_.data() + preloaded_at_, take);
			preloaded_at_ += take;
			out = out.subspan(take);
			if (out.empty()) {
				return {};
			}
		}
		if (preload_error_) {
			return std::unexpected(std::move(*preload_error_));
		}
		ZSTD_outBuffer output{out.data(), out.size(), 0};
		while (output.pos < output.size) {
			if (done_) {
				return std::unexpected(
					make_error(ErrorCode::kInvalidPatch, input_.offset(), "a frame ends early"));
			}
			if (std::expected<void, Error> step = decompress(output); !step) {
				return step;
			}
		}
		return {};
	}

	// Decompresses ahead into buffer, within the frame in progress, while stop remains false, so read() drains
	// memory before resuming.
	void preload(std::span<std::byte> buffer, const std::atomic<bool> &stop) noexcept
	{
		constexpr std::size_t kSlice = std::size_t{64} << 10;
		std::size_t filled = 0;
		while (filled < buffer.size() && !done_ && !stop.load(std::memory_order_relaxed)) {
			const std::size_t piece = std::min(buffer.size() - filled, kSlice);
			ZSTD_outBuffer output{buffer.data() + filled, piece, 0};
			while (output.pos < output.size && !done_ && !stop.load(std::memory_order_relaxed)) {
				if (std::expected<void, Error> step = decompress(output); !step) {
					preload_error_ = std::move(step.error());
					filled += output.pos;
					preloaded_ = buffer.first(filled);
					preloaded_at_ = 0;
					return;
				}
			}
			filled += output.pos;
		}
		preloaded_ = buffer.first(filled);
		preloaded_at_ = 0;
	}

	// Whether preload() took the whole content of the last frame there is.
	bool preloaded_all() const noexcept { return done_ && !preload_error_ && open_ && frame_ == frames_.size(); }

	std::optional<std::byte> next() noexcept
	{
		std::byte byte{};
		if (std::expected<void, Error> result = read({&byte, 1}); !result) {
			error_ = std::move(result.error());
			return std::nullopt;
		}
		return byte;
	}

	// The error behind the last failed next(), if reading failed rather than the value being malformed.
	std::optional<Error> take_error() noexcept { return std::exchange(error_, std::nullopt); }

	// Checks that the last frame is used up and the patch ends after it.
	std::expected<void, Error> finish() noexcept
	{
		if (left_ != 0) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "a frame holds more than what it is read for"));
		}
		if (open_) {
			if (std::expected<void, Error> ended = end(); !ended) {
				return ended;
			}
		}
		if (input_.fill()) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "the patch has data after its last frame"));
		}
		if (input_.failed()) {
			return std::unexpected(input_error(input_, ""));
		}
		return {};
	}

private:
	static constexpr std::uint64_t kNoChunk = ~std::uint64_t{0};

	std::expected<void, Error> start(const Frame &frame) noexcept
	{
		if (open_) {
			if (std::expected<void, Error> ended = end(); !ended) {
				return ended;
			}
		}
		open_ = true;
		done_ = false;
		codec_ = frame.codec;
		remaining_ = frame.size;
		preloaded_ = {};
		preloaded_at_ = 0;
		return codec_ == Codec::kZstd ? check_zstd() : std::expected<void, Error>{};
	}

	// Checks that the frame in progress holds nothing more and that all its bytes were read.
	std::expected<void, Error> end() noexcept
	{
		const auto extra = [&] {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "a frame holds more than its chunks"));
		};
		if (preloaded_at_ < preloaded_.size()) {
			return extra();
		}
		if (preload_error_) {
			return std::unexpected(std::move(*preload_error_));
		}
		std::byte byte{};
		while (!done_) {
			ZSTD_outBuffer output{&byte, 1, 0};
			if (std::expected<void, Error> step = decompress(output); !step) {
				return step;
			}
			if (output.pos > 0) {
				return extra();
			}
		}
		open_ = false;
		return {};
	}

	std::expected<void, Error> check_zstd() noexcept
	{
		input_.ensure(static_cast<std::size_t>(std::min<std::uint64_t>(ZSTD_FRAMEHEADERSIZE_MAX, remaining_)));
		if (input_.failed()) {
			return std::unexpected(input_error(input_, ""));
		}
		const std::span<const std::byte> pending = input_.pending();
		ZSTD_frameHeader frame{};
		if (ZSTD_getFrameHeader(
			    &frame, pending.data(),
			    static_cast<std::size_t>(std::min<std::uint64_t>(pending.size(), remaining_))) != 0 ||
		    frame.frameType != ZSTD_frame || frame.checksumFlag == 0 ||
		    frame.windowSize > (std::uint64_t{1} << header_.window_log)) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidPatch, input_.offset(),
					   "a frame is not a zstd frame with a checksum that fits the stated window"));
		}
		return {};
	}

	std::expected<void, Error> decompress(ZSTD_outBuffer &output) noexcept
	{
		std::span<const std::byte> pending = input_.pending();
		if (pending.empty() && remaining_ > 0) {
			if (!input_.fill()) {
				return std::unexpected(input_error(input_, "the patch ends inside a frame"));
			}
			pending = input_.pending();
		}
		pending = pending.first(static_cast<std::size_t>(std::min<std::uint64_t>(pending.size(), remaining_)));
		if (codec_ == Codec::kRaw) {
			const std::size_t take = std::min(pending.size(), output.size - output.pos);
			std::memcpy(static_cast<std::byte *>(output.dst) + output.pos, pending.data(), take);
			output.pos += take;
			input_.consume(take);
			remaining_ -= take;
			done_ = remaining_ == 0;
			return {};
		}
		ZSTD_inBuffer in{pending.data(), pending.size(), 0};
		const std::size_t before = output.pos;
		const std::size_t result = decoder_.decompress(stream_, &output, &in);
		input_.consume(in.pos);
		remaining_ -= in.pos;
		if (ZSTD_isError(result) != 0) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidPatch, input_.offset(), "a compressed frame is corrupt"));
		}
		if (result == 0) {
			done_ = true;
			if (remaining_ != 0) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
								  "a frame ends before its stated size"));
			}
		} else if (output.pos == before && in.pos == 0) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "a compressed frame is cut short"));
		}
		return {};
	}

	PatchInput &input_;
	const ZstdDecoder &decoder_;
	ZSTD_DStream *stream_;
	const Header &header_;
	std::span<const FrameEntry> frames_;
	std::span<const ChunkEntry> chunks_;
	bool open_ = false;
	bool done_ = false;
	Codec codec_ = Codec::kRaw;
	// Bytes of the frame in progress not read from the patch yet.
	std::uint64_t remaining_ = 0;
	// Bytes of the chunk or map in progress not read yet.
	std::uint64_t left_ = 0;
	std::uint64_t chunk_ = kNoChunk;
	std::size_t frame_ = 0;
	std::uint64_t frame_chunks_ = 0;
	std::optional<Error> error_;
	std::span<const std::byte> preloaded_;
	std::size_t preloaded_at_ = 0;
	std::optional<Error> preload_error_;
};

// The lengths of a chunk's control, run and difference bytes.
using ChunkSizes = std::array<std::uint64_t, 3>;

// The body as the decoder reads it, a chunk at a time. Pipelined, a second thread decompresses ahead of the decoder:
// a chunk's header, control and runs as soon as the decoder asks for the chunk, then its data while the decoder reads
// old and applies the copies, and data() waits until the bytes asked for are in. Otherwise each call decompresses at
// once. While the thread runs, only it touches the zstd stream and the patch input.
class BodyStream {
public:
	BodyStream(Body &body, PatchInput &input, std::span<std::byte> control, std::span<std::byte> runs,
		   std::size_t slice) noexcept
		: body_(body), input_(input), control_(control), runs_(runs), slice_(slice)
	{
	}
	BodyStream(const BodyStream &) = delete;
	BodyStream(BodyStream &&) = delete;
	BodyStream &operator=(const BodyStream &) = delete;
	BodyStream &operator=(BodyStream &&) = delete;
	~BodyStream() { stop(); }

	// Moves decompression to a second thread; returns false and stays synchronous when the thread cannot start.
	bool start() noexcept
	{
		offset_ = input_.offset();
		try {
			thread_ = std::thread([this] { run(); });
			return true;
		} catch (const std::exception &) {
			return false;
		}
	}

	std::expected<ChunkSizes, Error> chunk_header(std::uint64_t chunk) noexcept
	{
		if (!thread_.joinable()) {
			return read_chunk_header(chunk);
		}
		chunk_at_ = posted_;
		enqueue({.kind = Request::Kind::kChunk, .chunk = chunk, .into = {}});
		if (std::expected<void, Error> result = wait(chunk_at_ + 1); !result) {
			return std::unexpected(std::move(result.error()));
		}
		offset_ = reached_;
		if (header_) {
			control_end_ = chunk_at_ + 1 + (*header_)[0];
			runs_end_ = control_end_ + (*header_)[1];
		}
		return std::move(header_);
	}

	// The chunk's control bytes, into the start of the control buffer.
	std::expected<void, Error> control(std::size_t length) noexcept
	{
		if (!thread_.joinable()) {
			return body_.read(control_.first(length));
		}
		return wait(control_end_);
	}

	// The chunk's run bytes, into the start of the runs buffer, and then its data: in the pipelined case the data
	// keeps arriving after this returns.
	std::expected<void, Error> runs_and_data(std::size_t runs_length, std::span<std::byte> data) noexcept
	{
		data_known_ = 0;
		if (!thread_.joinable()) {
			if (std::expected<void, Error> result = body_.read(runs_.first(runs_length)); !result) {
				return result;
			}
			data_known_ = data.size();
			return body_.read(data);
		}
		data_at_ = runs_end_;
		posted_ = data_at_ + data.size();
		enqueue({.kind = Request::Kind::kData, .chunk = 0, .into = data});
		return wait(runs_end_);
	}

	// Waits until the chunk's data holds its first count bytes.
	std::expected<void, Error> data(std::uint64_t count) noexcept
	{
		if (count <= data_known_) {
			return {};
		}
		std::expected<std::uint64_t, Error> delivered = wait_for(data_at_ + count);
		if (!delivered) {
			return std::unexpected(std::move(delivered.error()));
		}
		data_known_ = *delivered - data_at_;
		return {};
	}

	std::uint64_t known() const noexcept { return data_known_; }

	// Checks that the body and then the patch end here.
	std::expected<void, Error> finish() noexcept
	{
		if (!thread_.joinable()) {
			return body_.finish();
		}
		const std::uint64_t at = posted_;
		posted_ = at + 1;
		enqueue({.kind = Request::Kind::kFinish, .chunk = 0, .into = {}});
		if (std::expected<void, Error> result = wait(at + 1); !result) {
			return result;
		}
		offset_ = reached_;
		return {};
	}

	// Pipelined, how far the thread has read depends on timing, so the offset is where the current chunk's header
	// ends, or the end of the patch once finish() has passed.
	std::uint64_t offset() const noexcept { return thread_.joinable() ? offset_ : input_.offset(); }

private:
	struct Request {
		enum class Kind : std::uint8_t { kChunk, kData, kFinish };
		Kind kind = Kind::kChunk;
		std::uint64_t chunk = 0;
		std::span<std::byte> into;
	};

	static constexpr std::uint64_t kFailed = ~std::uint64_t{0};

	std::expected<ChunkSizes, Error> read_chunk_header(std::uint64_t chunk) noexcept
	{
		if (std::expected<void, Error> started = body_.start_chunk(chunk); !started) {
			return std::unexpected(std::move(started.error()));
		}
		ChunkSizes sizes{};
		const auto next = [&] {
			return body_.next();
		};
		for (std::uint64_t &size : sizes) {
			const std::optional<std::uint64_t> value = get_uleb(next);
			if (!value) {
				if (std::optional<Error> error = body_.take_error()) {
					return std::unexpected(std::move(*error));
				}
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
								  "a chunk header is malformed"));
			}
			size = *value;
		}
		return sizes;
	}

	void enqueue(Request request) noexcept
	{
		{
			const std::scoped_lock lock(mutex_);
			requests_[tail_ % requests_.size()] = request;
			++tail_;
			queued_.store(tail_, std::memory_order_release);
		}
		wake_.notify_one();
	}

	// Each side spins for a while before it sleeps: a handoff that waits for the system to wake a thread costs
	// tens of microseconds, as much as a small patch takes.
	std::expected<std::uint64_t, Error> wait_for(std::uint64_t position) noexcept
	{
		for (int done = 0, step = 1; done < kSpins; done += step, step = std::min(step * 2, 16)) {
			const std::uint64_t delivered = delivered_.load(std::memory_order_acquire);
			if (delivered == kFailed && failure_) {
				return std::unexpected(std::move(*failure_));
			}
			if (delivered >= position) {
				return delivered;
			}
			spin_step(step);
		}
		decoder_sleeps_.store(true, std::memory_order_seq_cst);
		for (;;) {
			const std::uint64_t delivered = delivered_.load(std::memory_order_seq_cst);
			if (delivered == kFailed && failure_) {
				decoder_sleeps_.store(false, std::memory_order_relaxed);
				return std::unexpected(std::move(*failure_));
			}
			if (delivered >= position) {
				decoder_sleeps_.store(false, std::memory_order_relaxed);
				return delivered;
			}
			delivered_.wait(delivered, std::memory_order_seq_cst);
		}
	}

	std::expected<void, Error> wait(std::uint64_t position) noexcept
	{
		if (std::expected<std::uint64_t, Error> delivered = wait_for(position); !delivered) {
			return std::unexpected(std::move(delivered.error()));
		}
		return {};
	}

	void stop() noexcept
	{
		if (!thread_.joinable()) {
			return;
		}
		stopping_.store(true, std::memory_order_relaxed);
		{
			const std::scoped_lock lock(mutex_);
			stop_requested_ = true;
		}
		wake_.notify_one();
		thread_.join();
	}

	void publish(std::uint64_t delivered) noexcept
	{
		delivered_.store(delivered, std::memory_order_seq_cst);
		if (decoder_sleeps_.load(std::memory_order_seq_cst)) {
			delivered_.notify_one();
		}
	}

	void fail(Error error) noexcept
	{
		failure_ = std::move(error);
		publish(kFailed);
	}

	bool decompress(std::span<std::byte> into, std::uint64_t &delivered) noexcept
	{
		while (!into.empty()) {
			if (stopping_.load(std::memory_order_relaxed)) {
				return false;
			}
			const std::size_t piece = std::min(into.size(), slice_);
			std::expected<void, Error> result = body_.read(into.first(piece));
			if (!result) {
				fail(std::move(result.error()));
				return false;
			}
			into = into.subspan(piece);
			delivered += piece;
			publish(delivered);
		}
		return true;
	}

	// The decompressing thread: takes the decoder's requests in order. A chunk's header is followed at once by its
	// control and runs when they fit their buffers; otherwise the decoder rejects the header and asks no more.
	void run() noexcept
	{
		std::uint64_t delivered = 0;
		for (;;) {
			Request request;
			for (int done = 0, step = 1;
			     done < kSpins && queued_.load(std::memory_order_acquire) == head_ &&
			     !stopping_.load(std::memory_order_relaxed);
			     done += step, step = std::min(step * 2, 16)) {
				spin_step(step);
			}
			{
				std::unique_lock lock(mutex_);
				wake_.wait(lock, [&] { return stop_requested_ || head_ != tail_; });
				if (stop_requested_) {
					return;
				}
				request = requests_[head_ % requests_.size()];
				++head_;
			}
			if (request.kind == Request::Kind::kChunk) {
				header_ = read_chunk_header(request.chunk);
				reached_ = input_.offset();
				const bool fits = header_ && (*header_)[0] <= control_.size() &&
						  (*header_)[1] <= runs_.size();
				publish(++delivered);
				if (fits &&
				    (!decompress(control_.first(static_cast<std::size_t>((*header_)[0])), delivered) ||
				     !decompress(runs_.first(static_cast<std::size_t>((*header_)[1])), delivered))) {
					return;
				}
			} else if (request.kind == Request::Kind::kData) {
				if (!decompress(request.into, delivered)) {
					return;
				}
			} else {
				std::expected<void, Error> result = body_.finish();
				reached_ = input_.offset();
				if (!result) {
					fail(std::move(result.error()));
					return;
				}
				publish(++delivered);
			}
		}
	}

	Body &body_;
	PatchInput &input_;
	std::span<std::byte> control_;
	std::span<std::byte> runs_;
	std::size_t slice_;
	std::thread thread_;
	std::mutex mutex_;
	std::condition_variable wake_;
	// The decoder has at most a data request and a finish outstanding.
	std::array<Request, 4> requests_{};
	std::size_t head_ = 0;
	std::size_t tail_ = 0;
	std::atomic<std::size_t> queued_{0};
	bool stop_requested_ = false;
	std::atomic<bool> stopping_{false};
	std::atomic<bool> decoder_sleeps_{false};
	std::atomic<std::uint64_t> delivered_{0};
	// Written by the thread before it publishes the position that makes them visible to the decoder.
	std::expected<ChunkSizes, Error> header_{ChunkSizes{}};
	std::optional<Error> failure_;
	std::uint64_t reached_ = 0;
	// The decoder's side.
	std::uint64_t offset_ = 0;
	std::uint64_t posted_ = 0;
	std::uint64_t chunk_at_ = 0;
	std::uint64_t control_end_ = 0;
	std::uint64_t runs_end_ = 0;
	std::uint64_t data_at_ = 0;
	std::uint64_t data_known_ = 0;
};

// Writes the new file and takes its hash on a further thread, in the order the pieces are queued, and with chunks
// checks each chunk's hash where end_chunk() marks its end. A queued piece's bytes must stay as they are until
// wait_done() has passed the count queue() returned for it.
class WriteBehind {
public:
	WriteBehind(Writer out, bool chunks) noexcept : out_(out), chunks_(chunks) {}
	WriteBehind(const WriteBehind &) = delete;
	WriteBehind(WriteBehind &&) = delete;
	WriteBehind &operator=(const WriteBehind &) = delete;
	WriteBehind &operator=(WriteBehind &&) = delete;
	~WriteBehind() { stop(); }

	bool start() noexcept
	{
		try {
			thread_ = std::thread([this] { run(); });
			return true;
		} catch (const std::exception &) {
			return false;
		}
	}

	// Queues data, to be reported at offset if writing it fails.
	std::uint64_t queue(std::span<const std::byte> data, std::uint64_t offset) noexcept
	{
		return push({.kind = Piece::Kind::kData, .data = data, .offset = offset, .hash = {}});
	}

	// Marks the end of the current chunk, whose hash must be the given one.
	void end_chunk(const ChunkHash &hash, std::uint64_t offset) noexcept
	{
		push({.kind = Piece::Kind::kChunkEnd, .data = {}, .offset = offset, .hash = hash});
	}

	// Waits until the first count pieces are written.
	void wait_done(std::uint64_t count) noexcept
	{
		for (int done = 0, step = 1; done < kSpins; done += step, step = std::min(step * 2, 16)) {
			if (done_.load(std::memory_order_acquire) >= count) {
				return;
			}
			spin_step(step);
		}
		decoder_sleeps_.store(true, std::memory_order_seq_cst);
		for (std::uint64_t done = done_.load(std::memory_order_seq_cst); done < count;
		     done = done_.load(std::memory_order_seq_cst)) {
			done_.wait(done, std::memory_order_seq_cst);
		}
		decoder_sleeps_.store(false, std::memory_order_relaxed);
	}

	void wait_all() noexcept { wait_done(queued_.load(std::memory_order_relaxed)); }
	bool failed() const noexcept { return failed_.load(std::memory_order_acquire); }

	// What failed, once failed() is true.
	Error error() const noexcept
	{
		return mismatch_ ? make_error(ErrorCode::kNewMismatch, failed_at_,
					      "a chunk of the new file does not match its hash in the patch")
				 : make_error(ErrorCode::kIo, failed_at_, "writing the new file failed");
	}

	// Writes what is queued and stops the thread; the hash is then complete.
	std::expected<void, Error> finish() noexcept
	{
		stop();
		if (failed()) {
			return std::unexpected(error());
		}
		return {};
	}

	Hash digest() const noexcept { return hasher_.digest(); }

private:
	struct Piece {
		enum class Kind : std::uint8_t { kData, kChunkEnd, kStop };
		Kind kind = Kind::kData;
		std::span<const std::byte> data;
		std::uint64_t offset = 0;
		ChunkHash hash{};
	};

	static constexpr std::uint64_t kPieces = 64;

	std::uint64_t push(const Piece &piece) noexcept
	{
		const std::uint64_t at = queued_.load(std::memory_order_relaxed);
		if (at >= kPieces) {
			wait_done(at + 1 - kPieces);
		}
		pieces_[at % kPieces] = piece;
		queued_.store(at + 1, std::memory_order_seq_cst);
		if (writer_sleeps_.load(std::memory_order_seq_cst)) {
			queued_.notify_one();
		}
		return at + 1;
	}

	void stop() noexcept
	{
		if (!thread_.joinable()) {
			return;
		}
		push({.kind = Piece::Kind::kStop, .data = {}, .offset = 0, .hash = {}});
		thread_.join();
	}

	void await(std::uint64_t count) noexcept
	{
		for (int done = 0, step = 1; done < kSpins; done += step, step = std::min(step * 2, 16)) {
			if (queued_.load(std::memory_order_acquire) >= count) {
				return;
			}
			spin_step(step);
		}
		writer_sleeps_.store(true, std::memory_order_seq_cst);
		for (std::uint64_t queued = queued_.load(std::memory_order_seq_cst); queued < count;
		     queued = queued_.load(std::memory_order_seq_cst)) {
			queued_.wait(queued, std::memory_order_seq_cst);
		}
		writer_sleeps_.store(false, std::memory_order_relaxed);
	}

	void fail(std::uint64_t offset, bool mismatch) noexcept
	{
		failed_at_ = offset;
		mismatch_ = mismatch;
		failed_.store(true, std::memory_order_release);
	}

	// After a failure the rest of the pieces are only counted.
	void run() noexcept
	{
		for (std::uint64_t next = 0;; ++next) {
			await(next + 1);
			const Piece piece = pieces_[next % kPieces];
			if (piece.kind == Piece::Kind::kStop) {
				return;
			}
			if (!failed_.load(std::memory_order_relaxed)) {
				if (piece.kind == Piece::Kind::kChunkEnd) {
					if (chunk_hasher_.digest() != piece.hash) {
						fail(piece.offset, true);
					}
					chunk_hasher_ = ChunkHasher(++chunk_);
				} else {
					hasher_.update(piece.data);
					if (chunks_) {
						chunk_hasher_.update(piece.data);
					}
					if (!out_.write(out_.context, piece.data)) {
						fail(piece.offset, false);
					}
				}
			}
			done_.store(next + 1, std::memory_order_seq_cst);
			if (decoder_sleeps_.load(std::memory_order_seq_cst)) {
				done_.notify_one();
			}
		}
	}

	Writer out_;
	bool chunks_;
	std::thread thread_;
	std::array<Piece, kPieces> pieces_{};
	std::atomic<std::uint64_t> queued_{0};
	std::atomic<std::uint64_t> done_{0};
	std::atomic<bool> writer_sleeps_{false};
	std::atomic<bool> decoder_sleeps_{false};
	std::atomic<bool> failed_{false};
	// The thread's own, read by the decoder once failed_ or the thread's end makes them visible.
	Hasher hasher_;
	ChunkHasher chunk_hasher_;
	std::uint64_t chunk_ = 0;
	std::uint64_t failed_at_ = 0;
	bool mismatch_ = false;
};

// With a writer thread, the output buffer is split into this many slots that the decoder fills in turn while the
// thread writes the others.
constexpr std::size_t kWriteSlots = 4;

struct Entry {
	std::uint64_t old_pos = 0;
	std::uint64_t copy = 0;
	std::uint64_t literal = 0;
};

// Reads one canonical LEB128 value from [p, end), matching get_uleb() with a fast single-byte path.
bool read_uleb(const std::byte *&p, const std::byte *end, std::uint64_t &out) noexcept
{
	if (p == end) {
		return false;
	}
	const auto first = static_cast<std::uint64_t>(*p++);
	if (first < 0x80U) [[likely]] {
		out = first;
		return true;
	}
	std::uint64_t value = first & 0x7FU;
	for (unsigned shift = 7; shift < 64; shift += 7) {
		if (p == end) {
			return false;
		}
		const auto bits = static_cast<std::uint64_t>(*p++);
		if (shift == 63 && bits > 1) {
			return false;
		}
		value |= (bits & 0x7FU) << shift;
		if (bits < 0x80U) {
			if (bits == 0) {
				return false;
			}
			out = value;
			return true;
		}
	}
	return false;
}

// Steps through a chunk's control entries, checking each against the old file and the chunk.
class Control {
public:
	Control(std::span<const std::byte> bytes, std::uint64_t old_pos, std::uint64_t old_size,
		std::uint64_t chunk_size) noexcept
		: at_(bytes.data()),
		  end_(bytes.data() + bytes.size()),
		  old_pos_(old_pos),
		  old_size_(old_size),
		  room_(chunk_size)
	{
	}

	bool at_end() const noexcept { return at_ == end_; }

	std::optional<Entry> next() noexcept
	{
		std::uint64_t delta = 0;
		std::uint64_t copy = 0;
		std::uint64_t literal = 0;
		if (!read_uleb(at_, end_, delta) || !read_uleb(at_, end_, copy) || !read_uleb(at_, end_, literal) ||
		    (copy == 0 && literal == 0) || copy > room_ || literal > room_ - copy) {
			return std::nullopt;
		}
		const std::int64_t move = unzigzag(delta);
		const std::uint64_t distance = move < 0 ? 0 - static_cast<std::uint64_t>(move)
							: static_cast<std::uint64_t>(move);
		if (move < 0 ? distance > old_pos_ : distance > old_size_ - old_pos_) {
			return std::nullopt;
		}
		const std::uint64_t start = move < 0 ? old_pos_ - distance : old_pos_ + distance;
		if (copy > old_size_ - start) {
			return std::nullopt;
		}
		old_pos_ = start + copy;
		room_ -= copy + literal;
		return Entry{start, copy, literal};
	}

	std::uint64_t room() const noexcept { return room_; }

private:
	const std::byte *at_;
	const std::byte *end_;
	std::uint64_t old_pos_;
	std::uint64_t old_size_;
	std::uint64_t room_;
};

// Steps through a chunk's (zero run, other run) length pairs.
class Runs {
public:
	explicit Runs(std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}

	// Checks that the pairs cover exactly copied bytes, others of them other bytes, and use up every byte.
	bool check(std::uint64_t copied, std::uint64_t others) noexcept
	{
		const std::byte *p = bytes_.data();
		const std::byte *const end = p + bytes_.size();
		std::uint64_t covered = 0;
		std::uint64_t other = 0;
		while (p < end) {
			std::uint64_t z = 0;
			std::uint64_t o = 0;
			if (!read_uleb(p, end, z) || !read_uleb(p, end, o) || (z == 0 && o == 0) ||
			    z > copied - covered || o > copied - covered - z) {
				return false;
			}
			covered += z + o;
			other += o;
		}
		at_ = 0;
		zeros_ = 0;
		others_ = 0;
		return covered == copied && other == others;
	}

	// Adds the next differences to target. Only after check() succeeded, which also validated every run.
	void apply(std::span<std::byte> target, std::span<const std::byte> others, std::size_t &other_at) noexcept
	{
		auto *out = reinterpret_cast<std::uint8_t *>(target.data());
		const auto *add = reinterpret_cast<const std::uint8_t *>(others.data()) + other_at;
		const std::byte *const bytes = bytes_.data();
		std::size_t at = at_;
		std::uint64_t zeros = zeros_;
		std::uint64_t rem = others_;
		const std::size_t size = target.size();
		const auto take_fast = [&]() noexcept -> std::uint64_t {
			auto value = static_cast<std::uint64_t>(bytes[at++]);
			if (value < 0x80U) [[likely]] {
				return value;
			}
			value &= 0x7FU;
			for (unsigned shift = 7;; shift += 7) {
				const auto bits = static_cast<std::uint64_t>(bytes[at++]);
				value |= (bits & 0x7FU) << shift;
				if (bits < 0x80U) {
					return value;
				}
			}
		};
		for (std::size_t i = 0; i < size;) {
			if (zeros == 0 && rem == 0) {
				zeros = take_fast();
				rem = take_fast();
			}
			const std::size_t room = size - i;
			if (zeros > 0) {
				const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(zeros, room));
				zeros -= count;
				i += count;
				continue;
			}
			const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(rem, room));
			for (std::size_t k = 0; k < count; ++k) {
				out[i + k] = static_cast<std::uint8_t>(out[i + k] + add[k]);
			}
			add += count;
			rem -= count;
			i += count;
		}
		at_ = at;
		zeros_ = zeros;
		others_ = rem;
		other_at = static_cast<std::size_t>(add - reinterpret_cast<const std::uint8_t *>(others.data()));
	}

private:
	std::span<const std::byte> bytes_;
	std::size_t at_ = 0;
	std::uint64_t zeros_ = 0;
	std::uint64_t others_ = 0;
};

// A copy of the chunk being decoded, and where its old bytes sit in the source buffer once gather() read them.
struct Job {
	std::uint64_t old_pos = 0;
	std::uint64_t copy = 0;
	std::uint64_t literal = 0;
	std::size_t source = 0;
};

class Decoder {
public:
	struct Buffers {
		std::span<std::byte> chunk;
		std::span<std::byte> control;
		std::span<std::byte> runs;
		std::span<std::byte> source;
		std::span<std::byte> out;
		std::span<Job> jobs;
		std::span<std::uint32_t> order;
		// The fields where old as predicted differs from old, for an executable-aware patch.
		std::span<const OverlayField> overlay;
	};

	// memory, when set, holds the whole old file, and copies read it in place, under guard when that is set. behind,
	// when set, writes the new file and takes its hash instead of out.
	Decoder(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard, Writer out,
		WriteBehind *behind, BodyStream &body, const Header &header, std::span<const ChunkEntry> index,
		const Buffers &buffers, const BufferSizes &sizes, bool verify_old) noexcept
		: old_(old_file),
		  memory_(memory),
		  guard_(guard),
		  out_(out),
		  behind_(behind),
		  body_(body),
		  header_(header),
		  index_(index),
		  buffers_(buffers),
		  sizes_(sizes),
		  verify_old_(verify_old),
		  slots_(behind != nullptr ? kWriteSlots : 1),
		  slot_size_(buffers.out.size() / slots_)
	{
	}

	// A failed write comes first: everything queued precedes what the decoder reached, so on one thread the write
	// would have failed before any later error was found.
	std::expected<void, Error> run(const ApplyOptions &options) noexcept
	{
		std::expected<void, Error> decoded = decode(options);
		{
			if (behind_ != nullptr) {
				if (std::expected<void, Error> written = behind_->finish(); !written) {
					return old_first(std::move(written));
				}
			}
			if (!decoded) {
				return old_first(std::move(decoded));
			}
			if (!header_.matches(header_.new_hash,
					     behind_ != nullptr ? behind_->digest() : hasher_.digest())) {
				return std::unexpected(make_error(ErrorCode::kNewMismatch, body_.offset(),
								  "the new file's hash does not match the patch"));
			}
		}
		return {};
	}

private:
	// A changed old file makes a chunk fail its hash before old is hashed through. When the old hash fails too, that
	// is the error to report.
	std::expected<void, Error> old_first(std::expected<void, Error> failed) noexcept
	{
		if (failed.error().code != ErrorCode::kNewMismatch || !verify_old_ || old_checked_) {
			return failed;
		}
		const bool read = memory_ != nullptr ? hash_memory()
						     : hash_through(header_.old_size, header_.old_size).has_value();
		if (read && !header_.matches(header_.old_hash, old_hasher_.digest())) {
			return std::unexpected(make_error(ErrorCode::kOldMismatch, failed.error().offset,
							  "the old file's hash does not match the patch"));
		}
		return failed;
	}

	std::expected<void, Error> decode(const ApplyOptions &options) noexcept
	{
		while (produced_ < header_.new_size) {
			if (options.stop.stop_requested()) {
				return std::unexpected(make_error(ErrorCode::kCancelled, body_.offset(), "cancelled"));
			}
			if (std::expected<void, Error> result = chunk(); !result) {
				return result;
			}
		}
		{
			if (std::expected<void, Error> result = body_.finish(); !result) {
				return result;
			}
		}
		{
			if (memory_ != nullptr) {
				if (verify_old_ && !hash_memory()) {
					return memory_failed();
				}
			} else if (std::expected<void, Error> result = hash_through(header_.old_size, header_.old_size);
				   !result) {
				return result;
			}
			old_checked_ = true;
			if (verify_old_ && !header_.matches(header_.old_hash, old_hasher_.digest())) {
				return std::unexpected(make_error(ErrorCode::kOldMismatch, body_.offset(),
								  "the old file's hash does not match the patch"));
			}
		}
		return {};
	}

	std::expected<void, Error> invalid(const char *what) const noexcept
	{
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, body_.offset(), what));
	}

	std::expected<void, Error> chunk() noexcept
	{
		const std::uint64_t length = header_.chunk_length(chunk_);
		std::uint64_t runs_length = 0;
		std::uint64_t others_length = 0;
		std::uint64_t copied = 0;
		std::size_t count = 0;
		{
			std::expected<ChunkSizes, Error> sizes = body_.chunk_header(chunk_);
			if (!sizes) {
				return std::unexpected(std::move(sizes.error()));
			}
			const auto [control_length, chunk_runs, chunk_others] = *sizes;
			runs_length = chunk_runs;
			others_length = chunk_others;
			if (control_length > header_.control_size || runs_length > header_.runs_size) {
				return invalid("a chunk has more control or run bytes than the header allows");
			}
			const std::span<std::byte> control =
				buffers_.control.first(static_cast<std::size_t>(control_length));
			if (std::expected<void, Error> result = body_.control(control.size()); !result) {
				return result;
			}
			Control entries(control, 0, header_.old_size, length);
			while (!entries.at_end()) {
				const std::optional<Entry> entry = entries.next();
				if (!entry) {
					return invalid("a control entry is out of range");
				}
				if (count == buffers_.jobs.size()) {
					return invalid("a chunk has more control entries than its bytes allow");
				}
				buffers_.jobs[count++] = {entry->old_pos, entry->copy, entry->literal, 0};
				copied += entry->copy;
			}
			if (entries.room() != 0) {
				return invalid("a chunk's control entries do not add up to its size");
			}
			if (others_length > copied) {
				return invalid("a chunk has more difference bytes than copied bytes");
			}
		}

		const std::span<std::byte> runs_bytes = buffers_.runs.first(static_cast<std::size_t>(runs_length));
		const std::span<std::byte> data =
			buffers_.chunk.first(static_cast<std::size_t>(others_length + (length - copied)));
		// The data, the gathered copies and the back window overwrite what the last chunk queued.
		if (behind_ != nullptr) {
			behind_->wait_all();
		}
		Runs runs(runs_bytes);
		{
			if (std::expected<void, Error> result = body_.runs_and_data(runs_bytes.size(), data); !result) {
				return result;
			}
			if (!runs.check(copied, others_length)) {
				return invalid("a chunk's zero runs do not match its copies");
			}
		}
		if (memory_ == nullptr) {
			// The back window lies in a buffer the previous chunk wrote over.
			back_begin_ = 0;
			back_end_ = 0;
			const std::span<const std::uint32_t> order = old_order(count);
			streaming_ = streams(count, order);
			if (!streaming_) {
				if (std::expected<void, Error> result = gather(order); !result) {
					return result;
				}
			}
		}

		const std::span<const std::byte> others = data.first(static_cast<std::size_t>(others_length));
		std::size_t other_at = 0;
		auto literal_at = static_cast<std::size_t>(others_length);
		{
			if (memory_ != nullptr && guard_ != nullptr) {
				if (std::expected<void, Error> result = apply_guarded(
					    buffers_.jobs.first(count), runs, data, others, other_at, literal_at);
				    !result) {
					return result;
				}
			} else {
				for (const Job &job : buffers_.jobs.first(count)) {
					if (std::expected<void, Error> result =
						    streaming_ ? stream(job, runs, others, other_at)
							       : copy(job, runs, others, other_at);
					    !result) {
						return result;
					}
					for (auto left = static_cast<std::size_t>(job.literal); left > 0;) {
						const std::size_t piece = std::min(left, slot_size_);
						if (std::expected<void, Error> result = body_.data(literal_at + piece);
						    !result) {
							return result;
						}
						if (std::expected<void, Error> result =
							    write(data.subspan(literal_at, piece));
						    !result) {
							return result;
						}
						literal_at += piece;
						left -= piece;
					}
				}
			}
			if (std::expected<void, Error> result = flush(); !result) {
				return result;
			}
		}
		if (header_.chunk_hashes()) {
			if (std::expected<void, Error> result = end_chunk(); !result) {
				return result;
			}
		}
		produced_ += length;
		++chunk_;
		return {};
	}

	// Checks the chunk's hash, on the writer thread when there is one.
	std::expected<void, Error> end_chunk() noexcept
	{
		const ChunkHash &expected = index_[static_cast<std::size_t>(chunk_)].hash;
		if (behind_ != nullptr) {
			behind_->end_chunk(expected, body_.offset());
			return {};
		}
		if (chunk_hasher_.digest() != expected) {
			return std::unexpected(
				make_error(ErrorCode::kNewMismatch, body_.offset(),
					   "a chunk of the new file does not match its hash in the patch"));
		}
		chunk_hasher_ = ChunkHasher(chunk_ + 1);
		return {};
	}

	std::expected<void, Error> read_old(std::uint64_t position, std::span<std::byte> into) noexcept
	{
		if (!old_.read(old_.context, position, into)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, body_.offset(), "reading the old file failed"));
		}
		return {};
	}

	std::span<std::byte> window() const noexcept
	{
		return buffers_.source.subspan(static_cast<std::size_t>(header_.chunk_size), sizes_.old_window);
	}

	// Loads the window at position, stopping at cap, and feeds the old hash the part of it not hashed yet.
	std::expected<void, Error> load_window(std::uint64_t position, std::uint64_t cap) noexcept
	{
		const auto length =
			static_cast<std::size_t>(std::min<std::uint64_t>(sizes_.old_window, cap - position));
		if (std::expected<void, Error> result = read_old(position, window().first(length)); !result) {
			return result;
		}
		window_begin_ = position;
		window_end_ = position + length;
		frontier_ = std::max(frontier_, window_end_);
		if (verify_old_ && hashed_to_ >= window_begin_ && hashed_to_ < window_end_) {
			old_hasher_.update(window().subspan(static_cast<std::size_t>(hashed_to_ - window_begin_),
							    static_cast<std::size_t>(window_end_ - hashed_to_)));
			hashed_to_ = window_end_;
		}
		return {};
	}

	// Feeds the old hash every byte before position, through windows that stop at cap.
	std::expected<void, Error> hash_through(std::uint64_t position, std::uint64_t cap) noexcept
	{
		while (verify_old_ && hashed_to_ < position) {
			if (std::expected<void, Error> result = load_window(hashed_to_, cap); !result) {
				return result;
			}
		}
		return {};
	}

	// The output buffer is empty while a chunk's copies are gathered, and the source buffer unused while they are
	// streamed, so the start of the one not in use serves as a second, short window for copies that lie away from the
	// frontier.
	std::span<std::byte> back_window() const noexcept
	{
		return (streaming_ ? buffers_.source : buffers_.out).first(sizes_.back_window);
	}

	std::expected<void, Error> load_back_window(std::uint64_t position) noexcept
	{
		const auto length = static_cast<std::size_t>(
			std::min<std::uint64_t>(sizes_.back_window, header_.old_size - position));
		if (std::expected<void, Error> result = read_old(position, back_window().first(length)); !result) {
			return result;
		}
		back_begin_ = position;
		back_end_ = position + length;
		return {};
	}

	// Whether a copy continues the run of old bytes the window is moving through: it starts at or after the
	// window and within one window of the furthest byte read in line, or it is long enough to be where the bulk of
	// the copies now is. The first copy of all anchors the run.
	bool in_line(const Job &job) const noexcept
	{
		return !started_ || (job.old_pos >= window_begin_ && job.old_pos <= frontier_ + sizes_.old_window) ||
		       job.copy >= sizes_.old_window;
	}

	std::span<const std::uint32_t> old_order(std::size_t count) const noexcept
	{
		const std::span<std::uint32_t> order = buffers_.order.first(count);
		bool sorted = true;
		std::uint64_t prev = 0;
		for (std::size_t i = 0; i < count; ++i) {
			order[i] = static_cast<std::uint32_t>(i);
			const std::uint64_t pos = buffers_.jobs[i].old_pos;
			if (pos < prev) {
				sorted = false;
			}
			prev = pos;
		}
		if (!sorted) {
			std::ranges::sort(order, {}, [&](std::uint32_t i) { return buffers_.jobs[i].old_pos; });
		}
		return order;
	}

	// Streaming reads each copy as it is applied, which leaves most of the source buffer, whose pages can cost more
	// to touch the first time than the copies through them, untouched; in the order the copies come it may read more
	// of old. Its back window takes the start of the source buffer, clear of the window.
	bool streams(std::size_t count, std::span<const std::uint32_t> order) const noexcept
	{
		if (sizes_.stream_percent == 0 || header_.chunk_size < sizes_.back_window) {
			return false;
		}
		constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
		const std::uint64_t gathered = old_bytes_read(order, kMax);
		const std::uint64_t percent = sizes_.stream_percent;
		const std::uint64_t limit = percent != 0 && gathered > kMax / percent ? kMax : gathered * percent / 100;
		return old_bytes_read(std::views::iota(std::uint32_t{0}, static_cast<std::uint32_t>(count)), limit) <=
		       limit;
	}

	// The bytes of old that gather() or stream() would read for the copies in this order; it stops past limit.
	template<class Order> std::uint64_t old_bytes_read(const Order &order, std::uint64_t limit) const noexcept
	{
		std::uint64_t window_begin = window_begin_;
		std::uint64_t window_end = window_end_;
		std::uint64_t frontier = frontier_;
		std::uint64_t hashed_to = hashed_to_;
		std::uint64_t back_begin = 0;
		std::uint64_t back_end = 0;
		bool started = started_;
		std::uint64_t total = 0;
		const auto load_window = [&](std::uint64_t position, std::uint64_t cap) {
			const std::uint64_t length = std::min<std::uint64_t>(sizes_.old_window, cap - position);
			total += length;
			window_begin = position;
			window_end = position + length;
			frontier = std::max(frontier, window_end);
			if (verify_old_ && hashed_to >= window_begin && hashed_to < window_end) {
				hashed_to = window_end;
			}
		};
		for (const std::uint32_t index : order) {
			const Job &job = buffers_.jobs[index];
			if (total > limit) {
				break;
			}
			if (job.copy == 0) {
				continue;
			}
			const std::uint64_t end = job.old_pos + job.copy;
			const bool near =
				!started ||
				(job.old_pos >= window_begin && job.old_pos <= frontier + sizes_.old_window) ||
				job.copy >= sizes_.old_window;
			const bool direct = job.copy >= sizes_.back_window;
			started = true;
			while (near && verify_old_ && hashed_to < job.old_pos) {
				load_window(hashed_to, direct ? job.old_pos : header_.old_size);
			}
			if (direct) {
				const bool overlaps = job.old_pos >= window_begin && job.old_pos < window_end;
				total += job.copy - (overlaps ? std::min(window_end - job.old_pos, job.copy) : 0);
				if (near) {
					frontier = std::max(frontier, end);
				}
				if (verify_old_ && hashed_to >= job.old_pos && hashed_to < end) {
					hashed_to = end;
				}
			} else if (job.old_pos < window_begin || end > window_end) {
				if (near) {
					load_window(job.old_pos, header_.old_size);
				} else if (job.old_pos < back_begin || end > back_end) {
					back_begin = job.old_pos;
					back_end =
						job.old_pos + std::min<std::uint64_t>(sizes_.back_window,
										      header_.old_size - job.old_pos);
					total += back_end - back_begin;
				}
			}
		}
		return total;
	}

	// Reads the old bytes of the chunk's copies in old order. A window moves forward through old, feeding the old
	// hash in order, so old is read once as long as the chunks' copies keep to old order. A copy as long as the
	// back window or longer is read straight into the source buffer, a shorter one is taken from the window, and a
	// copy that lies away from the window, behind it or far ahead, is served from the back window so that the few
	// references a chunk makes elsewhere do not drag the window and the hash about.
	std::expected<void, Error> gather(std::span<const std::uint32_t> order) noexcept
	{
		std::size_t base = 0;
		for (const std::uint32_t index : order) {
			Job &job = buffers_.jobs[index];
			if (job.copy == 0) {
				continue;
			}
			job.source = base;
			const auto length = static_cast<std::size_t>(job.copy);
			std::expected<bool, Error> near = approach(job);
			if (!near) {
				return std::unexpected(std::move(near.error()));
			}
			if (job.copy >= sizes_.back_window) {
				if (std::expected<void, Error> result =
					    read_direct(job.old_pos, buffers_.source.subspan(base, length));
				    !result) {
					return result;
				}
				if (*near) {
					frontier_ = std::max(frontier_, job.old_pos + job.copy);
				}
			} else {
				std::expected<const std::byte *, Error> from = place(job, *near);
				if (!from) {
					return std::unexpected(std::move(from.error()));
				}
				std::memcpy(&buffers_.source[base], *from, length);
			}
			base += length;
		}
		return {};
	}

	std::expected<void, Error> stream(const Job &job, Runs &runs, std::span<const std::byte> others,
					  std::size_t &other_at) noexcept
	{
		if (job.copy == 0) {
			return {};
		}
		std::expected<bool, Error> near = approach(job);
		if (!near) {
			return std::unexpected(std::move(near.error()));
		}
		const bool direct = job.copy >= sizes_.back_window;
		const std::byte *from = nullptr;
		if (!direct) {
			std::expected<const std::byte *, Error> placed = place(job, *near);
			if (!placed) {
				return std::unexpected(std::move(placed.error()));
			}
			from = *placed;
		}
		for (std::uint64_t done = 0; done < job.copy;) {
			if (out_fill_ == slot_size_) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const auto piece = static_cast<std::size_t>(
				std::min<std::uint64_t>(job.copy - done, slot_size_ - out_fill_));
			const std::span<std::byte> target = slot().subspan(out_fill_, piece);
			if (direct) {
				if (std::expected<void, Error> result = read_direct(job.old_pos + done, target);
				    !result) {
					return result;
				}
			} else {
				std::memcpy(target.data(), from + done, piece);
			}
			predicted(job.old_pos + done, target);
			if (std::expected<void, Error> result = body_.data(std::min(others.size(), other_at + piece));
			    !result) {
				return result;
			}
			runs.apply(target, others, other_at);
			out_fill_ += piece;
			done += piece;
		}
		if (direct && *near) {
			frontier_ = std::max(frontier_, job.old_pos + job.copy);
		}
		return {};
	}

	// Whether a copy is read in line with the window, which first feeds the old hash every byte before it.
	std::expected<bool, Error> approach(const Job &job) noexcept
	{
		const bool near = in_line(job);
		started_ = true;
		if (near) {
			const std::uint64_t cap = job.copy >= sizes_.back_window ? job.old_pos : header_.old_size;
			if (std::expected<void, Error> result = hash_through(job.old_pos, cap); !result) {
				return std::unexpected(std::move(result.error()));
			}
		}
		return near;
	}

	std::expected<const std::byte *, Error> place(const Job &job, bool near) noexcept
	{
		const std::uint64_t end = job.old_pos + job.copy;
		if (job.old_pos < window_begin_ || end > window_end_) {
			if (near) {
				if (std::expected<void, Error> result = load_window(job.old_pos, header_.old_size);
				    !result) {
					return std::unexpected(std::move(result.error()));
				}
			} else {
				if (job.old_pos < back_begin_ || end > back_end_) {
					if (std::expected<void, Error> result = load_back_window(job.old_pos);
					    !result) {
						return std::unexpected(std::move(result.error()));
					}
				}
				return &back_window()[static_cast<std::size_t>(job.old_pos - back_begin_)];
			}
		}
		return &window()[static_cast<std::size_t>(job.old_pos - window_begin_)];
	}

	std::expected<void, Error> read_direct(std::uint64_t position, std::span<std::byte> into) noexcept
	{
		std::size_t have = 0;
		if (position >= window_begin_ && position < window_end_) {
			have = static_cast<std::size_t>(std::min<std::uint64_t>(window_end_ - position, into.size()));
			std::memcpy(into.data(), &window()[static_cast<std::size_t>(position - window_begin_)], have);
		}
		if (have < into.size()) {
			if (std::expected<void, Error> result = read_old(position + have, into.subspan(have));
			    !result) {
				return result;
			}
		}
		const std::uint64_t end = position + into.size();
		if (verify_old_ && hashed_to_ >= position && hashed_to_ < end) {
			old_hasher_.update(into.subspan(static_cast<std::size_t>(hashed_to_ - position)));
			hashed_to_ = end;
		}
		return {};
	}

	std::expected<void, Error> copy(const Job &job, Runs &runs, std::span<const std::byte> others,
					std::size_t &other_at) noexcept
	{
		const std::byte *from = memory_ != nullptr ? memory_->data() + job.old_pos
							   : buffers_.source.data() + job.source;
		for (std::uint64_t done = 0; done < job.copy;) {
			const std::uint64_t left = job.copy - done;
			if (left >= slot_size_ && memory_ == nullptr) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
				std::span<std::byte> rest = buffers_.source.subspan(
					job.source + static_cast<std::size_t>(done), static_cast<std::size_t>(left));
				while (!rest.empty()) {
					const std::span<std::byte> target =
						rest.first(std::min(rest.size(), slot_size_));
					predicted(job.old_pos + (job.copy - rest.size()), target);
					if (std::expected<void, Error> result =
						    body_.data(std::min(others.size(), other_at + target.size()));
					    !result) {
						return result;
					}
					runs.apply(target, others, other_at);
					if (std::expected<void, Error> result = emit(target); !result) {
						return result;
					}
					rest = rest.subspan(target.size());
				}
				return {};
			}
			if (out_fill_ == slot_size_) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const auto piece =
				static_cast<std::size_t>(std::min<std::uint64_t>(left, slot_size_ - out_fill_));
			const std::span<std::byte> target = slot().subspan(out_fill_, piece);
			std::memcpy(target.data(), from + done, piece);
			predicted(job.old_pos + done, target);
			if (std::expected<void, Error> result = body_.data(std::min(others.size(), other_at + piece));
			    !result) {
				return result;
			}
			runs.apply(target, others, other_at);
			out_fill_ += piece;
			done += piece;
		}
		return {};
	}

	std::span<std::byte> slot() const noexcept { return buffers_.out.subspan(slot_ * slot_size_, slot_size_); }

	// Turns the bytes of old from position on into those of old as predicted. The old hash has taken them already.
	void predicted(std::uint64_t position, std::span<std::byte> bytes) noexcept
	{
		if (!buffers_.overlay.empty()) {
			apply_overlay(buffers_.overlay, position, bytes, overlay_hint_);
		}
	}

	std::expected<void, Error> write(std::span<const std::byte> data) noexcept
	{
		if (data.size() >= slot_size_) {
			if (std::expected<void, Error> result = flush(); !result) {
				return result;
			}
			return emit(data);
		}
		while (!data.empty()) {
			if (out_fill_ == slot_size_) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const std::size_t piece = std::min(data.size(), slot_size_ - out_fill_);
			std::memcpy(&slot()[out_fill_], data.data(), piece);
			out_fill_ += piece;
			data = data.subspan(piece);
		}
		return {};
	}

	std::expected<void, Error> flush() noexcept
	{
		if (out_fill_ == 0) {
			return {};
		}
		const std::span<const std::byte> pending = slot().first(out_fill_);
		out_fill_ = 0;
		if (behind_ == nullptr) {
			return emit(pending);
		}
		slot_free_at_[slot_] = behind_->queue(pending, body_.offset());
		slot_ = (slot_ + 1) % slots_;
		behind_->wait_done(slot_free_at_[slot_]);
		return written();
	}

	// After a failed write or chunk the decoder stops; run() then reports it.
	std::expected<void, Error> written() const noexcept
	{
		if (behind_->failed()) {
			return std::unexpected(behind_->error());
		}
		return {};
	}

	// Reconstructs a chunk from a guarded mapped old file, batching copies per output slot under one fault guard
	// instead of entering the guard on every copy. Waiting for decompressed data and flushing slots stay outside
	// the guard so a SIGBUS longjmp never crosses locks or writer calls.
	std::expected<void, Error> apply_guarded(std::span<const Job> jobs, Runs &runs, std::span<const std::byte> data,
						 std::span<const std::byte> others, std::size_t &other_at,
						 std::size_t &literal_at) noexcept
	{
		struct State {
			std::span<const Job> jobs;
			const std::byte *memory = nullptr;
			std::span<const OverlayField> overlay;
			Runs *runs = nullptr;
			std::span<const std::byte> data;
			std::span<const std::byte> others;
			std::span<std::byte> out_slot;
			std::size_t job_index = 0;
			std::uint64_t copy_done = 0;
			std::uint64_t literal_done = 0;
			std::size_t out_fill = 0;
			std::size_t other_at = 0;
			std::size_t literal_at = 0;
			std::size_t overlay_hint = 0;
			std::uint64_t data_known = 0;
		};
		State state{
			.jobs = jobs,
			.memory = memory_->data(),
			.overlay = buffers_.overlay,
			.runs = &runs,
			.data = data,
			.others = others,
			.out_slot = {},
			.job_index = 0,
			.copy_done = 0,
			.literal_done = 0,
			.out_fill = out_fill_,
			.other_at = other_at,
			.literal_at = literal_at,
			.overlay_hint = overlay_hint_,
			.data_known = 0,
		};
		while (state.job_index < jobs.size()) {
			if (state.out_fill == slot_size_) {
				out_fill_ = state.out_fill;
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
				state.out_fill = out_fill_;
			}
			const Job &current = jobs[state.job_index];
			if (state.copy_done < current.copy) {
				const auto need = static_cast<std::size_t>(std::min<std::uint64_t>(
					current.copy - state.copy_done, slot_size_ - state.out_fill));
				if (std::expected<void, Error> result =
					    body_.data(std::min(others.size(), state.other_at + need));
				    !result) {
					return result;
				}
			} else if (state.literal_done < current.literal) {
				const auto need = static_cast<std::size_t>(std::min<std::uint64_t>(
					current.literal - state.literal_done, slot_size_ - state.out_fill));
				if (std::expected<void, Error> result = body_.data(state.literal_at + need); !result) {
					return result;
				}
			}
			state.out_slot = slot();
			state.data_known = body_.known();
			const bool ok = guard_(
				*memory_,
				[](void *context) {
					auto *s = static_cast<State *>(context);
					const std::size_t slot_cap = s->out_slot.size();
					while (s->job_index < s->jobs.size() && s->out_fill < slot_cap) {
						const Job &job = s->jobs[s->job_index];
						if (s->copy_done < job.copy) {
							const std::size_t room = slot_cap - s->out_fill;
							std::uint64_t limit = room;
							if (s->other_at < s->others.size()) {
								if (s->data_known <= s->other_at) {
									break;
								}
								limit = std::min<std::uint64_t>(
									limit, s->data_known - s->other_at);
							}
							const auto piece = static_cast<std::size_t>(
								std::min<std::uint64_t>(job.copy - s->copy_done,
											limit));
							const std::span<std::byte> target =
								s->out_slot.subspan(s->out_fill, piece);
							std::memcpy(target.data(),
								    s->memory + job.old_pos + s->copy_done, piece);
							if (!s->overlay.empty()) {
								apply_overlay(s->overlay, job.old_pos + s->copy_done,
									      target, s->overlay_hint);
							}
							s->runs->apply(target, s->others, s->other_at);
							s->out_fill += piece;
							s->copy_done += piece;
							continue;
						}
						if (s->literal_done < job.literal) {
							if (s->data_known <= s->literal_at) {
								break;
							}
							const std::size_t room = slot_cap - s->out_fill;
							const auto piece =
								static_cast<std::size_t>(std::min<std::uint64_t>(
									{job.literal - s->literal_done, room,
									 s->data_known - s->literal_at}));
							std::memcpy(s->out_slot.data() + s->out_fill,
								    s->data.data() + s->literal_at, piece);
							s->out_fill += piece;
							s->literal_at += piece;
							s->literal_done += piece;
							continue;
						}
						++s->job_index;
						s->copy_done = 0;
						s->literal_done = 0;
					}
				},
				&state);
			if (!ok) {
				return memory_failed();
			}
		}
		out_fill_ = state.out_fill;
		other_at = state.other_at;
		literal_at = state.literal_at;
		overlay_hint_ = state.overlay_hint;
		return {};
	}

	bool hash_memory() noexcept
	{
		if (guard_ == nullptr) {
			old_hasher_.update(*memory_);
			return true;
		}
		struct Update {
			Hasher *hasher = nullptr;
			std::span<const std::byte> data;
		} update{&old_hasher_, *memory_};
		return guard_(
			*memory_,
			[](void *context) {
				const auto *job = static_cast<Update *>(context);
				job->hasher->update(job->data);
			},
			&update);
	}

	std::expected<void, Error> memory_failed() const noexcept
	{
		return std::unexpected(make_error(ErrorCode::kIo, body_.offset(), "reading the old file failed"));
	}

	// The new file's hash takes whole buffers: an update per copy or literal costs more than the hashing itself.
	std::expected<void, Error> emit(std::span<const std::byte> data) noexcept
	{
		if (behind_ != nullptr) {
			behind_->queue(data, body_.offset());
			return written();
		}
		hasher_.update(data);
		if (header_.chunk_hashes()) {
			chunk_hasher_.update(data);
		}
		if (!out_.write(out_.context, data)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, body_.offset(), "writing the new file failed"));
		}
		return {};
	}

	OldReader old_;
	const std::span<const std::byte> *memory_;
	ReadGuard guard_;
	Writer out_;
	WriteBehind *behind_;
	BodyStream &body_;
	const Header &header_;
	std::span<const ChunkEntry> index_;
	Buffers buffers_;
	BufferSizes sizes_;
	bool verify_old_;
	std::size_t slots_;
	std::size_t slot_size_;
	std::size_t slot_ = 0;
	// How many pieces the writer thread must have written before each slot is free again.
	std::array<std::uint64_t, kWriteSlots> slot_free_at_{};
	Hasher hasher_;
	ChunkHasher chunk_hasher_;
	Hasher old_hasher_;
	std::uint64_t hashed_to_ = 0;
	std::uint64_t frontier_ = 0;
	std::uint64_t window_begin_ = 0;
	std::uint64_t window_end_ = 0;
	std::uint64_t back_begin_ = 0;
	std::uint64_t back_end_ = 0;
	bool started_ = false;
	bool streaming_ = false;
	bool old_checked_ = false;
	std::uint64_t produced_ = 0;
	std::uint64_t chunk_ = 0;
	std::size_t out_fill_ = 0;
	std::size_t overlay_hint_ = 0;
};

// Reads the map from its frame through staging.
std::expected<void, Error> read_map(Body &body, PatchInput &input, const Header &header, std::span<std::byte> staging,
				    std::vector<Block> &map)
{
	if (std::expected<void, Error> started = body.start_map(); !started) {
		return started;
	}
	const ExeGroup &exe = header.exe;
	std::uint64_t left = exe.map_size;
	std::size_t at = 0;
	std::size_t have = 0;
	std::optional<Error> failure;
	const auto next = [&]() -> std::optional<std::byte> {
		if (at == have) {
			if (left == 0 || failure) {
				return std::nullopt;
			}
			have = static_cast<std::size_t>(std::min<std::uint64_t>(staging.size(), left));
			at = 0;
			if (std::expected<void, Error> result = body.read(staging.first(have)); !result) {
				failure = std::move(result.error());
				have = 0;
				return std::nullopt;
			}
			left -= have;
		}
		return staging[at++];
	};
	MapDecoder decoder;
	for (std::uint64_t i = 0; i < exe.map_blocks; ++i) {
		const std::optional<Block> block = decoder.next(next);
		if (failure) {
			return std::unexpected(std::move(*failure));
		}
		if (!block) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
							  "the map has a malformed block or one that ends past 2^64"));
		}
		map.push_back(*block);
	}
	if (at != have || left != 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the map's blocks do not take up its size"));
	}
	return {};
}

// Uninitialized storage for OverlayField so the finder's worker threads fault and populate their slices in parallel
// instead of zeroing the whole buffer serially on one thread.
class RawOverlay {
public:
	RawOverlay() = default;
	RawOverlay(const RawOverlay &) = delete;
	RawOverlay(RawOverlay &&) = delete;
	RawOverlay &operator=(const RawOverlay &) = delete;
	RawOverlay &operator=(RawOverlay &&) = delete;
	~RawOverlay()
	{
		if (data_ != nullptr) {
			std::allocator<OverlayField>{}.deallocate(data_, capacity_);
		}
	}

	void allocate(std::size_t count)
	{
		if (count != 0) {
			data_ = std::allocator<OverlayField>{}.allocate(count);
			capacity_ = count;
		}
	}

	std::span<OverlayField> capacity_span() noexcept { return {data_, capacity_}; }
	std::span<const OverlayField> span() const noexcept { return {data_, count_}; }
	void set_count(std::size_t count) noexcept { count_ = count; }

private:
	OverlayField *data_ = nullptr;
	std::size_t capacity_ = 0;
	std::size_t count_ = 0;
};

// Reads the map and finds where old as the map predicts it differs from old, before anything is written. scratch
// stages the map, then holds the finder's taken-bytes bitmap. The finder's threads take tens of microseconds each to
// start, so they start while the map is read, old parsed and the finder's first steps run; they spin between the
// finder's jobs, many of which are short; they end before it returns, so that what starting them allocated is free
// again for the threads that start after it.
std::expected<void, Error> predict_old(Body &body, PatchInput &input, const Header &header, ExeFile &old,
				       std::span<std::byte> scratch, std::span<std::byte> preload_buf, unsigned threads,
				       std::vector<Block> &map, RawOverlay &overlay) noexcept
{
	// The preload thread reads input once it starts, so errors from then on report where the map ended.
	std::optional<std::uint64_t> map_end;
	const auto failed = [&](ErrorCode code, const char *what) {
		return std::unexpected(make_error(code, map_end ? *map_end : input.offset(), what));
	};
	try {
		const unsigned max_threads = old.in_memory() ? threads : std::min(threads, 16U);
		auto count = static_cast<unsigned>(
			std::clamp<std::uint64_t>(old.size() / kFinderBytesPerThread, 1, std::min(max_threads, 16U)));
		if (max_threads > 16U && old.size() >= (std::uint64_t{4} << 20)) {
			const auto extra = static_cast<unsigned>(
				std::min<std::uint64_t>(old.size() / (std::uint64_t{2} << 20), max_threads - 16U));
			count = std::min(max_threads, 16U + extra);
		}
		Workers workers(count, std::defer_lock, Workers::Wait::kSpin);
		map.reserve(static_cast<std::size_t>(header.exe.map_blocks));
		{
			if (std::expected<void, Error> result = read_map(body, input, header, scratch, map); !result) {
				return result;
			}
		}
		// Overlap body decompression with parsing and reference prediction using already-budgeted headroom.
		struct PreloadGuard {
			std::atomic<bool> stop{false};
			std::thread thread;
			PreloadGuard() = default;
			PreloadGuard(const PreloadGuard &) = delete;
			PreloadGuard &operator=(const PreloadGuard &) = delete;
			~PreloadGuard()
			{
				if (thread.joinable()) {
					stop.store(true, std::memory_order_relaxed);
					thread.join();
				}
			}
		} preloader;
		if (!preload_buf.empty() && header.chunk_count() > 0) {
			if (std::expected<void, Error> started = body.start_chunk(0); !started) {
				return started;
			}
			map_end = input.offset();
			try {
				preloader.thread = std::thread([&] { body.preload(preload_buf, preloader.stop); });
			} catch (const std::exception &) {
				preload_buf = {};
			}
		}
		TableBudget budget(header.exe.table_entries);
		std::expected<Image, ImageError> image = std::unexpected(ImageError::kUnknownFormat);
		{
			image = parse_image(old, budget);
		}
		if (old.failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!image || static_cast<std::uint64_t>(image->format) != header.exe.format) {
			return failed(ErrorCode::kOldMismatch,
				      image || image.error() != ImageError::kBudget
					      ? "the old file is not the kind of executable the patch is for"
					      : "the old file's tables need more memory than the patch states");
		}
		overlay.allocate(static_cast<std::size_t>(header.exe.overlay_fields));
		const std::span<std::byte> taken = scratch.first(static_cast<std::size_t>(taken_bytes(old.size())));
		std::ranges::fill(taken, std::byte{0});
		bool found = false;
		std::size_t found_count = 0;
		{
			found = predict(*image, old, map, taken, budget, overlay.capacity_span(), found_count, &workers,
					scratch);
		}
		if (old.failed()) {
			return failed(ErrorCode::kIo, "reading the old file failed");
		}
		if (!found) {
			return failed(ErrorCode::kOldMismatch,
				      "the old file has more changed fields or table entries than the patch states");
		}
		overlay.set_count(found_count);
	} catch (const std::exception &) {
		return failed(ErrorCode::kOutOfMemory, "out of memory");
	}
	return {};
}

} // namespace

std::expected<PatchInfo, Error> inspect(PatchReader patch) noexcept
{
	std::array<std::byte, kHeaderBufferSize> buffer{};
	PatchInput input(patch, buffer);
	std::expected<Header, Error> header = decode_header(input);
	if (!header) {
		return std::unexpected(std::move(header.error()));
	}
	return patch_info(*header);
}

namespace {

std::expected<void, Error> run_apply(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard,
				     PatchReader patch, Writer out, const ApplyOptions &options,
				     const ApplyThreads &threads, const BufferSizes &sizes) noexcept
{
	std::array<std::byte, kHeaderBufferSize> header_buffer{};
	PatchInput input(patch, header_buffer);
	std::expected<Header, Error> header = std::unexpected(make_error(ErrorCode::kInvalidPatch, 0, ""));
	std::uint64_t old_size = 0;
	{
		header = decode_header(input);
		if (!header) {
			return std::unexpected(std::move(header.error()));
		}
		if (!old_file.size(old_file.context, old_size)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, input.offset(), "reading the old file's size failed"));
		}
		if (header->old_size != old_size) {
			return std::unexpected(make_error(ErrorCode::kOldMismatch, input.offset(),
							  "the old file's size does not match the patch"));
		}
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : default_apply_memory_limit();
		if (memory_needed(*header) > limit) {
			return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
							  "the patch needs more memory than allowed"));
		}
	}

	const std::size_t workspace_size = zstd_stream_size(std::size_t{1} << header->window_log);
	Buffer workspace;
	Buffer patch_buffer;
	// The chunk and source buffers in one, which the finder of an executable-aware patch borrows, enlarged when it
	// needs more, before the first chunk.
	Buffer work;
	Buffer preload;
	Buffer control;
	Buffer runs;
	Buffer out_buffer;
	Array<Job> jobs;
	Array<std::uint32_t> order;
	Array<FrameEntry> frames;
	Array<ChunkEntry> chunks;
	const std::uint64_t job_count = (header->control_size / kMinControlEntry) + 1;
	BufferSizes effective = sizes;
	const std::uint64_t out_size =
		header->new_size == 0
			? 0
			: std::min<std::uint64_t>(sizes.output, std::max<std::uint64_t>(header->new_size, kWriteSlots));
	effective.output = static_cast<std::size_t>(out_size);
	std::uint64_t source_size = 0;
	std::uint64_t order_count = 0;
	if (memory == nullptr) {
		effective.old_window = static_cast<std::size_t>(
			std::min<std::uint64_t>(sizes.old_window, std::max<std::uint64_t>(old_size, 1)));
		effective.back_window =
			std::min<std::size_t>({sizes.back_window, effective.old_window, effective.output});
		source_size = header->chunk_size + effective.old_window;
		order_count = job_count;
	}
	std::uint64_t finder_window = 0;
	if (memory == nullptr) {
		finder_window = kFinderWindow;
	} else if (guard != nullptr) {
		finder_window = ExeFile::kSmallLoad;
	}
	std::uint64_t finder = header->executable_aware() ? taken_bytes(old_size) + finder_window : 0;
	if (header->executable_aware() && header->exe.map_size > 0) {
		finder = std::max<std::uint64_t>(finder, std::min<std::uint64_t>(header->exe.map_size, 4096));
	}
	const std::uint64_t work_size = std::max(header->chunk_size + source_size, finder);
	std::uint64_t preload_size = 0;
	if (memory != nullptr && header->executable_aware() && threads.decompress &&
	    old_size >= (std::uint64_t{4} << 20)) {
		constexpr std::uint64_t kExtraThreadHeadroom = std::uint64_t{8} << 10;
		const std::uint64_t budgeted = std::max(header->chunk_size + header->chunk_size + kOldBufferSize,
							taken_bytes(old_size) + kFinderWindow);
		if (budgeted > work_size + kExtraThreadHeadroom) {
			preload_size = std::min<std::uint64_t>(budgeted - work_size - kExtraThreadHeadroom,
							       std::uint64_t{16} << 20);
		}
	}
	const std::size_t map_from = sizes.map_from;
	const ZstdDecoder &zstd = zstd_decoder();
	ZSTD_DStream *stream = nullptr;
	std::size_t frame_count = 0;
	{
		if (!workspace.allocate(workspace_size, map_from) ||
		    !patch_buffer.allocate(kPatchBufferSize, map_from) || !work.allocate(work_size, map_from) ||
		    !preload.allocate(preload_size, map_from) || !control.allocate(header->control_size, map_from) ||
		    !runs.allocate(header->runs_size, map_from) || !out_buffer.allocate(out_size, map_from) ||
		    !jobs.allocate(job_count, map_from) || !order.allocate(order_count, map_from) ||
		    !frames.allocate(header->chunk_count(), map_from) ||
		    !chunks.allocate(header->chunk_count(), map_from)) {
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
		}
		input.rebind(patch_buffer.span());
		std::expected<std::size_t, Error> read = decode_index(input, *header, frames.span(), chunks.span());
		if (!read) {
			return std::unexpected(std::move(read.error()));
		}
		frame_count = *read;
		stream = zstd.init_static(workspace.span().data(), workspace_size);
		if (stream == nullptr || ZSTD_isError(zstd.set_parameter(stream, ZSTD_d_windowLogMax,
									 static_cast<int>(header->window_log))) != 0) {
			return std::unexpected(
				make_error(ErrorCode::kOutOfMemory, input.offset(), "zstd could not start"));
		}
	}
	const std::span<std::byte> chunk = work.span().first(static_cast<std::size_t>(header->chunk_size));
	const std::span<std::byte> source = work.span().subspan(static_cast<std::size_t>(header->chunk_size),
								static_cast<std::size_t>(source_size));
	Body body(input, zstd, stream, *header, frames.span().first(frame_count), chunks.span());
	std::vector<Block> map;
	RawOverlay overlay;
	if (header->executable_aware()) {
		if (options.stop.stop_requested()) {
			return std::unexpected(make_error(ErrorCode::kCancelled, input.offset(), "cancelled"));
		}
		const std::span<std::byte> window =
			work.span().subspan(static_cast<std::size_t>(taken_bytes(old_size)));
		std::optional<ExeFile> old_view;
		if (memory == nullptr) {
			old_view.emplace(old_file, old_size, window);
		} else if (guard == nullptr) {
			old_view.emplace(*memory);
		} else {
			old_view.emplace(*memory, guard, window);
		}
		if (std::expected<void, Error> result = predict_old(body, input, *header, *old_view, work.span(),
								    preload.span(), threads.finder, map, overlay);
		    !result) {
			return result;
		}
	}
	BodyStream body_stream(body, input, control.span(), runs.span(), effective.slice);
	if (threads.decompress && !body.preloaded_all()) {
		body_stream.start();
	}
	WriteBehind behind(out, header->chunk_hashes());
	const bool writes_behind = threads.write_from && header->new_size >= *threads.write_from &&
				   (header->executable_aware() || header->new_size <= threads.write_up_to) &&
				   behind.start();
	Decoder decoder(old_file, memory, guard, out, writes_behind ? &behind : nullptr, body_stream, *header,
			chunks.span(),
			{.chunk = chunk,
			 .control = control.span(),
			 .runs = runs.span(),
			 .source = source,
			 .out = out_buffer.span(),
			 .jobs = jobs.span(),
			 .order = order.span(),
			 .overlay = overlay.span()},
			effective, options.verify_old);
	return decoder.run(options);
}

} // namespace

std::expected<void, Error> apply(OldReader old_file, PatchReader patch, Writer out,
				 const ApplyOptions &options) noexcept
{
	return run_apply(old_file, nullptr, nullptr, patch, out, options, {}, {});
}

ApplyThreads apply_threads(std::uint64_t patch_size) noexcept
{
	const unsigned hardware = hardware_threads();
	ApplyThreads threads{.decompress = patch_size >= kPipelinedPatch && hardware > 1,
			     .finder = std::min(hardware, kFinderThreads)};
	if (hardware > (threads.decompress ? 2U : 1U)) {
		threads.write_from = kWriteBehindOutput;
		threads.write_up_to = patch_size > threads.write_up_to / kWriteBehindRatio
					      ? threads.write_up_to
					      : patch_size * kWriteBehindRatio;
	}
	return threads;
}

std::expected<void, Error> apply_buffered(OldReader old_file, PatchReader patch, Writer out,
					  const ApplyOptions &options, const ApplyThreads &threads,
					  const BufferSizes &sizes) noexcept
{
	return run_apply(old_file, nullptr, nullptr, patch, out, options, threads, sizes);
}

std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options, const ApplyThreads &threads, ReadGuard guard,
					   const BufferSizes &sizes) noexcept
{
	SpanOld old_file{old_data};
	return run_apply(old_reader(old_file), &old_data, guard, patch, out, options, threads, sizes);
}

} // namespace weld::detail

namespace weld {

std::expected<PatchInfo, Error> inspect(std::span<const std::byte> patch) noexcept
{
	detail::SpanSource source{patch};
	return detail::inspect(detail::patch_reader(source));
}

std::expected<std::vector<std::byte>, Error>
apply(std::span<const std::byte> old_data, std::span<const std::byte> patch, const ApplyOptions &options) noexcept
{
	std::vector<std::byte> result;
	// Grown as it is written, the result would be copied about twice over. The reservation stops at the size of the
	// inputs, which the caller holds already, whatever size a patch states.
	if (const std::expected<PatchInfo, Error> info = inspect(patch); info) {
		try {
			result.reserve(static_cast<std::size_t>(
				std::min<std::uint64_t>(info->new_size, old_data.size() + patch.size())));
		} catch (const std::exception &) {
			return std::unexpected(detail::make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
		}
	}
	bool out_of_memory = false;
	auto sink = [&](std::span<const std::byte> data) noexcept {
		try {
			result.insert(result.end(), data.begin(), data.end());
			return true;
		} catch (const std::exception &) {
			out_of_memory = true;
			return false;
		}
	};
	detail::SpanSource source{patch};
	std::expected<void, Error> applied = detail::apply_in_memory(old_data, detail::patch_reader(source),
								     detail::writer(sink), options,
								     detail::apply_threads(patch.size()));
	if (!applied) {
		if (out_of_memory) {
			return std::unexpected(
				detail::make_error(ErrorCode::kOutOfMemory, applied.error().offset, "out of memory"));
		}
		return std::unexpected(std::move(applied.error()));
	}
	return result;
}

} // namespace weld
