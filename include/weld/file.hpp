#pragma once

#include "config.hpp" // IWYU pragma: export
#include "error.hpp"
#include "patch.hpp"

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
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
	// apply_file reads the old file through a memory mapping on Linux, and on Windows when it rebuilds chunks side by
	// side or applies an executable-aware patch; elsewhere this is ignored. The mapping's pages count as resident
	// memory up to the old file's size. On Linux the first such call installs a process-wide SIGBUS handler once
	// (thread-safely) with thread-local fault guards, which turns an old file truncated during apply into an error
	// and hands every other SIGBUS to the handler that was in place before; a handler installed after it replaces
	// it.
	bool map_old = true;
	// apply_file writes the new file under its name with ".weld-partial" added, keeps that file when it fails, and
	// when the file is there already, keeps those of its chunks that match the patch's chunk hashes instead of
	// rebuilding them. Only a patch of several chunks that states their hashes, rebuilt side by side on Linux or
	// Windows, reuses chunks.
	bool resume = false;
};

WELD_EXPORT struct InPlaceOptions {
	// Bytes the journal may take on disk, or 0 for no limit. It holds the old bytes that a chunk overwrites before
	// another reads them, the old bytes one chunk reads from its own place, and an executable-aware patch's changed
	// fields of old.
	std::uint64_t scratch_limit = 0;
	// Flush the file and the journal at each step, so that a power loss cannot lose what the journal records.
	bool flush = false;
	// The journal, or empty for the file's name with ".weld-journal" added.
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::filesystem::path journal{};
};

// Reads and checks the patch header from a file. Concurrent calls are safe.
WELD_EXPORT [[nodiscard]] std::expected<PatchInfo, Error> inspect_file(const std::filesystem::path &patch) noexcept;

// verify for a patch file. Given an old file, it also rebuilds the new file as apply does without keeping it, which
// checks the old file's hash, each chunk's and the new file's. Concurrent calls are safe.
WELD_EXPORT [[nodiscard]] std::expected<PatchInfo, Error> verify_file(const std::filesystem::path &patch,
								      const std::filesystem::path &old_file = {},
								      const ApplyOptions &options = {}) noexcept;

// The output is written under a temporary name in its folder and renamed on success; on failure it is deleted. The
// output must not be the old file or the patch. Concurrent calls with distinct destination paths are safe;
// cancellation through options.stop is best-effort and may race normal completion.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> apply_file(const std::filesystem::path &old_file,
								const std::filesystem::path &patch,
								const std::filesystem::path &new_file,
								const ApplyOptions &options = {},
								const FileOptions &file_options = {}) noexcept;

// Rebuilds the new file in the old file's place, so that it needs room on disk for a journal beside the file rather
// than for a second copy. Before it writes, it checks that the patch rebuilds the new file and saves in the journal
// the old bytes it would overwrite before reading them; it then writes the chunks in an order that reads every other
// old byte first, recording each chunk in the journal. Should it stop for any reason, a crash, a full disk or a
// cancellation among them, calling it again with the same patch goes on from the journal, and until then the file is
// neither old nor new. On success the journal is deleted. Patches that rebuild compressed streams are kUnsupported.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> apply_in_place(const std::filesystem::path &file,
								    const std::filesystem::path &patch,
								    const ApplyOptions &options = {},
								    const InPlaceOptions &in_place = {}) noexcept;

// Maps both inputs into memory; the output and concurrency rules follow apply_file. With options.memory_budget it
// drops their pages from memory as it goes. When they are larger together than the budget, it also keeps the search
// within it: a suffix search that would not fit leaves the bytes it would search to the literals, and executables are
// coded the general way when old does not fit beside the budget's other needs. The patch then depends on the budget.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> diff_file(const std::filesystem::path &old_file,
							       const std::filesystem::path &new_file,
							       const std::filesystem::path &patch,
							       const DiffOptions &options = {},
							       const FileOptions &file_options = {}) noexcept;

} // namespace weld
