#include "format/format.hpp"

#include "core/error.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "format/codecs.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

std::uint64_t saturating_times(std::uint64_t count, std::uint64_t size) noexcept
{
	return count > std::numeric_limits<std::uint64_t>::max() / size ? std::numeric_limits<std::uint64_t>::max()
									: count * size;
}

} // namespace

void put_frame(std::vector<std::byte> &out, const Frame &frame)
{
	put_uleb(out, static_cast<std::uint64_t>(frame.codec));
	put_uleb(out, frame.size);
}

std::expected<Frame, Error> get_frame(PatchInput &input, std::uint64_t flags) noexcept
{
	const auto next = [&] {
		return input.next();
	};
	const std::optional<std::uint64_t> codec = get_uleb(next);
	if (!codec) {
		return std::unexpected(input_error(input, "a frame's codec is malformed"));
	}
	if (*codec >= kCodecs) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(), "unknown codec"));
	}
	const auto known = static_cast<Codec>(*codec);
	if ((flags & codec_flag(known)) != codec_flag(known)) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "a frame's codec is not one the header states"));
	}
	const std::optional<std::uint64_t> size = get_uleb(next);
	if (!size) {
		return std::unexpected(input_error(input, "a frame's size is malformed"));
	}
	if (*size == 0 && known != Codec::kRaw) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(), "a compressed frame is empty"));
	}
	return Frame{.codec = known, .size = *size};
}

std::optional<std::byte> PatchInput::next() noexcept
{
	if (begin_ == end_ && !fill()) {
		return std::nullopt;
	}
	++offset_;
	return buffer_[begin_++];
}

bool PatchInput::fill() noexcept
{
	if (begin_ != end_) {
		return true;
	}
	if (failed_) {
		return false;
	}
	begin_ = 0;
	end_ = 0;
	const std::optional<std::size_t> count = source_.read(source_.context, buffer_);
	if (!count || *count > buffer_.size()) {
		failed_ = true;
		return false;
	}
	end_ = *count;
	return end_ > 0;
}

bool PatchInput::ensure(std::size_t count) noexcept
{
	std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(begin_),
		  buffer_.begin() + static_cast<std::ptrdiff_t>(end_), buffer_.begin());
	end_ -= begin_;
	begin_ = 0;
	while (end_ < count && !failed_) {
		const std::optional<std::size_t> read = source_.read(source_.context, buffer_.subspan(end_));
		if (!read || *read > buffer_.size() - end_) {
			failed_ = true;
		} else if (*read == 0) {
			break;
		} else {
			end_ += *read;
		}
	}
	return end_ >= count;
}

void PatchInput::rebind(std::span<std::byte> buffer) noexcept
{
	const std::span<const std::byte> unread = pending();
	std::ranges::copy(unread, buffer.begin());
	buffer_ = buffer;
	end_ = unread.size();
	begin_ = 0;
}

Error input_error(const PatchInput &input, std::string_view what) noexcept
{
	if (input.failed()) {
		return make_error(ErrorCode::kIo, input.offset(), "reading the patch failed");
	}
	return make_error(ErrorCode::kInvalidPatch, input.offset(), what);
}

std::vector<std::byte> encode_header(const Header &header)
{
	std::vector<std::byte> out(kMagic.begin(), kMagic.end());
	put_uleb(out, header.version);
	put_uleb(out, header.flags);
	put_uleb(out, header.old_size);
	put_uleb(out, header.new_size);
	const auto stated = static_cast<std::ptrdiff_t>(header.hash_size());
	out.insert(out.end(), header.old_hash.begin(), header.old_hash.begin() + stated);
	out.insert(out.end(), header.new_hash.begin(), header.new_hash.begin() + stated);
	if (header.transformed()) {
		return out;
	}
	put_uleb(out, header.window_log);
	put_uleb(out, header.chunk_size);
	put_uleb(out, header.control_size);
	put_uleb(out, header.group_size);
	if (header.executable_aware()) {
		put_uleb(out, header.exe.rules);
		if (header.exe.listed != nullptr) {
			put_uleb(out, header.exe.listed->size());
			std::uint64_t end = 0;
			for (const ExeElement &element : *header.exe.listed) {
				for (const std::uint64_t value :
				     {element.offset - end, element.length, element.format, element.map_size,
				      element.map_blocks, element.overlay_fields, element.table_entries}) {
					put_uleb(out, value);
				}
				end = element.offset + element.length;
			}
		} else {
			for (const std::uint64_t value : {header.exe.format, header.exe.map_size, header.exe.map_blocks,
							  header.exe.overlay_fields, header.exe.table_entries}) {
				put_uleb(out, value);
			}
		}
		put_frame(out, header.exe.map_frame);
	}
	return out;
}

