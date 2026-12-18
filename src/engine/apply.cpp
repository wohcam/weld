#include "core/array.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/progress.hpp"
#include "core/types.hpp"
#include "engine/chunk_reader.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_image.hpp"
#include "exe/exe_predict.hpp"
#include "exe/exe_references.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"
#include "transform/transform.hpp"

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
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// The patch's frames, read in order, each through its codec from exactly its bytes in the patch.
class FrameReader {
public:
	FrameReader(PatchInput &input, FrameDecoder &decoder) noexcept : input_(input), decoder_(decoder) {}

	// Starts the next frame. The one before must have been ended.
	std::expected<void, Error> start(const Frame &frame) noexcept
	{
		done_ = false;
		codec_ = frame.codec;
		remaining_ = frame.size;
		return codec_ == Codec::kRaw ? std::expected<void, Error>{} : start_decoder();
	}

	// The next bytes of the frame's content.
	std::expected<void, Error> read(std::span<std::byte> out) noexcept
	{
		std::size_t at = 0;
		while (at < out.size()) {
			if (done_) {
				return std::unexpected(
					make_error(ErrorCode::kInvalidPatch, input_.offset(), "a frame ends early"));
			}
			std::expected<std::size_t, Error> given = decompress(out.subspan(at));
			if (!given) {
				return std::unexpected(std::move(given.error()));
			}
			at += *given;
		}
		return {};
	}

	// Checks that the frame holds nothing more than what was read, and that all its bytes were read.
	std::expected<void, Error> end(const char *extra) noexcept
	{
		std::byte byte{};
		while (!done_) {
			std::expected<std::size_t, Error> given = decompress(std::span(&byte, 1));
			if (!given) {
				return std::unexpected(std::move(given.error()));
			}
			if (*given > 0) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(), extra));
			}
		}
		return {};
	}

	std::expected<void, Error> read_frame(const Frame &frame, std::span<std::byte> content) noexcept
	{
		std::expected<void, Error> result = start(frame);
		if (result) {
			result = read(content);
		}
		if (result) {
			result = end("a frame holds more than its sections");
		}
		return result;
	}

	// Checks that the patch ends here.
	std::expected<void, Error> finish() noexcept
	{
		if (input_.fill()) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "the patch has data after its last frame"));
		}
		if (input_.failed()) {
			return std::unexpected(input_error(input_, ""));
		}
		return {};
	}

	std::uint64_t offset() const noexcept { return input_.offset(); }

private:
	std::expected<void, Error> start_decoder() noexcept
	{
		input_.ensure(static_cast<std::size_t>(std::min<std::uint64_t>(FrameDecoder::kStartBytes, remaining_)));
		if (input_.failed()) {
			return std::unexpected(input_error(input_, ""));
		}
		const std::span<const std::byte> pending = input_.pending();
		switch (decoder_.start(codec_, pending.first(static_cast<std::size_t>(
						       std::min<std::uint64_t>(pending.size(), remaining_))))) {
		case FrameStart::kReady:
			return {};
		case FrameStart::kOutOfMemory:
			return std::unexpected(
				make_error(ErrorCode::kOutOfMemory, input_.offset(), "a decoder could not start"));
		case FrameStart::kBadStart:
			break;
		}
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input_.offset(),
				   "a frame does not start as its codec's frames do in the stated window"));
	}

	// Decodes into out and returns how many bytes it gave.
	std::expected<std::size_t, Error> decompress(std::span<std::byte> out) noexcept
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
			const std::size_t take = std::min(pending.size(), out.size());
			std::memcpy(out.data(), pending.data(), take);
			input_.consume(take);
			remaining_ -= take;
			done_ = remaining_ == 0;
			return take;
		}
		const DecodeStep step = decoder_.decode(pending, out);
		input_.consume(step.taken);
		remaining_ -= step.taken;
		switch (step.status) {
		case StepStatus::kCorrupt:
			return std::unexpected(
				make_error(ErrorCode::kInvalidPatch, input_.offset(), "a compressed frame is corrupt"));
		case StepStatus::kOutOfMemory:
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, input_.offset(), "out of memory"));
		case StepStatus::kEnded:
			done_ = true;
			if (remaining_ != 0) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
								  "a frame ends before its stated size"));
			}
			break;
		case StepStatus::kMore:
			if (step.given == 0 && step.taken == 0) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
								  "a compressed frame is cut short"));
			}
			break;
		}
		return step.given;
	}

	PatchInput &input_;
	FrameDecoder &decoder_;
	bool done_ = true;
	Codec codec_ = Codec::kRaw;
	// Bytes of the frame in progress not read from the patch yet.
	std::uint64_t remaining_ = 0;
};

// Reads a group's four frames into content, each section stream after the one before, as the index sizes them.
std::expected<void, Error> read_group(FrameReader &reader, const GroupEntry &group, const Sections &sections,
				      std::span<std::byte> content) noexcept
{
	std::size_t at = 0;
	for (std::size_t s = 0; s < kSections; ++s) {
		const auto size = static_cast<std::size_t>(sections[s]);
		if (std::expected<void, Error> read = reader.read_frame(group.frames[s], content.subspan(at, size));
		    !read) {
			return read;
		}
		at += size;
	}
	return {};
}

