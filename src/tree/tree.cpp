#include "tree/tree.hpp"

#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/progress.hpp"
#include "core/varint.hpp"
#include "engine/memory_io.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"
#include "tree/manifest.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>
#include <weld/tree.hpp>

#include <zstd.h>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

namespace fs = std::filesystem;

// "WELDTREE" read as a little-endian number.
constexpr std::uint64_t kUpdateMagic = 0x4545'5254'444C'4557;
constexpr std::uint64_t kUpdateVersion = 1;
constexpr std::uint64_t kBackupFlag = 1;
constexpr std::size_t kUpdateHead = 64;
constexpr std::size_t kRecordSize = 24;
constexpr std::size_t kReadBlock = std::size_t{1} << 20;
constexpr int kManifestLevel = 19;
constexpr std::string_view kUpdatePrefix = ".weld-update-";
// The update folder's suffix while it is deleted after the update finished, and after it was rolled back.
constexpr std::string_view kDone = "-done";
constexpr std::string_view kUndone = "-undone";

// The phases an update records in its journal, in order.
enum class Phase : std::uint64_t { kNone, kStaged, kCommitting, kCommitted, kRollingBack };

#ifdef _WIN32
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif

void put64(std::vector<std::byte> &out, std::uint64_t value)
{
	for (unsigned i = 0; i < 8; ++i) {
		out.push_back(static_cast<std::byte>(value >> (8 * i)));
	}
}

std::uint64_t get64(std::span<const std::byte> in, std::size_t at) noexcept
{
	std::uint64_t value = 0;
	for (unsigned i = 0; i < 8; ++i) {
		value |= static_cast<std::uint64_t>(in[at + i]) << (8 * i);
	}
	return value;
}

std::uint64_t add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

std::string hex(std::span<const std::byte> bytes)
{
	constexpr std::string_view kDigits = "0123456789abcdef";
	std::string text;
	for (const std::byte b : bytes) {
		text += kDigits[static_cast<std::size_t>(b) >> 4U];
		text += kDigits[static_cast<std::size_t>(b) & 15U];
	}
	return text;
}

// A path of a tree, '/' between its components, as this system names it.
fs::path native_path(std::string_view relative)
{
	std::u8string text(relative.size(), u8'\0');
	std::ranges::transform(relative, text.begin(), [](char c) { return static_cast<char8_t>(c); });
	return {text};
}

std::string text_of(const fs::path &path)
{
	const std::u8string text = path.generic_u8string();
	std::string out(text.size(), '\0');
	std::ranges::transform(text, out.begin(), [](char8_t c) { return static_cast<char>(c); });
	return out;
}

Error failed(ErrorCode code, std::string_view path, std::string_view what)
{
	std::string detail(path);
	detail += ": ";
	detail += what;
	return make_error(code, 0, detail);
}

Error io_error(std::string_view what, const fs::path &path, std::error_code error) noexcept
{
	return system_error(what, path, error);
}

// What is at place, or kOther when it cannot be read.
EntryType type_of(const fs::path &place) noexcept
{
	return entry_type(place).value_or(EntryType::kOther);
}

class Steps {
public:
	explicit Steps(TreeFaults *faults) noexcept : faults_(faults) {}

	// Whether the next change to the file system may run.
	bool next() noexcept
	{
		if (faults_ == nullptr) {
			return true;
		}
		if (taken_ == faults_->steps) {
			faults_->hit = true;
			return false;
		}
		++taken_;
		return true;
	}

private:
	TreeFaults *faults_;
	std::uint64_t taken_ = 0;
};

Error crashed() noexcept
{
	return make_error(ErrorCode::kCancelled, 0, "stopped where a test asked");
}

struct Scanned {
	std::string path;
	EntryKind kind = EntryKind::kFile;
	std::uint64_t size = 0;
	std::uint64_t attributes = 0;
	std::string target;
	std::int64_t time = 0;
	std::vector<Hole> holes;
	Hash hash{};
};

// What a scan reads of each file besides its bytes.
struct ScanOptions {
	bool times = false;
	bool holes = false;
};

// Adds every entry of folder, inside the tree at root, to entries, and those of its folders, never following a link.
std::expected<void, Error> walk(const fs::path &root, const fs::path &folder, ScanOptions options,
				std::vector<Scanned> &entries)
{
	std::error_code error;
	std::vector<fs::path> places;
	for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
		places.push_back(it->path());
	}
	if (error) {
		return std::unexpected(io_error("cannot read", folder, error));
	}
	for (const fs::path &place : places) {
		Scanned entry;
		entry.path = text_of(place.lexically_relative(root));
		if (folder == root && entry.path.starts_with(kUpdatePrefix)) {
			continue;
		}
		if (const char *wrong = path_problem(entry.path, false); wrong != nullptr) {
			return std::unexpected(failed(ErrorCode::kUnsupported, entry.path, wrong));
		}
		std::expected<EntryType, Error> type = entry_type(place);
		if (!type) {
			return std::unexpected(std::move(type.error()));
		}
		if (*type == EntryType::kLink) {
			entry.kind = EntryKind::kLink;
			std::expected<std::string, Error> target = link_target(place);
			if (!target) {
				return std::unexpected(std::move(target.error()));
			}
			entry.target = std::move(*target);
			if (const char *wrong = link_problem(entry.path, entry.target); wrong != nullptr) {
				return std::unexpected(failed(ErrorCode::kUnsupported, entry.path, wrong));
			}
		} else if (*type == EntryType::kFolder) {
			entry.kind = EntryKind::kFolder;
		} else if (*type == EntryType::kFile) {
			std::expected<std::uint64_t, Error> size = file_size_at(place);
			if (!size) {
				return std::unexpected(std::move(size.error()));
			}
			entry.size = *size;
			if (options.holes) {
				std::expected<std::vector<Hole>, Error> holes = file_holes(place);
				if (!holes) {
					return std::unexpected(std::move(holes.error()));
				}
				entry.holes = std::move(*holes);
			}
			if (options.times) {
				std::expected<std::int64_t, Error> time = modified_time(place);
				if (!time) {
					return std::unexpected(std::move(time.error()));
				}
				entry.time = *time;
			}
		} else {
			return std::unexpected(failed(ErrorCode::kUnsupported, entry.path,
						      "it is neither a file, a folder nor a link"));
		}
		std::expected<std::uint64_t, Error> attributes = entry_attributes(place);
		if (!attributes) {
			return std::unexpected(std::move(attributes.error()));
		}
		entry.attributes = *attributes;
		const bool inside = entry.kind == EntryKind::kFolder;
		entries.push_back(std::move(entry));
		if (inside) {
			if (std::expected<void, Error> walked = walk(root, place, options, entries); !walked) {
				return walked;
			}
		}
	}
	return {};
}

// Every entry of the tree at root but weld's update folders, sorted by path.
std::expected<std::vector<Scanned>, Error> scan(const fs::path &root, ScanOptions options)
{
	const EntryType root_type = type_of(root);
	if (root_type != EntryType::kFolder && root_type != EntryType::kLink) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, path_text(root) + " is not a folder"));
	}
	std::vector<Scanned> entries;
	if (std::expected<void, Error> walked = walk(root, root, options, entries); !walked) {
		return std::unexpected(std::move(walked.error()));
	}
	std::ranges::sort(entries, {}, &Scanned::path);
	return entries;
}

// Reads the whole file at place, which must be a file of size bytes and no link, into out.
std::expected<void, Error> read_file(const fs::path &place, std::span<std::byte> out)
{
	if (type_of(place) != EntryType::kFile) {
		return std::unexpected(make_error(ErrorCode::kOldMismatch, 0, path_text(place) + " is not a file"));
	}
	std::expected<InputFile, Error> file = InputFile::open(place);
	if (!file) {
		return std::unexpected(std::move(file.error()));
	}
	if (file->size() != out.size()) {
		return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
						  path_text(place) + " does not have the size the patch states"));
	}
	if (!file->read(0, out)) {
		return std::unexpected(file->error());
	}
	return {};
}