std::vector<ExeElement> exe_elements(const Header &header)
{
	if (header.exe.listed != nullptr) {
		return *header.exe.listed;
	}
	return {{.offset = 0,
		 .length = header.old_size,
		 .format = header.exe.format,
		 .map_size = header.exe.map_size,
		 .map_blocks = header.exe.map_blocks,
		 .overlay_fields = header.exe.overlay_fields,
		 .table_entries = header.exe.table_entries}};
}

void encode_index(std::span<const GroupEntry> groups, std::span<const ChunkEntry> chunks, bool hashes,
		  std::vector<std::byte> &out)
{
	put_uleb(out, groups.size());
	for (const GroupEntry &group : groups) {
		put_uleb(out, group.chunks);
		for (const Frame &frame : group.frames) {
			put_frame(out, frame);
		}
	}
	for (const ChunkEntry &chunk : chunks) {
		for (const std::uint64_t size : chunk.sizes) {
			put_uleb(out, size);
		}
		if (hashes) {
			out.insert(out.end(), chunk.hash.begin(), chunk.hash.end());
		}
	}
}

std::expected<std::size_t, Error> decode_index(PatchInput &input, const Header &header, std::span<GroupEntry> groups,
					       std::span<ChunkEntry> chunks) noexcept
{
	const auto next = [&] {
		return input.next();
	};
	const auto malformed = [&](const char *what) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(), what));
	};
	const std::uint64_t chunk_count = header.chunk_count();
	const std::optional<std::uint64_t> group_count = get_uleb(next);
	if (!group_count) {
		return std::unexpected(input_error(input, "the index is malformed"));
	}
	if (*group_count > chunk_count || (*group_count == 0) != (chunk_count == 0)) {
		return malformed("the index has a bad number of groups");
	}
	std::uint64_t held = 0;
	for (GroupEntry &group : groups.first(static_cast<std::size_t>(*group_count))) {
		const std::optional<std::uint64_t> count = get_uleb(next);
		if (!count) {
			return std::unexpected(input_error(input, "the index is malformed"));
		}
		if (*count == 0 || *count > chunk_count - held) {
			return malformed("a group holds a bad number of chunks");
		}
		group.chunks = *count;
		held += *count;
		for (Frame &frame : group.frames) {
			std::expected<Frame, Error> read = get_frame(input, header.flags);
			if (!read) {
				return std::unexpected(std::move(read.error()));
			}
			frame = *read;
		}
	}
	if (held != chunk_count) {
		return malformed("the groups do not hold every chunk");
	}
	for (ChunkEntry &chunk : chunks.first(static_cast<std::size_t>(chunk_count))) {
		for (std::uint64_t &size : chunk.sizes) {
			const std::optional<std::uint64_t> read = get_uleb(next);
			if (!read) {
				return std::unexpected(input_error(input, "the index is malformed"));
			}
			size = *read;
		}
		if (header.chunk_hashes()) {
			for (std::byte &byte : chunk.hash) {
				const std::optional<std::byte> read = input.next();
				if (!read) {
					return std::unexpected(input_error(input, "the patch ends inside its index"));
				}
				byte = *read;
			}
		}
	}
	std::size_t chunk = 0;
	for (const GroupEntry &group : groups.first(static_cast<std::size_t>(*group_count))) {
		Sections sections{};
		for (std::uint64_t i = 0; i < group.chunks; ++i, ++chunk) {
			for (std::size_t s = 0; s < kSections; ++s) {
				sections[s] = saturating_add(sections[s], chunks[chunk].sizes[s]);
			}
		}
		std::uint64_t content = 0;
		for (std::size_t s = 0; s < kSections; ++s) {
			content = saturating_add(content, sections[s]);
			if (group.frames[s].codec == Codec::kRaw && sections[s] != group.frames[s].size) {
				return malformed("a stored frame's size is not that of its sections");
			}
		}
		if (content > header.group_size) {
			return malformed("a group holds more than the header allows");
		}
	}
	return static_cast<std::size_t>(*group_count);
}

