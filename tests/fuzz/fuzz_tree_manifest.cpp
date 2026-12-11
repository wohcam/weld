#include "tree/manifest.hpp"

#include <weld/error.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <span>
#include <vector>

// A manifest that decodes must encode to one that decodes to the same encoding: what the decoder accepts, it reads
// completely.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::expected<weld::detail::Manifest, weld::Error> first =
		weld::detail::decode_manifest(std::as_bytes(std::span(data, size)));
	if (!first) {
		return 0;
	}
	const std::vector<std::byte> encoded = weld::detail::encode_manifest(*first);
	const std::expected<weld::detail::Manifest, weld::Error> second = weld::detail::decode_manifest(encoded);
	if (!second || weld::detail::encode_manifest(*second) != encoded) {
		std::abort();
	}
	return 0;
}
