#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>
#include <weld/version.hpp>

#include "core/error.hpp" // IWYU pragma: export
#include "core/hash.hpp"
#include "core/varint.hpp" // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#endif

namespace weld::detail {

inline constexpr std::array<std::byte, 4> kMagic{std::byte{'W'}, std::byte{'E'}, std::byte{'L'}, std::byte{'D'}};
inline constexpr std::uint64_t kVersion = 1;
static_assert(kVersion == kFormatVersion);
inline constexpr std::uint64_t kMinWindowLog = 10;
inline constexpr std::uint64_t kMaxWindowLog = 31;
inline constexpr std::size_t kPatchBufferSize = std::size_t{64} << 10;
inline constexpr std::size_t kOldBufferSize = std::size_t{1} << 20;
inline constexpr std::size_t kOutputBufferSize = std::size_t{1} << 20;
// weld's differ cuts the new file into chunks of the smallest power of two bytes, from kMinChunk, that makes at most
// kChunkTarget of them: enough to rebuild side by side, few enough that their index entries cost little.
inline constexpr std::uint64_t kMinChunk = std::uint64_t{2} << 20;
inline constexpr std::uint64_t kChunkTarget = 64;

constexpr std::uint64_t chunk_size_for(std::uint64_t new_size) noexcept
{
	return std::max(kMinChunk, std::bit_ceil((new_size / kChunkTarget) + (new_size % kChunkTarget != 0 ? 1 : 0)));
}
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
// flags bit 1: the patch states the first kCompactHashSize bytes of each file's hash and no chunk hashes, which it
// does when it is smaller than kCompactPatch bytes that way.
inline constexpr std::uint64_t kCompactHashes = 2;
inline constexpr std::size_t kCompactHashSize = 16;
inline constexpr std::uint64_t kCompactPatch = 4096;
inline constexpr std::uint64_t kExeRules = 1;
// flags bit 5: the exe group lists the executables inside old that the rules read, each with its own map, instead of
// reading old as one executable.
inline constexpr std::uint64_t kExeElements = 32;
inline constexpr std::uint64_t kMaxElements = std::uint64_t{1} << 16;
// flags bit 6: the header ends after the hashes; a transform, the recipes' frame and an inner patch from old with its
// compressed streams inflated to new with them inflated follow.
inline constexpr std::uint64_t kTransformed = 64;
// flags bit 7, alone: the patch turns one folder into another, which a patch of one file never does.
inline constexpr std::uint64_t kTreePatch = 128;
// A map block is two LEB128 values.
inline constexpr std::uint64_t kMinMapBlock = 2;
// What the applier holds per map block, per overlay field and per table unit.
inline constexpr std::uint64_t kMapBlockBytes = 16;
inline constexpr std::uint64_t kOverlayFieldBytes = 16;
inline constexpr std::uint64_t kTableUnitBytes = 8;
// What the applier holds per element an exe group lists: the element, and a copy of it.
inline constexpr std::uint64_t kElementBytes = 128;
// The finder reads old through a window of this size when old is not in memory.
inline constexpr std::uint64_t kFinderWindow = std::uint64_t{1} << 20;

// A frame's codec on the wire: 0 for a frame stored as it is, 1 for zstd frames in the magicless format, 2 for raw
// LZMA2 streams and 3 for standard LZ4 frames of 64 KiB blocks. Codec::kDefault never reaches a patch.
static_assert(static_cast<int>(Codec::kZstd) == 1 && static_cast<int>(Codec::kLzma2) == 2 &&
	      static_cast<int>(Codec::kLz4) == 3);
inline constexpr std::uint64_t kCodecs = 4;

constexpr std::uint64_t wire_codec(Codec codec) noexcept
{
	return codec == Codec::kRaw ? 0 : static_cast<std::uint64_t>(codec);
}

// A wire codec below kCodecs.
constexpr Codec codec_of_wire(std::uint64_t wire) noexcept
{
	return wire == 0 ? Codec::kRaw : static_cast<Codec>(wire);
}

// flags bits 2 to 4: the patch has frames of zstd, LZMA2 and LZ4, so the applier holds a decoder of each.
constexpr std::uint64_t codec_flag(Codec codec) noexcept
{
	return codec == Codec::kRaw ? 0 : std::uint64_t{2} << wire_codec(codec);
}
inline constexpr std::uint64_t kCodecFlags = codec_flag(Codec::kZstd) | codec_flag(Codec::kLzma2) |
					     codec_flag(Codec::kLz4);

// A frame as the patch states it: its codec and its size in the patch.
struct Frame {
	Codec codec = Codec::kRaw;
	std::uint64_t size = 0;
};

// A chunk's sections, in the order their streams follow each other in a group.
inline constexpr std::size_t kControl = 0;
inline constexpr std::size_t kRuns = 1;
inline constexpr std::size_t kOthers = 2;
inline constexpr std::size_t kLiterals = 3;
inline constexpr std::size_t kSections = 4;
using Sections = std::array<std::uint64_t, kSections>;

// A group of the index: how many chunks, after those of the groups before it, it holds, and the frame of each of its
// sections' streams. Each stream is its chunks' sections of that kind one after another.
struct GroupEntry {
	std::uint64_t chunks = 0;
	std::array<Frame, kSections> frames{};
};

// A chunk of the index: the bytes of each of its sections, and its hash, which the index states only when there is
// more than one chunk and the patch is not compact.
struct ChunkEntry {
	Sections sizes{};
	ChunkHash hash{};
};

// What the applier holds of the index per chunk: there are no more groups than chunks.
inline constexpr std::uint64_t kEntryBytes = 128;
static_assert(sizeof(GroupEntry) + sizeof(ChunkEntry) <= kEntryBytes);
// weld's differ starts a new group after the chunk that brings a group's sections to this many bytes.
inline constexpr std::uint64_t kGroupContent = std::uint64_t{32} << 20;

// An executable inside old that the rules read: length bytes from offset, read as a file of their own.
struct ExeElement {
	std::uint64_t offset = 0;
	std::uint64_t length = 0;
	// The values of ExeFormat.
	std::uint64_t format = 0;
	std::uint64_t map_size = 0;
	std::uint64_t map_blocks = 0;
	std::uint64_t overlay_fields = 0;
	std::uint64_t table_entries = 0;

