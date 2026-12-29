#include "core/file_system.hpp"
#include "format/codecs.hpp"
#include "tree/manifest.hpp"
#include "tree/tree.hpp"
#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <initializer_list>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <random>
#include <ranges>
#include <stop_token>
#include <string>
#include <tuple>
#include <vector>

namespace {

using weld::ErrorCode;
using weld_test::Bytes;
namespace fs = std::filesystem;

using weld::detail::EntryType;

EntryType type_of(const fs::path &place)
{
	return weld::detail::entry_type(place).value_or(EntryType::kOther);
}

void make_folders(const fs::path &path)
{
	if (type_of(path) == EntryType::kNone) {
		make_folders(path.parent_path());
		fs::create_directory(path);
	}
}

void write_file(const fs::path &path, const Bytes &bytes)
{
	make_folders(path.parent_path());
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

Bytes read_file(const fs::path &path)
{
	std::ifstream file(path, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

std::vector<fs::path> children(const fs::path &folder)
{
	std::vector<fs::path> out;
	for (const fs::directory_entry &entry : fs::directory_iterator(folder)) {
		out.push_back(entry.path());
	}
	return out;
}

// Makes every entry under path writable, so that it can be deleted.
void unlock(const fs::path &path)
{
	const EntryType type = type_of(path);
	if (type == EntryType::kNone || type == EntryType::kLink) {
		return;
	}
	const std::uint64_t attributes = weld::detail::entry_attributes(path).value_or(0);
	const std::uint64_t writable = (attributes & weld::detail::kPermissionsStated) != 0 ? 0200U : 0U;
	ASSERT_TRUE(weld::detail::set_entry_attributes(path, (attributes & ~weld::detail::kReadOnly) | writable));
	if (type == EntryType::kFolder) {
		for (const fs::path &child : children(path)) {
			unlock(child);
		}
	}
}

void erase(const fs::path &path)
{
	const EntryType type = type_of(path);
	if (type == EntryType::kNone) {
		return;
	}
	if (type == EntryType::kFolder) {
		for (const fs::path &child : children(path)) {
			erase(child);
		}
	}
	fs::remove(path);
}

void clear(const fs::path &path)
{
	unlock(path);
	erase(path);
}

void copy_entries(const fs::path &from, const fs::path &to)
{
	fs::create_directory(to);
	for (const fs::path &child : children(from)) {
		const fs::path target = to / child.filename();
		const EntryType type = type_of(child);
		if (type == EntryType::kFolder) {
			copy_entries(child, target);
		} else if (type == EntryType::kLink) {
			ASSERT_TRUE(weld::detail::make_link(target, weld::detail::link_target(child).value(), false));
		} else {
			fs::copy_file(child, target);
		}
		ASSERT_TRUE(weld::detail::set_entry_attributes(target, weld::detail::entry_attributes(child).value()));
	}
}

void copy_tree(const fs::path &from, const fs::path &to)
{
	clear(to);
	copy_entries(from, to);
}

// What a tree holds, entry by entry: its kind, its bytes or link target, and its attributes.
using Snapshot = std::map<std::string, std::tuple<EntryType, Bytes, std::uint64_t>>;

void add_entries(const fs::path &root, const fs::path &folder, Snapshot &entries)
{
	for (const fs::path &child : children(folder)) {
		const std::string path = child.lexically_relative(root).generic_string();
		if (path.starts_with(".weld-update-")) {
			continue;
		}
		const EntryType type = type_of(child);
		const std::uint64_t attributes = weld::detail::entry_attributes(child).value_or(~std::uint64_t{0});
		if (type == EntryType::kLink) {
			entries[path] = {type, weld_test::from_string(weld::detail::link_target(child).value_or("?")),
					 attributes};
		} else if (type == EntryType::kFolder) {
			entries[path] = {type, {}, attributes};
			add_entries(root, child, entries);
		} else {
			entries[path] = {type, read_file(child), attributes};
		}
	}
}

Snapshot snapshot(const fs::path &root)
{
	Snapshot entries;
	add_entries(root, root, entries);
	return entries;
}

bool has_update_folder(const fs::path &root)
{
	return std::ranges::any_of(children(root), [](const fs::path &child) {
		return child.filename().string().starts_with(".weld-update-");
	});
}

class Trees : public testing::Test {
protected:
	void SetUp() override
	{
		const testing::TestInfo *info = testing::UnitTest::GetInstance()->current_test_info();
		// Unique to the process, as builds of other compilers can run the same tests at once.
		folder_ = fs::path(testing::TempDir()) /
			  (std::string("weld-tree-") + info->name() + "-" + std::to_string(std::random_device{}()));
		clear(folder_);
		make_folders(folder_);
		make_trees();
		ASSERT_TRUE(weld::diff_tree(old_tree(), new_tree(), patch(), {.threads = 2}));
		old_ = snapshot(old_tree());
		new_ = snapshot(new_tree());
	}

	void TearDown() override { clear(folder_); }

	fs::path old_tree() const { return folder_ / "old"; }
	fs::path new_tree() const { return folder_ / "new"; }
	fs::path work() const { return folder_ / "work"; }
	fs::path patch() const { return folder_ / "tree.weld"; }

	void make_trees()
	{
		const Bytes text = weld_test::random_bytes(3000, 11, 30);
		const Bytes data = weld_test::random_bytes(60000, 12, 64);
		const Bytes deep = weld_test::random_bytes(30000, 13);
		const Bytes moved = weld_test::random_bytes(20000, 14, 64);
		const Bytes same = weld_test::random_bytes(5000, 15, 64);
		write_file(old_tree() / "a.txt", text);
		write_file(old_tree() / "b.bin", data);
		write_file(old_tree() / "sub" / "c.txt", same);
		write_file(old_tree() / "sub" / "deep" / "d.bin", deep);
		write_file(old_tree() / "same.txt", same);
		write_file(old_tree() / "gone.txt", weld_test::random_bytes(700, 16, 30));
		write_file(old_tree() / "gone_dir" / "x.txt", weld_test::random_bytes(900, 17, 30));
		write_file(old_tree() / "moved_src.bin", moved);
		write_file(old_tree() / "kind_change", weld_test::random_bytes(400, 18, 30));
		write_file(old_tree() / "attr.txt", weld_test::random_bytes(300, 19, 30));
		make_folders(old_tree() / "old_empty");

		write_file(new_tree() / "a.txt", weld_test::mutate(text, 1));
		write_file(new_tree() / "b.bin", weld_test::mutate(data, 2));
		write_file(new_tree() / "sub" / "c.txt", same);
		write_file(new_tree() / "sub" / "deep" / "d.bin", weld_test::mutate(deep, 3));
		write_file(new_tree() / "same.txt", same);
		write_file(new_tree() / "moved" / "dst.bin", moved);
		const Bytes twin = weld_test::random_bytes(8000, 20, 64);
		write_file(new_tree() / "dup1.bin", twin);
		write_file(new_tree() / "dup2.bin", twin);
		write_file(new_tree() / "copy_of_same.txt", same);
		write_file(new_tree() / "kind_change" / "inner.txt", weld_test::random_bytes(500, 21, 30));
		make_folders(new_tree() / "new_dir" / "empty_dir");
		write_file(new_tree() / "empty.txt", {});
		write_file(new_tree() / "attr.txt", read_file(old_tree() / "attr.txt"));
		make_folders(new_tree() / "old_empty");
		const std::uint64_t attributes = weld::detail::entry_attributes(new_tree() / "attr.txt").value();
		ASSERT_TRUE(weld::detail::set_entry_attributes(new_tree() / "attr.txt",
							       attributes | weld::detail::kReadOnly | 0100U));
#ifndef _WIN32
		fs::create_symlink("sub/c.txt", new_tree() / "link_to_c");
		fs::create_symlink("../a.txt", new_tree() / "sub" / "link_up");
#endif
	}

	Snapshot old_;
	Snapshot new_;
	fs::path folder_;
};

TEST_F(Trees, RoundTrip)
{
	copy_tree(old_tree(), work());
	const std::expected<void, weld::Error> applied = weld::apply_tree(work(), patch());
	ASSERT_TRUE(applied) << applied.error().detail;
	EXPECT_EQ(snapshot(work()), new_);
	EXPECT_FALSE(has_update_folder(work()));

	const std::expected<weld::TreeInfo, weld::Error> info = weld::inspect_tree(patch());
	ASSERT_TRUE(info);
	EXPECT_EQ(info->kept, 3U);
	EXPECT_EQ(info->copied, 3U);
	EXPECT_GE(info->rebuilt, 4U);
	EXPECT_GE(info->removed, 5U);
}

TEST_F(Trees, ReportsProgress)
{
	std::vector<weld::Progress> seen;
	const weld::ProgressCallback record = [&seen](const weld::Progress &p) {
		seen.push_back(p);
	};
	const fs::path again = folder_ / "again.weld";
	ASSERT_TRUE(weld::diff_tree(old_tree(), new_tree(), again, {.threads = 2, .progress = record}));
	EXPECT_EQ(read_file(again), read_file(patch()));
	ASSERT_FALSE(seen.empty());
	EXPECT_EQ(seen.front().phase, weld::Phase::kScan);
	EXPECT_EQ(seen.front().done, 0U);
	const auto scanned = std::ranges::find_if(seen, [](const weld::Progress &p) {
		return p.phase == weld::Phase::kScan && p.done == p.total;
	});
	ASSERT_NE(scanned, seen.end());
	EXPECT_GE(scanned->total, 20U);

	seen.clear();
	copy_tree(old_tree(), work());
	ASSERT_TRUE(weld::apply_tree(work(), patch(), {.progress = record}));
	EXPECT_EQ(snapshot(work()), new_);
	const auto last_of = [&](weld::Phase phase) {
		const auto it = std::ranges::find_if(std::views::reverse(seen),
						     [phase](const weld::Progress &p) { return p.phase == phase; });
		return it == std::views::reverse(seen).end() ? weld::Progress{} : *it;
	};
	for (const weld::Phase phase : {weld::Phase::kRebuild, weld::Phase::kStage, weld::Phase::kCommit}) {
		const weld::Progress last = last_of(phase);
		EXPECT_EQ(last.phase, phase);
		EXPECT_GT(last.total, 0U);
		EXPECT_EQ(last.done, last.total);
	}
	EXPECT_EQ(seen.back().phase, weld::Phase::kCommit);
}

TEST_F(Trees, StopsWhenAskedAndGoesOnAfterwards)
{
	std::stop_source scan_stop;
	const fs::path stopped = folder_ / "stopped.weld";
	const std::expected<void, weld::Error> diffed =
		weld::diff_tree(old_tree(), new_tree(), stopped,
				{.stop = scan_stop.get_token(), .progress = [&](const weld::Progress &p) {
					 if (p.phase == weld::Phase::kScan) {
						 scan_stop.request_stop();
					 }
				 }});
	ASSERT_FALSE(diffed);
	EXPECT_EQ(diffed.error().code, ErrorCode::kCancelled);
	EXPECT_FALSE(fs::exists(stopped));

	copy_tree(old_tree(), work());
	std::stop_source stage_stop;
	const std::expected<void, weld::Error> applied = weld::apply_tree(
		work(), patch(), {.stop = stage_stop.get_token(), .progress = [&](const weld::Progress &p) {
					  if (p.phase == weld::Phase::kStage) {
						  stage_stop.request_stop();
					  }
				  }});
	ASSERT_FALSE(applied);
	EXPECT_EQ(applied.error().code, ErrorCode::kCancelled);
	EXPECT_EQ(read_file(work() / "a.txt"), read_file(old_tree() / "a.txt"));
	const std::expected<void, weld::Error> resumed = weld::apply_tree(work(), patch());
	ASSERT_TRUE(resumed) << resumed.error().detail;
	EXPECT_EQ(snapshot(work()), new_);
	EXPECT_FALSE(has_update_folder(work()));
}

TEST_F(Trees, BacksUpAndRollsBack)
{
	copy_tree(old_tree(), work());
	ASSERT_TRUE(weld::apply_tree(work(), patch(), {}, {.backup = true}));
	EXPECT_EQ(snapshot(work()), new_);
	EXPECT_TRUE(has_update_folder(work()));
	ASSERT_TRUE(weld::apply_tree(work(), patch(), {}, {.backup = true}));
	const std::expected<void, weld::Error> rolled = weld::rollback_tree(work());
	ASSERT_TRUE(rolled) << rolled.error().detail;
	EXPECT_EQ(snapshot(work()), old_);
	EXPECT_FALSE(has_update_folder(work()));
	EXPECT_EQ(weld::rollback_tree(work()).error().code, ErrorCode::kInvalidArgument);
}

TEST_F(Trees, GoesOnFromEveryCutPoint)
{
	for (const bool flush : {false, true}) {
		for (std::uint64_t steps = 0;; ++steps) {
			copy_tree(old_tree(), work());
			weld::detail::TreeFaults faults{.steps = steps};
			const std::expected<void, weld::Error> first =
				weld::detail::apply_tree(work(), patch(), {}, {.flush = flush}, &faults);
			if (!faults.hit) {
				ASSERT_TRUE(first) << first.error().detail;
				EXPECT_GT(steps, 10U);
				break;
			}
			const std::expected<void, weld::Error> resumed = weld::apply_tree(work(), patch());
			ASSERT_TRUE(resumed) << "cut at " << steps << ": " << resumed.error().detail;
			ASSERT_EQ(snapshot(work()), new_) << "cut at " << steps;
			ASSERT_FALSE(has_update_folder(work())) << "cut at " << steps;
		}
	}
}

TEST_F(Trees, RollsBackFromEveryCutPoint)
{
	for (std::uint64_t steps = 0;; ++steps) {
		copy_tree(old_tree(), work());
		weld::detail::TreeFaults faults{.steps = steps};
		const std::expected<void, weld::Error> first =
			weld::detail::apply_tree(work(), patch(), {}, {.backup = true}, &faults);
		ASSERT_EQ(static_cast<bool>(first), !faults.hit);
		if (has_update_folder(work())) {
			// A rollback cut short is rolled back again; one that found no whole update has nothing to undo.
			weld::detail::TreeFaults again{.steps = steps % 5};
			const std::expected<void, weld::Error> cut = weld::detail::rollback_tree(work(), {}, &again);
			ASSERT_TRUE(cut || again.hit || cut.error().code == ErrorCode::kInvalidArgument)
				<< "cut at " << steps << ": " << cut.error().detail;
			const std::expected<void, weld::Error> rolled = weld::rollback_tree(work());
			ASSERT_TRUE(rolled || rolled.error().code == ErrorCode::kInvalidArgument)
				<< "cut at " << steps << ": " << rolled.error().detail;
		}
		ASSERT_EQ(snapshot(work()), old_) << "cut at " << steps;
		ASSERT_FALSE(has_update_folder(work())) << "cut at " << steps;
		if (!faults.hit) {
			break;
		}
	}
}

TEST_F(Trees, WithoutABackupOnlyGoesOn)
{
	copy_tree(old_tree(), work());
	weld::detail::TreeFaults faults{.steps = 25};
	ASSERT_FALSE(weld::detail::apply_tree(work(), patch(), {}, {}, &faults));
	ASSERT_TRUE(faults.hit);
	const std::expected<void, weld::Error> rolled = weld::rollback_tree(work());
	ASSERT_FALSE(rolled);
	EXPECT_EQ(rolled.error().code, ErrorCode::kUnsupported);
	ASSERT_TRUE(weld::apply_tree(work(), patch()));
	EXPECT_EQ(snapshot(work()), new_);
}

TEST_F(Trees, RefusesAnotherUpdateUntilTheFirstIsDone)
{
	copy_tree(old_tree(), work());
	weld::detail::TreeFaults faults{.steps = 3};
	ASSERT_FALSE(weld::detail::apply_tree(work(), patch(), {}, {}, &faults));
	const fs::path other = folder_ / "other.weld";
	ASSERT_TRUE(weld::diff_tree(old_tree(), old_tree(), other));
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), other);
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kExists);
	ASSERT_TRUE(weld::apply_tree(work(), patch()));
	EXPECT_EQ(snapshot(work()), new_);
}

TEST_F(Trees, VerifiesAgainstTheOldTree)
{
	ASSERT_TRUE(weld::verify_tree(patch()));
	const std::expected<weld::TreeInfo, weld::Error> checked = weld::verify_tree(patch(), old_tree());
	ASSERT_TRUE(checked) << checked.error().detail;
	const std::expected<weld::TreeInfo, weld::Error> wrong = weld::verify_tree(patch(), new_tree());
	ASSERT_FALSE(wrong);
	EXPECT_EQ(wrong.error().code, ErrorCode::kOldMismatch);

	copy_tree(old_tree(), work());
	write_file(work() / "b.bin", weld_test::random_bytes(60000, 99, 64));
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), patch());
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kOldMismatch);
	ASSERT_TRUE(weld::rollback_tree(work()));
	EXPECT_FALSE(has_update_folder(work()));
}

