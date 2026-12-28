#include <lz4frame.h>
#include <lzma.h>
#include <zstd.h>

#include "core/error.hpp"
#include "format/codecs.hpp"
#include "format/zstd_decoder.hpp"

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
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {
namespace {

// liblzma takes dictionaries from 4 KiB, and its encoder up to 1.5 GiB.
constexpr std::uint32_t kMinDictionary = 4096;
constexpr std::uint64_t kMaxDictionary = std::uint64_t{1} << 30;
// liblzma's own estimate of a raw decoder's memory leaves out the stream it decodes through.
constexpr std::uint64_t kLzma2Allowance = std::uint64_t{4} << 10;
// For frames of 64 KiB blocks, the decoder allocates a block in and a block out for independent blocks, then a block
// in and three out once linked blocks come, besides its own state.
constexpr std::uint64_t kLz4Memory = std::uint64_t{400} << 10;
constexpr std::size_t kLz4HeaderStart = 6;
constexpr std::array kLz4Magic{std::byte{0x04}, std::byte{0x22}, std::byte{0x4D}, std::byte{0x18}};
constexpr unsigned kLz4BlockShift = 4;
constexpr unsigned kLz4BlockBits = 7;
constexpr unsigned kLz4Block64KiB = 4;

void *lzma_alloc(void * /*opaque*/, std::size_t count, std::size_t size) noexcept
{
	return size != 0 && count > SIZE_MAX / size ? nullptr : ::operator new(count * size, std::nothrow);
}

void lzma_free(void * /*opaque*/, void *address) noexcept
{
	::operator delete(address);
}

std::uint32_t dictionary(std::uint64_t window_log) noexcept
{
	return static_cast<std::uint32_t>(
		std::clamp(std::uint64_t{1} << window_log, std::uint64_t{kMinDictionary}, kMaxDictionary));
}

// The options of an xz preset, or none for a preset that liblzma does not know.
std::optional<lzma_options_lzma> preset_options(std::uint32_t preset) noexcept
{
	// NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): lzma_lzma_preset sets every field.
	lzma_options_lzma options{};
	if (lzma_lzma_preset(&options, preset) != 0) {
		return std::nullopt;
	}
	return options;
}

// The options of the xz preset for a level of 1 to 22.
std::optional<lzma_options_lzma> level_options(int level) noexcept
{
	constexpr int kExtremeFrom = 19;
	return preset_options(static_cast<std::uint32_t>(std::min(9, level / 2)) |
			      (level >= kExtremeFrom ? LZMA_PRESET_EXTREME : 0U));
}

bool zstd_frame_fits(std::span<const std::byte> begin, std::uint64_t window_log) noexcept
{
	ZSTD_frameHeader header{};
	return ZSTD_getFrameHeader_advanced(&header, begin.data(), begin.size(), ZSTD_f_zstd1_magicless) == 0 &&
	       header.frameType == ZSTD_frame && header.windowSize <= (std::uint64_t{1} << window_log);
}

// The most that size bytes take as LZMA2, which stores data that does not shrink in chunks of 64 KiB with a 3-byte
// header each.
std::size_t part_room(std::size_t size) noexcept
{
	return size + (size / 64) + 1024;
}

// The decoder's memory depends on the frame's block size, so only frames of 64 KiB blocks are taken.
bool lz4_frame_fits(std::span<const std::byte> begin) noexcept
{
	return begin.size() >= kLz4HeaderStart && std::ranges::equal(begin.first(kLz4Magic.size()), kLz4Magic) &&
	       ((std::to_integer<unsigned>(begin[kLz4HeaderStart - 1]) >> kLz4BlockShift) & kLz4BlockBits) ==
		       kLz4Block64KiB;
}

#if WELD_LZ4_DLL
// LZ4's DLL does not export the functions that take an allocator, so its contexts come from the C heap there.
LZ4F_dctx *make_lz4_decoder() noexcept
{
	LZ4F_dctx *context = nullptr;
	return LZ4F_isError(LZ4F_createDecompressionContext(&context, LZ4F_VERSION)) == 0 ? context : nullptr;
}

LZ4F_cctx *make_lz4_encoder() noexcept
{
	LZ4F_cctx *context = nullptr;
	return LZ4F_isError(LZ4F_createCompressionContext(&context, LZ4F_VERSION)) == 0 ? context : nullptr;
}
#else
constexpr LZ4F_CustomMem kLz4Allocator{.customAlloc = allocate_bytes,
				       .customCalloc = allocate_zeroed,
				       .customFree = free_bytes,
				       .opaqueState = nullptr};

LZ4F_dctx *make_lz4_decoder() noexcept
{
	return LZ4F_createDecompressionContext_advanced(kLz4Allocator, LZ4F_VERSION);
}

LZ4F_cctx *make_lz4_encoder() noexcept
{
	return LZ4F_createCompressionContext_advanced(kLz4Allocator, LZ4F_VERSION);
}
#endif

std::uint64_t lzma2_memory(std::uint64_t window_log) noexcept
{
	std::optional<lzma_options_lzma> options = preset_options(0);
	if (!options) {
		return UINT64_MAX;
	}
	options->dict_size = dictionary(window_log);
	const lzma_filter filters[] = {{.id = LZMA_FILTER_LZMA2, .options = &*options},
				       {.id = LZMA_VLI_UNKNOWN, .options = nullptr}};
	return lzma_raw_decoder_memusage(filters) + kLzma2Allowance;
}

} // namespace

void *allocate_bytes(void * /*opaque*/, std::size_t size) noexcept
{
	return ::operator new(size, std::nothrow);
}

void *allocate_zeroed(void * /*opaque*/, std::size_t size) noexcept
{
	void *memory = ::operator new(size, std::nothrow);
	if (memory != nullptr) {
		std::memset(memory, 0, size);
	}
	return memory;
}

void free_bytes(void * /*opaque*/, void *address) noexcept
{
	::operator delete(address);
}

struct FrameDecoder::Lzma2 {
	lzma_allocator allocator{.alloc = lzma_alloc, .free = lzma_free, .opaque = nullptr};
	lzma_stream stream{};
};

FrameDecoder::FrameDecoder(std::uint64_t window_log, std::span<std::byte> zstd_workspace) noexcept
	: window_log_(window_log), workspace_(zstd_workspace)
{
}

FrameDecoder::~FrameDecoder()
{
	if (lzma2_) {
		lzma_end(&lzma2_->stream);
	}
	if (lz4_ != nullptr) {
		LZ4F_freeDecompressionContext(static_cast<LZ4F_dctx *>(lz4_));
	}
}

FrameStart FrameDecoder::start(Codec codec, std::span<const std::byte> begin) noexcept
{
	codec_ = codec;
	switch (codec) {
	case Codec::kZstd: {
		if (!zstd_frame_fits(begin, window_log_)) {
			return FrameStart::kBadStart;
		}
		const ZstdDecoder &zstd = zstd_decoder();
		zstd_ = zstd.init_static(workspace_.data(), workspace_.size());
		if (zstd_ == nullptr ||
		    ZSTD_isError(zstd.set_parameter(zstd_, ZSTD_d_windowLogMax, static_cast<int>(window_log_))) != 0 ||
		    ZSTD_isError(zstd.set_parameter(zstd_, ZSTD_d_format, ZSTD_f_zstd1_magicless)) != 0) {
			return FrameStart::kOutOfMemory;
		}
		zstd_build_ = &zstd;
		return FrameStart::kReady;
	}
	case Codec::kLzma2: {
		if (!lzma2_) {
			lzma2_.reset(new (std::nothrow) Lzma2);
			if (!lzma2_) {
				return FrameStart::kOutOfMemory;
			}
			lzma2_->stream.allocator = &lzma2_->allocator;
		}
		std::optional<lzma_options_lzma> options = preset_options(0);
		if (!options) {
			return FrameStart::kOutOfMemory;
		}
		options->dict_size = dictionary(window_log_);
		const lzma_filter filters[] = {{.id = LZMA_FILTER_LZMA2, .options = &*options},
					       {.id = LZMA_VLI_UNKNOWN, .options = nullptr}};
		return lzma_raw_decoder(&lzma2_->stream, filters) == LZMA_OK ? FrameStart::kReady
									     : FrameStart::kOutOfMemory;
	}
	case Codec::kLz4:
		if (!lz4_frame_fits(begin)) {
			return FrameStart::kBadStart;
		}
		if (lz4_ == nullptr) {
			lz4_ = make_lz4_decoder();
			return lz4_ != nullptr ? FrameStart::kReady : FrameStart::kOutOfMemory;
		}
		LZ4F_resetDecompressionContext(static_cast<LZ4F_dctx *>(lz4_));
		return FrameStart::kReady;
	case Codec::kDefault:
	case Codec::kRaw:
		break;
	}
	return FrameStart::kBadStart;
}

DecodeStep FrameDecoder::decode(std::span<const std::byte> in, std::span<std::byte> out) noexcept
{
	switch (codec_) {
	case Codec::kZstd: {
		ZSTD_inBuffer input{in.data(), in.size(), 0};
		ZSTD_outBuffer output{out.data(), out.size(), 0};
		const std::size_t result = zstd_build_->decompress(zstd_, &output, &input);
		StepStatus status = result == 0 ? StepStatus::kEnded : StepStatus::kMore;
		if (ZSTD_isError(result) != 0) {
			status = StepStatus::kCorrupt;
		}
		return {.taken = input.pos, .given = output.pos, .status = status};
	}
	case Codec::kLzma2: {
		lzma_stream &stream = lzma2_->stream;
		stream.next_in = reinterpret_cast<const std::uint8_t *>(in.data());
		stream.avail_in = in.size();
		stream.next_out = reinterpret_cast<std::uint8_t *>(out.data());
		stream.avail_out = out.size();
		const lzma_ret result = lzma_code(&stream, LZMA_RUN);
		StepStatus status = StepStatus::kCorrupt;
		if (result == LZMA_OK || result == LZMA_BUF_ERROR) {
			status = StepStatus::kMore;
		} else if (result == LZMA_STREAM_END) {
			status = StepStatus::kEnded;
		} else if (result == LZMA_MEM_ERROR) {
			status = StepStatus::kOutOfMemory;
		}
		return {.taken = in.size() - stream.avail_in, .given = out.size() - stream.avail_out, .status = status};
	}
	case Codec::kLz4: {
		std::size_t given = out.size();
		std::size_t taken = in.size();
		const std::size_t result =
			LZ4F_decompress(static_cast<LZ4F_dctx *>(lz4_), out.data(), &given, in.data(), &taken, nullptr);
		StepStatus status = result == 0 ? StepStatus::kEnded : StepStatus::kMore;
		if (LZ4F_isError(result) != 0) {
			status = std::string_view(LZ4F_getErrorName(result)) == "ERROR_allocation_failed"
					 ? StepStatus::kOutOfMemory
					 : StepStatus::kCorrupt;
		}
		return {.taken = taken, .given = given, .status = status};
	}
	case Codec::kDefault:
	case Codec::kRaw:
		break;
	}
	return {.taken = 0, .given = 0, .status = StepStatus::kCorrupt};
}

std::uint64_t decoder_memory(Codec codec, std::uint64_t window_log) noexcept
{
	switch (codec) {
	case Codec::kZstd:
		return zstd_stream_size(std::size_t{1} << window_log);
	case Codec::kLzma2:
		return lzma2_memory(window_log);
	case Codec::kLz4:
		return kLz4Memory;
	case Codec::kDefault:
	case Codec::kRaw:
		break;
	}
	return 0;
}

std::uint64_t lzma2_dictionary_log(std::size_t size, std::uint64_t window_log) noexcept
{
	const auto needed = static_cast<std::uint32_t>(std::bit_ceil(std::min<std::uint64_t>(size, kMaxDictionary)));
	return static_cast<std::uint64_t>(
		std::countr_zero(std::max(kMinDictionary, std::min(needed, dictionary(window_log)))));
}

std::expected<std::vector<std::byte>, Error> compress_lzma2_part(std::span<const std::byte> data, std::size_t part,
								 int level, std::uint64_t window_log, LzmaModel model)
{
	std::optional<lzma_options_lzma> options = level_options(level);
	if (!options) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the LZMA2 level is out of range"));
	}
	const std::size_t begin = part * lzma2_part(data.size());
	const std::size_t size = std::min(lzma2_part(data.size()), data.size() - begin);
	// The bytes before a part are its dictionary, as they are the decoder's by then, so the frame is one stream.
	options->dict_size = std::uint32_t{1} << lzma2_dictionary_log(begin + size, window_log);
	const auto primed = static_cast<std::uint32_t>(
		std::min({begin, 2 * lzma2_part(data.size()), std::size_t{options->dict_size}}));
	if (primed != 0) {
		options->preset_dict = reinterpret_cast<const std::uint8_t *>(&data[begin - primed]);
		options->preset_dict_size = primed;
	}
	options->lc = model.lc;
	options->lp = model.lp;
	options->pb = model.pb;
	const lzma_filter filters[] = {{.id = LZMA_FILTER_LZMA2, .options = &*options},
				       {.id = LZMA_VLI_UNKNOWN, .options = nullptr}};
	std::vector<std::byte> out(part_room(size));
	std::size_t written = 0;
	const lzma_allocator allocator{.alloc = lzma_alloc, .free = lzma_free, .opaque = nullptr};
	const lzma_ret result = lzma_raw_buffer_encode(
		filters, &allocator, reinterpret_cast<const std::uint8_t *>(data.subspan(begin).data()), size,
		reinterpret_cast<std::uint8_t *>(out.data()), &written, out.size());
	if (result != LZMA_OK) {
		return std::unexpected(
			make_error(result == LZMA_MEM_ERROR ? ErrorCode::kOutOfMemory : ErrorCode::kInvalidArgument, 0,
				   "LZMA2 could not compress a frame"));
	}
	// A zero byte ends the stream after the last part.
	out.resize(begin + size == data.size() ? written : written - 1);
	return out;
}

