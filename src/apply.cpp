#include <zstd.h>

#include "format.hpp"
#include "memory_io.hpp"
#include "hash.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

template<class T> class Array {
public:
	bool allocate(std::uint64_t count) noexcept
	{
		size_ = static_cast<std::size_t>(count);
		data_.reset(size_ == 0 ? nullptr : new (std::nothrow) T[size_]);
		return size_ == 0 || data_ != nullptr;
	}
	std::span<T> span() const noexcept { return {data_.get(), size_}; }

private:
	std::unique_ptr<T[]> data_;
	std::size_t size_ = 0;
};

using Buffer = Array<std::byte>;

// The decompressed body, read through a zstd stream from the patch input.
class Body {
public:
	Body(PatchInput &input, ZSTD_DStream *stream) noexcept : input_(input), stream_(stream) {}

	std::expected<void, Error> read(std::span<std::byte> out) noexcept
	{
		ZSTD_outBuffer output{out.data(), out.size(), 0};
		while (output.pos < output.size) {
			if (done_) {
				return std::unexpected(
					make_error(ErrorCode::kInvalidPatch, input_.offset(), "the body ends early"));
			}
			if (std::expected<void, Error> step = decompress(output); !step) {
				return step;
			}
		}
		return {};
	}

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

	// Checks that the body and then the patch end here.
	std::expected<void, Error> finish() noexcept
	{
		std::byte extra{};
		while (!done_) {
			ZSTD_outBuffer output{&extra, 1, 0};
			if (std::expected<void, Error> step = decompress(output); !step) {
				return step;
			}
			if (output.pos > 0) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
								  "the body has data after the last chunk"));
			}
		}
		if (input_.fill()) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "the patch has data after its body"));
		}
		if (input_.failed()) {
			return std::unexpected(input_error(input_, ""));
		}
		return {};
	}

private:
	std::expected<void, Error> decompress(ZSTD_outBuffer &output) noexcept
	{
		const std::span<const std::byte> pending = input_.pending();
		ZSTD_inBuffer in{pending.data(), pending.size(), 0};
		const std::size_t before = output.pos;
		const std::size_t result = ZSTD_decompressStream(stream_, &output, &in);
		input_.consume(in.pos);
		if (ZSTD_isError(result) != 0) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(),
							  "the compressed body is corrupt"));
		}
		if (result == 0) {
			done_ = true;
		} else if (output.pos == before && in.pos == 0) {
			if (!pending.empty() || !input_.fill()) {
				return std::unexpected(input_error(input_, "the patch ends inside its body"));
			}
		}
		return {};
	}

	PatchInput &input_;
	ZSTD_DStream *stream_;
	bool done_ = false;
	std::optional<Error> error_;
};

struct Entry {
	std::uint64_t old_pos = 0;
	std::uint64_t copy = 0;
	std::uint64_t literal = 0;
};

// Steps through a chunk's control entries, checking each against the old file and the chunk.
class Control {
public:
	Control(std::span<const std::byte> bytes, std::uint64_t old_pos, std::uint64_t old_size,
		std::uint64_t chunk_size) noexcept
		: bytes_(bytes), old_pos_(old_pos), old_size_(old_size), room_(chunk_size)
	{
	}

	bool at_end() const noexcept { return at_ == bytes_.size(); }

	std::optional<Entry> next() noexcept
	{
		const auto byte = [&]() -> std::optional<std::byte> {
			if (at_ == bytes_.size()) {
				return std::nullopt;
			}
			return bytes_[at_++];
		};
		const std::optional<std::uint64_t> delta = get_uleb(byte);
		const std::optional<std::uint64_t> copy = delta ? get_uleb(byte) : std::nullopt;
		const std::optional<std::uint64_t> literal = copy ? get_uleb(byte) : std::nullopt;
		if (!literal || (*copy == 0 && *literal == 0) || *copy > room_ || *literal > room_ - *copy) {
			return std::nullopt;
		}
		const std::int64_t move = unzigzag(*delta);
		const std::uint64_t distance = move < 0 ? 0 - static_cast<std::uint64_t>(move)
							: static_cast<std::uint64_t>(move);
		if (move < 0 ? distance > old_pos_ : distance > old_size_ - old_pos_) {
			return std::nullopt;
		}
		const std::uint64_t start = move < 0 ? old_pos_ - distance : old_pos_ + distance;
		if (*copy > old_size_ - start) {
			return std::nullopt;
		}
		old_pos_ = start + *copy;
		room_ -= *copy + *literal;
		return Entry{start, *copy, *literal};
	}

