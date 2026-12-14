#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/patch.hpp>

#include "core/file_system.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {

inline constexpr std::uint64_t kTreeRules = 1;

enum class EntryKind : std::uint8_t { kFile, kFolder, kLink };

// Old entries' roles: its bytes are part of the inner patch's old file; it is moved away at commit; its attributes
// change while it stays.
inline constexpr std::uint64_t kDonor = 1;
inline constexpr std::uint64_t kRemoved = 2;
inline constexpr std::uint64_t kRestyled = 4;

// Where a new entry comes from: a file, folder or link at its place in old as it is; the inner patch's next bytes
// (files), a new folder or a new link; a copy of an old file; a copy of an earlier new file.
enum class Source : std::uint8_t { kKeep, kMake, kOld, kNew };

struct OldEntry {
	std::string path;
	EntryKind kind = EntryKind::kFile;
	std::uint64_t attributes = 0;
	std::uint64_t roles = 0;
	std::uint64_t size = 0;
};

struct NewEntry {
	std::string path;
	EntryKind kind = EntryKind::kFile;
	std::uint64_t attributes = 0;
	Source source = Source::kKeep;
	// For a copy, the old or new entry it copies.
	std::uint64_t from = 0;
	std::uint64_t size = 0;
	// Nanoseconds since 1970 UTC, when the manifest states times, for files that are not kept.
	std::int64_t time = 0;
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::string target{};
	// For a file that is not kept, when the manifest states holes: the ranges the file system keeps no data for.
	// NOLINTNEXTLINE(readability-redundant-member-init): spares designated initializers a missing-field warning.
	std::vector<Hole> holes{};
};

struct Manifest {
	bool times = false;
	bool holes = false;
	std::vector<OldEntry> old_entries;
	std::vector<NewEntry> new_entries;
	// The hash of the hashes of the old files that new files copy, in the order of those new files.
	Hash copies{};
};

// Why path cannot name an entry of a tree, or nullptr. Every system refuses an empty path, an absolute one, empty,
// "." or ".." components, backslashes, NUL and other control characters, and a first component that starts with
// ".weld-update-"; for windows, also ':', '*', '?', '"', '<', '>', '|', components that end in a dot or a space and
// the names of Windows devices.
const char *path_problem(std::string_view path, bool windows) noexcept;

// Why a link at path to target would leave its tree, or nullptr.
const char *link_problem(std::string_view path, std::string_view target) noexcept;

std::vector<std::byte> encode_manifest(const Manifest &manifest);

// Decodes and checks a manifest: every path as path_problem() without the Windows rules, both lists sorted and
// unique, every copy naming an earlier entry of its kind and size, and the two lists agreeing on what stays. What it
// allocates for the entries, their paths, link targets and holes is taken from limit before it is allocated, and
// kLimits refuses a manifest that needs more.
std::expected<Manifest, Error>
decode_manifest(std::span<const std::byte> bytes,
		std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) noexcept;

} // namespace weld::detail