// The bytes of each section of a group's chunks.
Sections sections_of(std::span<const ChunkEntry> chunks) noexcept
{
	Sections sections{};
	for (const ChunkEntry &chunk : chunks) {
		for (std::size_t s = 0; s < kSections; ++s) {
			sections[s] += chunk.sizes[s];
		}
	}
	return sections;
}

// Writes the new file and takes its hash on a further thread, in the order the pieces are queued, and with chunks
// checks each chunk's hash where end_chunk() marks its end. A queued piece's bytes must stay as they are until
// wait_done() has passed the count queue() returned for it.
class WriteBehind {
public:
	WriteBehind(Writer out, bool chunks, bool hash) noexcept : out_(out), chunks_(chunks), hash_(hash) {}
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
					if (hash_) {
						hasher_.update(piece.data);
					}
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
	bool hash_;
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
		// A group's section streams, one after another.
		std::span<std::byte> group;
		std::span<std::byte> source;
		std::span<std::byte> out;
		std::span<Job> jobs;
		std::span<std::uint32_t> order;
		// The fields where old as predicted differs from old, for an executable-aware patch.
		std::span<const OverlayField> overlay;
	};

	// memory, when set, holds the whole old file, and copies read it in place, under guard when that is set. behind,
	// when set, writes the new file and takes its hash instead of out. With loaded set, the group buffer holds the
	// first group already.
	Decoder(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard, Writer out,
		WriteBehind *behind, FrameReader &body, const Header &header, std::span<const GroupEntry> groups,
		std::span<const ChunkEntry> index, bool loaded, const Buffers &buffers, const BufferSizes &sizes,
		bool verify_old, bool hash_new) noexcept
		: old_(old_file),
		  memory_(memory),
		  guard_(guard),
		  out_(out),
		  behind_(behind),
		  body_(body),
		  header_(header),
		  groups_(groups),
		  index_(index),
		  loaded_(loaded),
		  buffers_(buffers),
		  sizes_(sizes),
		  verify_old_(verify_old),
		  hash_new_(hash_new),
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
			if (hash_new_ && !header_.matches(header_.new_hash,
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
		std::size_t first = 0;
		for (std::size_t g = 0; g < groups_.size(); ++g) {
			const std::span<const ChunkEntry> members =
				index_.subspan(first, static_cast<std::size_t>(groups_[g].chunks));
			first += members.size();
			const Sections sections = sections_of(members);
			if (g != 0 || !loaded_) {
				// Writes queued from the group before can still point into its buffer.
				if (behind_ != nullptr) {
					behind_->wait_all();
				}
				if (std::expected<void, Error> read =
					    read_group(body_, groups_[g], sections, buffers_.group);
				    !read) {
					return read;
				}
			}
			std::array<std::size_t, kSections> at{};
			for (std::size_t s = 1; s < kSections; ++s) {
				at[s] = at[s - 1] + static_cast<std::size_t>(sections[s - 1]);
			}
			for (const ChunkEntry &member : members) {
				if (options.stop.stop_requested()) {
					return std::unexpected(
						make_error(ErrorCode::kCancelled, body_.offset(), "cancelled"));
				}
				std::array<std::span<const std::byte>, kSections> parts{};
				for (std::size_t s = 0; s < kSections; ++s) {
					parts[s] = buffers_.group.subspan(at[s],
									  static_cast<std::size_t>(member.sizes[s]));
					at[s] += parts[s].size();
				}
				if (std::expected<void, Error> result = chunk(parts); !result) {
					return result;
				}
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

	std::expected<void, Error> chunk(const std::array<std::span<const std::byte>, kSections> &parts) noexcept
	{
		const std::uint64_t length = header_.chunk_length(chunk_);
		const std::span<const std::byte> control = parts[kControl];
		const std::span<const std::byte> runs_bytes = parts[kRuns];
		const std::span<const std::byte> others = parts[kOthers];
		const std::span<const std::byte> literals = parts[kLiterals];
		std::uint64_t copied = 0;
		std::size_t count = 0;
		{
			if (control.size() > header_.control_size) {
				return invalid("a chunk has more control bytes than the header allows");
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
			if (others.size() > copied) {
				return invalid("a chunk has more difference bytes than copied bytes");
			}
			if (literals.size() != length - copied) {
				return invalid("a chunk's literals do not fill it");
			}
		}

		// The gathered copies and the back window overwrite what the last chunk queued.
		if (behind_ != nullptr) {
			behind_->wait_all();
		}
		Runs runs(runs_bytes);
		{
			if (!runs.check(copied, others.size())) {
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

		std::size_t other_at = 0;
		std::size_t literal_at = 0;
		{
			if (memory_ != nullptr && guard_ != nullptr) {
				if (std::expected<void, Error> result = apply_guarded(
					    buffers_.jobs.first(count), runs, literals, others, other_at, literal_at);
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
						if (std::expected<void, Error> result =
							    write(literals.subspan(literal_at, piece));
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
		if (header_.chunk_hashes() && hash_new_) {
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
	// instead of entering the guard on every copy. Flushing slots stays outside the guard so a SIGBUS longjmp never
	// crosses locks or writer calls.
	std::expected<void, Error> apply_guarded(std::span<const Job> jobs, Runs &runs,
						 std::span<const std::byte> literals, std::span<const std::byte> others,
						 std::size_t &other_at, std::size_t &literal_at) noexcept
	{
		struct State {
			std::span<const Job> jobs;
			const std::byte *memory = nullptr;
			std::span<const OverlayField> overlay;
			Runs *runs = nullptr;
			std::span<const std::byte> literals;
			std::span<const std::byte> others;
			std::span<std::byte> out_slot;
			std::size_t job_index = 0;
			std::uint64_t copy_done = 0;
			std::uint64_t literal_done = 0;
			std::size_t out_fill = 0;
			std::size_t other_at = 0;
			std::size_t literal_at = 0;
			std::size_t overlay_hint = 0;
		};
		State state{
			.jobs = jobs,
			.memory = memory_->data(),
			.overlay = buffers_.overlay,
			.runs = &runs,
			.literals = literals,
			.others = others,
			.out_slot = {},
			.job_index = 0,
			.copy_done = 0,
			.literal_done = 0,
			.out_fill = out_fill_,
			.other_at = other_at,
			.literal_at = literal_at,
			.overlay_hint = overlay_hint_,
		};
		while (state.job_index < jobs.size()) {
			if (state.out_fill == slot_size_) {
				out_fill_ = state.out_fill;
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
				state.out_fill = out_fill_;
			}
			state.out_slot = slot();
			const bool ok = guard_(
				*memory_,
				[](void *context) {
					auto *s = static_cast<State *>(context);
					const std::size_t slot_cap = s->out_slot.size();
					while (s->job_index < s->jobs.size() && s->out_fill < slot_cap) {
						const Job &job = s->jobs[s->job_index];
						if (s->copy_done < job.copy) {
							const auto piece = static_cast<std::size_t>(
								std::min<std::uint64_t>(job.copy - s->copy_done,
											slot_cap - s->out_fill));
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
							const auto piece = static_cast<std::size_t>(
								std::min<std::uint64_t>(job.literal - s->literal_done,
											slot_cap - s->out_fill));
							std::memcpy(s->out_slot.data() + s->out_fill,
								    s->literals.data() + s->literal_at, piece);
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
		if (hash_new_) {
			hasher_.update(data);
			if (header_.chunk_hashes()) {
				chunk_hasher_.update(data);
			}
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
	FrameReader &body_;
	const Header &header_;
	std::span<const GroupEntry> groups_;
	std::span<const ChunkEntry> index_;
	bool loaded_;
	Buffers buffers_;
	BufferSizes sizes_;
	bool verify_old_;
	bool hash_new_;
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

// Reads each element's map from the map's frame through staging, one after another.
std::expected<void, Error> read_maps(FrameReader &body, PatchInput &input, const Header &header,
				     std::span<const ExeElement> elements, std::span<std::byte> staging,
				     std::vector<std::vector<Block>> &maps)
{
	if (std::expected<void, Error> started = body.start(header.exe.map_frame); !started) {
		return started;
	}
	std::uint64_t left = header.exe.map_size;
	std::size_t at = 0;
	std::size_t have = 0;
	std::uint64_t read = 0;
	std::uint64_t limit = 0;
	std::optional<Error> failure;
	const auto next = [&]() -> std::optional<std::byte> {
		if (read == limit) {
			return std::nullopt;
		}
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
		++read;
		return staging[at++];
	};
	for (const ExeElement &element : elements) {
		limit = read + element.map_size;
		std::vector<Block> &map = maps.emplace_back();
		map.reserve(static_cast<std::size_t>(element.map_blocks));
		MapDecoder decoder;
		for (std::uint64_t i = 0; i < element.map_blocks; ++i) {
			const std::optional<Block> block = decoder.next(next);
			if (failure) {
				return std::unexpected(std::move(*failure));
			}
			if (!block) {
				return std::unexpected(
					make_error(ErrorCode::kInvalidPatch, input.offset(),
						   "the map has a malformed block or one that ends past 2^64"));
			}
			map.push_back(*block);
		}
		if (read != limit) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
							  "the map's blocks do not take up its size"));
		}
	}
	if (at != have || left != 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the map's blocks do not take up its size"));
	}
	return body.end("the map's frame holds more than the map");
}

// Reads the first group on a thread of its own while old is predicted, which does not read the patch.
struct GroupPreload {
	FrameReader *reader = nullptr;
	const GroupEntry *group = nullptr;
	Sections sections{};
	std::span<std::byte> buffer;
	std::expected<void, Error> result;
	std::thread thread;

	GroupPreload() = default;
	GroupPreload(const GroupPreload &) = delete;
	GroupPreload(GroupPreload &&) = delete;
	GroupPreload &operator=(const GroupPreload &) = delete;
	GroupPreload &operator=(GroupPreload &&) = delete;
	~GroupPreload() { join(); }

	bool start() noexcept
	{
		try {
			thread = std::thread([this] { result = read_group(*reader, *group, sections, buffer); });
			return true;
		} catch (const std::exception &) {
			return false;
		}
	}

	void join() noexcept
	{
		if (thread.joinable()) {
			thread.join();
		}
	}
};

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

// Reads the maps and finds where old as the maps predict it differs from old, before anything is written. scratch
// stages the maps, then holds the finder's taken-bytes bitmap. The finder's threads take tens of microseconds each to
// start, so they start while the maps are read, old parsed and the finder's first steps run; they spin between the
// finder's jobs, many of which are short; they end before it returns, so that what starting them allocated is free
// again for the threads that start after it.
std::expected<void, Error> predict_old(FrameReader &body, PatchInput &input, const Header &header, ExeFile &old,
				       std::span<std::byte> scratch, GroupPreload *preload, unsigned threads,
				       RawOverlay &overlay) noexcept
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
		const std::vector<ExeElement> elements = exe_elements(header);
		std::vector<std::vector<Block>> maps;
		maps.reserve(elements.size());
		{
			if (std::expected<void, Error> result = read_maps(body, input, header, elements, scratch, maps);
			    !result) {
				return result;
			}
		}
		if (preload != nullptr) {
			map_end = input.offset();
			if (!preload->start()) {
				preload->reader = nullptr;
			}
		}
		overlay.allocate(static_cast<std::size_t>(header.exe.overlay_fields));
		std::size_t found_total = 0;
		for (std::size_t e = 0; e < elements.size(); ++e) {
			const ExeElement &element = elements[e];
			std::optional<ExeFile> part;
			if (element.offset != 0 || element.length != old.size()) {
				part.emplace(old, element.offset, element.length);
			}
			ExeFile &file = part ? *part : old;
			TableBudget budget(element.table_entries);
			std::expected<Image, ImageError> image = std::unexpected(ImageError::kUnknownFormat);
			{
				image = parse_image(file, budget);
			}
			if (file.failed()) {
				return failed(ErrorCode::kIo, "reading the old file failed");
			}
			if (!image || static_cast<std::uint64_t>(image->format) != element.format) {
				return failed(ErrorCode::kOldMismatch,
					      image || image.error() != ImageError::kBudget
						      ? "the old file is not the kind of executable the patch is for"
						      : "the old file's tables need more memory than the patch states");
			}
			const std::span<std::byte> taken =
				scratch.first(static_cast<std::size_t>(taken_bytes(element.length)));
			std::ranges::fill(taken, std::byte{0});
			const std::span<OverlayField> room = overlay.capacity_span().subspan(
				found_total, static_cast<std::size_t>(element.overlay_fields));
			bool found = false;
			std::size_t found_count = 0;
			{
				found = predict(*image, file, maps[e], taken, budget, room, found_count, &workers,
						scratch);
			}
			if (file.failed()) {
				return failed(ErrorCode::kIo, "reading the old file failed");
			}
			if (!found) {
				return failed(
					ErrorCode::kOldMismatch,
					"the old file has more changed fields or table entries than the patch states");
			}
			for (OverlayField &field : room.first(found_count)) {
				field.place += element.offset << 1U;
			}
			found_total += found_count;
		}
		overlay.set_count(found_total);
	} catch (...) {
		return std::unexpected(caught_error(map_end ? *map_end : input.offset()));
	}
	return {};
}

} // namespace

namespace {

// Reads the recipes' frame that follows a transform.
std::expected<std::vector<std::byte>, Error> read_recipes(PatchInput &input, const TransformPlan &plan)
{
	std::vector<std::byte> recipes(static_cast<std::size_t>(plan.recipe_size));
	std::vector<std::byte> workspace(
		plan.recipe_frame.codec == Codec::kZstd
			? static_cast<std::size_t>(decoder_memory(Codec::kZstd, plan.window_log))
			: 0);
	FrameDecoder frames(plan.window_log, workspace);
	FrameReader body(input, frames);
	if (std::expected<void, Error> started = body.start(plan.recipe_frame); !started) {
		return std::unexpected(std::move(started.error()));
	}
	if (std::expected<void, Error> read = body.read(recipes); !read) {
		return std::unexpected(std::move(read.error()));
	}
	if (std::expected<void, Error> ended = body.end("the recipes' frame holds more than the recipes"); !ended) {
		return std::unexpected(std::move(ended.error()));
	}
	if (const std::expected<void, ErrorCode> checked = check_recipes(plan, recipes); !checked) {
		return std::unexpected(make_error(checked.error(), input.offset(),
						  checked.error() == ErrorCode::kUnsupported
							  ? "a recipe names an unknown baseline"
							  : "a recipe is malformed"));
	}
	return recipes;
}

// Reads the header of the inner patch, which follows the recipes' frame: a patch from old' to new' that is not
// transformed itself, since a nested transform would only cost more memory.
std::expected<Header, Error> read_inner_header(PatchInput &input, const TransformPlan &plan)
{
	std::expected<Header, Error> inner = decode_header(input);
	if (!inner) {
		return inner;
	}
	if (inner->transformed()) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(), "a transformed patch holds another"));
	}
	if (inner->old_size != plan.old_plain_size || inner->new_size != plan.new_plain_size) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the inner patch does not turn old's streams inflated into new's"));
	}
	return inner;
}

// What a transformed patch states: its own sizes and hashes, the inner patch's chunks and executables, and the memory
// of both.
PatchInfo transformed_info(const Header &header, const TransformPlan &plan, PatchInfo inner) noexcept
{
	inner.old_size = header.old_size;
	inner.new_size = header.new_size;
	inner.old_hash = header.old_hash;
	inner.new_hash = header.new_hash;
	inner.hash_size = static_cast<std::uint32_t>(header.hash_size());
	inner.memory = transform_memory(header, plan).total(inner.memory);
	inner.compressed_streams = plan.news.size();
	return inner;
}

} // namespace

std::expected<PatchInfo, Error> inspect(PatchReader patch) noexcept
{
	return guarded([&]() -> std::expected<PatchInfo, Error> {
		std::array<std::byte, kHeaderBufferSize> buffer{};
		PatchInput input(patch, buffer);
		std::expected<Header, Error> header = decode_header(input);
		if (!header) {
			return std::unexpected(std::move(header.error()));
		}
		if (!header->transformed()) {
			return patch_info(*header);
		}
		std::expected<TransformPlan, Error> plan = decode_plan(input, *header);
		if (!plan) {
			return std::unexpected(std::move(plan.error()));
		}
		for (std::uint64_t left = plan->recipe_frame.size; left > 0;) {
			if (!input.fill()) {
				return std::unexpected(input_error(input, "the patch ends inside the recipes' frame"));
			}
			const auto count =
				static_cast<std::size_t>(std::min<std::uint64_t>(input.pending().size(), left));
			input.consume(count);
			left -= count;
		}
		std::expected<Header, Error> inner = read_inner_header(input, *plan);
		if (!inner) {
			return std::unexpected(std::move(inner.error()));
		}
		return transformed_info(*header, *plan, patch_info(*inner));
	});
}

namespace {

// Checks the rest of a patch that is not transformed, whose header input has read, within a memory limit.
std::expected<PatchInfo, Error> verify_decoded(PatchInput &input, const Header &decoded, std::uint64_t limit,
					       const ApplyOptions &options) noexcept
{
	const Header *header = &decoded;
	if (memory_needed(*header) > limit) {
		return std::unexpected(
			make_error(ErrorCode::kLimits, input.offset(), "the patch needs more memory than allowed"));
	}
	const std::uint64_t workspace_size =
		(header->flags & codec_flag(Codec::kZstd)) != 0 ? decoder_memory(Codec::kZstd, header->window_log) : 0;
	const std::size_t map_from = BufferSizes{}.map_from;
	Buffer workspace;
	Buffer patch_buffer;
	Buffer group;
	Array<GroupEntry> groups;
	Array<ChunkEntry> chunks;
	if (!workspace.allocate(workspace_size, map_from) || !patch_buffer.allocate(kPatchBufferSize, map_from) ||
	    !group.allocate(header->group_size, map_from) || !groups.allocate(header->chunk_count(), map_from) ||
	    !chunks.allocate(header->chunk_count(), map_from)) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
	}
	input.rebind(patch_buffer.span());
	std::expected<std::size_t, Error> group_count = decode_index(input, *header, groups.span(), chunks.span());
	if (!group_count) {
		return std::unexpected(std::move(group_count.error()));
	}
	FrameDecoder frames(header->window_log, workspace.span());
	FrameReader body(input, frames);
	if (header->executable_aware()) {
		std::array<std::byte, 4096> staging{};
		try {
			const std::vector<ExeElement> elements = exe_elements(*header);
			std::vector<std::vector<Block>> maps;
			maps.reserve(elements.size());
			if (std::expected<void, Error> read = read_maps(body, input, *header, elements, staging, maps);
			    !read) {
				return std::unexpected(std::move(read.error()));
			}
		} catch (...) {
			return std::unexpected(caught_error(input.offset()));
		}
	}
	std::size_t first = 0;
	for (const GroupEntry &entry : groups.span().first(*group_count)) {
		if (options.stop.stop_requested()) {
			return std::unexpected(make_error(ErrorCode::kCancelled, input.offset(), "cancelled"));
		}
		const std::span<const ChunkEntry> members =
			chunks.span().subspan(first, static_cast<std::size_t>(entry.chunks));
		const Sections sections = sections_of(members);
		if (std::expected<void, Error> read = read_group(body, entry, sections, group.span()); !read) {
			return std::unexpected(std::move(read.error()));
		}
		std::array<std::size_t, kSections> at{};
		for (std::size_t s = 1; s < kSections; ++s) {
			at[s] = at[s - 1] + static_cast<std::size_t>(sections[s - 1]);
		}
		for (const ChunkEntry &chunk : members) {
			std::array<std::span<const std::byte>, kSections> parts{};
			for (std::size_t s = 0; s < kSections; ++s) {
				parts[s] = group.span().subspan(at[s], static_cast<std::size_t>(chunk.sizes[s]));
				at[s] += parts[s].size();
			}
			if (const char *wrong = check_sections(parts[kControl], parts[kRuns], parts[kOthers],
							       parts[kLiterals], header->old_size,
							       header->chunk_length(first), header->control_size);
			    wrong != nullptr) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(), wrong));
			}
			++first;
		}
	}
	if (std::expected<void, Error> finished = body.finish(); !finished) {
		return std::unexpected(std::move(finished.error()));
	}
	return patch_info(*header);
}

} // namespace

std::expected<PatchInfo, Error> verify(PatchReader patch, const ApplyOptions &options) noexcept
{
	return guarded([&]() -> std::expected<PatchInfo, Error> {
		std::array<std::byte, kHeaderBufferSize> head{};
		PatchInput input(patch, head);
		std::expected<Header, Error> header = decode_header(input);
		if (!header) {
			return std::unexpected(std::move(header.error()));
		}
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : default_apply_memory_limit();
		if (!header->transformed()) {
			return verify_decoded(input, *header, limit, options);
		}
		try {
			std::expected<TransformPlan, Error> plan = decode_plan(input, *header, limit);
			if (!plan) {
				return std::unexpected(std::move(plan.error()));
			}
			const TransformMemory memory = transform_memory(*header, *plan);
			if (memory.total(0) > limit) {
				return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
								  "the patch needs more memory than allowed"));
			}
			if (std::expected<std::vector<std::byte>, Error> recipes = read_recipes(input, *plan);
			    !recipes) {
				return std::unexpected(std::move(recipes.error()));
			}
			const std::expected<Header, Error> inner = read_inner_header(input, *plan);
			if (!inner) {
				return std::unexpected(inner.error());
			}
			std::expected<PatchInfo, Error> info =
				verify_decoded(input, *inner, limit - memory.shared - memory.inner, options);
			if (!info) {
				return info;
			}
			return transformed_info(*header, *plan, *info);
		} catch (...) {
			return std::unexpected(caught_error(input.offset()));
		}
	});
}

namespace {

std::expected<void, Error> run_decoded(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard,
				       PatchInput &input, const Header &decoded, Writer out,
				       const ApplyOptions &options, const ApplyThreads &threads,
				       const BufferSizes &sizes) noexcept;

// The hash of the old file read through old_file in pieces, or nothing when a read fails.
std::optional<Hash> hash_old_file(OldReader old_file, std::uint64_t size)
{
	std::vector<std::byte> piece(static_cast<std::size_t>(std::min<std::uint64_t>(size, kOldPiece)));
	Hasher hasher;
	for (std::uint64_t at = 0; at < size;) {
		const std::span<std::byte> part = std::span(piece).first(
			static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), size - at)));
		if (!old_file.read(old_file.context, at, part)) {
			return std::nullopt;
		}
		hasher.update(part);
		at += part.size();
	}
	return hasher.digest();
}

// Applies a transformed patch, whose header input has read: inflates old's streams, applies the inner patch to old
// read with them inflated, and deflates new's streams with their recipes as the inner patch writes them. Only old's
// streams' plaintext and the streams waiting to be rebuilt are held.
std::expected<void, Error> apply_transformed(OldReader old_file, const std::span<const std::byte> *memory,
					     PatchInput &input, const Header &header, Writer out,
					     const ApplyOptions &options, const ApplyThreads &threads) noexcept
{
	try {
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : default_apply_memory_limit();
		std::expected<TransformPlan, Error> plan = decode_plan(input, header, limit);
		if (!plan) {
			return std::unexpected(std::move(plan.error()));
		}
		const TransformMemory held = transform_memory(header, *plan);
		if (held.total(0) > limit) {
			return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
							  "the patch needs more memory than allowed"));
		}
		std::expected<std::vector<std::byte>, Error> recipes = read_recipes(input, *plan);
		if (!recipes) {
			return std::unexpected(std::move(recipes.error()));
		}
		// The inner patch's header says what it needs before old's streams are inflated; it gets what the transform
		// leaves of the limit, and none left is no room rather than the default.
		const std::expected<Header, Error> inner = read_inner_header(input, *plan);
		if (!inner) {
			return std::unexpected(inner.error());
		}
		const std::uint64_t room = limit - held.shared - held.inner;
		if (memory_needed(*inner) > room) {
			return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
							  "the patch needs more memory than allowed"));
		}
		Workers workers(std::max(1U, std::min(threads.finder, kRebuildThreads)));
		if (options.verify_old) {
			const std::optional<Hash> old_hash = memory != nullptr
								     ? std::optional<Hash>(hash_of(*memory, &workers))
								     : hash_old_file(old_file, header.old_size);
			if (!old_hash) {
				return std::unexpected(
					make_error(ErrorCode::kIo, input.offset(), "reading the old file failed"));
			}
			if (!header.matches(header.old_hash, *old_hash)) {
				return std::unexpected(make_error(ErrorCode::kOldMismatch, input.offset(),
								  "the old file's hash does not match"));
			}
		}
		std::uint64_t plain = 0;
		for (const OldStream &s : plan->olds) {
			plain += s.plain;
		}
		std::vector<std::byte> plains(static_cast<std::size_t>(plain));
		if (const std::expected<void, ErrorCode> inflated =
			    inflate_olds(*plan, old_file, memory, plains, &workers, options.stop);
		    !inflated) {
			switch (inflated.error()) {
			case ErrorCode::kCancelled:
				return std::unexpected(make_error(ErrorCode::kCancelled, input.offset(), "cancelled"));
			case ErrorCode::kIo:
				return std::unexpected(
					make_error(ErrorCode::kIo, input.offset(), "reading the old file failed"));
			default:
				return std::unexpected(
					make_error(ErrorCode::kOldMismatch, input.offset(),
						   "a stream of the old file does not inflate as the patch states"));
			}
		}
		InflatedOld old_plain(*plan, old_file, plains);
		Hasher new_hasher;
		auto hashed = [&](std::span<const std::byte> data) {
			if (threads.hash_new) {
				new_hasher.update(data);
			}
			return out.write(out.context, data);
		};
		Contractor contractor(*plan, *recipes, writer(hashed), &workers, options.stop);
		auto sink = [&](std::span<const std::byte> data) {
			return contractor.write(data);
		};
		ApplyOptions inner_options = options;
		inner_options.memory_limit = room;
		std::expected<void, Error> applied = run_decoded(old_reader(old_plain), nullptr, nullptr, input, *inner,
								 writer(sink), inner_options, threads, {});
		if (applied) {
			contractor.finish();
		}
		if (contractor.failed()) {
			return std::unexpected(make_error(contractor.error(), input.offset(), contractor.detail()));
		}
		if (!applied) {
			// old's hash matched, or was not checked, so old' not matching the inner patch is the patch's fault.
			if (applied.error().code == ErrorCode::kOldMismatch) {
				return std::unexpected(make_error(
					ErrorCode::kInvalidPatch, applied.error().offset,
					"the inner patch's old hash is not that of old with its streams inflated"));
			}
			return applied;
		}
		if (threads.hash_new && !header.matches(header.new_hash, new_hasher.digest())) {
			return std::unexpected(make_error(ErrorCode::kNewMismatch, input.offset(),
							  "the new file's hash does not match"));
		}
		return {};
	} catch (...) {
		return std::unexpected(caught_error(input.offset()));
	}
}

