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
// state through operator new, or an LZ4 DLL from the C heap, when their first frame starts.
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

// An LZMA2 frame of size bytes is made in parts of this many that do not wait for each other. A short part adapts to
// what it holds, a long one finds more of what text repeats.
constexpr std::size_t lzma2_part(std::size_t size) noexcept
{
	return size < std::size_t{16} << 20 ? std::size_t{2} << 20 : std::size_t{4} << 20;
}
// The bits of a byte before a literal, of its position and of a match's position that LZMA codes them by.
struct LzmaModel {
	std::uint32_t lc = 3;
	std::uint32_t lp = 0;
	std::uint32_t pb = 2;
};
// The log of the dictionary for a frame of size bytes, of at most max(4 KiB, 2^window_log) bytes.
std::uint64_t lzma2_dictionary_log(std::size_t size, std::uint64_t window_log) noexcept;
// The bytes of data's raw LZMA2 stream for one of its parts at a level of 1 to 22: the parts' bytes one after another
// are the stream.
std::expected<std::vector<std::byte>, Error> compress_lzma2_part(std::span<const std::byte> data, std::size_t part,
								 int level, std::uint64_t window_log, LzmaModel model);
// The same without looking for anything to shrink.
std::vector<std::byte> store_lzma2_part(std::span<const std::byte> data, std::size_t part);
// What compress_lzma2_part holds at most for a frame of size bytes, the part it makes included.
std::uint64_t lzma2_part_memory(std::size_t size, int level, std::uint64_t window_log) noexcept;
// An LZ4 frame of data in linked blocks of 64 KiB, fast below level 3 and high-compression from it.
std::expected<std::vector<std::byte>, Error> compress_lz4(std::span<const std::byte> data, int level);

// Allocation functions for the compression libraries' hooks, over operator new.
void *allocate_bytes(void *opaque, std::size_t size) noexcept;
void *allocate_zeroed(void *opaque, std::size_t size) noexcept;
void free_bytes(void *opaque, void *address) noexcept;

// zstd's one-shot compression and decompression: the bytes written, or an error code ZSTD_isError tells. Like every
// compression context weld makes but those of an LZ4 DLL, theirs come from operator new, which the shared library
// routes to the allocator weld_set_allocator names. Decompression takes exactly one frame, with its magic number, that
// states a window of at most 2^31 bytes and no dictionary.
std::size_t zstd_compress(std::span<std::byte> out, std::span<const std::byte> in, int level) noexcept;
std::size_t zstd_decompress(std::span<std::byte> out, std::span<const std::byte> in) noexcept;

} // namespace weld::detail
