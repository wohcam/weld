#pragma once

#include "config.hpp" // IWYU pragma: export
#include "error.hpp"
#include "patch.hpp"

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <expected>
#include <filesystem>
#endif
#endif

namespace weld {

WELD_EXPORT struct FileOptions {
	// Replace an existing output file instead of failing with kExists.
	bool overwrite = false;
	// Flush the output to disk before renaming it into place. On Linux the rename is flushed too, so that a crash
	// right after cannot lose the file.
	bool flush = false;
	// Linux only, ignored elsewhere: apply_file reads the old file through a memory mapping, whose pages count as
	// resident memory up to the old file's size. The first such call installs a SIGBUS handler for the process,
	// which turns an old file truncated during apply into an error and hands every other SIGBUS to the handler that
	// was in place before; a handler installed after it replaces it.
	bool map_old = true;
};

WELD_EXPORT [[nodiscard]] std::expected<PatchInfo, Error> inspect_file(const std::filesystem::path &patch) noexcept;

// The output is written under a temporary name in its folder and renamed on success; on failure it is deleted. The
// output must not be the old file or the patch.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> apply_file(const std::filesystem::path &old_file,
								const std::filesystem::path &patch,
								const std::filesystem::path &new_file,
								const ApplyOptions &options = {},
								const FileOptions &file_options = {}) noexcept;

// Maps both inputs into memory; the output follows the rules of apply_file.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> diff_file(const std::filesystem::path &old_file,
							       const std::filesystem::path &new_file,
							       const std::filesystem::path &patch,
							       const DiffOptions &options = {},
							       const FileOptions &file_options = {}) noexcept;

} // namespace weld