// The patch removes gone_dir and the x.txt it held; an entry it does not know of in gone_dir stops the update before it
// changes anything, as removing the folder would not remove it.
TEST_F(Trees, RefusesARemovedFolderThatHoldsMore)
{
	copy_tree(old_tree(), work());
	write_file(work() / "gone_dir" / "extra.txt", weld_test::random_bytes(100, 23, 30));
	const std::expected<weld::TreeInfo, weld::Error> checked = weld::verify_tree(patch(), work());
	ASSERT_FALSE(checked);
	EXPECT_EQ(checked.error().code, ErrorCode::kOldMismatch);
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), patch());
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kOldMismatch);
	EXPECT_TRUE(fs::exists(work() / "gone_dir" / "x.txt"));
	EXPECT_FALSE(has_update_folder(work()));
}

TEST_F(Trees, KeepsFilesAndPatchesApart)
{
	const fs::path file_patch = folder_ / "file.weld";
	ASSERT_TRUE(weld::diff_file(old_tree() / "a.txt", new_tree() / "a.txt", file_patch));
	copy_tree(old_tree(), work());
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), file_patch);
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kInvalidArgument);
	EXPECT_EQ(weld::inspect_file(patch()).error().code, ErrorCode::kUnsupported);
}

TEST_F(Trees, SetsTimesWhenAsked)
{
	const fs::path timed = folder_ / "timed.weld";
	const std::int64_t when =
		weld::detail::modified_time(new_tree() / "a.txt").value() - (std::int64_t{48} * 3600 * 1'000'000'000);
	ASSERT_TRUE(weld::detail::set_modified_time(new_tree() / "a.txt", when));
	ASSERT_TRUE(weld::diff_tree(old_tree(), new_tree(), timed, {}, {.times = true}));
	copy_tree(old_tree(), work());
	ASSERT_TRUE(weld::apply_tree(work(), timed));
	EXPECT_EQ(weld::detail::modified_time(work() / "a.txt").value(),
		  weld::detail::modified_time(new_tree() / "a.txt").value());
}

TEST_F(Trees, KeepsTheHolesOfSparseFiles)
{
	using weld::detail::Hole;
	constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
	const fs::path sparse = new_tree() / "sparse.bin";
	Bytes bytes(static_cast<std::size_t>(4 * kMiB));
	std::ranges::fill(std::span(bytes).subspan(static_cast<std::size_t>(kMiB), 4096), std::byte{7});
	write_file(sparse, bytes);
	const std::vector<Hole> holes{{0, kMiB}, {2 * kMiB, 2 * kMiB}};
	ASSERT_TRUE(weld::detail::punch_holes(sparse, holes));
	const std::expected<std::vector<Hole>, weld::Error> made = weld::detail::file_holes(sparse);
	ASSERT_TRUE(made);
	if (made->empty()) {
		GTEST_SKIP() << "the file system keeps no holes";
	}
	const fs::path holed = folder_ / "holes.weld";
	ASSERT_TRUE(weld::diff_tree(old_tree(), new_tree(), holed));
	copy_tree(old_tree(), work());
	ASSERT_TRUE(weld::apply_tree(work(), holed));
	EXPECT_EQ(snapshot(work()), snapshot(new_tree()));
	const std::vector<Hole> kept = weld::detail::file_holes(work() / "sparse.bin").value();
#ifdef _WIN32
	// NTFS may leave any part of a hole allocated, so what it frees only has to lie inside the holes asked for.
	EXPECT_FALSE(kept.empty());
	EXPECT_TRUE(std::ranges::all_of(kept, [&](const Hole &part) {
		return std::ranges::any_of(holes, [&](const Hole &hole) {
			return part.offset >= hole.offset && part.offset + part.length <= hole.offset + hole.length;
		});
	}));
#else
	EXPECT_EQ(kept, *made);
#endif
}

// An update holds the old files it reads beside what the inner patch's apply allocates.
TEST_F(Trees, OldFilesCountAgainstTheMemoryLimit)
{
	copy_tree(old_tree(), work());
	const std::expected<weld::TreeInfo, weld::Error> info = weld::inspect_tree(patch());
	ASSERT_TRUE(info);
	const weld::ApplyOptions less{.memory_limit = info->patch.old_size + info->patch.memory - 1};
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), patch(), less);
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kLimits);
	EXPECT_EQ(snapshot(work()), old_);
	const std::expected<weld::TreeInfo, weld::Error> unchecked = weld::verify_tree(patch(), old_tree(), less);
	ASSERT_FALSE(unchecked);
	EXPECT_EQ(unchecked.error().code, ErrorCode::kLimits);
	const weld::ApplyOptions enough{.memory_limit = info->patch.old_size +
							std::max(info->patch.memory, info->patch.new_size + 1)};
	EXPECT_TRUE(weld::verify_tree(patch(), old_tree(), enough));
	ASSERT_TRUE(weld::apply_tree(work(), patch(), enough));
	EXPECT_EQ(snapshot(work()), new_);
}