	std::uint64_t old_pos() const noexcept { return old_pos_; }
	std::uint64_t room() const noexcept { return room_; }

private:
	std::span<const std::byte> bytes_;
	std::size_t at_ = 0;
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
		std::uint64_t covered = 0;
		std::uint64_t other = 0;
		while (at_ < bytes_.size()) {
			if (!next() || zeros_ > copied - covered || others_ > copied - covered - zeros_) {
				return false;
			}
			covered += zeros_ + others_;
			other += others_;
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
		const std::size_t size = target.size();
		for (std::size_t i = 0; i < size;) {
			if (zeros_ == 0 && others_ == 0) {
				zeros_ = take();
				others_ = take();
			}
			const std::size_t left = size - i;
			if (zeros_ > 0) {
				const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(zeros_, left));
				zeros_ -= count;
				i += count;
				continue;
			}
			const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(others_, left));
			for (std::size_t k = 0; k < count; ++k) {
				out[i + k] = static_cast<std::uint8_t>(out[i + k] + add[k]);
			}
			add += count;
			others_ -= count;
			i += count;
		}
		other_at = static_cast<std::size_t>(add - reinterpret_cast<const std::uint8_t *>(others.data()));
	}

private:
	// The next value, which check() has already validated.
	std::uint64_t take() noexcept
	{
		auto value = static_cast<std::uint64_t>(bytes_[at_++]);
		if (value < 0x80U) {
			return value;
		}
		value &= 0x7fU;
		for (unsigned shift = 7;; shift += 7) {
			const auto bits = static_cast<std::uint64_t>(bytes_[at_++]);
			value |= (bits & 0x7fU) << shift;
			if (bits < 0x80U) {
				return value;
			}
		}
	}

	bool next() noexcept
	{
		const auto byte = [&]() -> std::optional<std::byte> {
			if (at_ == bytes_.size()) {
				return std::nullopt;
			}
			return bytes_[at_++];
		};
		const std::optional<std::uint64_t> zeros = get_uleb(byte);
		const std::optional<std::uint64_t> others = zeros ? get_uleb(byte) : std::nullopt;
		if (!others || (*zeros == 0 && *others == 0)) {
			return false;
		}
		zeros_ = *zeros;
		others_ = *others;
		return true;
	}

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

constexpr std::size_t kBackWindow = std::size_t{64} << 10;
static_assert(kBackWindow <= kOutputBufferSize);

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
	};

	// memory, when set, holds the whole old file, and copies read it in place.
	Decoder(OldReader old_file, const std::span<const std::byte> *memory, Writer out, PatchInput &input, Body &body,
		const Header &header, const Buffers &buffers, bool verify_old) noexcept
		: old_(old_file),
		  memory_(memory),
		  out_(out),
		  input_(input),
		  body_(body),
		  header_(header),
		  buffers_(buffers),
		  verify_old_(verify_old)
	{
	}

	std::expected<void, Error> run(const ApplyOptions &options) noexcept
	{
		while (produced_ < header_.new_size) {
			if (options.stop.stop_requested()) {
				return std::unexpected(make_error(ErrorCode::kCancelled, input_.offset(), "cancelled"));
			}
			if (std::expected<void, Error> result = chunk(); !result) {
				return result;
			}
		}
		if (std::expected<void, Error> result = body_.finish(); !result) {
			return result;
		}
		if (memory_ != nullptr) {
			if (verify_old_) {
				old_hasher_.update(*memory_);
			}
		} else if (std::expected<void, Error> result = hash_through(header_.old_size, header_.old_size);
			   !result) {
			return result;
		}
		if (verify_old_ && old_hasher_.digest() != header_.old_hash) {
			return std::unexpected(make_error(ErrorCode::kOldMismatch, input_.offset(),
							  "the old file's hash does not match the patch"));
		}
		if (hasher_.digest() != header_.new_hash) {
			return std::unexpected(make_error(ErrorCode::kNewMismatch, input_.offset(),
							  "the new file's hash does not match the patch"));
		}
		return {};
	}

