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

WELD_EXPORT struct TreeOptions {
	// apply_tree keeps what it replaces or removes until rollback_tree undoes the update or the folder it is kept in,
	// <folder>/.weld-update-<id>, is deleted.
	bool backup = false;
	// Flush each step to disk, so that a power loss cannot lose what the update's journal records.
	bool flush = false;
	// diff_tree records the modification time of each file it adds or changes, and apply_tree sets it.
	bool times = false;
	// diff_tree replaces an existing patch file.
	bool overwrite = false;
};

WELD_EXPORT struct TreeInfo {
	// Entries of the new tree.
	std::uint64_t files = 0;
	std::uint64_t folders = 0;
	std::uint64_t links = 0;
	// Its files that stay as they are, that are copies of other files, and that the inner patch rebuilds.
	std::uint64_t kept = 0;
	std::uint64_t copied = 0;
	std::uint64_t rebuilt = 0;
	// Entries of the old tree that the update removes or replaces, and old files the inner patch reads.
	std::uint64_t removed = 0;
	std::uint64_t read = 0;
	// The inner patch, from the old files it reads one after another to the files it rebuilds one after another.
	PatchInfo patch;
};

// Writes a patch that turns the folder old_tree into new_tree: its files, folders and links, with their permissions
// on POSIX systems and their read-only, hidden and system attributes on Windows. A file kept at its place is only
// named; a file equal to another, of either tree, is a copy of it; the others are rebuilt by one inner patch from the
// old files that change or go, so that what moves between files is found. Links are kept as links and must point
// inside the tree. The patch does not depend on the thread count.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> diff_tree(const std::filesystem::path &old_tree,
							       const std::filesystem::path &new_tree,
							       const std::filesystem::path &patch,
							       const DiffOptions &options = {},
							       const TreeOptions &tree_options = {}) noexcept;

// Updates the folder tree, which holds the old tree, to the new one. It first builds every new or changed file in
// <tree>/.weld-update-<id>, then moves the old entries away and the new ones into place, recording each phase in a
// journal there. Should it stop for any reason, calling it again with the same patch goes on, and rollback_tree
// undoes what it did, as long as the update has not begun moving entries without a backup. It never follows a link
// inside the tree, and refuses paths that would leave it. Entries the patch does not name stay as they are.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> apply_tree(const std::filesystem::path &tree,
								const std::filesystem::path &patch,
								const ApplyOptions &options = {},
								const TreeOptions &tree_options = {}) noexcept;

// Undoes the update of the folder tree that apply_tree started or finished with a backup, and deletes its folder.
WELD_EXPORT [[nodiscard]] std::expected<void, Error> rollback_tree(const std::filesystem::path &tree,
								   const TreeOptions &tree_options = {}) noexcept;

// Reads and checks a tree patch's header and manifest.
WELD_EXPORT [[nodiscard]] std::expected<TreeInfo, Error> inspect_tree(const std::filesystem::path &patch) noexcept;

// Checks a tree patch as far as it can without the old tree, as verify does a patch. Given the old tree, it also
// rebuilds what apply_tree would without writing it, which checks every old file the update reads and the entries it
// removes.
WELD_EXPORT [[nodiscard]] std::expected<TreeInfo, Error> verify_tree(const std::filesystem::path &patch,
								     const std::filesystem::path &old_tree = {},
								     const ApplyOptions &options = {}) noexcept;

} // namespace weld