// Passes what apply writes on to out and reports it as rebuilt, at least every kStep bytes and at the end.
struct ProgressOut {
	static constexpr std::uint64_t kStep = std::uint64_t{1} << 20;

	bool operator()(std::span<const std::byte> data)
	{
		if (!out.write(out.context, data)) {
			return false;
		}
		done += data.size();
		if (done >= next || done == total) {
			report(*progress, Phase::kRebuild, done, total);
			next = done + kStep;
		}
		return true;
	}

	Writer out;
	const ProgressCallback *progress = nullptr;
	std::uint64_t total = 0;
	std::uint64_t done = 0;
	std::uint64_t next = kStep;
};

std::expected<void, Error> run_apply(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard,
				     PatchReader patch, Writer out, const ApplyOptions &options,
				     const ApplyThreads &threads, const BufferSizes &sizes) noexcept
{
	std::array<std::byte, kHeaderBufferSize> header_buffer{};
	PatchInput input(patch, header_buffer);
	std::expected<Header, Error> header = std::unexpected(make_error(ErrorCode::kInvalidPatch, 0, ""));
	{
		std::uint64_t old_size = 0;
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
		if (header->transformed()) {
			return apply_transformed(old_file, memory, input, *header, out, options, threads);
		}
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : default_apply_memory_limit();
		if (memory_needed(*header) > limit) {
			return std::unexpected(make_error(ErrorCode::kLimits, input.offset(),
							  "the patch needs more memory than allowed"));
		}
	}
	return run_decoded(old_file, memory, guard, input, *header, out, options, threads, sizes);
}