	friend bool operator==(const ExeElement &, const ExeElement &) = default;
};

// The sizes are the elements' sums and format the first element's when the group lists elements.
struct ExeGroup {
	std::uint64_t rules = kExeRules;
	std::uint64_t format = 0;
	std::uint64_t map_size = 0;
	std::uint64_t map_blocks = 0;
	std::uint64_t overlay_fields = 0;
	std::uint64_t table_entries = 0;
	Frame map_frame;
	// Null when old is read as one executable. Shared so that copying a header cannot throw.
	std::shared_ptr<const std::vector<ExeElement>> listed;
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
	// No group's sections hold more bytes than this.
	std::uint64_t group_size = 0;
	// Present when flags has kExecutableAware.
	ExeGroup exe;

	bool executable_aware() const noexcept { return (flags & kExecutableAware) != 0; }
	bool transformed() const noexcept { return (flags & kTransformed) != 0; }
	std::uint64_t element_count() const noexcept
	{
		if (!executable_aware()) {
			return 0;
		}
		return exe.listed != nullptr ? exe.listed->size() : 1;
	}
	// Whether the index states each chunk's hash.
	bool chunk_hashes() const noexcept { return (flags & kCompactHashes) == 0 && chunk_count() > 1; }
	std::uint64_t chunk_count() const noexcept
	{
		return chunk_size == 0 ? 0 : (new_size / chunk_size) + (new_size % chunk_size != 0 ? 1 : 0);
	}
	// New bytes chunk index produces: chunk_size, or what is left for the last one.
	std::uint64_t chunk_length(std::uint64_t index) const noexcept
	{
		return std::min(chunk_size, new_size - (index * chunk_size));
	}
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

// The elements an executable-aware patch's rules read: those it lists, or old as one.
std::vector<ExeElement> exe_elements(const Header &header);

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

void put_frame(std::vector<std::byte> &out, const Frame &frame);
// Reads a frame's codec and size. A codec the reader does not know makes the patch unsupported, and one the flags do
// not state makes it invalid.
std::expected<Frame, Error> get_frame(PatchInput &input, std::uint64_t flags) noexcept;

std::vector<std::byte> encode_header(const Header &header);
std::expected<Header, Error> decode_header(PatchInput &input) noexcept;
// Appends the index to out, with the chunks' hashes when hashes is set.
void encode_index(std::span<const GroupEntry> groups, std::span<const ChunkEntry> chunks, bool hashes,
		  std::vector<std::byte> &out);
// Reads the index into groups and chunks, which hold the header's chunk_count() entries each, and returns how many
// groups it has.
std::expected<std::size_t, Error> decode_index(PatchInput &input, const Header &header, std::span<GroupEntry> groups,
					       std::span<ChunkEntry> chunks) noexcept;
// The bytes of each section stream of each group, from the chunks the index gives it.
std::vector<Sections> group_sections(std::span<const GroupEntry> groups, std::span<const ChunkEntry> chunks);

std::uint64_t memory_needed(const Header &header) noexcept;
// The bytes the applier's finder needs for its taken-bytes bitmap and read window beyond the source buffers, which it
// borrows before the first chunk.
std::uint64_t finder_extra(const Header &header) noexcept;
PatchInfo patch_info(const Header &header) noexcept;

} // namespace weld::detail