std::vector<Sections> group_sections(std::span<const GroupEntry> groups, std::span<const ChunkEntry> chunks)
{
	std::vector<Sections> out(groups.size());
	std::size_t chunk = 0;
	for (std::size_t g = 0; g < groups.size(); ++g) {
		for (std::uint64_t i = 0; i < groups[g].chunks; ++i, ++chunk) {
			for (std::size_t s = 0; s < kSections; ++s) {
				out[g][s] += chunks[chunk].sizes[s];
			}
		}
	}
	return out;
}

std::expected<Header, Error> decode_header(PatchInput &input) noexcept
{
	const auto next = [&] {
		return input.next();
	};
	for (const std::byte expected : kMagic) {
		const std::optional<std::byte> byte = input.next();
		if (!byte) {
			return std::unexpected(input_error(input, "the patch ends inside its header"));
		}
		if (*byte != expected) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, 0, "not a weld patch"));
		}
	}
	Header header;
	const auto field = [&](std::uint64_t &value) {
		const std::optional<std::uint64_t> read = get_uleb(next);
		if (read) {
			value = *read;
		}
		return read.has_value();
	};
	const auto hash = [&](Hash &value) {
		for (std::byte &byte : std::span(value).first(header.hash_size())) {
			const std::optional<std::byte> read = input.next();
			if (!read) {
				return false;
			}
			byte = *read;
		}
		return true;
	};
	if (!field(header.version)) {
		return std::unexpected(input_error(input, "the patch header has a bad version field"));
	}
	if (header.version != kVersion) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(), "unknown patch version"));
	}
	if (!field(header.flags)) {
		return std::unexpected(input_error(input, "the patch header has a bad flags field"));
	}
	if ((header.flags & kTreePatch) != 0) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(),
						  "the patch turns a folder, not a file: apply it with apply_tree"));
	}
	if ((header.flags & ~(kExecutableAware | kCompactHashes | kCodecFlags | kExeElements | kTransformed)) != 0) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(), "unknown patch flags"));
	}
	if (header.transformed() && (header.flags & (kExecutableAware | kExeElements)) != 0) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "a transformed patch is executable-aware only inside"));
	}
	if ((header.flags & kExeElements) != 0 && !header.executable_aware()) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the patch lists executables but is not executable-aware"));
	}
	if (!field(header.old_size) || !field(header.new_size) || !hash(header.old_hash) || !hash(header.new_hash)) {
		return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
	}
	if (header.transformed()) {
		return header;
	}
	if (!field(header.window_log) || !field(header.chunk_size) || !field(header.control_size) ||
	    !field(header.group_size)) {
		return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
	}
	if (header.window_log < kMinWindowLog || header.window_log > kMaxWindowLog) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(), "the window size is out of range"));
	}
	if (header.chunk_size > header.new_size || (header.new_size > 0) != (header.chunk_size > 0)) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(), "the chunk size is out of range"));
	}
	if (!header.executable_aware()) {
		return header;
	}
	ExeGroup &exe = header.exe;
	if (!field(exe.rules)) {
		return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
	}
	if (exe.rules != kExeRules) {
		return std::unexpected(
			make_error(ErrorCode::kUnsupported, input.offset(), "unknown rules for executables"));
	}
	const auto known = [&](std::uint64_t format) -> std::expected<void, Error> {
		if (format_traits(format) == nullptr) {
			return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(),
							  "the executable format is unknown"));
		}
		return {};
	};
	const auto check = [&](const ExeElement &element) -> std::expected<void, Error> {
		if (element.map_blocks > element.map_size / kMinMapBlock) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
							  "the map has more blocks than bytes allow"));
		}
		if (element.overlay_fields > element.length) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidPatch, input.offset(),
					   "the patch states more changed fields than the old file can hold"));
		}
		return {};
	};
	if ((header.flags & kExeElements) == 0) {
		if (!field(exe.format)) {
			return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
		}
		if (std::expected<void, Error> valid = known(exe.format); !valid) {
			return std::unexpected(std::move(valid.error()));
		}
		if (!field(exe.map_size) || !field(exe.map_blocks) || !field(exe.overlay_fields) ||
		    !field(exe.table_entries)) {
			return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
		}
	} else {
		std::uint64_t count = 0;
		if (!field(count)) {
			return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
		}
		if (count == 0 || count > kMaxElements) {
			return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
							  "the patch lists a bad number of executables"));
		}
		std::shared_ptr<std::vector<ExeElement>> listed;
		try {
			listed = std::make_shared<std::vector<ExeElement>>();
		} catch (const std::exception &) {
			return std::unexpected(make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
		}
		std::uint64_t end = 0;
		for (std::uint64_t i = 0; i < count; ++i) {
			ExeElement element;
			std::uint64_t gap = 0;
			if (!field(gap) || !field(element.length)) {
				return std::unexpected(
					input_error(input, "the patch header is truncated or malformed"));
			}
			if (gap > header.old_size - end || element.length == 0 ||
			    element.length > header.old_size - end - gap) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
								  "an executable does not lie inside the old file"));
			}
			element.offset = end + gap;
			end = element.offset + element.length;
			if (!field(element.format)) {
				return std::unexpected(
					input_error(input, "the patch header is truncated or malformed"));
			}
			if (std::expected<void, Error> valid = known(element.format); !valid) {
				return std::unexpected(std::move(valid.error()));
			}
			if (!field(element.map_size) || !field(element.map_blocks) || !field(element.overlay_fields) ||
			    !field(element.table_entries)) {
				return std::unexpected(
					input_error(input, "the patch header is truncated or malformed"));
			}
			if (std::expected<void, Error> valid = check(element); !valid) {
				return std::unexpected(std::move(valid.error()));
			}
			const std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
			if (element.map_size > max - exe.map_size || element.table_entries > max - exe.table_entries) {
				return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
								  "the executables' maps or tables are too large"));
			}
			exe.map_size += element.map_size;
			exe.map_blocks += element.map_blocks;
			exe.overlay_fields += element.overlay_fields;
			exe.table_entries += element.table_entries;
			try {
				listed->push_back(element);
			} catch (const std::exception &) {
				return std::unexpected(
					make_error(ErrorCode::kOutOfMemory, input.offset(), "out of memory"));
			}
		}
		exe.format = listed->front().format;
		exe.listed = std::move(listed);
	}
	std::expected<Frame, Error> map_frame = get_frame(input, header.flags);
	if (!map_frame) {
		return std::unexpected(std::move(map_frame.error()));
	}
	exe.map_frame = *map_frame;
	if (exe.listed == nullptr) {
		const ExeElement whole{.offset = 0,
				       .length = header.old_size,
				       .format = exe.format,
				       .map_size = exe.map_size,
				       .map_blocks = exe.map_blocks,
				       .overlay_fields = exe.overlay_fields,
				       .table_entries = exe.table_entries};
		if (std::expected<void, Error> valid = check(whole); !valid) {
			return std::unexpected(std::move(valid.error()));
		}
	}
	return header;
}