TEST(TreeExecutables, AreReadInsideTheJoinedFiles)
{
	const fs::path folder =
		fs::path(testing::TempDir()) / ("weld-tree-executables-" + std::to_string(std::random_device{}()));
	const fs::path exe = fs::path(WELD_TEST_DATA_DIR) / "exe";
	write_file(folder / "old" / "a.exe", read_file(exe / "pe-base.exe"));
	write_file(folder / "old" / "b.elf", read_file(exe / "elf-pie-base.elf"));
	write_file(folder / "new" / "a.exe", read_file(exe / "pe-inserted.exe"));
	write_file(folder / "new" / "b.elf", read_file(exe / "elf-pie-inserted.elf"));
	ASSERT_TRUE(weld::diff_tree(folder / "old", folder / "new", folder / "tree.weld"));
	const std::expected<weld::TreeInfo, weld::Error> info = weld::inspect_tree(folder / "tree.weld");
	ASSERT_TRUE(info);
	EXPECT_TRUE(info->patch.executable_aware);
	EXPECT_EQ(info->patch.executable_elements, 2U);
	clear(folder);
}

TEST(TreePaths, StayInsideTheTree)
{
	using weld::detail::link_problem;
	using weld::detail::path_problem;
	for (const char *bad : {"", "/a", "a//b", "a/", "../a", "a/../b", "./a", "a\\b", ".weld-update-1/x", "a\tb"}) {
		EXPECT_NE(path_problem(bad, false), nullptr) << bad;
	}
	for (const char *good : {"a", "a/b.c", ".hidden/x", "a b/c", "weld-update-1"}) {
		EXPECT_EQ(path_problem(good, false), nullptr) << good;
	}
	for (const char *windows : {"a:b", "con", "Aux.txt", "com1", "a/b.", "a /b", "a|b"}) {
		EXPECT_EQ(path_problem(windows, false), nullptr) << windows;
		EXPECT_NE(path_problem(windows, true), nullptr) << windows;
	}
	EXPECT_EQ(link_problem("a/b", "c"), nullptr);
	EXPECT_EQ(link_problem("a/b", "../c/d"), nullptr);
	EXPECT_NE(link_problem("a/b", "../../c"), nullptr);
	EXPECT_NE(link_problem("a", "/etc/passwd"), nullptr);
	EXPECT_NE(link_problem("a", "C:/x"), nullptr);
	EXPECT_NE(link_problem("a", "b/../../c"), nullptr);
	EXPECT_NE(link_problem("a", ""), nullptr);
}