Error cancelled()
{
	return make_error(ErrorCode::kCancelled, 0, "cancelled");
}

// Hashes each file of entries under root on the workers.
std::expected<void, Error> hash_files(const fs::path &root, std::span<Scanned> entries, Workers &workers,
				      const std::stop_token &stop)
{
	std::vector<std::optional<Error>> errors(entries.size());
	workers.run(entries.size(), [&](std::size_t i) {
		Scanned &entry = entries[i];
		if (entry.kind != EntryKind::kFile || stop.stop_requested()) {
			return;
		}
		try {
			std::expected<InputFile, Error> file = InputFile::open(root / native_path(entry.path));
			if (!file) {
				errors[i] = std::move(file.error());
				return;
			}
			if (file->size() != entry.size) {
				errors[i] = failed(ErrorCode::kIo, entry.path, "the file changed while it was read");
				return;
			}
			std::vector<std::byte> block(
				static_cast<std::size_t>(std::min<std::uint64_t>(kReadBlock, entry.size)));
			Hasher hasher;
			for (std::uint64_t at = 0; at < entry.size; at += block.size()) {
				const std::span<std::byte> part = std::span(block).first(static_cast<std::size_t>(
					std::min<std::uint64_t>(block.size(), entry.size - at)));
				if (!file->read(at, part)) {
					errors[i] = file->error();
					return;
				}
				hasher.update(part);
			}
			entry.hash = hasher.digest();
		} catch (...) {
			errors[i] = caught_error();
		}
	});
	if (stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	for (std::optional<Error> &error : errors) {
		if (error) {
			return std::unexpected(std::move(*error));
		}
	}
	return {};
}

// Reads the files at places into out one after another, side by side.
std::expected<void, Error> read_files(std::span<const fs::path> places, std::span<const std::uint64_t> sizes,
				      std::span<std::byte> out, Workers &workers, const std::stop_token &stop)
{
	std::vector<std::uint64_t> starts(places.size());
	std::uint64_t at = 0;
	for (std::size_t i = 0; i < places.size(); ++i) {
		starts[i] = at;
		at += sizes[i];
	}
	std::vector<std::optional<Error>> errors(places.size());
	workers.run(places.size(), [&](std::size_t i) {
		if (stop.stop_requested()) {
			return;
		}
		try {
			std::expected<void, Error> read =
				read_file(places[i], out.subspan(static_cast<std::size_t>(starts[i]),
								 static_cast<std::size_t>(sizes[i])));
			if (!read) {
				errors[i] = std::move(read.error());
			}
		} catch (...) {
			errors[i] = caught_error();
		}
	});
	if (stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	for (std::optional<Error> &error : errors) {
		if (error) {
			return std::unexpected(std::move(*error));
		}
	}
	return {};
}

std::uint64_t memory_limit(const ApplyOptions &options) noexcept
{
	return options.memory_limit != 0 ? options.memory_limit : default_apply_memory_limit();
}

// A tree patch read whole, its manifest decoded and checked against its inner patch.
struct TreePatch {
	std::vector<std::byte> bytes;
	std::vector<std::byte> manifest_bytes;
	Hash manifest_hash{};
	Manifest manifest;
	std::span<const std::byte> inner;
	PatchInfo inner_info;
};

class Bytes {
public:
	explicit Bytes(std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}

	std::optional<std::uint64_t> uleb() noexcept
	{
		return get_uleb([this]() -> std::optional<std::byte> {
			if (at_ == bytes_.size()) {
				return std::nullopt;
			}
			return bytes_[at_++];
		});
	}

	std::optional<std::span<const std::byte>> take(std::uint64_t size) noexcept
	{
		if (size > bytes_.size() - at_) {
			return std::nullopt;
		}
		const std::span<const std::byte> part = bytes_.subspan(at_, static_cast<std::size_t>(size));
		at_ += static_cast<std::size_t>(size);
		return part;
	}

	std::span<const std::byte> rest() const noexcept { return bytes_.subspan(at_); }

private:
	std::span<const std::byte> bytes_;
	std::size_t at_ = 0;
};

std::expected<TreePatch, Error> parse_tree_patch(std::vector<std::byte> bytes, std::uint64_t limit)
{
	TreePatch patch;
	patch.bytes = std::move(bytes);
	Bytes in(patch.bytes);
	const auto invalid = [](const char *what) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, 0, what));
	};
	const std::optional<std::span<const std::byte>> magic = in.take(4);
	if (!magic || !std::ranges::equal(*magic, kMagic)) {
		return invalid("the file is not a weld patch");
	}
	const std::optional<std::uint64_t> version = in.uleb();
	if (!version) {
		return invalid("the patch's header is cut short");
	}
	if (*version != 1) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, 0, "the patch has a wire version weld does not read"));
	}
	const std::optional<std::uint64_t> flags = in.uleb();
	if (!flags) {
		return invalid("the patch's header is cut short");
	}
	if ((*flags & kTreePatch) == 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0,
						  "the patch is for a file, not a tree: apply it with apply"));
	}
	const std::optional<std::uint64_t> rules = in.uleb();
	if (!rules) {
		return invalid("the tree patch's header is cut short");
	}
	if (*flags != kTreePatch || *rules != kTreeRules) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, 0, "the tree patch has flags or rules weld does not know"));
	}
	const std::optional<std::uint64_t> codec = in.uleb();
	const std::optional<std::uint64_t> frame_size = in.uleb();
	const std::optional<std::uint64_t> size = in.uleb();
	const std::optional<std::span<const std::byte>> hash = in.take(patch.manifest_hash.size());
	if (!codec || !frame_size || !size || !hash) {
		return invalid("the tree patch's header is cut short");
	}
	if (*codec > 1) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, 0, "the manifest has a codec weld does not know"));
	}
	if (*size > limit) {
		return std::unexpected(
			make_error(ErrorCode::kLimits, 0, "the manifest needs more memory than the limit allows"));
	}
	std::ranges::copy(*hash, patch.manifest_hash.begin());
	const std::optional<std::span<const std::byte>> frame = in.take(*frame_size);
	if (!frame) {
		return invalid("the tree patch ends in its manifest");
	}
	patch.manifest_bytes.resize(static_cast<std::size_t>(*size));
	if (*codec == 0) {
		if (*frame_size != *size) {
			return invalid("the manifest's frame does not hold the manifest");
		}
		std::ranges::copy(*frame, patch.manifest_bytes.begin());
	} else {
		const std::size_t made = zstd_decompress(patch.manifest_bytes, *frame);
		if (ZSTD_getErrorCode(made) == ZSTD_error_memory_allocation) {
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
		}
		if (ZSTD_isError(made) != 0 || made != patch.manifest_bytes.size() ||
		    ZSTD_findFrameCompressedSize(frame->data(), frame->size()) != frame->size()) {
			return invalid("the manifest's frame does not hold the manifest");
		}
	}
	if (hash_of(patch.manifest_bytes) != patch.manifest_hash) {
		return invalid("the manifest does not match its hash");
	}
	const std::uint64_t held = add(patch.bytes.size(), patch.manifest_bytes.size());
	std::expected<Manifest, Error> manifest =
		decode_manifest(patch.manifest_bytes, held > limit ? 0 : limit - held);
	if (!manifest) {
		return std::unexpected(std::move(manifest.error()));
	}
	patch.manifest = std::move(*manifest);
	patch.inner = in.rest();
	std::expected<PatchInfo, Error> info = weld::inspect(patch.inner);
	if (!info) {
		return std::unexpected(std::move(info.error()));
	}
	patch.inner_info = *info;
	std::uint64_t read = 0;
	for (const OldEntry &entry : patch.manifest.old_entries) {
		read = (entry.roles & kDonor) != 0 ? add(read, entry.size) : read;
	}
	std::uint64_t made = 0;
	for (const NewEntry &entry : patch.manifest.new_entries) {
		made = entry.kind == EntryKind::kFile && entry.source == Source::kMake ? add(made, entry.size) : made;
	}
	if (read != info->old_size || made != info->new_size) {
		return invalid("the inner patch does not join the files the manifest names");
	}
	return patch;
}

