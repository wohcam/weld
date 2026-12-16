#include "tree/manifest.hpp"

#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/varint.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// No path or link target is longer, and no component of a path.
constexpr std::size_t kMaxPath = 4096;
constexpr std::size_t kMaxName = 255;
constexpr std::uint64_t kTimes = 1;
constexpr std::uint64_t kHoles = 2;
constexpr std::uint64_t kMaxAttributes = (std::uint64_t{1} << 14) - 1;

// Attribute bits come with the bit of the system that states them.
constexpr bool stated(std::uint64_t attributes) noexcept
{
	return attributes <= kMaxAttributes &&
	       ((attributes & kPermissions) == 0 || (attributes & kPermissionsStated) != 0) &&
	       ((attributes & (kReadOnly | kHidden | kSystem)) == 0 || (attributes & kWindowsStated) != 0);
}

char lower(char c) noexcept
{
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// Whether name, up to its first dot, is a Windows device name such as "con" or "com1".
bool device_name(std::string_view name) noexcept
{
	const std::string_view stem = name.substr(0, name.find('.'));
	constexpr std::array<std::string_view, 6> kNames{"con", "prn", "aux", "nul", "conin$", "conout$"};
	std::string folded;
	try {
		for (const char c : stem) {
			folded += lower(c);
		}
	} catch (const std::exception &) {
		return true;
	}
	if (std::ranges::find(kNames, folded) != kNames.end()) {
		return true;
	}
	return folded.size() == 4 && (folded.starts_with("com") || folded.starts_with("lpt")) && folded[3] >= '1' &&
	       folded[3] <= '9';
}

class Reader {
public:
	explicit Reader(std::span<const std::byte> bytes) noexcept : bytes_(bytes) {}

	std::optional<std::uint64_t> uleb() noexcept
	{
		return get_uleb([this]() -> std::optional<std::byte> {
			if (at_ == bytes_.size()) {
				return std::nullopt;
			}
			return bytes_[at_++];
		});
	}

	std::optional<std::string_view> text(std::uint64_t length) noexcept
	{
		if (length > bytes_.size() - at_) {
			return std::nullopt;
		}
		const std::string_view text(reinterpret_cast<const char *>(bytes_.data() + at_),
					    static_cast<std::size_t>(length));
		at_ += static_cast<std::size_t>(length);
		return text;
	}

	std::size_t left() const noexcept { return bytes_.size() - at_; }

private:
	std::span<const std::byte> bytes_;
	std::size_t at_ = 0;
};

void put_text(std::vector<std::byte> &out, std::string_view text)
{
	for (const char c : text) {
		out.push_back(static_cast<std::byte>(c));
	}
}

// Writes path as the length it shares with the path before and the rest.
void put_path(std::vector<std::byte> &out, std::string_view path, std::string_view before)
{
	std::size_t shared = 0;
	while (shared < path.size() && shared < before.size() && path[shared] == before[shared]) {
		++shared;
	}
	put_uleb(out, shared);
	put_uleb(out, path.size() - shared);
	put_text(out, path.substr(shared));
}

std::optional<std::string> get_path(Reader &in, std::string_view before)
{
	const std::optional<std::uint64_t> shared = in.uleb();
	const std::optional<std::uint64_t> rest = in.uleb();
	if (!shared || !rest || *shared > before.size() ||
	    *rest > kMaxPath - std::min<std::uint64_t>(*shared, kMaxPath)) {
		return std::nullopt;
	}
	const std::optional<std::string_view> tail = in.text(*rest);
	if (!tail) {
		return std::nullopt;
	}
	std::string path(before.substr(0, static_cast<std::size_t>(*shared)));
	path += *tail;
	return path;
}

Error invalid(const char *what) noexcept
{
	return make_error(ErrorCode::kInvalidPatch, 0, what);
}

// What decoding a manifest allocates, taken from a limit before it is allocated.
class Held {
public:
	explicit Held(std::uint64_t limit) noexcept : left_(limit) {}
	// Takes count items of size bytes each; false when they do not fit in what is left.
	bool take(std::uint64_t count, std::uint64_t size) noexcept
	{
		if (size != 0 && count > left_ / size) {
			return false;
		}
		left_ -= count * size;
		return true;
	}

private:
	std::uint64_t left_;
};

Error over_limit() noexcept
{
	return make_error(ErrorCode::kLimits, 0, "the manifest needs more memory than the limit allows");
}

// Reads a file's holes: each the bytes after the end of the hole before (from 0 for the first) and its length, in
// order, at least one byte long and inside the file.
std::expected<void, Error> get_holes(Reader &in, NewEntry &entry, Held &held)
{
	const std::optional<std::uint64_t> count = in.uleb();
	if (!count || *count > in.left()) {
		return std::unexpected(invalid("a file's holes do not fit in the manifest"));
	}
	if (!held.take(*count, sizeof(Hole))) {
		return std::unexpected(over_limit());
	}
	entry.holes.resize(static_cast<std::size_t>(*count));
	std::uint64_t end = 0;
	for (Hole &hole : entry.holes) {
		const std::optional<std::uint64_t> gap = in.uleb();
		const std::optional<std::uint64_t> length = in.uleb();
		if (!gap || !length || *length == 0 || *gap > entry.size - end || *length > entry.size - end - *gap) {
			return std::unexpected(invalid("a file's hole is empty or lies outside it"));
		}
		hole = {end + *gap, *length};
		end = hole.offset + hole.length;
	}
	return {};
}

std::string_view parent_of(std::string_view path) noexcept
{
	const std::size_t slash = path.rfind('/');
	return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
}

template<class Entry> const Entry *find(std::span<const Entry> entries, std::string_view path) noexcept
{
	const auto it =
		std::ranges::lower_bound(entries, path, {}, [](const Entry &e) { return std::string_view(e.path); });
	return it != entries.end() && it->path == path ? &*it : nullptr;
}

std::optional<EntryKind> kind_of(std::uint64_t value) noexcept
{
	if (value > static_cast<std::uint64_t>(EntryKind::kLink)) {
		return std::nullopt;
	}
	return static_cast<EntryKind>(value);
}

const char *check_lists(const Manifest &manifest)
{
	const std::span<const OldEntry> olds = manifest.old_entries;
	const std::span<const NewEntry> news = manifest.new_entries;
	std::vector<bool> copied(olds.size());
	for (const OldEntry &old : olds) {
		const NewEntry *now = find(news, old.path);
		if ((old.roles & kRemoved) == 0 &&
		    (now == nullptr || now->kind != old.kind || now->source != Source::kKeep)) {
			return "an old entry that stays is not kept in the new tree";
		}
		if ((old.roles & kRemoved) != 0 && now != nullptr && now->source == Source::kKeep) {
			return "an old entry is both removed and kept";
		}
	}
	for (std::size_t i = 0; i < news.size(); ++i) {
		const NewEntry &entry = news[i];
		const OldEntry *before = find(olds, entry.path);
		if (entry.source != Source::kKeep && before != nullptr && (before->roles & kRemoved) == 0) {
			return "a new entry takes the place of an old one that stays";
		}
		const std::string_view parent = parent_of(entry.path);
		if (!parent.empty()) {
			const NewEntry *folder = find(news, parent);
			if (folder == nullptr || folder->kind != EntryKind::kFolder) {
				return "a new entry is not inside a folder of the new tree";
			}
		}
		if (entry.source == Source::kKeep) {
			for (std::string_view up = parent; !up.empty(); up = parent_of(up)) {
				const OldEntry *above = find(olds, up);
				if (above != nullptr && (above->roles & kRemoved) != 0) {
					return "a kept entry is inside a folder that is removed";
				}
			}
		}
		if (entry.source == Source::kOld &&
		    (entry.from >= olds.size() || olds[entry.from].kind != EntryKind::kFile ||
		     olds[entry.from].size != entry.size)) {
			return "a new file copies an old entry that is not a file of its size";
		}
		if (entry.source == Source::kOld) {
			copied[static_cast<std::size_t>(entry.from)] = true;
		}
		if (entry.source == Source::kNew && (entry.from >= i || news[entry.from].kind != EntryKind::kFile ||
						     news[entry.from].size != entry.size)) {
			return "a new file copies an entry that is not an earlier file of its size";
		}
	}
	for (std::size_t k = 0; k < olds.size(); ++k) {
		if (olds[k].roles == 0 && !copied[k]) {
			return "the old list names an entry the update does not touch";
		}
	}
	return nullptr;
}

} // namespace