std::vector<std::byte> store_lzma2_part(std::span<const std::byte> data, std::size_t part)
{
	constexpr std::size_t kChunk = std::size_t{64} << 10;
	const std::size_t begin = part * lzma2_part(data.size());
	const std::size_t end = std::min(data.size(), begin + lzma2_part(data.size()));
	std::vector<std::byte> out;
	out.reserve((end - begin) + (3 * (((end - begin) / kChunk) + 1)) + 1);
	for (std::size_t at = begin; at < end; at += kChunk) {
		const auto chunk = data.subspan(at, std::min(kChunk, end - at));
		// The stream's first chunk resets the dictionary.
		out.push_back(at == 0 ? std::byte{1} : std::byte{2});
		out.push_back(static_cast<std::byte>((chunk.size() - 1) >> 8U));
		out.push_back(static_cast<std::byte>(chunk.size() - 1));
		out.insert(out.end(), chunk.begin(), chunk.end());
	}
	if (end == data.size()) {
		out.push_back(std::byte{0});
	}
	return out;
}

std::uint64_t lzma2_part_memory(std::size_t size, int level, std::uint64_t window_log) noexcept
{
	std::optional<lzma_options_lzma> options = level_options(level);
	if (!options) {
		return UINT64_MAX;
	}
	options->dict_size = std::uint32_t{1} << lzma2_dictionary_log(size, window_log);
	const lzma_filter filters[] = {{.id = LZMA_FILTER_LZMA2, .options = &*options},
				       {.id = LZMA_VLI_UNKNOWN, .options = nullptr}};
	return lzma_raw_encoder_memusage(filters) + part_room(std::min(size, lzma2_part(size)));
}