private:
	std::expected<void, Error> invalid(const char *what) const noexcept
	{
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input_.offset(), what));
	}

	std::expected<void, Error> chunk() noexcept
	{
		const auto next = [&] {
			return body_.next();
		};
		std::array<std::uint64_t, 4> sizes{};
		for (std::uint64_t &size : sizes) {
			const std::optional<std::uint64_t> value = get_uleb(next);
			if (!value) {
				if (std::optional<Error> error = body_.take_error()) {
					return std::unexpected(std::move(*error));
				}
				return invalid("a chunk header is malformed");
			}
			size = *value;
		}
		const auto [length, control_length, runs_length, others_length] = sizes;
		if (length == 0 || length > header_.chunk_size || length > header_.new_size - produced_) {
			return invalid("a chunk has a bad size");
		}
		if (control_length > header_.control_size || runs_length > header_.runs_size) {
			return invalid("a chunk has more control or run bytes than the header allows");
		}
		const std::span<std::byte> control = buffers_.control.first(static_cast<std::size_t>(control_length));
		if (std::expected<void, Error> result = body_.read(control); !result) {
			return result;
		}
		std::uint64_t copied = 0;
		std::size_t count = 0;
		Control entries(control, old_pos_, header_.old_size, length);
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

		const std::span<std::byte> runs_bytes = buffers_.runs.first(static_cast<std::size_t>(runs_length));
		const std::span<std::byte> data =
			buffers_.chunk.first(static_cast<std::size_t>(others_length + (length - copied)));
		if (std::expected<void, Error> result = body_.read(runs_bytes); !result) {
			return result;
		}
		if (std::expected<void, Error> result = body_.read(data); !result) {
			return result;
		}
		Runs runs(runs_bytes);
		if (!runs.check(copied, others_length)) {
			return invalid("a chunk's zero runs do not match its copies");
		}
		if (std::expected<void, Error> result = gather(count); !result) {
			return result;
		}

		const std::span<const std::byte> others = data.first(static_cast<std::size_t>(others_length));
		std::size_t other_at = 0;
		auto literal_at = static_cast<std::size_t>(others_length);
		for (const Job &job : buffers_.jobs.first(count)) {
			if (std::expected<void, Error> result = copy(job, runs, others, other_at); !result) {
				return result;
			}
			const std::span<const std::byte> literals =
				data.subspan(literal_at, static_cast<std::size_t>(job.literal));
			literal_at += literals.size();
			if (std::expected<void, Error> result = write(literals); !result) {
				return result;
			}
		}
		if (std::expected<void, Error> result = flush(); !result) {
			return result;
		}
		old_pos_ = entries.old_pos();
		produced_ += length;
		return {};
	}

	std::expected<void, Error> read_old(std::uint64_t position, std::span<std::byte> into) noexcept
	{
		if (!old_.read(old_.context, position, into)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, input_.offset(), "reading the old file failed"));
		}
		return {};
	}

	std::span<std::byte> window() const noexcept
	{
		return buffers_.source.subspan(static_cast<std::size_t>(header_.chunk_size), kOldBufferSize);
	}

	// Loads the window at position, stopping at cap, and feeds the old hash the part of it not hashed yet.
	std::expected<void, Error> load_window(std::uint64_t position, std::uint64_t cap) noexcept
	{
		const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(kOldBufferSize, cap - position));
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

	// The output buffer is empty while a chunk's copies are gathered, so its start serves as a second, short window
	// for copies that lie away from the frontier.
	std::span<std::byte> back_window() const noexcept { return buffers_.out.first(kBackWindow); }

	std::expected<void, Error> load_back_window(std::uint64_t position) noexcept
	{
		const auto length =
			static_cast<std::size_t>(std::min<std::uint64_t>(kBackWindow, header_.old_size - position));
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
		return !started_ || (job.old_pos >= window_begin_ && job.old_pos <= frontier_ + kOldBufferSize) ||
		       job.copy >= kOldBufferSize;
	}

	// Reads the old bytes of the chunk's copies in old order. A window moves forward through old, feeding the old
	// hash in order, so old is read once as long as the chunks' copies keep to old order. A copy of kDirectRead
	// bytes or more is read straight into the source buffer, a shorter one is taken from the window, and a copy
	// that lies away from the window, behind it or far ahead, is served from a short second window so that the
	// few references a chunk makes elsewhere do not drag the window and the hash about.
	std::expected<void, Error> gather(std::size_t count) noexcept
	{
		constexpr std::uint64_t kDirectRead = std::uint64_t{64} << 10;
		if (memory_ != nullptr) {
			return {};
		}
		const std::span<std::uint32_t> order = buffers_.order.first(count);
		for (std::size_t i = 0; i < count; ++i) {
			order[i] = static_cast<std::uint32_t>(i);
		}
		std::ranges::sort(order, {}, [&](std::uint32_t i) { return buffers_.jobs[i].old_pos; });
		std::size_t base = 0;
		for (const std::uint32_t index : order) {
			Job &job = buffers_.jobs[index];
			if (job.copy == 0) {
				continue;
			}
			job.source = base;
			const std::uint64_t end = job.old_pos + job.copy;
			const auto length = static_cast<std::size_t>(job.copy);
			const bool near = in_line(job);
			started_ = true;
			if (near) {
				const std::uint64_t cap = job.copy >= kDirectRead ? job.old_pos : header_.old_size;
				if (std::expected<void, Error> result = hash_through(job.old_pos, cap); !result) {
					return result;
				}
			}
			if (job.copy >= kDirectRead) {
				const std::span<std::byte> into = buffers_.source.subspan(base, length);
				std::size_t have = 0;
				if (job.old_pos >= window_begin_ && job.old_pos < window_end_) {
					have = static_cast<std::size_t>(
						std::min<std::uint64_t>(window_end_ - job.old_pos, job.copy));
					std::memcpy(into.data(), &window()[static_cast<std::size_t>(job.old_pos - window_begin_)],
						    have);
				}
				if (have < length) {
					if (std::expected<void, Error> result =
						    read_old(job.old_pos + have, into.subspan(have));
					    !result) {
						return result;
					}
				}
				if (near) {
					frontier_ = std::max(frontier_, end);
				}
				if (verify_old_ && hashed_to_ >= job.old_pos && hashed_to_ < end) {
					old_hasher_.update(into.subspan(static_cast<std::size_t>(hashed_to_ - job.old_pos)));
					hashed_to_ = end;
				}
			} else if (job.old_pos >= window_begin_ && end <= window_end_) {
				std::memcpy(&buffers_.source[base],
					    &window()[static_cast<std::size_t>(job.old_pos - window_begin_)], length);
			} else if (near) {
				if (std::expected<void, Error> result = load_window(job.old_pos, header_.old_size); !result) {
					return result;
				}
				std::memcpy(&buffers_.source[base],
					    &window()[static_cast<std::size_t>(job.old_pos - window_begin_)], length);
			} else {
				if (job.old_pos < back_begin_ || end > back_end_) {
					if (std::expected<void, Error> result = load_back_window(job.old_pos); !result) {
						return result;
					}
				}
				std::memcpy(&buffers_.source[base],
					    &back_window()[static_cast<std::size_t>(job.old_pos - back_begin_)], length);
			}
			base += length;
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
			if (left >= buffers_.out.size() && memory_ == nullptr) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
				const std::span<std::byte> target = buffers_.source.subspan(
					job.source + static_cast<std::size_t>(done), static_cast<std::size_t>(left));
				runs.apply(target, others, other_at);
				hasher_.update(target);
				return emit(target);
			}
			if (out_fill_ == buffers_.out.size()) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const auto piece =
				static_cast<std::size_t>(std::min<std::uint64_t>(left, buffers_.out.size() - out_fill_));
			const std::span<std::byte> target = buffers_.out.subspan(out_fill_, piece);
			std::memcpy(target.data(), from + done, piece);
			runs.apply(target, others, other_at);
			hasher_.update(target);
			out_fill_ += piece;
			done += piece;
		}
		return {};
	}

	std::expected<void, Error> write(std::span<const std::byte> data) noexcept
	{
		hasher_.update(data);
		if (data.size() >= buffers_.out.size()) {
			if (std::expected<void, Error> result = flush(); !result) {
				return result;
			}
			return emit(data);
		}
		while (!data.empty()) {
			if (out_fill_ == buffers_.out.size()) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const std::size_t piece = std::min(data.size(), buffers_.out.size() - out_fill_);
			std::memcpy(&buffers_.out[out_fill_], data.data(), piece);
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
		const std::span<const std::byte> pending = buffers_.out.first(out_fill_);
		out_fill_ = 0;
		return emit(pending);
	}

	std::expected<void, Error> emit(std::span<const std::byte> data) noexcept
	{
		if (!out_.write(out_.context, data)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, input_.offset(), "writing the new file failed"));
		}
		return {};
	}

	OldReader old_;
	const std::span<const std::byte> *memory_;
	Writer out_;
	PatchInput &input_;
	Body &body_;
	const Header &header_;
	Buffers buffers_;
	bool verify_old_;
	Hasher hasher_;
	Hasher old_hasher_;
	std::uint64_t hashed_to_ = 0;
	std::uint64_t frontier_ = 0;
	std::uint64_t window_begin_ = 0;
	std::uint64_t window_end_ = 0;
	std::uint64_t back_begin_ = 0;
	std::uint64_t back_end_ = 0;
	bool started_ = false;
	std::uint64_t produced_ = 0;
	std::uint64_t old_pos_ = 0;
	std::size_t out_fill_ = 0;
};

