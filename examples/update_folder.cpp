// Updates an installed folder with a tree patch as an updater would: checks the patch against the folder first, keeps
// what it replaces, runs the caller's own check of the result, and rolls back when that fails. Calling it again after
// a crash goes on with the same update.
// Usage: weld_example_update_folder FOLDER PATCH [FILE-THAT-MUST-EXIST]
#include <weld/weld.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <print>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

// After a successful update with a backup, the backup stays in <folder>/.weld-update-<id> until it is deleted.
void drop_backup(const fs::path &folder)
{
	for (const auto &entry : fs::directory_iterator(folder)) {
		if (entry.path().filename().string().starts_with(".weld-update-")) {
			std::error_code ignored;
			fs::remove_all(entry.path(), ignored);
		}
	}
}

int run(int argc, char **argv)
{
	if (argc != 3 && argc != 4) {
		std::println(stderr, "usage: weld_example_update_folder FOLDER PATCH [FILE-THAT-MUST-EXIST]");
		return 2;
	}
	const fs::path folder = argv[1];
	const fs::path patch = argv[2];

	// Reads every old file the update needs and rebuilds what it would write, without changing the folder.
	if (const auto checked = weld::verify_tree(patch, folder); !checked) {
		std::println(stderr, "the patch does not fit this folder: {}", checked.error().detail);
		return 1;
	}
	if (const auto applied = weld::apply_tree(folder, patch, {}, {.backup = true}); !applied) {
		std::println(stderr, "update failed: {}", applied.error().detail);
		if (const auto undone = weld::rollback_tree(folder); !undone) {
			std::println(stderr, "rollback failed, run the update again: {}", undone.error().detail);
		}
		return 1;
	}
	if (argc == 4 && !fs::exists(folder / argv[3])) {
		std::println(stderr, "the updated folder has no {}; rolling back", argv[3]);
		const auto undone = weld::rollback_tree(folder);
		return undone ? 1 : 3;
	}
	drop_backup(folder);
	return 0;
}

} // namespace

int main(int argc, char **argv)
{
	try {
		return run(argc, argv);
	} catch (const std::exception &error) {
		std::fputs(error.what(), stderr);
		std::fputs("\n", stderr);
		return 1;
	}
}