std::expected<std::vector<std::byte>, Error> compress_lz4(std::span<const std::byte> data, int level)
{
	constexpr int kHighFrom = 3;
	constexpr int kHighest = 12;
	LZ4F_preferences_t preferences{};
	preferences.frameInfo.blockSizeID = LZ4F_max64KB;
	preferences.frameInfo.blockMode = LZ4F_blockLinked;
	preferences.compressionLevel = level < kHighFrom ? 0 : std::min(level, kHighest);
	std::vector<std::byte> out(LZ4F_compressFrameBound(data.size(), &preferences));
	LZ4F_cctx *context = make_lz4_encoder();
	if (context == nullptr) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
	const std::size_t written = LZ4F_compressFrame_usingCDict(context, out.data(), out.size(), data.data(),
								  data.size(), nullptr, &preferences);
	LZ4F_freeCompressionContext(context);
	if (LZ4F_isError(written) != 0) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "LZ4 could not compress a frame"));
	}
	out.resize(written);
	return out;
}

std::size_t zstd_compress(std::span<std::byte> out, std::span<const std::byte> in, int level) noexcept
{
	ZSTD_CCtx *context =
		ZSTD_createCCtx_advanced({.customAlloc = allocate_bytes, .customFree = free_bytes, .opaque = nullptr});
	if (context == nullptr) {
		return static_cast<std::size_t>(-ZSTD_error_memory_allocation);
	}
	const std::size_t written = ZSTD_compressCCtx(context, out.data(), out.size(), in.data(), in.size(), level);
	ZSTD_freeCCtx(context);
	return written;
}

std::size_t zstd_decompress(std::span<std::byte> out, std::span<const std::byte> in) noexcept
{
	ZSTD_frameHeader header{};
	if (ZSTD_getFrameHeader(&header, in.data(), in.size()) != 0 || header.frameType != ZSTD_frame ||
	    header.windowSize > (std::uint64_t{1} << 31U) || header.dictID != 0 ||
	    ZSTD_findFrameCompressedSize(in.data(), in.size()) != in.size()) {
		return static_cast<std::size_t>(-ZSTD_error_frameParameter_unsupported);
	}
	ZSTD_DCtx *context =
		ZSTD_createDCtx_advanced({.customAlloc = allocate_bytes, .customFree = free_bytes, .opaque = nullptr});
	if (context == nullptr) {
		return static_cast<std::size_t>(-ZSTD_error_memory_allocation);
	}
	const std::size_t made = ZSTD_decompressDCtx(context, out.data(), out.size(), in.data(), in.size());
	ZSTD_freeDCtx(context);
	return made;
}

} // namespace weld::detail