std::expected<TreePatch, Error> read_tree_patch(const fs::path &path, const ApplyOptions &options)
{
	std::expected<InputFile, Error> file = InputFile::open(path);
	if (!file) {
		return std::unexpected(std::move(file.error()));
	}
	if (file->size() > memory_limit(options)) {
		return std::unexpected(
			make_error(ErrorCode::kLimits, 0, "the patch needs more memory than the limit allows"));
	}
	std::vector<std::byte> bytes(static_cast<std::size_t>(file->size()));
	if (!file->read(0, bytes)) {
		return std::unexpected(file->error());
	}
	return parse_tree_patch(std::move(bytes), memory_limit(options));
}

// The options of the inner patch's apply, whose limit is what the old files it reads leave of the update's.
std::expected<ApplyOptions, Error> inner_options(const TreePatch &patch, const ApplyOptions &options)
{
	const std::uint64_t limit = memory_limit(options);
	if (patch.inner_info.old_size >= limit) {
		return std::unexpected(
			make_error(ErrorCode::kLimits, 0, "the old files need more memory than the limit allows"));
	}
	ApplyOptions inner = options;
	inner.memory_limit = limit - patch.inner_info.old_size;
	return inner;
}

TreeInfo info_of(const TreePatch &patch) noexcept
{
	TreeInfo info;
	for (const NewEntry &entry : patch.manifest.new_entries) {
		if (entry.kind == EntryKind::kFolder) {
			++info.folders;
		} else if (entry.kind == EntryKind::kLink) {
			++info.links;
		} else {
			++info.files;
			info.kept += entry.source == Source::kKeep ? 1 : 0;
			info.rebuilt += entry.source == Source::kMake ? 1 : 0;
			info.copied += entry.source == Source::kOld || entry.source == Source::kNew ? 1 : 0;
		}
	}
	for (const OldEntry &entry : patch.manifest.old_entries) {
		info.removed += (entry.roles & kRemoved) != 0 ? 1 : 0;
		info.read += (entry.roles & kDonor) != 0 ? 1 : 0;
	}
	info.patch = patch.inner_info;
	return info;
}

// Checks the manifest's paths against this system's rules, and on Windows that no two differ in case alone.
std::expected<void, Error> check_paths(const Manifest &manifest)
{
	std::vector<std::string> folded;
	for (const NewEntry &entry : manifest.new_entries) {
		if (const char *wrong = path_problem(entry.path, kWindows); wrong != nullptr) {
			return std::unexpected(failed(ErrorCode::kUnsupported, entry.path, wrong));
		}
		if (kWindows) {
			std::string lower = entry.path;
			std::ranges::transform(lower, lower.begin(), [](char c) {
				return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
			});
			folded.push_back(std::move(lower));
		}
	}
	for (const OldEntry &entry : manifest.old_entries) {
		if (const char *wrong = path_problem(entry.path, kWindows); wrong != nullptr) {
			return std::unexpected(failed(ErrorCode::kUnsupported, entry.path, wrong));
		}
	}
	std::ranges::sort(folded);
	if (std::ranges::adjacent_find(folded) != folded.end()) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, 0,
				   "the new tree has two paths that differ only in case, which Windows cannot hold"));
	}
	return {};
}

// What an update touches, from the tree's root: it never goes through a link or a junction.
class Places {
public:
	explicit Places(fs::path root) : root_(std::move(root)) {}

	const fs::path &root() const noexcept { return root_; }

	// The place of relative, every folder on the way to it that is there checked to be a folder of the tree and no
	// link. A folder that is not there yet redirects nowhere; making it, or anything in it, needs its own check.
	std::expected<fs::path, Error> at(std::string_view relative)
	{
		for (std::size_t slash = relative.find('/'); slash != std::string_view::npos;
		     slash = relative.find('/', slash + 1)) {
			const std::string_view way = relative.substr(0, slash);
			if (checked_.contains(way)) {
				continue;
			}
			const fs::path place = root_ / native_path(way);
			const EntryType type = type_of(place);
			if (type == EntryType::kNone) {
				break;
			}
			if (type != EntryType::kFolder) {
				return std::unexpected(failed(ErrorCode::kUnsupported, way,
							      "it is not a folder of the tree, or it is a link"));
			}
			checked_.emplace(way);
		}
		return root_ / native_path(relative);
	}

	void forget(std::string_view relative) { checked_.erase(std::string(relative)); }

private:
	fs::path root_;
	std::set<std::string, std::less<>> checked_;
};

bool present(const fs::path &place) noexcept
{
	return type_of(place) != EntryType::kNone;
}

// Removing a folder removes nothing it holds, so an update refuses to start while a folder it removes holds an entry
// it does not remove.
std::expected<void, Error> check_removed_folders(const Manifest &manifest, Places &places)
{
	const std::span<const OldEntry> olds = manifest.old_entries;
	for (const OldEntry &folder : olds) {
		if (folder.kind != EntryKind::kFolder || (folder.roles & kRemoved) == 0) {
			continue;
		}
		std::expected<fs::path, Error> place = places.at(folder.path);
		if (!place) {
			return std::unexpected(std::move(place.error()));
		}
		if (type_of(*place) != EntryType::kFolder) {
			continue;
		}
		std::error_code error;
		for (fs::directory_iterator it(*place, error), end; !error && it != end; it.increment(error)) {
			const std::string child = folder.path + "/" + text_of(it->path().filename());
			const auto listed =
				std::ranges::lower_bound(olds, std::string_view(child), {},
							 [](const OldEntry &e) { return std::string_view(e.path); });
			if (listed == olds.end() || listed->path != child || (listed->roles & kRemoved) == 0) {
				return std::unexpected(
					failed(ErrorCode::kOldMismatch, child,
					       "it is inside a folder the update removes, which leaves it"));
			}
		}
		if (error) {
			return std::unexpected(system_error("cannot list", *place, error));
		}
	}
	return {};
}

// Deletes place and, when it is a folder, all it holds, never following a link.
std::expected<void, Error> remove_tree(const fs::path &place)
{
	if (type_of(place) == EntryType::kFolder) {
		std::error_code error;
		std::vector<fs::path> inside;
		for (fs::directory_iterator it(place, error), end; !error && it != end; it.increment(error)) {
			inside.push_back(it->path());
		}
		if (error) {
			return std::unexpected(io_error("cannot delete", place, error));
		}
		for (const fs::path &entry : inside) {
			if (std::expected<void, Error> removed = remove_tree(entry); !removed) {
				return removed;
			}
		}
	}
	return remove_entry(place);
}

// An update of a tree in progress: its folder, the manifest it began with, and its journal.
class Update {
public:
	Update(const fs::path &tree, const TreeOptions &options, TreeFaults *faults)
		: places_(tree), flush_(options.flush), backup_(options.backup), steps_(faults)
	{
	}

