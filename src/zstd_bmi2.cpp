// zstd's decoder compiled a second time, for BMI2, under the names in zstd_bmi2_names.hpp. Built as C++, only
// zstd.h's extern "C" functions keep unmangled names, and those are the ones renamed. This file must not use inline
// C++ functions that other files also use: the linker may keep this file's BMI2 copy of them for every caller.
#include "zstd_bmi2_names.hpp"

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

#include "../third_party/zstd/common/zstd_deps.h"

#include "../third_party/zstd/common/debug.c"
#include "../third_party/zstd/common/entropy_common.c"
#include "../third_party/zstd/common/error_private.c"
#include "../third_party/zstd/common/fse_decompress.c"
#include "../third_party/zstd/decompress/huf_decompress.c"
#include "../third_party/zstd/decompress/zstd_ddict.c"
#include "../third_party/zstd/decompress/zstd_decompress.c"
#include "../third_party/zstd/decompress/zstd_decompress_block.c"

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

// Data, so that it can be read on CPUs that cannot run this build.
extern "C" const size_t weld_bmi2_dctx_size = sizeof(ZSTD_DCtx);
