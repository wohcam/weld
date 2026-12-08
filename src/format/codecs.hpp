#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/patch.hpp>

#include <zstd.h>

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>
#endif

namespace weld::detail {

struct ZstdDecoder;

enum class StepStatus : std::uint8_t { kMore, kEnded, kCorrupt, kOutOfMemory };

// What one step of decoding a frame took from its input and gave to its output.
struct DecodeStep {
	std::size_t taken = 0;
	std::size_t given = 0;
	StepStatus status = StepStatus::kMore;
};

enum class FrameStart : std::uint8_t { kReady, kBadStart, kOutOfMemory };

// Decodes frames of each compressed codec, one at a time, from a dictionary or window of at most 2^window_log
// bytes. A zstd frame decodes in the workspace, of zstd_stream_size(2^window_log) bytes; the others allocate their
// state through operator new when their first frame starts.
class FrameDecoder {
public:
	// The most of a frame's first bytes that start() looks at.
	static constexpr std::size_t kStartBytes = ZSTD_FRAMEHEADERSIZE_MAX;

	FrameDecoder(std::uint64_t window_log, std::span<std::byte> zstd_workspace) noexcept;
	FrameDecoder(const FrameDecoder &) = delete;
	FrameDecoder(FrameDecoder &&) = delete;
	FrameDecoder &operator=(const FrameDecoder &) = delete;
	FrameDecoder &operator=(FrameDecoder &&) = delete;
	~FrameDecoder();

	// Readies the decoder for a frame of a compressed codec whose first bytes are begin: kStartBytes of them, or
	// the whole frame when it is shorter. kBadStart when they do not start a frame that fits the window.
	FrameStart start(Codec codec, std::span<const std::byte> begin) noexcept;
	DecodeStep decode(std::span<const std::byte> in, std::span<std::byte> out) noexcept;

private:
	struct Lzma2;

	std::uint64_t window_log_;
	std::span<std::byte> workspace_;
	Codec codec_ = Codec::kZstd;
	const ZstdDecoder *zstd_build_ = nullptr;
	ZSTD_DStream *zstd_ = nullptr;
	std::unique_ptr<Lzma2> lzma2_;
	void *lz4_ = nullptr;
};

// What a decoder of the codec holds at most for frames in a window of 2^window_log bytes.
std::uint64_t decoder_memory(Codec codec, std::uint64_t window_log) noexcept;

// A raw LZMA2 stream of data at a level of 1 to 22, from a dictionary of at most max(4 KiB, 2^window_log) bytes,
// and the log of the dictionary it used.
std::expected<std::vector<std::byte>, Error> compress_lzma2(std::span<const std::byte> data, int level,
							    std::uint64_t window_log, std::uint64_t &dictionary_log);
// An LZ4 frame of data in linked blocks of 64 KiB, fast below level 3 and high-compression from it.
std::expected<std::vector<std::byte>, Error> compress_lz4(std::span<const std::byte> data, int level);

} // namespace weld::detail
