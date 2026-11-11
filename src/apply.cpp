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

std::expected<void, Error> check_old(OldReader old_file, std::uint64_t old_size, const Hash &expected,
				     std::span<std::byte> buffer, const ApplyOptions &options) noexcept
{
	Hasher hasher;
	for (std::uint64_t at = 0; at < old_size;) {
		if (options.stop.stop_requested()) {
			return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
		}
		const auto piece =
			buffer.first(static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), old_size - at)));
		if (!old_file.read(old_file.context, at, piece)) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the old file failed"));
		}
		hasher.update(piece);
		at += piece.size();
	}
	if (hasher.digest() != expected) {
		return std::unexpected(
			make_error(ErrorCode::kOldMismatch, 0, "the old file's hash does not match the patch"));
	}
	return {};
}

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

	// Adds the next differences to target. Only after check() succeeded.
	void apply(std::span<std::byte> target, std::span<const std::byte> others, std::size_t &other_at) noexcept
	{
		for (std::size_t i = 0; i < target.size();) {
			while (zeros_ == 0 && others_ == 0) {
				next();
			}
			const std::size_t left = target.size() - i;
			if (zeros_ > 0) {
				const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(zeros_, left));
				zeros_ -= count;
				i += count;
				continue;
			}
			const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(others_, left));
			for (std::size_t k = 0; k < count; ++k) {
				target[i + k] = static_cast<std::byte>(static_cast<unsigned>(target[i + k]) +
								       static_cast<unsigned>(others[other_at + k]));
			}
			others_ -= count;
			other_at += count;
			i += count;
		}
	}

private:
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

	Decoder(OldReader old_file, Writer out, PatchInput &input, Body &body, const Header &header,
		const Buffers &buffers) noexcept
		: old_(old_file), out_(out), input_(input), body_(body), header_(header), buffers_(buffers)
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

	std::expected<void, Error> read_range(std::uint64_t start, std::uint64_t end, std::size_t base) noexcept
	{
		if (!old_.read(old_.context, start,
			       buffers_.source.subspan(base, static_cast<std::size_t>(end - start)))) {
			return std::unexpected(
				make_error(ErrorCode::kIo, input_.offset(), "reading the old file failed"));
		}
		return {};
	}

	// Reads the old bytes of the chunk's copies in old order, one read per run of copies that touch or sit within
	// a short gap of each other, so the reads are few and sequential. The gaps read along the way fit the
	// buffer's allowance beyond the chunk size.
	std::expected<void, Error> gather(std::size_t count) noexcept
	{
		constexpr std::uint64_t kGap = std::uint64_t{64} << 10;
		const std::span<std::uint32_t> order = buffers_.order.first(count);
		for (std::size_t i = 0; i < count; ++i) {
			order[i] = static_cast<std::uint32_t>(i);
		}
		std::ranges::sort(order, {}, [&](std::uint32_t i) { return buffers_.jobs[i].old_pos; });
		std::uint64_t range_start = 0;
		std::uint64_t range_end = 0;
		std::size_t base = 0;
		std::uint64_t gaps = 0;
		bool open = false;
		for (const std::uint32_t index : order) {
			Job &job = buffers_.jobs[index];
			if (job.copy == 0) {
				continue;
			}
			const std::uint64_t gap = job.old_pos > range_end ? job.old_pos - range_end : 0;
			if (!open || gap > kGap || gaps + gap > kOldBufferSize) {
				if (open) {
					if (std::expected<void, Error> result =
						    read_range(range_start, range_end, base);
					    !result) {
						return result;
					}
					base += static_cast<std::size_t>(range_end - range_start);
				}
				range_start = job.old_pos;
				range_end = job.old_pos;
				open = true;
			} else {
				gaps += gap;
			}
			range_end = std::max(range_end, job.old_pos + job.copy);
			job.source = base + static_cast<std::size_t>(job.old_pos - range_start);
		}
		if (open) {
			return read_range(range_start, range_end, base);
		}
		return {};
	}

	std::expected<void, Error> copy(const Job &job, Runs &runs, std::span<const std::byte> others,
					std::size_t &other_at) noexcept
	{
		for (std::uint64_t done = 0; done < job.copy;) {
			if (out_fill_ == buffers_.out.size()) {
				if (std::expected<void, Error> result = flush(); !result) {
					return result;
				}
			}
			const auto piece = static_cast<std::size_t>(
				std::min<std::uint64_t>(job.copy - done, buffers_.out.size() - out_fill_));
			const std::span<std::byte> target = buffers_.out.subspan(out_fill_, piece);
			std::memcpy(target.data(), &buffers_.source[job.source + static_cast<std::size_t>(done)],
				    piece);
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
		if (!out_.write(out_.context, buffers_.out.first(out_fill_))) {
			return std::unexpected(
				make_error(ErrorCode::kIo, input_.offset(), "writing the new file failed"));
		}
		out_fill_ = 0;
		return {};
	}

	OldReader old_;
	Writer out_;
	PatchInput &input_;
	Body &body_;
	const Header &header_;
	Buffers buffers_;
	Hasher hasher_;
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

std::expected<void, Error> apply(OldReader old_file, PatchReader patch, Writer out,
				 const ApplyOptions &options) noexcept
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

	if (options.verify_old) {
		if (std::expected<void, Error> result = check_old(old_file, old_size, header->old_hash,
								  source.span().first(kOldBufferSize), options);
		    !result) {
			return result;
		}
	}

	ZSTD_DStream *stream = ZSTD_initStaticDStream(workspace.span().data(), workspace_size);
	if (stream == nullptr || ZSTD_isError(ZSTD_DCtx_setParameter(stream, ZSTD_d_windowLogMax,
								     static_cast<int>(header->window_log))) != 0) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "zstd could not start"));
	}
	if (std::expected<void, Error> result = check_frame(input, *header); !result) {
		return result;
	}
	Body body(input, stream);
	Decoder decoder(old_file, out, input, body, *header,
			{.chunk = chunk.span(),
			 .control = control.span(),
			 .runs = runs.span(),
			 .source = source.span(),
			 .out = out_buffer.span(),
			 .jobs = jobs.span(),
			 .order = order.span()});
	return decoder.run(options);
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
	detail::SpanOld old_file{old_data};
	detail::SpanSource source{patch};
	std::expected<void, Error> applied = detail::apply(detail::old_reader(old_file), detail::patch_reader(source),
							   detail::writer(sink), options);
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