TEST(TreePaths, ManifestRefusesPathsThatLeaveTheTree)
{
	using weld::detail::EntryKind;
	using weld::detail::Manifest;
	using weld::detail::NewEntry;
	using weld::detail::Source;
	for (const char *bad : {"../x", "/x", "a//b", "a\\b", ".weld-update-x"}) {
		Manifest manifest;
		manifest.new_entries.push_back(
			NewEntry{.path = bad, .kind = EntryKind::kFile, .source = Source::kMake, .size = 0});
		const std::expected<Manifest, weld::Error> decoded =
			weld::detail::decode_manifest(weld::detail::encode_manifest(manifest));
		ASSERT_FALSE(decoded) << bad;
		EXPECT_EQ(decoded.error().code, ErrorCode::kInvalidPatch);
	}
	Manifest manifest;
	manifest.new_entries.push_back(
		NewEntry{.path = "x", .kind = EntryKind::kLink, .source = Source::kMake, .target = "../y"});
	EXPECT_FALSE(weld::detail::decode_manifest(weld::detail::encode_manifest(manifest)));
	manifest.new_entries.front().target = "y";
	EXPECT_TRUE(weld::detail::decode_manifest(weld::detail::encode_manifest(manifest)));
}

// A folder that is removed takes what it holds with it, so nothing inside it can be kept, even when it is made again.
TEST(TreePaths, ManifestRefusesAKeptEntryInARemovedFolder)
{
	using weld::detail::EntryKind;
	using weld::detail::Manifest;
	using weld::detail::NewEntry;
	using weld::detail::OldEntry;
	using weld::detail::Source;
	Manifest manifest;
	manifest.old_entries.push_back(
		OldEntry{.path = "a", .kind = EntryKind::kFolder, .roles = weld::detail::kRemoved});
	manifest.new_entries.push_back(NewEntry{.path = "a", .kind = EntryKind::kFolder, .source = Source::kMake});
	manifest.new_entries.push_back(NewEntry{.path = "a/b", .kind = EntryKind::kFolder, .source = Source::kMake});
	EXPECT_TRUE(weld::detail::decode_manifest(weld::detail::encode_manifest(manifest)));
	manifest.new_entries.push_back(NewEntry{.path = "a/b/k", .kind = EntryKind::kFile, .source = Source::kKeep});
	const std::expected<Manifest, weld::Error> decoded =
		weld::detail::decode_manifest(weld::detail::encode_manifest(manifest));
	ASSERT_FALSE(decoded);
	EXPECT_EQ(decoded.error().code, ErrorCode::kInvalidPatch);
}