std::uint64_t memory_needed(const Header &header) noexcept
{
	constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
	const std::uint64_t jobs = (header.control_size / kMinControlEntry) + 1;
	std::uint64_t total = 0;
	for (const Codec codec : {Codec::kZstd, Codec::kLzma2, Codec::kLz4}) {
		if ((header.flags & codec_flag(codec)) != 0) {
			total = saturating_add(total, decoder_memory(codec, header.window_log));
		}
	}
	total = saturating_add(total, header.group_size);
	total = saturating_add(total, header.chunk_size);
	total = saturating_add(total, jobs > kMax / kJobBytes ? kMax : jobs * kJobBytes);
	total = saturating_add(total, kPatchBufferSize);
	total = saturating_add(total, kOldBufferSize);
	total = saturating_add(total, kThreadAllowance);
	total = saturating_add(total, kOutputBufferSize);
	total = saturating_add(total, saturating_times(header.chunk_count(), kEntryBytes));
	if (!header.executable_aware()) {
		return total;
	}
	total = saturating_add(total, saturating_times(header.exe.map_blocks, kMapBlockBytes));
	total = saturating_add(total, saturating_times(header.exe.overlay_fields, kOverlayFieldBytes));
	total = saturating_add(total, saturating_times(header.exe.table_entries, kTableUnitBytes));
	if (header.exe.listed != nullptr) {
		total = saturating_add(total, saturating_times(header.exe.listed->size(), kElementBytes));
	}
	return saturating_add(total, finder_extra(header));
}

