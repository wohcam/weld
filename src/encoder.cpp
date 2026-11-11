#include <zstd.h>

#include "encoder.hpp"
#include "format.hpp"
#include "hash.hpp"
#include "matcher.hpp"

#include <weld/error.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>
#endif

namespace weld::detail {
namespace {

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
			for (std::uint64_t i = 0; i < length; ++i) {
				differences_.push_back(
					static_cast<std::byte>(static_cast<unsigned>(new_[copy.new_pos + done + i]) -
							       static_cast<unsigned>(old_[copy.old_pos + done + i])));
			}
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

	void finish() { close_chunk(); }

	std::vector<std::byte> &body() { return body_; }
	std::uint64_t max_chunk() const { return max_chunk_; }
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
		put_uleb(body_, produced_);
		put_uleb(body_, control_.size());
		body_.insert(body_.end(), control_.begin(), control_.end());
		body_.insert(body_.end(), differences_.begin(), differences_.end());
		body_.insert(body_.end(), literals_.begin(), literals_.end());
		max_chunk_ = std::max(max_chunk_, produced_);
		max_control_ = std::max<std::uint64_t>(max_control_, control_.size());
		control_.clear();
		differences_.clear();
		literals_.clear();
		produced_ = 0;
	}

	std::span<const std::byte> old_;
	std::span<const std::byte> new_;
	std::uint64_t chunk_size_;
	std::vector<std::byte> body_;
	std::vector<std::byte> control_;
	std::vector<std::byte> differences_;
	std::vector<std::byte> literals_;
	std::uint64_t produced_ = 0;
	std::uint64_t old_pos_ = 0;
	std::int64_t delta_ = 0;
	std::uint64_t copy_ = 0;
	std::uint64_t literal_ = 0;
	bool open_ = false;
	std::uint64_t max_chunk_ = 0;
	std::uint64_t max_control_ = 0;
};

struct FreeCctx {
	void operator()(ZSTD_CCtx *context) const noexcept { ZSTD_freeCCtx(context); }
};

std::expected<std::vector<std::byte>, Error> compress(std::span<const std::byte> body, const EncodeOptions &options,
						      std::uint64_t &window_log)
{
	const std::unique_ptr<ZSTD_CCtx, FreeCctx> context(ZSTD_createCCtx());
	if (!context) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
	std::vector<std::byte> frame(ZSTD_compressBound(body.size()));
	std::size_t result = ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, options.level);
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context.get(), ZSTD_c_windowLog, options.window_log);
	}
	if (ZSTD_isError(result) == 0) {
		result = ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 1);
	}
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

std::expected<std::vector<std::byte>, Error> encode(std::span<const std::byte> old_data,
						    std::span<const std::byte> new_data, std::span<const Copy> copies,
						    const EncodeOptions &options)
{
	BodyBuilder builder(old_data, new_data, options.chunk_size);
	std::uint64_t at = 0;
	for (const Copy &copy : copies) {
		builder.literal(at, copy.new_pos - at);
		builder.copy(copy);
		at = copy.new_pos + copy.length;
	}
	builder.literal(at, new_data.size() - at);
	builder.finish();

	Header header;
	header.old_size = old_data.size();
	header.new_size = new_data.size();
	header.old_hash = hash_of(old_data);
	header.new_hash = hash_of(new_data);
	header.chunk_size = builder.max_chunk();
	header.control_size = builder.max_control();
	std::expected<std::vector<std::byte>, Error> frame = compress(builder.body(), options, header.window_log);
	if (!frame) {
		return frame;
	}
	builder.body() = {};
	std::vector<std::byte> patch = encode_header(header);
	patch.insert(patch.end(), frame->begin(), frame->end());
	return patch;
}

} // namespace weld::detail