// The old list names only what the update touches: an entry it neither removes, reads, restyles nor copies is refused.
TEST(TreePaths, ManifestRefusesAnUntouchedOldEntry)
{
	using weld::detail::EntryKind;
	using weld::detail::Manifest;
	using weld::detail::NewEntry;
	using weld::detail::OldEntry;
	using weld::detail::Source;
	Manifest manifest;
	manifest.old_entries.push_back(OldEntry{.path = "s", .kind = EntryKind::kFile, .size = 3});
	manifest.new_entries.push_back(NewEntry{.path = "s", .kind = EntryKind::kFile, .source = Source::kKeep});
	const std::expected<Manifest, weld::Error> untouched =
		weld::detail::decode_manifest(weld::detail::encode_manifest(manifest));
	ASSERT_FALSE(untouched);
	EXPECT_EQ(untouched.error().code, ErrorCode::kInvalidPatch);
	manifest.new_entries.push_back(
		NewEntry{.path = "t", .kind = EntryKind::kFile, .source = Source::kOld, .from = 0, .size = 3});
	EXPECT_TRUE(weld::detail::decode_manifest(weld::detail::encode_manifest(manifest)));
}

// Permission bits come with bit 9 and Windows attribute bits with bit 13, in old and new entries alike.
TEST(TreePaths, ManifestRefusesAttributesNoSystemStated)
{
	using weld::detail::EntryKind;
	using weld::detail::Manifest;
	using weld::detail::NewEntry;
	using weld::detail::OldEntry;
	using weld::detail::Source;
	const auto decodes = [](std::uint64_t attributes, bool old_entry) {
		Manifest manifest;
		if (old_entry) {
			manifest.old_entries.push_back(OldEntry{.path = "x",
								.kind = EntryKind::kFolder,
								.attributes = attributes,
								.roles = weld::detail::kRestyled});
			manifest.new_entries.push_back(NewEntry{.path = "x", .kind = EntryKind::kFolder});
		} else {
			manifest.new_entries.push_back(NewEntry{.path = "x",
								.kind = EntryKind::kFolder,
								.attributes = attributes,
								.source = Source::kMake});
		}
		const std::expected<Manifest, weld::Error> decoded =
			weld::detail::decode_manifest(weld::detail::encode_manifest(manifest));
		return decoded ? std::optional<ErrorCode>{} : std::optional(decoded.error().code);
	};
	for (const bool old_entry : {false, true}) {
		for (const std::uint64_t good : {0x000U, 0x200U, 0x3EDU, 0x2000U, 0x3C00U}) {
			EXPECT_EQ(decodes(good, old_entry), std::nullopt) << good;
		}
		for (const std::uint64_t bad : {0x1EDU, 0x001U, 0x400U, 0x1C00U, 0x21EDU, 0x4000U}) {
			EXPECT_EQ(decodes(bad, old_entry), ErrorCode::kInvalidPatch) << bad;
		}
	}
}