const char *path_problem(std::string_view path, bool windows) noexcept
{
	if (path.empty() || path.size() > kMaxPath) {
		return "a path is empty or too long";
	}
	if (path.starts_with(".weld-update-")) {
		return "a path names weld's update folder";
	}
	for (std::size_t start = 0; start <= path.size();) {
		const std::size_t end = std::min(path.find('/', start), path.size());
		const std::string_view name = path.substr(start, end - start);
		if (name.empty() || name == "." || name == "..") {
			return R"(a path has an empty, "." or ".." component, or is absolute)";
		}
		if (name.size() > kMaxName) {
			return "a path has a component that is too long";
		}
		for (const char c : name) {
			if (static_cast<unsigned char>(c) < 0x20 || c == '\\' || c == 0x7F) {
				return "a path holds a backslash or a control character";
			}
			if (windows && std::string_view(R"(:*?"<>|)").contains(c)) {
				return "a path holds a character Windows does not allow in names";
			}
		}
		if (windows && (name.back() == '.' || name.back() == ' ' || device_name(name))) {
			return "a path has a component Windows cannot name";
		}
		start = end + 1;
	}
	return nullptr;
}

const char *link_problem(std::string_view path, std::string_view target) noexcept
{
	if (target.empty() || target.size() > kMaxPath || target.starts_with('/') ||
	    (target.size() >= 2 && target[1] == ':')) {
		return "a link is empty, too long or absolute";
	}
	std::int64_t depth = 0;
	for (std::size_t at = 0; (at = path.find('/', at)) != std::string_view::npos; ++at) {
		++depth;
	}
	for (std::size_t start = 0; start <= target.size();) {
		const std::size_t end = std::min(target.find('/', start), target.size());
		const std::string_view name = target.substr(start, end - start);
		if (name.empty() && end != target.size()) {
			return "a link has an empty component";
		}
		if (name.find_first_of(std::string_view("\\\0", 2)) != std::string_view::npos) {
			return "a link holds a backslash or NUL";
		}
		if (name == "..") {
			if (--depth < 0) {
				return "a link points out of its tree";
			}
		} else if (!name.empty() && name != ".") {
			++depth;
		}
		start = end + 1;
	}
	return nullptr;
}