std::uint64_t finder_extra(const Header &header) noexcept
{
	const std::uint64_t borrowed = saturating_add(header.chunk_size, kOldBufferSize);
	const std::uint64_t needed = saturating_add(taken_bytes(header.old_size), kFinderWindow);
	return needed > borrowed ? needed - borrowed : 0;
}

PatchInfo patch_info(const Header &header) noexcept
{
	PatchInfo info;
	info.version = static_cast<std::uint32_t>(header.version);
	info.old_size = header.old_size;
	info.new_size = header.new_size;
	info.old_hash = header.old_hash;
	info.new_hash = header.new_hash;
	info.hash_size = static_cast<std::uint32_t>(header.hash_size());
	info.chunks = header.chunk_count();
	info.memory = memory_needed(header);
	info.executable_aware = header.executable_aware();
	if (info.executable_aware) {
		const FormatTraits &traits = *format_traits(header.exe.format);
		switch (traits.container) {
		case Container::kPe:
			info.executable_format = ExecutableFormat::kPe;
			break;
		case Container::kElf:
			info.executable_format = ExecutableFormat::kElf;
			break;
		case Container::kMachO:
			info.executable_format = ExecutableFormat::kMachO;
			break;
		case Container::kWasm:
			info.executable_format = ExecutableFormat::kWasm;
			break;
		case Container::kDex:
			info.executable_format = ExecutableFormat::kDex;
			break;
		}
		switch (traits.isa) {
		case Isa::kX64:
			info.instruction_set = InstructionSet::kX64;
			break;
		case Isa::kArm64:
			info.instruction_set = InstructionSet::kArm64;
			break;
		case Isa::kX86:
			info.instruction_set = InstructionSet::kX86;
			break;
		case Isa::kArm:
			info.instruction_set = InstructionSet::kArm;
			break;
		case Isa::kRiscV64:
			info.instruction_set = InstructionSet::kRiscV64;
			break;
		case Isa::kWasm:
			info.instruction_set = InstructionSet::kWasm;
			break;
		case Isa::kDalvik:
			info.instruction_set = InstructionSet::kDalvik;
			break;
		}
		info.executable_elements = header.element_count();
		info.map_blocks = header.exe.map_blocks;
		info.changed_fields = header.exe.overlay_fields;
		info.executable_rules = header.exe.rules;
	}
	return info;
}

} // namespace weld::detail