// manifest_flags bits other than 0 and 1 are reserved for later readers, which makes them unsupported here.
TEST(TreePaths, ManifestFlagsAReaderDoesNotKnowAreUnsupported)
{
	weld::detail::Manifest manifest;
	manifest.times = true;
	const Bytes bytes = weld::detail::encode_manifest(manifest);
	ASSERT_EQ(bytes.front(), std::byte{1});
	ASSERT_TRUE(weld::detail::decode_manifest(bytes));
	for (const Bytes &flags : {Bytes{std::byte{5}}, Bytes{std::byte{0x81}, std::byte{0x01}}}) {
		Bytes changed = flags;
		changed.insert(changed.end(), bytes.begin() + 1, bytes.end());
		const std::expected<weld::detail::Manifest, weld::Error> decoded =
			weld::detail::decode_manifest(changed);
		ASSERT_FALSE(decoded);
		EXPECT_EQ(decoded.error().code, ErrorCode::kUnsupported);
	}
}

// What a manifest's counts, paths, link targets and holes allocate is checked against the limit before it is
// allocated: paths that share a long prefix cost a few bytes of the manifest each but their whole length in memory.
TEST(TreePaths, ManifestAllocationsStayWithinTheLimit)
{
	using weld::detail::EntryKind;
	using weld::detail::Manifest;
	using weld::detail::NewEntry;
	using weld::detail::Source;
	Manifest manifest;
	std::string folder;
	for (char c = 'a'; c <= 'k'; ++c) {
		folder += (folder.empty() ? "" : "/") + std::string(250, c);
		manifest.new_entries.push_back(
			NewEntry{.path = folder, .kind = EntryKind::kFolder, .source = Source::kMake});
	}
	for (int i = 0; i < 1000; ++i) {
		manifest.new_entries.push_back(NewEntry{.path = folder + "/" + std::to_string(10000 + i),
							.kind = EntryKind::kFolder,
							.source = Source::kMake});
	}
	std::uint64_t paths = 0;
	for (const NewEntry &entry : manifest.new_entries) {
		paths += entry.path.size();
	}
	const Bytes bytes = weld::detail::encode_manifest(manifest);
	ASSERT_LT(bytes.size() * 100, paths);
	ASSERT_TRUE(weld::detail::decode_manifest(bytes));
	const std::uint64_t entries = manifest.new_entries.size() * sizeof(NewEntry);
	const std::expected<Manifest, weld::Error> refused = weld::detail::decode_manifest(bytes, entries + paths - 1);
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kLimits);
	EXPECT_TRUE(weld::detail::decode_manifest(bytes, entries + paths));
}