std::vector<std::byte> encode_manifest(const Manifest &manifest)
{
	std::vector<std::byte> out;
	put_uleb(out, (manifest.times ? kTimes : 0) | (manifest.holes ? kHoles : 0));
	put_uleb(out, manifest.old_entries.size());
	std::string_view before;
	for (const OldEntry &entry : manifest.old_entries) {
		put_path(out, entry.path, before);
		before = entry.path;
		put_uleb(out, static_cast<std::uint64_t>(entry.kind));
		put_uleb(out, entry.attributes);
		put_uleb(out, entry.roles);
		if (entry.kind == EntryKind::kFile) {
			put_uleb(out, entry.size);
		}
	}
	put_uleb(out, manifest.new_entries.size());
	before = {};
	for (const NewEntry &entry : manifest.new_entries) {
		put_path(out, entry.path, before);
		before = entry.path;
		put_uleb(out, static_cast<std::uint64_t>(entry.kind));
		put_uleb(out, entry.attributes);
		put_uleb(out, static_cast<std::uint64_t>(entry.source));
		if (entry.kind == EntryKind::kFile) {
			put_uleb(out, entry.size);
			if (entry.source == Source::kOld || entry.source == Source::kNew) {
				put_uleb(out, entry.from);
			}
			if (manifest.times && entry.source != Source::kKeep) {
				put_uleb(out, zigzag(entry.time));
			}
			if (manifest.holes && entry.source != Source::kKeep) {
				put_uleb(out, entry.holes.size());
				std::uint64_t end = 0;
				for (const Hole &hole : entry.holes) {
					put_uleb(out, hole.offset - end);
					put_uleb(out, hole.length);
					end = hole.offset + hole.length;
				}
			}
		} else if (entry.kind == EntryKind::kLink && entry.source == Source::kMake) {
			put_uleb(out, entry.target.size());
			put_text(out, entry.target);
		}
	}
	out.insert(out.end(), manifest.copies.begin(), manifest.copies.end());
	return out;
}