	// Finds the update folder of the tree, deleting those left half deleted; finished() then says whether one of them
	// was the folder of the update of the manifest with hash wanted, which finished. Returns whether there is one, with
	// its manifest and phase loaded; an update folder that does not hold its manifest whole is deleted, since nothing
	// in the tree has changed then.
	std::expected<bool, Error> find(const Hash *wanted = nullptr)
	{
		std::error_code error;
		std::vector<fs::path> found;
		for (fs::directory_iterator it(places_.root(), error), end; !error && it != end; it.increment(error)) {
			const std::string name = text_of(it->path().filename());
			if (!name.starts_with(kUpdatePrefix)) {
				continue;
			}
			if (name.ends_with(kDone) || name.ends_with(kUndone)) {
				finished_ = finished_ ||
					    (wanted != nullptr && name == folder_name(*wanted) + std::string(kDone));
				if (std::expected<void, Error> removed = remove_all(it->path()); !removed) {
					return std::unexpected(std::move(removed.error()));
				}
				continue;
			}
			found.push_back(it->path());
		}
		if (error) {
			return std::unexpected(io_error("cannot read", places_.root(), error));
		}
		if (found.empty()) {
			return false;
		}
		if (found.size() > 1) {
			return std::unexpected(
				make_error(ErrorCode::kExists, 0,
					   path_text(places_.root()) + " holds more than one unfinished update"));
		}
		folder_ = found.front();
		std::expected<bool, Error> loaded = load();
		if (!loaded) {
			return std::unexpected(std::move(loaded.error()));
		}
		if (!*loaded) {
			if (std::expected<void, Error> removed = remove_all(folder_); !removed) {
				return std::unexpected(std::move(removed.error()));
			}
			folder_.clear();
			return false;
		}
		return true;
	}

	const Hash &manifest_hash() const noexcept { return manifest_hash_; }
	bool finished() const noexcept { return finished_; }
	bool backed_up() const noexcept { return backup_; }
	Phase phase() const noexcept { return phase_; }
	const Manifest &manifest() const noexcept { return manifest_; }

	// Makes the update folder and writes the manifest into it.
	std::expected<void, Error> begin(const TreePatch &patch)
	{
		folder_ = places_.root() / native_path(folder_name(patch.manifest_hash));
		manifest_ = patch.manifest;
		manifest_hash_ = patch.manifest_hash;
		std::vector<std::byte> head;
		put64(head, kUpdateMagic);
		put64(head, kUpdateVersion);
		put64(head, backup_ ? kBackupFlag : 0);
		put64(head, patch.manifest_bytes.size());
		head.insert(head.end(), patch.manifest_hash.begin(), patch.manifest_hash.end());
		head.insert(head.end(), patch.manifest_bytes.begin(), patch.manifest_bytes.end());
		if (std::expected<void, Error> made = make_folder(folder_); !made) {
			return made;
		}
		return write_file(folder_ / "manifest", head);
	}

	std::expected<void, Error> record(Phase phase)
	{
		std::vector<std::byte> record;
		put64(record, static_cast<std::uint64_t>(phase));
		const ChunkHash check = chunk_hash(static_cast<std::uint64_t>(phase), manifest_hash_);
		record.insert(record.end(), check.begin(), check.end());
		std::expected<UpdateFile, Error> journal = UpdateFile::open(folder_ / "journal", true);
		if (!journal) {
			return std::unexpected(std::move(journal.error()));
		}
		const std::uint64_t at = journal->size() - (journal->size() % kRecordSize);
		if (!steps_.next()) {
			static_cast<void>(journal->write(at, std::span(record).first(record.size() / 2)));
			return std::unexpected(crashed());
		}
		if (!journal->write(at, record)) {
			return std::unexpected(journal->error("write"));
		}
		if (flush_) {
			if (!steps_.next()) {
				return std::unexpected(crashed());
			}
			if (!journal->sync()) {
				return std::unexpected(journal->error("flush"));
			}
		}
		phase_ = phase;
		return {};
	}