// A manifest's zstd frame may state any window up to 2^31 bytes, the most libzstd decodes, whatever the manifest's
// size; a larger one is refused, as is a second frame.
TEST(TreePaths, ManifestFramesStateAWindowOfAtMostTwoGiB)
{
	const Bytes manifest = weld_test::random_bytes(5000, 31, 16);
	ZSTD_CCtx *context = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(context, ZSTD_c_contentSizeFlag, 0);
	Bytes frame(ZSTD_compressBound(manifest.size()));
	frame.resize(ZSTD_compress2(context, frame.data(), frame.size(), manifest.data(), manifest.size()));
	ZSTD_freeCCtx(context);
	ASSERT_FALSE(ZSTD_isError(frame.size()));
	ASSERT_EQ(std::to_integer<unsigned>(frame[4]) & 0x20U, 0U);
	Bytes out(manifest.size());
	for (const unsigned window_log : {31U, 32U}) {
		frame[5] = static_cast<std::byte>((window_log - 10) << 3U);
		const std::size_t made = weld::detail::zstd_decompress(out, frame);
		EXPECT_EQ(ZSTD_isError(made) == 0 && out == manifest, window_log <= 31) << window_log;
	}
	// Window log 31 with a mantissa of 1: 2^31 + 2^28 bytes.
	frame[5] = static_cast<std::byte>((21U << 3U) | 1U);
	EXPECT_TRUE(ZSTD_isError(weld::detail::zstd_decompress(out, frame)));
	frame[5] = static_cast<std::byte>(21U << 3U);
	Bytes twice = frame;
	twice.insert(twice.end(), frame.begin(), frame.end());
	Bytes both(2 * manifest.size());
	EXPECT_TRUE(ZSTD_isError(weld::detail::zstd_decompress(both, twice)));
}

