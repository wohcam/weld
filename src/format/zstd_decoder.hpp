#pragma once

#include <zstd.h>

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <optional>
#endif

namespace weld::detail {

enum class ZstdBuild : std::uint8_t { kPortable, kBmi2 };

// One build of zstd's streaming decoder. A stream must only be used through the build that made it.
struct ZstdDecoder {
	ZstdBuild build;
	ZSTD_DStream *(*init_static)(void *workspace, std::size_t size);
	std::size_t (*set_parameter)(ZSTD_DCtx *stream, ZSTD_dParameter parameter, int value);
	std::size_t (*decompress)(ZSTD_DStream *stream, ZSTD_outBuffer *output, ZSTD_inBuffer *input);
};

bool zstd_build_supported(ZstdBuild build) noexcept;

// Only for a supported build.
const ZstdDecoder &zstd_decoder(ZstdBuild build) noexcept;

// On Windows the BMI2 build where the CPU runs it, else the portable one, unless use_zstd_build chose one.
const ZstdDecoder &zstd_decoder() noexcept;

// For tests: makes zstd_decoder() return this build, or its own choice again for nullopt. Returns false, and
// changes nothing, for a build this CPU cannot run.
bool use_zstd_build(std::optional<ZstdBuild> build) noexcept;

// A stream's workspace in whichever build needs more, so that a patch's memory figure fits any build on any CPU.
std::size_t zstd_stream_size(std::size_t max_window_size) noexcept;

} // namespace weld::detail
