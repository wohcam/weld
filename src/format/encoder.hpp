#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>
#include <weld/patch.hpp>

#include "core/hash.hpp"
#include "core/types.hpp"
#include "format/format.hpp"

#include <zstd.h>

#if WELD_IMPORT_STD
import std;
#else
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>
#endif

namespace weld::detail {

class Workers;

struct EncodeOptions {
	int level = 19;
	int window_log = 23;
	// Frames that the codec does not shrink, and all frames for kRaw, are stored as they are.
	Codec codec = Codec::kZstd;
	unsigned threads = 1;
	// Memory the encoder may hold while it compresses, zstd's included, or 0 for no budget. It runs fewer zstd
	// workers to fit, down to one.
	std::uint64_t memory_budget = 0;
	std::uint64_t held = 0;
	std::uint64_t chunk_size = kMinChunk;
	std::uint64_t group_content = kGroupContent;
	// A frame whose sampled bytes look random is stored as it is without trying the codec.
	bool raw_noise = false;
	// zstd codes the frames that are small beside the new file at higher levels, which takes next to no time.
	bool raise_level = false;
};

// content as one frame of options.codec, which is not kRaw; window_log gets the window the frame states.
std::expected<std::vector<std::byte>, Error> compress_frame(std::span<const std::byte> content,
							    const EncodeOptions &options, std::uint64_t held,
							    std::uint64_t &window_log);

// The chunks' sections before they are compressed: each kind of section of every chunk one after another, and each
// chunk's sizes.
struct PreparedPatch {
	std::array<std::unique_ptr<std::byte[]>, kSections> sections;
	Sections sizes{};
	std::vector<Sections> chunks;
	std::uint64_t chunk_size = 0;
	std::uint64_t max_control = 0;

	std::span<const std::byte> section(std::size_t s) const noexcept
	{
		return {sections[s].get(), static_cast<std::size_t>(sizes[s])};
	}
};

// Bytes of a prepared patch's sections, and what holding them takes.
std::uint64_t prepared_size(const PreparedPatch &prepared) noexcept;
std::uint64_t prepared_capacity(const PreparedPatch &prepared) noexcept;
void release(PreparedPatch &prepared) noexcept;

// The hashes a patch states: of old as it is, of new, and of each chunk of new when there is more than one.
struct PatchHashes {
	Hash old_hash{};
	Hash new_hash{};
	std::vector<ChunkHash> chunks;
};

// The hashes of new's chunks of chunk_size bytes, on workers when there are any; none for one chunk or none.
// release, when given, gets each chunk once it is hashed.
std::vector<ChunkHash> hash_chunks(std::span<const std::byte> new_data, std::uint64_t chunk_size,
				   Workers *workers = nullptr, Release release = nullptr);

// The patch hashes of old and new as independent jobs, each a leaf of a file or a chunk of new, so that they can run
// beside other work. Distinct jobs may run at once.
class HashJobs {
public:
	HashJobs(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::uint64_t chunk_size);
	std::size_t count() const noexcept { return old_leaves_.size() + new_leaves_.size() + chunks_.size(); }
	void run(std::size_t job) noexcept;
	// The hashes once every job ran.
	PatchHashes finish();

private:
	std::span<const std::byte> old_;
	std::span<const std::byte> new_;
	std::size_t chunk_size_;
	std::vector<Hash> old_leaves_;
	std::vector<Hash> new_leaves_;
	std::vector<ChunkHash> chunks_;
};

// New bytes of a copy and the old bytes they are coded against, of the same length.
struct DifferencePair {
	std::span<const std::byte> new_bytes;
	std::span<const std::byte> old_bytes;
};

// Codes the differences (new minus old) of the pairs, taken in order as one sequence, as (zero run, other run)
// length pairs and the other bytes. A lone zero between other bytes stays among them, where it compresses better
// than as a run. No pair is empty.
void split_zero_runs(std::span<const DifferencePair> pairs, std::vector<std::byte> &runs,
		     std::vector<std::byte> &others);

// Sets up context to compress a body as the encoder does, on the given number of workers.
std::size_t configure(ZSTD_CCtx *context, const EncodeOptions &options, unsigned workers) noexcept;

// What zstd allocates at most to compress a body of this size as the encoder does, on the given number of workers.
std::uint64_t zstd_memory(std::size_t body, const EncodeOptions &options, unsigned workers) noexcept;

// How many zstd workers the encoder runs for a body of this size while it holds held bytes besides zstd's.
unsigned zstd_workers(std::size_t body, const EncodeOptions &options, std::uint64_t held) noexcept;

// What makes a patch executable-aware: the header's exe group, whose map fields finish_patch sets, the map, which
// goes in a frame of its own before the chunks' frames, and the hash of old as it is, where the chunks are coded
// against old as predicted.
struct ExeEncoding {
	ExeGroup group;
	std::span<const std::byte> map;
	Hash old_hash{};
};

// Builds the chunks' contents from the copies the matcher found, without compressing them yet. Chunks are chunk_size
// new bytes, or new's size when that is smaller. release, when given, gets each chunk's stretch of new and of old once
// the chunk is built on workers. hashes, when given, runs on the same workers as the chunks.
PreparedPatch prepare_patch(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			    std::span<const Copy> copies, std::uint64_t chunk_size, Workers *workers = nullptr,
			    Release release = nullptr, HashJobs *hashes = nullptr);

// Groups the chunks into groups of about options.group_content bytes of sections, compresses each group's section
// streams and any executable map in frames of their own, kept as they are where that is no larger, and writes the final
// patch bytes. With workers, frames are compressed side by side on them.
std::expected<std::vector<std::byte>, Error> finish_patch(const PreparedPatch &prepared, std::uint64_t old_size,
							  std::uint64_t new_size, const PatchHashes &hashes,
							  const EncodeOptions &options,
							  const ExeEncoding *exe = nullptr, Workers *workers = nullptr);

// Writes a whole patch from the copies the matcher found. The options must be in range.
std::expected<std::vector<std::byte>, Error> encode(std::span<const std::byte> old_data,
						    std::span<const std::byte> new_data, std::span<const Copy> copies,
						    const EncodeOptions &options, const ExeEncoding *exe = nullptr);

} // namespace weld::detail
