#pragma once

#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#endif

namespace weld::detail {

inline void report(const ProgressCallback &progress, Phase phase, std::uint64_t done, std::uint64_t total) noexcept
{
	if (!progress) {
		return;
	}
	try {
		progress(Progress{.phase = phase, .done = done, .total = total});
	} catch (...) { // NOLINT(bugprone-empty-catch): the callback's exceptions are ignored, as the API states.
	}
}

} // namespace weld::detail