	std::expected<void, Error> stage(const TreePatch &patch, const ApplyOptions &options, Workers &workers)
	{
		const fs::path stage = stage_folder();
		if (present(stage)) {
			if (std::expected<void, Error> removed = remove_all(stage); !removed) {
				return removed;
			}
		}
		if (std::expected<void, Error> made = make_folder(stage); !made) {
			return made;
		}
		const Manifest &manifest = patch.manifest;
		std::vector<fs::path> donors;
		std::vector<std::uint64_t> sizes;
		for (const OldEntry &entry : manifest.old_entries) {
			if ((entry.roles & kDonor) != 0) {
				std::expected<fs::path, Error> place = places_.at(entry.path);
				if (!place) {
					return std::unexpected(std::move(place.error()));
				}
				donors.push_back(std::move(*place));
				sizes.push_back(entry.size);
			}
		}
		const std::expected<ApplyOptions, Error> inner = inner_options(patch, options);
		if (!inner) {
			return std::unexpected(inner.error());
		}
		std::vector<std::byte> old_files(static_cast<std::size_t>(patch.inner_info.old_size));
		if (std::expected<void, Error> read = read_files(donors, sizes, old_files, workers, options.stop);
		    !read) {
			return read;
		}
		std::expected<std::vector<std::byte>, Error> new_files = weld::apply(old_files, patch.inner, *inner);
		if (!new_files) {
			return std::unexpected(std::move(new_files.error()));
		}
		old_files = {};
		const auto staged_file = [](const NewEntry &entry) {
			return entry.kind == EntryKind::kFile && entry.source != Source::kKeep;
		};
		const auto files = static_cast<std::uint64_t>(std::ranges::count_if(manifest.new_entries, staged_file));
		std::uint64_t staged_files = 0;
		report(options.progress, weld::Phase::kStage, 0, files);
		std::uint64_t made = 0;
		std::vector<std::byte> copies;
		for (std::size_t i = 0; i < manifest.new_entries.size(); ++i) {
			const NewEntry &entry = manifest.new_entries[i];
			if (!staged_file(entry)) {
				continue;
			}
			if (options.stop.stop_requested()) {
				return std::unexpected(cancelled());
			}
			std::vector<std::byte> bytes;
			std::span<const std::byte> content;
			if (entry.source == Source::kMake) {
				content = std::span(*new_files)
						  .subspan(static_cast<std::size_t>(made),
							   static_cast<std::size_t>(entry.size));
				made += entry.size;
			} else {
				std::expected<fs::path, Error> source = copy_source(manifest, entry);
				if (!source) {
					return std::unexpected(std::move(source.error()));
				}
				bytes.resize(static_cast<std::size_t>(entry.size));
				if (std::expected<void, Error> read = read_file(*source, bytes); !read) {
					return read;
				}
				content = bytes;
				if (entry.source == Source::kOld && options.verify_old) {
					const Hash hash = hash_of(bytes, &workers);
					copies.insert(copies.end(), hash.begin(), hash.end());
				}
			}
			const fs::path staged = stage / std::to_string(i);
			if (std::expected<void, Error> written = write_file(staged, content); !written) {
				return written;
			}
			if (std::expected<void, Error> punched = punch(staged, entry, content); !punched) {
				return punched;
			}
			if (std::expected<void, Error> styled = style(staged, entry); !styled) {
				return styled;
			}
			report(options.progress, weld::Phase::kStage, ++staged_files, files);
		}
		if (options.verify_old && hash_of(copies) != manifest.copies) {
			return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
							  "an old file the update copies does not match the patch"));
		}
		if (std::expected<void, Error> synced = sync(stage); !synced) {
			return synced;
		}
		return record(Phase::kStaged);
	}

	std::expected<void, Error> commit(const ProgressCallback &progress)
	{
		const std::span<const OldEntry> olds = manifest_.old_entries;
		const std::span<const NewEntry> news = manifest_.new_entries;
		const auto steps = static_cast<std::uint64_t>(
			std::ranges::count_if(olds, [](const OldEntry &old) { return (old.roles & kRemoved) != 0; }) +
			std::ranges::count_if(news,
					      [](const NewEntry &entry) { return entry.source != Source::kKeep; }));
		std::uint64_t done = 0;
		std::set<fs::path> touched;
		for (const OldEntry &old : std::views::reverse(olds)) {
			if ((old.roles & kRemoved) == 0) {
				continue;
			}
			report(progress, weld::Phase::kCommit, done++, steps);
			std::expected<fs::path, Error> place = places_.at(old.path);
			if (!place) {
				return std::unexpected(std::move(place.error()));
			}
			if (!present(*place) || placed(old.path, *place)) {
				continue;
			}
			if (std::expected<void, Error> checked = check_kind(*place, old); !checked) {
				return checked;
			}
			touched.insert(place->parent_path());
			if (old.kind == EntryKind::kFolder) {
				places_.forget(old.path);
				if (std::expected<void, Error> removed = remove(*place, old.path); !removed) {
					return removed;
				}
			} else if (backup_) {
				const fs::path kept = backup_folder() / native_path(old.path);
				if (std::expected<void, Error> made = make_folders(kept.parent_path()); !made) {
					return made;
				}
				if (std::expected<void, Error> moved = rename(*place, kept); !moved) {
					return moved;
				}
			} else if (std::expected<void, Error> removed = remove(*place, old.path); !removed) {
				return removed;
			}
		}
		for (std::size_t i = 0; i < news.size(); ++i) {
			const NewEntry &entry = news[i];
			if (entry.source == Source::kKeep) {
				continue;
			}
			report(progress, weld::Phase::kCommit, done++, steps);
			std::expected<fs::path, Error> place = places_.at(entry.path);
			if (!place) {
				return std::unexpected(std::move(place.error()));
			}
			touched.insert(place->parent_path());
			std::expected<void, Error> placed;
			if (entry.kind == EntryKind::kFolder) {
				placed = make_new_folder(*place, entry);
			} else if (entry.kind == EntryKind::kLink) {
				placed = make_link(*place, entry);
			} else {
				placed = place_file(*place, entry, i);
			}
			if (!placed) {
				return placed;
			}
		}
		for (const OldEntry &entry : olds) {
			if ((entry.roles & kRestyled) != 0) {
				const NewEntry *now = find_new(entry.path);
				std::expected<fs::path, Error> place = places_.at(entry.path);
				if (!place) {
					return std::unexpected(std::move(place.error()));
				}
				if (std::expected<void, Error> styled = set_attributes(*place, now->attributes);
				    !styled) {
					return styled;
				}
			}
		}
		for (const fs::path &folder : touched) {
			// A folder the update removed has nothing left to flush.
			if (!present(folder)) {
				continue;
			}
			if (std::expected<void, Error> synced = sync(folder); !synced) {
				return synced;
			}
		}
		report(progress, weld::Phase::kCommit, steps, steps);
		return record(Phase::kCommitted);
	}

	std::expected<void, Error> undo()
	{
		const std::span<const OldEntry> olds = manifest_.old_entries;
		const std::span<const NewEntry> news = manifest_.new_entries;
		for (const OldEntry &entry : olds) {
			if ((entry.roles & kRestyled) != 0) {
				std::expected<fs::path, Error> place = places_.at(entry.path);
				if (!place) {
					return std::unexpected(std::move(place.error()));
				}
				if (std::expected<void, Error> styled = set_attributes(*place, entry.attributes);
				    !styled) {
					return styled;
				}
			}
		}
		for (std::size_t i = news.size(); i-- != 0;) {
			const NewEntry &entry = news[i];
			if (entry.source == Source::kKeep) {
				continue;
			}
			std::expected<fs::path, Error> place = places_.at(entry.path);
			// What cannot lie under a folder of the tree was not placed there.
			if (!place) {
				continue;
			}
			if (!present(*place) ||
			    (entry.kind == EntryKind::kFile && present(stage_folder() / std::to_string(i))) ||
			    !holds_new(*place, entry.path)) {
				continue;
			}
			if (entry.kind == EntryKind::kFolder) {
				places_.forget(entry.path);
			}
			if (std::expected<void, Error> removed = remove(*place, entry.path); !removed) {
				return removed;
			}
		}
		for (const OldEntry &entry : olds) {
			if ((entry.roles & kRemoved) == 0) {
				continue;
			}
			std::expected<fs::path, Error> place = places_.at(entry.path);
			if (!place) {
				return std::unexpected(std::move(place.error()));
			}
			if (entry.kind == EntryKind::kFolder) {
				if (!present(*place)) {
					if (std::expected<void, Error> made = make_folder(*place); !made) {
						return made;
					}
					if (std::expected<void, Error> styled =
						    set_attributes(*place, entry.attributes);
					    !styled) {
						return styled;
					}
				}
				continue;
			}
			const fs::path kept = backup_folder() / native_path(entry.path);
			if (present(kept)) {
				if (std::expected<void, Error> moved = rename(kept, *place); !moved) {
					return moved;
				}
			}
		}
		return {};
	}

	// Deletes the update folder: renamed first, so that a crash cannot leave a folder that looks like an update, to a
	// name that says whether the update finished.
	std::expected<void, Error> discard(std::string_view suffix)
	{
		fs::path done = folder_;
		done += native_path(suffix);
		if (present(done)) {
			if (std::expected<void, Error> removed = remove_all(done); !removed) {
				return removed;
			}
		}
		if (std::expected<void, Error> moved = rename(folder_, done); !moved) {
			return moved;
		}
		if (std::expected<void, Error> synced = sync(places_.root()); !synced) {
			return synced;
		}
		return remove_all(done);
	}

	std::expected<void, Error> finish()
	{
		if (present(stage_folder())) {
			if (std::expected<void, Error> removed = remove_all(stage_folder()); !removed) {
				return removed;
			}
		}
		return backup_ ? std::expected<void, Error>{} : discard(kDone);
	}

