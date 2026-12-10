#include "transform/deflate.hpp"

#include <weld/weld.hpp>

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <vector>

namespace {

std::vector<std::byte> gzip(std::span<const std::byte> data, int level)
{
	std::vector<std::byte> out{std::byte{0x1F}, std::byte{0x8B}, std::byte{8}, std::byte{0}, std::byte{0},
				   std::byte{0},    std::byte{0},    std::byte{0}, std::byte{0}, std::byte{3}};
	z_stream s{};
	if (deflateInit2(&s, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
		__builtin_trap();
	}
	std::vector<std::byte> body(deflateBound(&s, static_cast<uLong>(data.size())) + 64);
	s.next_in = reinterpret_cast<const Bytef *>(data.data());
	s.avail_in = static_cast<uInt>(data.size());
	s.next_out = reinterpret_cast<Bytef *>(body.data());
	s.avail_out = static_cast<uInt>(body.size());
	deflate(&s, Z_FINISH);
	body.resize(s.total_out);
	deflateEnd(&s);
	out.insert(out.end(), body.begin(), body.end());
	out.resize(out.size() + 8);
	return out;
}

} // namespace

// Input: a mode byte, then for mode 0 a raw DEFLATE stream, which must come back exactly from its plaintext and recipe
// when it parses; for mode 1 a plaintext size as two bytes, the plaintext and a recipe, which must not crash; for mode
// 2 two halves, old's plaintext and new's (split where the second byte says), each deflated into a gzip member at the
// level the first byte gives, whose patch must rebuild new.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const std::span<const std::byte> input = std::as_bytes(std::span(data, size));
	if (input.size() < 3) {
		return 0;
	}
	const auto mode = static_cast<unsigned>(input[0]) % 3;
	const std::span<const std::byte> rest = input.subspan(1);
	namespace deflate = weld::detail::deflate;
	if (mode == 0) {
		const std::optional<deflate::Stream> stream = deflate::parse(rest, std::uint64_t{1} << 22);
		if (!stream) {
			return 0;
		}
		std::vector<std::byte> plain(stream->plain.size());
		if (!deflate::inflate(rest.first(static_cast<std::size_t>(stream->size)), plain) ||
		    plain != stream->plain) {
			__builtin_trap();
		}
		const std::optional<std::vector<std::byte>> recipe = deflate::best_recipe(*stream);
		if (!recipe) {
			return 0;
		}
		const std::optional<std::vector<std::byte>> rebuilt = deflate::rebuild(stream->plain, *recipe);
		if (!rebuilt || !std::ranges::equal(*rebuilt, rest.first(static_cast<std::size_t>(stream->size)))) {
			__builtin_trap();
		}
		return 0;
	}
	if (mode == 1) {
		const auto plain_size = static_cast<std::size_t>(rest[0]) | (static_cast<std::size_t>(rest[1]) << 8);
		if (rest.size() - 2 < plain_size) {
			return 0;
		}
		static_cast<void>(deflate::rebuild(rest.subspan(2, plain_size), rest.subspan(2 + plain_size)));
		return 0;
	}
	const std::size_t split = (static_cast<std::size_t>(rest[0]) * (rest.size() - 1)) / 255;
	const int level = 1 + ((static_cast<int>(input[0]) / 3) % 9);
	const std::span<const std::byte> body = rest.subspan(1);
	const std::vector<std::byte> old_data = gzip(body.first(std::min(split, body.size())), level);
	const std::vector<std::byte> new_data = gzip(body.subspan(std::min(split, body.size())), level);
	const std::expected<std::vector<std::byte>, weld::Error> patch = weld::diff(old_data, new_data, {.threads = 1});
	if (!patch) {
		__builtin_trap();
	}
	const std::expected<std::vector<std::byte>, weld::Error> rebuilt = weld::apply(old_data, *patch);
	if (!rebuilt || *rebuilt != new_data) {
		__builtin_trap();
	}
	return 0;
}
