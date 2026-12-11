#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/patch.hpp>
#include <weld/tree.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <vector>
#endif

namespace weld::detail {

// Stops a tree update or rollback as a crash would, for tests: once steps changes to the file system have run, the
// next file write stops halfway or the next other change is left out, and the call returns at once. hit is then set.
struct TreeFaults {
	std::uint64_t steps = 0;
	bool hit = false;
};

std::expected<void, Error> apply_tree(const std::filesystem::path &tree, const std::filesystem::path &patch,
				      const ApplyOptions &options, const TreeOptions &tree_options,
				      TreeFaults *faults) noexcept;

std::expected<void, Error> rollback_tree(const std::filesystem::path &tree, const TreeOptions &tree_options,
					 TreeFaults *faults) noexcept;

// A tree patch of an encoded manifest and an inner patch.
std::vector<std::byte> tree_patch(std::span<const std::byte> manifest, std::span<const std::byte> inner);

} // namespace weld::detail