private:
	static std::string folder_name(const Hash &manifest_hash)
	{
		return std::string(kUpdatePrefix) + hex(std::span(manifest_hash).first(8));
	}

	fs::path stage_folder() const { return folder_ / "stage"; }
	fs::path backup_folder() const { return folder_ / "backup"; }

	std::expected<bool, Error> load()
	{
		std::expected<InputFile, Error> file = InputFile::open(folder_ / "manifest");
		if (!file || file->size() < kUpdateHead) {
			return false;
		}
		std::vector<std::byte> bytes(static_cast<std::size_t>(file->size()));
		if (!file->read(0, bytes)) {
			return std::unexpected(file->error());
		}
		if (get64(bytes, 0) != kUpdateMagic || get64(bytes, 8) != kUpdateVersion ||
		    get64(bytes, 24) != bytes.size() - kUpdateHead) {
			return false;
		}
		std::ranges::copy(std::span(bytes).subspan(32, manifest_hash_.size()), manifest_hash_.begin());
		const std::span<const std::byte> manifest = std::span(bytes).subspan(kUpdateHead);
		if (hash_of(manifest) != manifest_hash_ || text_of(folder_.filename()) != folder_name(manifest_hash_)) {
			return false;
		}
		std::expected<Manifest, Error> decoded = decode_manifest(manifest);
		if (!decoded) {
			return false;
		}
		manifest_ = std::move(*decoded);
		backup_ = (get64(bytes, 16) & kBackupFlag) != 0;
		std::expected<InputFile, Error> journal = InputFile::open(folder_ / "journal");
		if (!journal) {
			return true;
		}
		std::array<std::byte, kRecordSize> record{};
		for (std::uint64_t at = 0; at + kRecordSize <= journal->size(); at += kRecordSize) {
			if (!journal->read(at, record)) {
				return std::unexpected(journal->error());
			}
			const std::uint64_t phase = get64(record, 0);
			const ChunkHash check = chunk_hash(phase, manifest_hash_);
			if (!std::ranges::equal(check, std::span(record).subspan(8)) ||
			    phase <= static_cast<std::uint64_t>(phase_) ||
			    phase > static_cast<std::uint64_t>(Phase::kRollingBack)) {
				break;
			}
			phase_ = static_cast<Phase>(phase);
		}
		return true;
	}

	std::expected<fs::path, Error> copy_source(const Manifest &manifest, const NewEntry &entry)
	{
		if (entry.source == Source::kOld) {
			return places_.at(manifest.old_entries[entry.from].path);
		}
		const NewEntry &from = manifest.new_entries[entry.from];
		if (from.source == Source::kKeep) {
			return places_.at(from.path);
		}
		return stage_folder() / std::to_string(entry.from);
	}

	const NewEntry *find_new(std::string_view path) const noexcept
	{
		const auto it = std::ranges::lower_bound(manifest_.new_entries, path, {},
							 [](const NewEntry &e) { return std::string_view(e.path); });
		return it != manifest_.new_entries.end() && it->path == path ? &*it : nullptr;
	}

	const OldEntry *removed_old(std::string_view path) const noexcept
	{
		const auto it = std::ranges::lower_bound(manifest_.old_entries, path, {},
							 [](const OldEntry &e) { return std::string_view(e.path); });
		return it != manifest_.old_entries.end() && it->path == path && (it->roles & kRemoved) != 0 ? &*it
													    : nullptr;
	}

	// Whether the new entry at path, if there is one that is not kept, is in place already: a file whose staged copy
	// is gone, a folder, or a link to its target.
	bool placed(std::string_view path, const fs::path &place) const
	{
		const NewEntry *entry = find_new(path);
		if (entry == nullptr || entry->source == Source::kKeep) {
			return false;
		}
		if (entry->kind == EntryKind::kFile) {
			const auto index = static_cast<std::size_t>(entry - manifest_.new_entries.data());
			return !present(stage_folder() / std::to_string(index));
		}
		if (entry->kind == EntryKind::kFolder) {
			return type_of(place) == EntryType::kFolder;
		}
		return type_of(place) == EntryType::kLink &&
		       link_target(place).value_or(std::string()) == entry->target;
	}

	// Whether the entry at place, at path, is the new one rather than an old entry the update has not moved away yet:
	// there was none, the old one is in the backup, or it was a folder and place now holds something else.
	bool holds_new(const fs::path &place, std::string_view path) const
	{
		const OldEntry *old = removed_old(path);
		if (old == nullptr) {
			return true;
		}
		if (old->kind == EntryKind::kFolder) {
			return type_of(place) != EntryType::kFolder;
		}
		return present(backup_folder() / native_path(path));
	}

	static std::expected<void, Error> check_kind(const fs::path &place, const OldEntry &entry)
	{
		EntryType expected = EntryType::kFile;
		if (entry.kind == EntryKind::kFolder) {
			expected = EntryType::kFolder;
		} else if (entry.kind == EntryKind::kLink) {
			expected = EntryType::kLink;
		}
		if (type_of(place) != expected) {
			return std::unexpected(
				failed(ErrorCode::kOldMismatch, entry.path, "it is not what the patch removes"));
		}
		return {};
	}

	std::expected<void, Error> make_new_folder(const fs::path &place, const NewEntry &entry)
	{
		if (!present(place)) {
			if (std::expected<void, Error> made = make_folder(place); !made) {
				return made;
			}
		}
		return set_attributes(place, entry.attributes);
	}

	std::expected<void, Error> make_link(const fs::path &place, const NewEntry &entry)
	{
		if (present(place)) {
			if (type_of(place) == EntryType::kLink &&
			    link_target(place).value_or(std::string()) == entry.target) {
				return {};
			}
			return std::unexpected(
				failed(ErrorCode::kExists, entry.path, "something is in the way of the new link"));
		}
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		const bool folder = kWindows &&
				    type_of(place.parent_path() / native_path(entry.target)) == EntryType::kFolder;
		return weld::detail::make_link(place, entry.target, folder);
	}

	std::expected<void, Error> place_file(const fs::path &place, const NewEntry &entry, std::size_t index)
	{
		const fs::path staged = stage_folder() / std::to_string(index);
		if (present(staged)) {
			return rename(staged, place);
		}
		if (present(place)) {
			return {};
		}
		return std::unexpected(failed(ErrorCode::kIo, entry.path, "its staged copy is missing"));
	}

	// Makes the holes the manifest states for a staged file, once its bytes there are seen to be zeros.
	std::expected<void, Error> punch(const fs::path &staged, const NewEntry &entry,
					 std::span<const std::byte> content)
	{
		if (entry.holes.empty()) {
			return {};
		}
		for (const Hole &hole : entry.holes) {
			const std::span<const std::byte> bytes = content.subspan(static_cast<std::size_t>(hole.offset),
										 static_cast<std::size_t>(hole.length));
			if (!std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{0}; })) {
				return std::unexpected(failed(ErrorCode::kInvalidPatch, entry.path,
							      "a hole the patch states holds data"));
			}
		}
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		return punch_holes(staged, entry.holes);
	}

	std::expected<void, Error> style(const fs::path &place, const NewEntry &entry)
	{
		if (std::expected<void, Error> styled = set_attributes(place, entry.attributes); !styled) {
			return styled;
		}
		if (manifest_.times) {
			if (!steps_.next()) {
				return std::unexpected(crashed());
			}
			if (std::expected<void, Error> set = set_modified_time(place, entry.time); !set) {
				return set;
			}
		}
		return {};
	}

	std::expected<void, Error> set_attributes(const fs::path &place, std::uint64_t attributes)
	{
		if ((attributes & (kWindows ? kWindowsStated : kPermissionsStated)) == 0) {
			return {};
		}
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		return set_entry_attributes(place, attributes);
	}

	std::expected<void, Error> write_file(const fs::path &place, std::span<const std::byte> bytes)
	{
		std::expected<UpdateFile, Error> file = UpdateFile::open(place, true);
		if (!file) {
			return std::unexpected(std::move(file.error()));
		}
		if (!steps_.next()) {
			static_cast<void>(file->write(0, bytes.first(bytes.size() / 2)));
			return std::unexpected(crashed());
		}
		if (!file->resize(0) || !file->write(0, bytes)) {
			return std::unexpected(file->error("write"));
		}
		if (flush_) {
			if (!steps_.next()) {
				return std::unexpected(crashed());
			}
			if (!file->sync()) {
				return std::unexpected(file->error("flush"));
			}
		}
		return {};
	}

	std::expected<void, Error> make_folder(const fs::path &place)
	{
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		std::error_code error;
		fs::create_directory(place, error);
		if (error) {
			return std::unexpected(io_error("cannot make the folder", place, error));
		}
		return {};
	}

	std::expected<void, Error> make_folders(const fs::path &place)
	{
		std::vector<fs::path> missing;
		for (fs::path at = place; !present(at); at = at.parent_path()) {
			missing.push_back(at);
		}
		for (const fs::path &folder : std::views::reverse(missing)) {
			if (std::expected<void, Error> made = make_folder(folder); !made) {
				return made;
			}
		}
		return {};
	}

	std::expected<void, Error> rename(const fs::path &from, const fs::path &to)
	{
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		return rename_entry(from, to, flush_);
	}

	std::expected<void, Error> remove(const fs::path &place, std::string_view relative)
	{
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		std::expected<void, Error> removed = remove_entry(place);
		if (!removed) {
			return std::unexpected(failed(ErrorCode::kIo, relative, removed.error().detail));
		}
		return {};
	}

	// Deletes a folder and all it holds, read-only entries too, never following a link.
	std::expected<void, Error> remove_all(const fs::path &place)
	{
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		return remove_tree(place);
	}

	std::expected<void, Error> sync(const fs::path &folder)
	{
		if (!flush_) {
			return {};
		}
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		return sync_folder(folder);
	}

	Places places_;
	bool flush_;
	bool backup_;
	Steps steps_;
	fs::path folder_;
	Manifest manifest_;
	Hash manifest_hash_{};
	Phase phase_ = Phase::kNone;
	bool finished_ = false;
};