std::expected<void, Error> run_decoded(OldReader old_file, const std::span<const std::byte> *memory, ReadGuard guard,
				       PatchInput &input, const Header &decoded, Writer out,
				       const ApplyOptions &options, const ApplyThreads &threads,
				       const BufferSizes &sizes) noexcept
{
	const Header *header = &decoded;
	const std::uint64_t old_size = decoded.old_size;
	ProgressOut progress_out{.out = out, .progress = &options.progress, .total = header->new_size};
	if (options.progress) {
		out = writer(progress_out);
		report(options.progress, Phase::kRebuild, 0, header->new_size);
	}

	const std::size_t workspace_size =
		(header->flags & codec_flag(Codec::kZstd)) != 0 ? decoder_memory(Codec::kZstd, header->window_log) : 0;
	Buffer workspace;
	Buffer patch_buffer;
	Buffer group;
	// The source buffer, which the finder of an executable-aware patch borrows, enlarged when it needs more, before
	// the first chunk.
	Buffer work;
	Buffer out_buffer;
	Array<Job> jobs;
	Array<std::uint32_t> order;
	Array<GroupEntry> groups;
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
	const std::uint64_t work_size = std::max(source_size, finder);
	const std::size_t map_from = sizes.map_from;
	std::size_t group_count = 0;
	{
		if (!workspace.allocate(workspace_size, map_from) ||
		    !patch_buffer.allocate(kPatchBufferSize, map_from) ||
		    !group.allocate(header->group_size, map_from) || !work.allocate(work_size, map_from) ||
		    !out_buffer.allocate(out_size, map_from) || !jobs.allocate(job_count, map_from) ||
		    !order.allocate(order_count, map_from) || !groups.allocate(header->chunk_count(), map_from) ||
		    !chunks.allocate(header->chunk_count(), map_from)) {
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
		}
		input.rebind(patch_buffer.span());
		std::expected<std::size_t, Error> read = decode_index(input, *header, groups.span(), chunks.span());
		if (!read) {
			return std::unexpected(std::move(read.error()));
		}
		group_count = *read;
	}
	const std::span<std::byte> source = work.span().first(static_cast<std::size_t>(source_size));
	const std::span<const GroupEntry> group_entries = groups.span().first(group_count);
	FrameDecoder frames(header->window_log, workspace.span());
	FrameReader body(input, frames);
	RawOverlay overlay;
	GroupPreload preload;
	bool loaded = false;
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
		const bool preloads = threads.decompress && group_count > 0;
		if (preloads) {
			preload.reader = &body;
			preload.group = group_entries.data();
			preload.sections =
				sections_of(chunks.span().first(static_cast<std::size_t>(group_entries[0].chunks)));
			preload.buffer = group.span();
		}
		std::expected<void, Error> predicted = predict_old(body, input, *header, *old_view, work.span(),
								   preloads ? &preload : nullptr, threads.finder,
								   overlay);
		preload.join();
		if (!predicted) {
			return predicted;
		}
		if (preload.reader != nullptr) {
			if (!preload.result) {
				return std::unexpected(std::move(preload.result.error()));
			}
			loaded = true;
		}
	}
	WriteBehind behind(out, header->chunk_hashes() && threads.hash_new, threads.hash_new);
	const bool writes_behind = threads.write_from && header->new_size >= *threads.write_from &&
				   (header->executable_aware() || header->new_size <= threads.write_up_to) &&
				   behind.start();
	Decoder decoder(old_file, memory, guard, out, writes_behind ? &behind : nullptr, body, *header, group_entries,
			chunks.span(), loaded,
			{.group = group.span(),
			 .source = source,
			 .out = out_buffer.span(),
			 .jobs = jobs.span(),
			 .order = order.span(),
			 .overlay = overlay.span()},
			effective, options.verify_old, threads.hash_new);
	return decoder.run(options);
}

} // namespace