std::expected<Manifest, Error> decode_manifest(std::span<const std::byte> bytes, std::uint64_t limit) noexcept
{
	try {
		Reader in(bytes);
		Held held(limit);
		Manifest manifest;
		const std::optional<std::uint64_t> flags = in.uleb();
		if (!flags) {
			return std::unexpected(invalid("the manifest's flags are malformed"));
		}
		if ((*flags & ~(kTimes | kHoles)) != 0) {
			return std::unexpected(
				make_error(ErrorCode::kUnsupported, 0, "the manifest's flags are not known"));
		}
		manifest.times = (*flags & kTimes) != 0;
		manifest.holes = (*flags & kHoles) != 0;
		const std::optional<std::uint64_t> old_count = in.uleb();
		if (!old_count || *old_count > in.left()) {
			return std::unexpected(invalid("the manifest's old entries do not fit in it"));
		}
		if (!held.take(*old_count, sizeof(OldEntry))) {
			return std::unexpected(over_limit());
		}
		manifest.old_entries.resize(static_cast<std::size_t>(*old_count));
		std::string_view before;
		for (OldEntry &entry : manifest.old_entries) {
			std::optional<std::string> path = get_path(in, before);
			const std::optional<std::uint64_t> kind_number = in.uleb();
			const std::optional<EntryKind> kind = kind_number ? kind_of(*kind_number) : std::nullopt;
			const std::optional<std::uint64_t> attributes = in.uleb();
			const std::optional<std::uint64_t> roles = in.uleb();
			if (!path || !kind || !attributes || !stated(*attributes) || !roles ||
			    *roles > (kDonor | kRemoved | kRestyled)) {
				return std::unexpected(invalid("an old entry of the manifest is malformed"));
			}
			if (!held.take(path->size(), 1)) {
				return std::unexpected(over_limit());
			}
			if (path_problem(*path, false) != nullptr || (!before.empty() && *path <= before)) {
				return std::unexpected(invalid("an old path is not valid or not in order"));
			}
			entry.path = std::move(*path);
			before = entry.path;
			entry.kind = *kind;
			entry.attributes = *attributes;
			entry.roles = *roles;
			if (entry.kind == EntryKind::kFile) {
				const std::optional<std::uint64_t> size = in.uleb();
				if (!size) {
					return std::unexpected(invalid("an old entry of the manifest is malformed"));
				}
				entry.size = *size;
			}
			if (((entry.roles & kDonor) != 0 && entry.kind != EntryKind::kFile) ||
			    (entry.roles & (kRemoved | kRestyled)) == (kRemoved | kRestyled)) {
				return std::unexpected(invalid("an old entry has roles that do not go together"));
			}
		}
		const std::optional<std::uint64_t> new_count = in.uleb();
		if (!new_count || *new_count > in.left()) {
			return std::unexpected(invalid("the manifest's new entries do not fit in it"));
		}
		if (!held.take(*new_count, sizeof(NewEntry))) {
			return std::unexpected(over_limit());
		}
		manifest.new_entries.resize(static_cast<std::size_t>(*new_count));
		before = {};
		for (NewEntry &entry : manifest.new_entries) {
			std::optional<std::string> path = get_path(in, before);
			const std::optional<std::uint64_t> kind_number = in.uleb();
			const std::optional<EntryKind> kind = kind_number ? kind_of(*kind_number) : std::nullopt;
			const std::optional<std::uint64_t> attributes = in.uleb();
			const std::optional<std::uint64_t> source = in.uleb();
			if (!path || !kind || !attributes || !stated(*attributes) || !source ||
			    *source > static_cast<std::uint64_t>(Source::kNew)) {
				return std::unexpected(invalid("a new entry of the manifest is malformed"));
			}
			if (!held.take(path->size(), 1)) {
				return std::unexpected(over_limit());
			}
			if (path_problem(*path, false) != nullptr || (!before.empty() && *path <= before)) {
				return std::unexpected(invalid("a new path is not valid or not in order"));
			}
			entry.path = std::move(*path);
			before = entry.path;
			entry.kind = *kind;
			entry.attributes = *attributes;
			entry.source = static_cast<Source>(*source);
			if (entry.kind == EntryKind::kFile) {
				const std::optional<std::uint64_t> size = in.uleb();
				if (!size) {
					return std::unexpected(invalid("a new file of the manifest is malformed"));
				}
				entry.size = *size;
				if (entry.source == Source::kOld || entry.source == Source::kNew) {
					const std::optional<std::uint64_t> from = in.uleb();
					if (!from) {
						return std::unexpected(
							invalid("a new file of the manifest is malformed"));
					}
					entry.from = *from;
				}
				if (manifest.times && entry.source != Source::kKeep) {
					const std::optional<std::uint64_t> time = in.uleb();
					if (!time) {
						return std::unexpected(
							invalid("a new file of the manifest is malformed"));
					}
					entry.time = unzigzag(*time);
				}
				if (manifest.holes && entry.source != Source::kKeep) {
					if (std::expected<void, Error> holes = get_holes(in, entry, held); !holes) {
						return std::unexpected(std::move(holes.error()));
					}
				}
				continue;
			}
			if (entry.source > Source::kMake) {
				return std::unexpected(invalid("a folder or link of the manifest is a copy"));
			}
			if (entry.kind == EntryKind::kLink && entry.source == Source::kMake) {
				const std::optional<std::uint64_t> length = in.uleb();
				const std::optional<std::string_view> target = length ? in.text(*length) : std::nullopt;
				if (!target || link_problem(entry.path, *target) != nullptr) {
					return std::unexpected(
						invalid("a link of the manifest is malformed or leaves its tree"));
				}
				if (!held.take(target->size(), 1)) {
					return std::unexpected(over_limit());
				}
				entry.target = *target;
			}
		}
		const std::optional<std::string_view> copies = in.text(manifest.copies.size());
		if (!copies || in.left() != 0) {
			return std::unexpected(invalid("the manifest does not end where its entries do"));
		}
		std::ranges::transform(*copies, manifest.copies.begin(),
				       [](char c) { return static_cast<std::byte>(c); });
		if (const char *wrong = check_lists(manifest); wrong != nullptr) {
			return std::unexpected(invalid(wrong));
		}
		return manifest;
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

} // namespace weld::detail
