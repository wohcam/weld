#include <zstd.h>

#include "format/zstd_decoder.hpp"

#if WELD_ZSTD_BMI2
#include "core/cpu.hpp"
#endif

#if !WELD_IMPORT_STD
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <optional>
#endif

// The second build is zstd 1.5.7's decoder, and contexts and errors pass between the two builds' functions.
static_assert(ZSTD_VERSION_NUMBER == 10507, "the zstd library must be the version in third_party/zstd");

#if WELD_ZSTD_BMI2
// NOLINTBEGIN(readability-identifier-naming)
extern "C" {
extern const std::size_t weld_bmi2_dctx_size;
ZSTD_DStream *weld_bmi2_ZSTD_initStaticDStream(void *workspace, std::size_t size);
std::size_t weld_bmi2_ZSTD_DCtx_setParameter(ZSTD_DCtx *stream, ZSTD_dParameter parameter, int value);
std::size_t weld_bmi2_ZSTD_decompressStream(ZSTD_DStream *stream, ZSTD_outBuffer *output, ZSTD_inBuffer *input);
}
// NOLINTEND(readability-identifier-naming)
#endif

namespace weld::detail {
namespace {

std::atomic<int> &chosen_build() noexcept
{
	static std::atomic<int> chosen{-1};
	return chosen;
}

} // namespace

bool zstd_build_supported(ZstdBuild build) noexcept
{
#if WELD_ZSTD_BMI2
	if (build == ZstdBuild::kPortable) {
		return true;
	}
	const CpuFeatures &cpu = cpu_features();
#if WELD_ZSTD_BMI2_AVX2
	if (!cpu.avx2 || !cpu.fma) {
		return false;
	}
#endif
	return cpu.bmi1 && cpu.bmi2 && cpu.lzcnt;
#else
	return build == ZstdBuild::kPortable;
#endif
}

const ZstdDecoder &zstd_decoder([[maybe_unused]] ZstdBuild build) noexcept
{
	static const ZstdDecoder kPortable{ZstdBuild::kPortable, ZSTD_initStaticDStream, ZSTD_DCtx_setParameter,
					   ZSTD_decompressStream};
#if WELD_ZSTD_BMI2
	static const ZstdDecoder kBmi2{ZstdBuild::kBmi2, weld_bmi2_ZSTD_initStaticDStream,
				       weld_bmi2_ZSTD_DCtx_setParameter, weld_bmi2_ZSTD_decompressStream};
	if (build == ZstdBuild::kBmi2) {
		return kBmi2;
	}
#endif
	return kPortable;
}

const ZstdDecoder &zstd_decoder() noexcept
{
#if WELD_ZSTD_BMI2_DEFAULT
	static const ZstdBuild kDefault = zstd_build_supported(ZstdBuild::kBmi2) ? ZstdBuild::kBmi2
										 : ZstdBuild::kPortable;
#else
	constexpr ZstdBuild kDefault = ZstdBuild::kPortable;
#endif
	const int chosen = chosen_build().load(std::memory_order_relaxed);
	return zstd_decoder(chosen < 0 ? kDefault : static_cast<ZstdBuild>(chosen));
}

bool use_zstd_build(std::optional<ZstdBuild> build) noexcept
{
	if (build && !zstd_build_supported(*build)) {
		return false;
	}
	chosen_build().store(build ? static_cast<int>(*build) : -1, std::memory_order_relaxed);
	return true;
}

// A stream's workspace is its context and its buffers, and only the context differs between the builds.
std::size_t zstd_stream_size(std::size_t max_window_size) noexcept
{
	std::size_t size = ZSTD_estimateDStreamSize(max_window_size);
#if WELD_ZSTD_BMI2
	const std::size_t context = ZSTD_estimateDCtxSize();
	size += std::max(context, weld_bmi2_dctx_size) - context;
#endif
	return size;
}

} // namespace weld::detail
