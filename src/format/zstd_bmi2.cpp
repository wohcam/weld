// zstd's decoder compiled a second time, for BMI2, under the names in zstd_bmi2_names.hpp. Built as C++, only
// zstd.h's extern "C" functions keep unmangled names, and those are the ones renamed. This file must not use inline
// C++ functions that other files also use: the linker may keep this file's BMI2 copy of them for every caller.
#include "format/zstd_bmi2_names.hpp"

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push, 0)
#endif

#define DEBUGLEVEL 0
#define MEM_MODULE
#define XXH_NAMESPACE ZSTD_
#define XXH_PRIVATE_API
#define XXH_INLINE_ALL
#define ZSTD_LEGACY_SUPPORT 0
#define ZSTD_STRIP_ERROR_STRINGS
#define ZSTD_TRACE 0
#define ZSTD_DISABLE_ASM 1
#define ZSTD_DEPS_NEED_MALLOC

#include <common/zstd_deps.h>

#include <common/debug.c>
#include <common/entropy_common.c>
#include <common/error_private.c>
#include <common/fse_decompress.c>
#include <decompress/huf_decompress.c>
#include <decompress/zstd_ddict.c>
#include <decompress/zstd_decompress.c>
#include <decompress/zstd_decompress_block.c>

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

// Data, so that it can be read on CPUs that cannot run this build.
extern "C" const size_t weld_bmi2_dctx_size = sizeof(ZSTD_DCtx);
