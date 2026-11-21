#include "exe_image.hpp"
#include "exe_references.hpp"
#include "format.hpp"
#include "zstd_decoder.hpp"

#include <weld/error.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {
namespace {

std::uint64_t saturating_add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

} // namespace

Error make_error(ErrorCode code, std::uint64_t offset, std::string_view detail) noexcept
{
	Error error{code, offset, {}};
	try {
		error.detail = detail;
	} catch (const std::bad_alloc &) {
		error.detail.clear();
	}
	return error;
}

void put_uleb(std::vector<std::byte> &out, std::uint64_t value)
{
	while (value >= 0x80U) {
		out.push_back(static_cast<std::byte>((value & 0x7fU) | 0x80U));
		value >>= 7;
	}
	out.push_back(static_cast<std::byte>(value));
}

std::uint64_t zigzag(std::int64_t value) noexcept
{
	return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
}

std::int64_t unzigzag(std::uint64_t value) noexcept
{
	return static_cast<std::int64_t>((value >> 1) ^ (~(value & 1U) + 1U));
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
	out.insert(out.end(), header.old_hash.begin(), header.old_hash.end());
	out.insert(out.end(), header.new_hash.begin(), header.new_hash.end());
	put_uleb(out, header.window_log);
	put_uleb(out, header.chunk_size);
	put_uleb(out, header.control_size);
	put_uleb(out, header.runs_size);
	if (header.executable_aware()) {
		for (const std::uint64_t value :
		     {header.exe.rules, header.exe.format, header.exe.map_size, header.exe.map_blocks,
		      header.exe.overlay_fields, header.exe.table_entries}) {
			put_uleb(out, value);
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
		for (std::byte &byte : value) {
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
	if ((header.flags & ~kExecutableAware) != 0) {
		return std::unexpected(make_error(ErrorCode::kUnsupported, input.offset(), "unknown patch flags"));
	}
	if (!field(header.old_size) || !field(header.new_size) || !hash(header.old_hash) || !hash(header.new_hash) ||
	    !field(header.window_log) || !field(header.chunk_size) || !field(header.control_size) ||
	    !field(header.runs_size)) {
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
	if (!field(exe.format) || !field(exe.map_size) || !field(exe.map_blocks) || !field(exe.overlay_fields) ||
	    !field(exe.table_entries)) {
		return std::unexpected(input_error(input, "the patch header is truncated or malformed"));
	}
	if (exe.format != static_cast<std::uint64_t>(ExeFormat::kPe) &&
	    exe.format != static_cast<std::uint64_t>(ExeFormat::kElf)) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidPatch, input.offset(), "the executable format is unknown"));
	}
	if (exe.map_blocks > exe.map_size / kMinMapBlock) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the map has more blocks than bytes allow"));
	}
	if (exe.overlay_fields > header.old_size / 4) {
		return std::unexpected(make_error(ErrorCode::kInvalidPatch, input.offset(),
						  "the patch states more changed fields than the old file can hold"));
	}
	return header;
}

std::uint64_t memory_needed(const Header &header) noexcept
{
	constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
	const std::uint64_t jobs = (header.control_size / kMinControlEntry) + 1;
	std::uint64_t total = zstd_stream_size(std::size_t{1} << header.window_log);
	total = saturating_add(total, header.chunk_size);
	total = saturating_add(total, header.control_size);
	total = saturating_add(total, header.runs_size);
	total = saturating_add(total, header.chunk_size);
	total = saturating_add(total, jobs > kMax / kJobBytes ? kMax : jobs * kJobBytes);
	total = saturating_add(total, kPatchBufferSize);
	total = saturating_add(total, kOldBufferSize);
	total = saturating_add(total, kThreadAllowance);
	total = saturating_add(total, kOutputBufferSize);
	if (!header.executable_aware()) {
		return total;
	}
	const auto times = [&](std::uint64_t count, std::uint64_t size) {
		return count > kMax / size ? kMax : count * size;
	};
	total = saturating_add(total, times(header.exe.map_blocks, kMapBlockBytes));
	total = saturating_add(total, times(header.exe.overlay_fields, kOverlayFieldBytes));
	total = saturating_add(total, times(header.exe.table_entries, kTableUnitBytes));
	return saturating_add(total, finder_extra(header));
}

std::uint64_t finder_extra(const Header &header) noexcept
{
	const std::uint64_t borrowed =
		saturating_add(saturating_add(header.chunk_size, header.chunk_size), kOldBufferSize);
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
	info.memory = memory_needed(header);
	info.executable_aware = header.executable_aware();
	if (info.executable_aware) {
		info.executable_format = header.exe.format == static_cast<std::uint64_t>(ExeFormat::kPe)
						 ? ExecutableFormat::kPe
						 : ExecutableFormat::kElf;
		info.map_blocks = header.exe.map_blocks;
		info.changed_fields = header.exe.overlay_fields;
		info.executable_rules = header.exe.rules;
	}
	return info;
}

} // namespace weld::detail
