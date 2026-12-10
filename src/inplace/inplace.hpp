#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/file.hpp>
#include <weld/patch.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <expected>
#include <filesystem>
#endif

namespace weld::detail {

// Stops an in-place apply as a crash would, for tests: once steps writes and flushes of the file and its journal have
// run, the next write stops halfway, or the next flush is left out, and the apply returns at once, leaving the file and
// the journal as they are. hit is then set.
struct InPlaceFaults {
	std::uint64_t steps = 0;
	bool hit = false;
};

std::expected<void, Error> apply_in_place(const std::filesystem::path &file, const std::filesystem::path &patch,
					  const ApplyOptions &options, const InPlaceOptions &in_place,
					  InPlaceFaults *faults) noexcept;

} // namespace weld::detail
