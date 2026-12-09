#include "exe/exe_predict.hpp"
#include "engine/memory_io.hpp"

#include <weld/weld.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

namespace {

void check_rebuilds(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
		    const std::expected<std::vector<std::byte>, weld::Error> &patch)
{
	if (!patch) {
		__builtin_trap();
	}
	const auto rebuilt = weld::apply(old_data, *patch);
	if (!rebuilt || !std::ranges::equal(*rebuilt, new_data)) {
		__builtin_trap();
	}
}

} // namespace

// Input: a byte for the level and the chunk size, the old file's size as two little-endian bytes, the map's size as a
// byte, an address map as a patch holds it, the old file, then the new file. The differ checks each patch through
// small buffers, so the reference finder also reads old through a window of a few KiB. The old file's size picks the
// codec and the profile.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> input = std::as_bytes(std::span(data, size));
	if (input.size() < 4) {
		return 0;
	}
	const auto old_size = static_cast<std::size_t>(input[1]) | (static_cast<std::size_t>(input[2]) << 8);
	const auto map_size = static_cast<std::size_t>(input[3]);
	if (input.size() - 4 < map_size || input.size() - 4 - map_size < old_size) {
		return 0;
	}
	const std::span<const std::byte> map_bytes = input.subspan(4, map_size);
	const std::span<const std::byte> old_data = input.subspan(4 + map_size, old_size);
	const std::span<const std::byte> new_data = input.subspan(4 + map_size + old_size);

	// The blocks up to the first that a patch's map could not hold.
	std::vector<weld::detail::Block> map;
	weld::detail::MapDecoder decoder;
	std::size_t at = 0;
	const auto next = [&]() -> std::optional<std::byte> {
		return at < map_bytes.size() ? std::optional(map_bytes[at++]) : std::nullopt;
	};
	while (at < map_bytes.size()) {
		const std::optional<weld::detail::Block> block = decoder.next(next);
		if (!block) {
			break;
		}
		map.push_back(*block);
	}

	constexpr std::array kLevels{1, 3, 9, 19};
	const auto settings = static_cast<std::size_t>(input[0]);
	constexpr std::array kCodecs{weld::Codec::kZstd, weld::Codec::kLzma2, weld::Codec::kLz4, weld::Codec::kRaw};
	constexpr std::array kProfiles{weld::Profile::kBalanced, weld::Profile::kFast, weld::Profile::kMax};
	const weld::DiffOptions options{.profile = kProfiles[(old_size / 4) % kProfiles.size()],
					.level = kLevels[settings % kLevels.size()],
					.codec = kCodecs[old_size % kCodecs.size()],
					.threads = 1};
	const weld::detail::DiffLayout layout{.chunk_size = std::uint64_t{64} << ((settings / kLevels.size()) % 8),
					      .check_buffers = weld::detail::kSmallBuffers,
					      .group_content = std::uint64_t{1} << (((settings / 32) % 8) * 3)};

	// Any map is valid: a poor one only gives the copies a worse old to read.
	const auto forced = weld::detail::diff_executable(old_data, new_data, map, options, layout);
	if (forced || forced.error().code != weld::ErrorCode::kInvalidArgument) {
		check_rebuilds(old_data, new_data, forced);
	}
	check_rebuilds(old_data, new_data, weld::detail::diff(old_data, new_data, options, layout));
	return 0;
}
