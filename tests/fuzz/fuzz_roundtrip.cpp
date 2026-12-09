#include "engine/memory_io.hpp"

#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// Input: a byte for the level and the chunk size, the old file's size as two little-endian bytes, the old file, then
// the new file. The old file's size picks the profile, and the codec of the patch in chunks.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> input = std::as_bytes(std::span(data, size));
	if (input.size() < 3) {
		return 0;
	}
	const auto old_size = static_cast<std::size_t>(input[1]) | (static_cast<std::size_t>(input[2]) << 8);
	if (input.size() - 3 < old_size) {
		return 0;
	}
	constexpr std::array kLevels{1, 3, 9, 19};
	const auto settings = static_cast<std::size_t>(input[0]);
	const int level = kLevels[settings % kLevels.size()];
	const std::span<const std::byte> old_data = input.subspan(3, old_size);
	const std::span<const std::byte> new_data = input.subspan(3 + old_size);
	constexpr std::array kProfiles{weld::Profile::kBalanced, weld::Profile::kFast, weld::Profile::kMax};
	const weld::Profile profile = kProfiles[(old_size / 4) % kProfiles.size()];
	const auto patch = weld::diff(old_data, new_data, {.profile = profile, .level = level});
	if (!patch) {
		__builtin_trap();
	}
	const auto rebuilt = weld::apply(old_data, *patch);
	if (!rebuilt || !std::ranges::equal(*rebuilt, new_data)) {
		__builtin_trap();
	}

	// Chunks of 64 bytes to 8 KB in groups of one chunk to all of them, checked by the differ through small
	// buffers, cross the applier's boundaries often.
	constexpr std::array kCodecs{weld::Codec::kZstd, weld::Codec::kLzma2, weld::Codec::kLz4, weld::Codec::kRaw};
	const auto chunked = weld::detail::diff(
		old_data, new_data, {.profile = profile, .level = level, .codec = kCodecs[old_size % kCodecs.size()]},
		{.chunk_size = std::uint64_t{64} << ((settings / kLevels.size()) % 8),
		 .check_buffers = weld::detail::kSmallBuffers,
		 .group_content = std::uint64_t{1} << (((settings / 32) % 8) * 3)});
	if (!chunked) {
		__builtin_trap();
	}
	const auto from_chunks = weld::apply(old_data, *chunked);
	if (!from_chunks || !std::ranges::equal(*from_chunks, new_data)) {
		__builtin_trap();
	}
	weld::detail::SpanOld old_file{old_data};
	weld::detail::SpanSource source{*chunked};
	std::vector<std::byte> piped;
	auto sink = [&](std::span<const std::byte> out) {
		piped.insert(piped.end(), out.begin(), out.end());
		return true;
	};
	if (!weld::detail::apply_buffered(weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
					  weld::detail::writer(sink), {}, {.decompress = true, .write_from = 0},
					  weld::detail::kSmallBuffers) ||
	    !std::ranges::equal(piped, new_data)) {
		__builtin_trap();
	}
	return 0;
}
