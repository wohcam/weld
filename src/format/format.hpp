#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#include "core/error.hpp"  // IWYU pragma: export
#include "core/varint.hpp" // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {

inline constexpr std::array<std::byte, 4> kMagic{std::byte{'W'}, std::byte{'E'}, std::byte{'L'}, std::byte{'D'}};
inline constexpr std::uint64_t kVersion = 1;
inline constexpr std::uint64_t kMinWindowLog = 10;
inline constexpr std::uint64_t kMaxWindowLog = 31;
inline constexpr std::size_t kPatchBufferSize = std::size_t{64} << 10;
inline constexpr std::size_t kOldBufferSize = std::size_t{1} << 20;
inline constexpr std::size_t kOutputBufferSize = std::size_t{1} << 20;
// New bytes per chunk.
inline constexpr std::uint64_t kChunkSize = std::uint64_t{8} << 20;
// Covers what the standard library allocates to start the threads that decompress ahead of the copies and write
// behind them.
inline constexpr std::size_t kThreadAllowance = std::size_t{4} << 10;
// A control entry is three uleb values, so at least this many bytes; the applier keeps a job of kJobBytes per
// possible entry while it reads a chunk's copies in old order.
inline constexpr std::uint64_t kMinControlEntry = 3;
inline constexpr std::uint64_t kJobBytes = 36;
inline constexpr std::size_t kHeaderBufferSize = 256;

// flags bit 0: the patch is executable-aware and its header ends with the exe group.
inline constexpr std::uint64_t kExecutableAware = 1;
// flags bit 1: the patch states the first kCompactHashSize bytes of each hash, which it does when it is smaller than
// kCompactPatch bytes that way.
inline constexpr std::uint64_t kCompactHashes = 2;
inline constexpr std::size_t kCompactHashSize = 16;
inline constexpr std::uint64_t kCompactPatch = 4096;
inline constexpr std::uint64_t kExeRules = 1;
// A map block is two LEB128 values.
inline constexpr std::uint64_t kMinMapBlock = 2;
// What the applier holds per map block, per overlay field and per table unit.
inline constexpr std::uint64_t kMapBlockBytes = 16;
inline constexpr std::uint64_t kOverlayFieldBytes = 16;
inline constexpr std::uint64_t kTableUnitBytes = 8;
// The finder reads old through a window of this size when old is not in memory.
inline constexpr std::uint64_t kFinderWindow = std::uint64_t{1} << 20;

struct ExeGroup {
	std::uint64_t rules = kExeRules;
	// The values of ExeFormat.
	std::uint64_t format = 0;
	std::uint64_t map_size = 0;
	std::uint64_t map_blocks = 0;
	std::uint64_t overlay_fields = 0;
	std::uint64_t table_entries = 0;
};

struct Header {
	std::uint64_t version = kVersion;
	std::uint64_t flags = 0;
	std::uint64_t old_size = 0;
	std::uint64_t new_size = 0;
	Hash old_hash{};
	Hash new_hash{};
	std::uint64_t window_log = kMinWindowLog;
	std::uint64_t chunk_size = 0;
	std::uint64_t control_size = 0;
	std::uint64_t runs_size = 0;
	// Present when flags has kExecutableAware.
	ExeGroup exe;

	bool executable_aware() const noexcept { return (flags & kExecutableAware) != 0; }
	std::size_t hash_size() const noexcept
	{
		return (flags & kCompactHashes) != 0 ? kCompactHashSize : Hash{}.size();
	}
	// Whether a hash the applier worked out is the one the header states.
	bool matches(const Hash &stated, const Hash &computed) const noexcept
	{
		return std::equal(stated.begin(), stated.begin() + static_cast<std::ptrdiff_t>(hash_size()),
				  computed.begin());
	}
};

// The patch read front to back through a buffer.
class PatchInput {
public:
	PatchInput(PatchReader source, std::span<std::byte> buffer) noexcept : source_(source), buffer_(buffer) {}

	// Returns the next byte, or no value at the end of the patch or when reading fails.
	std::optional<std::byte> next() noexcept;
	// Unread bytes in the buffer; empty only after fill() reached the end or failed.
	std::span<const std::byte> pending() const noexcept { return buffer_.subspan(begin_, end_ - begin_); }
	void consume(std::size_t count) noexcept
	{
		begin_ += count;
		offset_ += count;
	}
	// Reads more when no bytes are pending. Returns false at the end of the patch or when reading fails.
	bool fill() noexcept;
	// Reads until at least count bytes are pending or the patch ends. Returns whether count bytes are pending.
	bool ensure(std::size_t count) noexcept;
	// Moves the unread bytes to a larger buffer.
	void rebind(std::span<std::byte> buffer) noexcept;
	bool failed() const noexcept { return failed_; }
	std::uint64_t offset() const noexcept { return offset_; }

private:
	PatchReader source_;
	std::span<std::byte> buffer_;
	std::size_t begin_ = 0;
	std::size_t end_ = 0;
	std::uint64_t offset_ = 0;
	bool failed_ = false;
};

// An error for a patch that ended early or could not be read.
Error input_error(const PatchInput &input, std::string_view what) noexcept;

std::vector<std::byte> encode_header(const Header &header);
std::expected<Header, Error> decode_header(PatchInput &input) noexcept;

std::uint64_t memory_needed(const Header &header) noexcept;
// The bytes the applier's finder needs for its taken-bytes bitmap and read window beyond the chunk and source
// buffers, which it borrows before the first chunk.
std::uint64_t finder_extra(const Header &header) noexcept;
PatchInfo patch_info(const Header &header) noexcept;

} // namespace weld::detail