std::expected<void, Error> run_apply(const fs::path &tree, const fs::path &patch_path, const ApplyOptions &options,
				     const TreeOptions &tree_options, TreeFaults *faults)
{
	if (options.threads < 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
	}
	const EntryType root = type_of(tree);
	if (root != EntryType::kFolder && root != EntryType::kLink) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, path_text(tree) + " is not a folder"));
	}
	std::expected<TreePatch, Error> patch = read_tree_patch(patch_path, options);
	if (!patch) {
		return std::unexpected(std::move(patch.error()));
	}
	if (std::expected<void, Error> checked = check_paths(patch->manifest); !checked) {
		return checked;
	}
	Update update(tree, tree_options, faults);
	std::expected<bool, Error> found = update.find(&patch->manifest_hash);
	if (!found) {
		return std::unexpected(std::move(found.error()));
	}
	if (!*found && update.finished()) {
		return {};
	}
	if (*found && update.manifest_hash() != patch->manifest_hash) {
		return std::unexpected(make_error(ErrorCode::kExists, 0,
						  path_text(tree) +
							  " has an unfinished or backed-up update from another patch: "
							  "finish it, roll it back or delete its folder"));
	}
	if (*found && update.phase() == Phase::kRollingBack) {
		return std::unexpected(
			make_error(ErrorCode::kExists, 0,
				   path_text(tree) + " is being rolled back: finish that with rollback_tree"));
	}
	if (!*found) {
		Places places(tree);
		if (std::expected<void, Error> checked = check_removed_folders(patch->manifest, places); !checked) {
			return checked;
		}
		if (std::expected<void, Error> begun = update.begin(*patch); !begun) {
			return begun;
		}
	}
	Workers workers(thread_count(options.threads));
	if (update.phase() < Phase::kStaged) {
		if (std::expected<void, Error> staged = update.stage(*patch, options, workers); !staged) {
			return staged;
		}
	}
	if (update.phase() < Phase::kCommitting) {
		if (std::expected<void, Error> recorded = update.record(Phase::kCommitting); !recorded) {
			return recorded;
		}
	}
	if (update.phase() < Phase::kCommitted) {
		if (std::expected<void, Error> committed = update.commit(options.progress); !committed) {
			return committed;
		}
	}
	return update.finish();
}

std::expected<void, Error> run_rollback(const fs::path &tree, const TreeOptions &tree_options, TreeFaults *faults)
{
	Update update(tree, tree_options, faults);
	std::expected<bool, Error> found = update.find();
	if (!found) {
		return std::unexpected(std::move(found.error()));
	}
	if (!*found) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, path_text(tree) + " has no update to roll back"));
	}
	if (update.phase() >= Phase::kCommitting && !update.backed_up()) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, 0,
						  "the update kept no backup, so it can only be finished: apply the "
						  "same patch again"));
	}
	if (update.phase() >= Phase::kCommitting) {
		if (update.phase() < Phase::kRollingBack) {
			if (std::expected<void, Error> recorded = update.record(Phase::kRollingBack); !recorded) {
				return recorded;
			}
		}
		if (std::expected<void, Error> undone = update.undo(); !undone) {
			return undone;
		}
	}
	return update.discard(kUndone);
}

// Reads the old entries' files the inner patch reads, applies it and checks the copies and the entries the update
// removes or keeps, writing nothing.
std::expected<void, Error> check_old_tree(const TreePatch &patch, const fs::path &tree, const ApplyOptions &options)
{
	Places places(tree);
	Workers workers(thread_count(options.threads));
	const Manifest &manifest = patch.manifest;
	std::vector<fs::path> donors;
	std::vector<std::uint64_t> sizes;
	for (const OldEntry &entry : manifest.old_entries) {
		std::expected<fs::path, Error> place = places.at(entry.path);
		if (!place) {
			return std::unexpected(std::move(place.error()));
		}
		if (!present(*place)) {
			return std::unexpected(
				failed(ErrorCode::kOldMismatch, entry.path, "it is not in the old tree"));
		}
		if ((entry.roles & kDonor) != 0) {
			donors.push_back(std::move(*place));
			sizes.push_back(entry.size);
		}
	}
	if (std::expected<void, Error> checked = check_removed_folders(manifest, places); !checked) {
		return checked;
	}
	std::expected<ApplyOptions, Error> inner = inner_options(patch, options);
	if (!inner) {
		return std::unexpected(std::move(inner.error()));
	}
	inner->verify_old = true;
	std::vector<std::byte> old_files(static_cast<std::size_t>(patch.inner_info.old_size));
	if (std::expected<void, Error> read = read_files(donors, sizes, old_files, workers, options.stop); !read) {
		return read;
	}
	if (std::expected<std::vector<std::byte>, Error> applied = weld::apply(old_files, patch.inner, *inner);
	    !applied) {
		return std::unexpected(std::move(applied.error()));
	}
	std::vector<std::byte> copies;
	for (const NewEntry &entry : manifest.new_entries) {
		if (entry.source != Source::kKeep && entry.source != Source::kOld) {
			continue;
		}
		std::expected<fs::path, Error> place =
			places.at(entry.source == Source::kOld ? manifest.old_entries[entry.from].path : entry.path);
		if (!place) {
			return std::unexpected(std::move(place.error()));
		}
		if (entry.source == Source::kOld) {
			std::vector<std::byte> bytes(static_cast<std::size_t>(entry.size));
			if (std::expected<void, Error> read = read_file(*place, bytes); !read) {
				return read;
			}
			const Hash hash = hash_of(bytes, &workers);
			copies.insert(copies.end(), hash.begin(), hash.end());
		} else if (!present(*place)) {
			return std::unexpected(
				failed(ErrorCode::kOldMismatch, entry.path, "it is not in the old tree"));
		}
	}
	if (hash_of(copies) != manifest.copies) {
		return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
						  "an old file the update copies does not match the patch"));
	}
	return {};
}