std::expected<void, Error> apply(OldReader old_file, PatchReader patch, Writer out,
				 const ApplyOptions &options) noexcept
{
	return run_apply(old_file, nullptr, nullptr, patch, out, options, {}, {});
}

ApplyThreads apply_threads(std::uint64_t patch_size, unsigned limit) noexcept
{
	const unsigned hardware = std::min(hardware_threads(), std::max(1U, limit));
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

std::expected<PatchInfo, Error> verify(std::span<const std::byte> patch, const ApplyOptions &options) noexcept
{
	detail::SpanSource source{patch};
	return detail::verify(detail::patch_reader(source), options);
}

std::expected<std::vector<std::byte>, Error>
apply(std::span<const std::byte> old_data, std::span<const std::byte> patch, const ApplyOptions &options) noexcept
{
	return detail::guarded([&]() -> std::expected<std::vector<std::byte>, Error> {
		if (options.threads < 0) {
			return std::unexpected(
				detail::make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
		}
		std::vector<std::byte> result;
		const unsigned threads = detail::thread_count(options.threads);
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : detail::default_apply_memory_limit();
		// The new file is made whole up front, so it is held to the memory apply may use.
		const detail::OutputTarget target{.context = &result,
						  .make = [](void *context, std::uint64_t size) noexcept
							  -> std::expected<std::span<std::byte>, Error> {
							  auto &bytes = *static_cast<std::vector<std::byte> *>(context);
							  try {
								  bytes.resize(static_cast<std::size_t>(size));
							  } catch (...) {
								  return std::unexpected(detail::caught_error());
							  }
							  return std::span(bytes);
						  },
						  .reuse = false};
		std::expected<bool, Error> parallel =
			detail::apply_parallel(old_data, nullptr, patch, target, options, threads, limit);
		if (!parallel) {
			return std::unexpected(std::move(parallel.error()));
		}
		if (*parallel) {
			return result;
		}
		// Grown as it is written, the result would be copied about twice over. The reservation stops at the size of the
		// inputs, which the caller holds already, whatever size a patch states.
		if (const std::expected<PatchInfo, Error> info = inspect(patch); info) {
			if (info->new_size > limit) {
				return std::unexpected(detail::make_error(
					ErrorCode::kLimits, 0, "the patch needs more memory than the limit allows"));
			}
			try {
				result.reserve(static_cast<std::size_t>(
					std::min<std::uint64_t>(info->new_size, old_data.size() + patch.size())));
			} catch (...) {
				return std::unexpected(detail::caught_error());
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
		std::expected<void, Error> applied = detail::apply_in_memory(
			old_data, detail::patch_reader(source), detail::writer(sink), options,
			threads > 1 ? detail::apply_threads(patch.size(), threads) : detail::ApplyThreads{});
		if (!applied) {
			if (out_of_memory) {
				return std::unexpected(detail::make_error(ErrorCode::kOutOfMemory,
									  applied.error().offset, "out of memory"));
			}
			return std::unexpected(std::move(applied.error()));
		}
		return result;
	});
}

} // namespace weld