// The header is read in order: a later wire version is unsupported however the patch goes on, and a tree patch cut
// short before its rules is invalid, as apply reports them for a patch of one file.
TEST(TreePaths, HeaderFaultsHaveTheirCodes)
{
	const fs::path folder =
		fs::path(testing::TempDir()) / ("weld-tree-header-" + std::to_string(std::random_device{}()));
	const auto code_of = [&](std::initializer_list<unsigned> bytes) {
		Bytes patch = weld_test::from_string("WELD");
		for (const unsigned b : bytes) {
			patch.push_back(static_cast<std::byte>(b));
		}
		write_file(folder / "p.weld", patch);
		const std::expected<weld::TreeInfo, weld::Error> info = weld::inspect_tree(folder / "p.weld");
		return info ? std::optional<ErrorCode>{} : std::optional(info.error().code);
	};
	EXPECT_EQ(code_of({2}), ErrorCode::kUnsupported);
	EXPECT_EQ(code_of({1}), ErrorCode::kInvalidPatch);
	EXPECT_EQ(code_of({1, 0x80, 0x01}), ErrorCode::kInvalidPatch);
	EXPECT_EQ(code_of({1, 0x80, 0x01, 2}), ErrorCode::kUnsupported);
	fs::remove_all(folder);
}

TEST(TreePaths, FuzzSeedsDecode)
{
	for (const fs::directory_entry &seed : fs::directory_iterator(fs::path(WELD_TEST_EXE_DIR) / "tree_manifest")) {
		const Bytes bytes = read_file(seed.path());
		const std::expected<weld::detail::Manifest, weld::Error> decoded = weld::detail::decode_manifest(bytes);
		ASSERT_TRUE(decoded) << seed.path().string() << ": " << decoded.error().detail;
		EXPECT_EQ(weld::detail::encode_manifest(*decoded), bytes) << seed.path().string();
	}
}

#ifndef _WIN32
TEST_F(Trees, NeverFollowsALinkOutOfTheTree)
{
	copy_tree(old_tree(), work());
	const fs::path outside = folder_ / "outside";
	make_folders(outside / "deep");
	write_file(outside / "deep" / "d.bin", weld_test::random_bytes(10, 1));
	const Snapshot before = snapshot(outside);
	fs::remove_all(work() / "sub");
	fs::create_directory_symlink(outside, work() / "sub");
	const std::expected<void, weld::Error> refused = weld::apply_tree(work(), patch());
	ASSERT_FALSE(refused);
	EXPECT_EQ(snapshot(outside), before);
	ASSERT_TRUE(weld::rollback_tree(work()));
	EXPECT_EQ(snapshot(outside), before);
}

TEST_F(Trees, RefusesALinkThatLeavesTheTree)
{
	fs::create_symlink("../../outside", new_tree() / "sub" / "escape");
	const std::expected<void, weld::Error> refused = weld::diff_tree(old_tree(), new_tree(), folder_ / "x.weld");
	ASSERT_FALSE(refused);
	EXPECT_EQ(refused.error().code, ErrorCode::kUnsupported);
}
#endif

} // namespace