std::expected<void, Error> run_diff(const fs::path &old_tree, const fs::path &new_tree, const fs::path &patch_path,
				    const DiffOptions &options, const TreeOptions &tree_options)
{
	if (options.threads < 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
	}
	Workers workers(thread_count(options.threads));
	std::expected<std::vector<Scanned>, Error> olds = scan(old_tree, {});
	if (!olds) {
		return std::unexpected(std::move(olds.error()));
	}
	std::expected<std::vector<Scanned>, Error> news = scan(new_tree, {.times = tree_options.times, .holes = true});
	if (!news) {
		return std::unexpected(std::move(news.error()));
	}
	const std::uint64_t scanned = olds->size() + news->size();
	report(options.progress, weld::Phase::kScan, 0, scanned);
	if (std::expected<void, Error> hashed = hash_files(old_tree, *olds, workers, options.stop); !hashed) {
		return hashed;
	}
	report(options.progress, weld::Phase::kScan, olds->size(), scanned);
	if (std::expected<void, Error> hashed = hash_files(new_tree, *news, workers, options.stop); !hashed) {
		return hashed;
	}
	report(options.progress, weld::Phase::kScan, scanned, scanned);
	const auto at = [](std::span<const Scanned> entries, std::string_view path) -> std::optional<std::size_t> {
		const auto it = std::ranges::lower_bound(entries, path, {},
							 [](const Scanned &e) { return std::string_view(e.path); });
		if (it == entries.end() || it->path != path) {
			return std::nullopt;
		}
		return static_cast<std::size_t>(it - entries.begin());
	};
	std::map<Hash, std::size_t> old_by_hash;
	for (std::size_t k = 0; k < olds->size(); ++k) {
		if ((*olds)[k].kind == EntryKind::kFile) {
			old_by_hash.emplace((*olds)[k].hash, k);
		}
	}
	Manifest manifest;
	manifest.times = tree_options.times;
	manifest.new_entries.resize(news->size());
	std::vector<std::uint64_t> roles(olds->size());
	std::vector<bool> copied(olds->size());
	std::map<Hash, std::size_t> new_by_hash;
	for (std::size_t i = 0; i < news->size(); ++i) {
		const Scanned &now = (*news)[i];
		NewEntry &entry = manifest.new_entries[i];
		entry.path = now.path;
		entry.kind = now.kind;
		entry.attributes = now.attributes;
		const std::optional<std::size_t> before = at(*olds, now.path);
		const Scanned *old = before ? &(*olds)[*before] : nullptr;
		const bool same_kind = old != nullptr && old->kind == now.kind;
		if (now.kind == EntryKind::kFolder) {
			entry.source = same_kind ? Source::kKeep : Source::kMake;
		} else if (now.kind == EntryKind::kLink) {
			entry.source = same_kind && old->target == now.target ? Source::kKeep : Source::kMake;
			entry.target = entry.source == Source::kMake ? now.target : std::string();
		} else {
			entry.size = now.size;
			entry.time = now.time;
			entry.holes = now.holes;
			if (same_kind && old->hash == now.hash) {
				entry.source = Source::kKeep;
			} else if (const auto found = old_by_hash.find(now.hash); found != old_by_hash.end()) {
				entry.source = Source::kOld;
				entry.from = found->second;
				copied[found->second] = true;
			} else if (const auto twin = new_by_hash.find(now.hash); twin != new_by_hash.end()) {
				entry.source = Source::kNew;
				entry.from = twin->second;
			} else {
				entry.source = Source::kMake;
			}
			new_by_hash.emplace(now.hash, i);
			if (entry.source == Source::kKeep) {
				entry.holes.clear();
			}
			manifest.holes = manifest.holes || !entry.holes.empty();
		}
		if (before && entry.source == Source::kKeep && (*olds)[*before].attributes != now.attributes) {
			roles[*before] |= kRestyled;
		}
	}
	for (std::size_t k = 0; k < olds->size(); ++k) {
		const std::optional<std::size_t> now = at(*news, (*olds)[k].path);
		if (!now || manifest.new_entries[*now].source != Source::kKeep) {
			roles[k] |= kRemoved;
			if ((*olds)[k].kind == EntryKind::kFile && (*olds)[k].size != 0 && !copied[k]) {
				roles[k] |= kDonor;
			}
		}
	}
	std::vector<std::size_t> listed(olds->size());
	std::vector<fs::path> donors;
	std::vector<std::uint64_t> donor_sizes;
	for (std::size_t k = 0; k < olds->size(); ++k) {
		if (roles[k] == 0 && !copied[k]) {
			continue;
		}
		const Scanned &old = (*olds)[k];
		listed[k] = manifest.old_entries.size();
		manifest.old_entries.push_back({.path = old.path,
						.kind = old.kind,
						.attributes = old.attributes,
						.roles = roles[k],
						.size = old.size});
		if ((roles[k] & kDonor) != 0) {
			donors.push_back(old_tree / native_path(old.path));
			donor_sizes.push_back(old.size);
		}
	}
	std::vector<std::byte> copies;
	std::vector<fs::path> made;
	std::vector<std::uint64_t> made_sizes;
	for (NewEntry &entry : manifest.new_entries) {
		if (entry.kind == EntryKind::kFile && entry.source == Source::kOld) {
			const Hash &hash = (*olds)[entry.from].hash;
			copies.insert(copies.end(), hash.begin(), hash.end());
			entry.from = listed[entry.from];
		} else if (entry.kind == EntryKind::kFile && entry.source == Source::kMake) {
			made.push_back(new_tree / native_path(entry.path));
			made_sizes.push_back(entry.size);
		}
	}
	manifest.copies = hash_of(copies);
	std::uint64_t old_size = 0;
	for (const std::uint64_t size : donor_sizes) {
		old_size += size;
	}
	std::uint64_t new_size = 0;
	for (const std::uint64_t size : made_sizes) {
		new_size += size;
	}
	std::vector<std::byte> old_files(static_cast<std::size_t>(old_size));
	std::vector<std::byte> new_files(static_cast<std::size_t>(new_size));
	if (std::expected<void, Error> read = read_files(donors, donor_sizes, old_files, workers, options.stop);
	    !read) {
		return read;
	}
	if (std::expected<void, Error> read = read_files(made, made_sizes, new_files, workers, options.stop); !read) {
		return read;
	}
	DiffLayout layout;
	layout.joined = true;
	std::expected<std::vector<std::byte>, Error> inner = diff(old_files, new_files, options, layout);
	if (!inner) {
		return std::unexpected(std::move(inner.error()));
	}
	old_files = {};
	new_files = {};
	const std::vector<std::byte> bytes = tree_patch(encode_manifest(manifest), *inner);
	std::expected<OutputFile, Error> output =
		OutputFile::create(patch_path, tree_options.overwrite, tree_options.flush);
	if (!output) {
		return std::unexpected(std::move(output.error()));
	}
	if (!output->write(bytes)) {
		return std::unexpected(output->error());
	}
	return output->commit();
}

} // namespace

std::vector<std::byte> tree_patch(std::span<const std::byte> manifest, std::span<const std::byte> inner)
{
	std::vector<std::byte> out(kMagic.begin(), kMagic.end());
	put_uleb(out, 1);
	put_uleb(out, kTreePatch);
	put_uleb(out, kTreeRules);
	std::vector<std::byte> frame(ZSTD_compressBound(manifest.size()));
	const std::size_t packed = zstd_compress(frame, manifest, kManifestLevel);
	const bool compressed = ZSTD_isError(packed) == 0 && packed < manifest.size();
	if (compressed) {
		frame.resize(packed);
	} else {
		frame.assign(manifest.begin(), manifest.end());
	}
	put_uleb(out, compressed ? 1 : 0);
	put_uleb(out, frame.size());
	put_uleb(out, manifest.size());
	const Hash hash = hash_of(manifest);
	out.insert(out.end(), hash.begin(), hash.end());
	out.insert(out.end(), frame.begin(), frame.end());
	out.insert(out.end(), inner.begin(), inner.end());
	return out;
}

std::expected<void, Error> apply_tree(const fs::path &tree, const fs::path &patch, const ApplyOptions &options,
				      const TreeOptions &tree_options, TreeFaults *faults) noexcept
{
	try {
		return run_apply(tree, patch, options, tree_options, faults);
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

std::expected<void, Error> rollback_tree(const fs::path &tree, const TreeOptions &tree_options,
					 TreeFaults *faults) noexcept
{
	try {
		return run_rollback(tree, tree_options, faults);
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

} // namespace weld::detail

namespace weld {

std::expected<void, Error> diff_tree(const std::filesystem::path &old_tree, const std::filesystem::path &new_tree,
				     const std::filesystem::path &patch, const DiffOptions &options,
				     const TreeOptions &tree_options) noexcept
{
	try {
		return detail::run_diff(old_tree, new_tree, patch, options, tree_options);
	} catch (...) {
		return std::unexpected(detail::caught_error());
	}
}

std::expected<void, Error> apply_tree(const std::filesystem::path &tree, const std::filesystem::path &patch,
				      const ApplyOptions &options, const TreeOptions &tree_options) noexcept
{
	return detail::apply_tree(tree, patch, options, tree_options, nullptr);
}

std::expected<void, Error> rollback_tree(const std::filesystem::path &tree, const TreeOptions &tree_options) noexcept
{
	return detail::rollback_tree(tree, tree_options, nullptr);
}

std::expected<TreeInfo, Error> inspect_tree(const std::filesystem::path &patch) noexcept
{
	try {
		std::expected<detail::TreePatch, Error> read = detail::read_tree_patch(patch, {});
		if (!read) {
			return std::unexpected(std::move(read.error()));
		}
		return detail::info_of(*read);
	} catch (...) {
		return std::unexpected(detail::caught_error());
	}
}

std::expected<TreeInfo, Error> verify_tree(const std::filesystem::path &patch, const std::filesystem::path &old_tree,
					   const ApplyOptions &options) noexcept
{
	try {
		std::expected<detail::TreePatch, Error> read = detail::read_tree_patch(patch, options);
		if (!read) {
			return std::unexpected(std::move(read.error()));
		}
		if (old_tree.empty()) {
			std::expected<PatchInfo, Error> checked = weld::verify(read->inner, options);
			if (!checked) {
				return std::unexpected(std::move(checked.error()));
			}
		} else if (std::expected<void, Error> checked = detail::check_old_tree(*read, old_tree, options);
			   !checked) {
			return std::unexpected(std::move(checked.error()));
		}
		return detail::info_of(*read);
	} catch (...) {
		return std::unexpected(detail::caught_error());
	}
}

} // namespace weld