std::expected<void, Error> check_frame(PatchInput &input, const Header &header) noexcept
{
	input.ensure(ZSTD_FRAMEHEADERSIZE_MAX);
	if (input.failed()) {
		return std::unexpected(input_error(input, ""));
	}
	const std::span<const std::byte> pending = input.pending();
	ZSTD_frameHeader frame{};
	if (ZSTD_getFrameHeader(&frame, pending.data(), pending.size()) != 0 || frame.frameType != ZSTD_frame ||
	    frame.checksumFlag == 0 || frame.windowSize > (std::uint64_t{1} << header.window_log)) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(),
				   "the body is not a zstd frame with a checksum that fits the stated window"));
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

std::expected<void, Error> run_apply(OldReader old_file, const std::span<const std::byte> *memory, PatchReader patch,
				     Writer out, const ApplyOptions &options) noexcept
{
	std::array<std::byte, kHeaderBufferSize> header_buffer{};
	PatchInput input(patch, header_buffer);
	std::expected<Header, Error> header = decode_header(input);
	if (!header) {
		return std::unexpected(std::move(header.error()));
	}
	std::uint64_t old_size = 0;
	if (!old_file.size(old_file.context, old_size)) {
		return std::unexpected(
			make_error(ErrorCode::kIo, input.offset(), "reading the old file's size failed"));
	}
	if (header->old_size != old_size) {
		return std::unexpected(make_error(ErrorCode::kOldMismatch, input.offset(),
						  "the old file's size does not match the patch"));
	}
	if (memory_needed(*header) > options.memory_limit) {
		return std::unexpected(
			make_error(ErrorCode::kLimits, input.offset(), "the patch needs more memory than allowed"));
	}

	const std::size_t workspace_size = ZSTD_estimateDStreamSize(std::size_t{1} << header->window_log);
	Buffer workspace;
	Buffer patch_buffer;
	Buffer chunk;
	Buffer control;
	Buffer runs;
	Buffer source;
	Buffer out_buffer;
	Array<Job> jobs;
	Array<std::uint32_t> order;
	const std::uint64_t job_count = (header->control_size / kMinControlEntry) + 1;
	if (!workspace.allocate(workspace_size) || !patch_buffer.allocate(kPatchBufferSize) ||
	    !chunk.allocate(header->chunk_size) || !control.allocate(header->control_size) ||
	    !runs.allocate(header->runs_size) || !source.allocate(header->chunk_size + kOldBufferSize) ||
	    !out_buffer.allocate(kOutputBufferSize) || !jobs.allocate(job_count) || !order.allocate(job_count)) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
	}
	input.rebind(patch_buffer.span());

	ZSTD_DStream *stream = ZSTD_initStaticDStream(workspace.span().data(), workspace_size);
	if (stream == nullptr || ZSTD_isError(ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax,
								     static_cast<int>(header->window_log))) != 0) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "zstd could not start"));
	}
	if (std::expected<void, Error> result = check_frame(input, *header); !result) {
		return result;
	}
	Body body(input, stream);
	Decoder decoder(old_file, memory, out, input, body, *header,
			{.chunk = chunk.span(),
			 .control = control.span(),
			 .runs = runs.span(),
			 .source = source.span(),
			 .out = out_buffer.span(),
			 .jobs = jobs.span(),
			 .order = order.span()},
			options.verify_old);
	return decoder.run(options);
}

} // namespace

std::expected<void, Error> apply(OldReader old_file, PatchReader patch, Writer out,
				 const ApplyOptions &options) noexcept
{
	return run_apply(old_file, nullptr, patch, out, options);
}

std::expected<void, Error> apply_in_memory(std::span<const std::byte> old_data, PatchReader patch, Writer out,
					   const ApplyOptions &options) noexcept
{
	SpanOld old_file{old_data};
	return run_apply(old_reader(old_file), &old_data, patch, out, options);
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
	std::expected<void, Error> applied =
		detail::apply_in_memory(old_data, detail::patch_reader(source), detail::writer(sink), options);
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
