#include "transform/deflate_recipe.hpp"

#include "core/varint.hpp"
#include "transform/deflate.hpp"
#include "transform/deflate_codes.hpp"

#if !WELD_IMPORT_STD
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail::deflate {
namespace recipe {
namespace {

class Reader {
public:
	explicit Reader(coding::Bytes input) : remaining_(input) {}
	std::optional<std::byte> byte() noexcept
	{
		if (remaining_.empty()) {
			return std::nullopt;
		}
		const auto value = remaining_.front();
		remaining_ = remaining_.subspan(1);
		return value;
	}
	std::optional<std::uint64_t> number() noexcept
	{
		return get_uleb([&] { return byte(); });
	}
	std::size_t left() const noexcept { return remaining_.size(); }

	bool read(Token &token)
	{
		const auto length = number();
		if (!length) {
			return false;
		}
		if (*length == 0) {
			return true;
		}
		if (*length < coding::kMinMatch || *length > coding::kMaxMatch) {
			return false;
		}
		const auto distance = number();
		if (!distance || *distance >= 32768) {
			return false;
		}
		token = {static_cast<std::uint16_t>(*length), static_cast<std::uint16_t>(*distance + 1)};
		return true;
	}
	bool read(Override &change)
	{
		const auto flags = byte();
		if (!flags || *flags == std::byte{} || *flags > std::byte{15}) {
			return false;
		}
		change.boundary = static_cast<Boundary>(static_cast<unsigned>(*flags) & 3U);
		change.method = static_cast<Method>(static_cast<unsigned>(*flags) >> 2U);
		if (change.counted()) {
			const auto count = number();
			if (!count) {
				return false;
			}
			change.count = *count;
		}
		if (change.method == Method::kDynamic) {
			const auto size = number();
			if (!size || *size > 400 || *size > left()) {
				return false;
			}
			change.header.reserve(*size);
			for (const auto value : remaining_.first(*size)) {
				change.header.push_back(static_cast<std::uint8_t>(value));
			}
			remaining_ = remaining_.subspan(*size);
		}
		return true;
	}
	// Each change needs at least a gap and a value. Bound allocations before trusting the count.
	template<class Value> bool changes(std::vector<Change<Value>> &entries, std::uint64_t size)
	{
		const auto count = number();
		if (!count || *count > left() / 2) {
			return false;
		}
		entries.reserve(*count);
		std::uint64_t next = 0;
		for (std::uint64_t i = 0; i < *count; ++i) {
			const auto gap = number();
			Value value;
			if (!gap || *gap > size || !read(value)) {
				return false;
			}
			next += *gap;
			entries.push_back({next++, std::move(value)});
		}
		return true;
	}
	bool advance(Checkpoint &point, std::uint64_t size)
	{
		const auto step = number();
		const auto back = number();
		const auto packed = byte();
		const auto length = number();
		const auto distance = number();
		const auto window = number();
		const auto emissions = number();
		const auto blocks = number();
		if (!step || !back || !packed || !length || !distance || !window || !emissions || !blocks) {
			return false;
		}
		const auto flags = static_cast<unsigned>(*packed);
		if (*step == 0 || *step > size - point.position || *back > 1 || flags > 31 ||
		    *length > coding::kMaxMatch || *emissions > size || *blocks == 0 || *blocks > size) {
			return false;
		}
		point.position += static_cast<std::uint32_t>(*step);
		if (*distance > point.position || *window > (point.position >> 15U)) {
			return false;
		}
		point.block_start = point.position - static_cast<std::uint32_t>(*back);
		point.inserted = point.position + ((flags >> 1U) & 1U);
		point.pending = (flags & 1U) != 0;
		point.bit = flags >> 2U;
		point.length = static_cast<unsigned>(*length);
		point.source = point.position - static_cast<std::uint32_t>(*distance);
		point.base = *window << 15U;
		point.emissions += *emissions;
		point.blocks += *blocks;
		return point.inserted <= size;
	}

private:
	coding::Bytes remaining_;
};

void write(std::vector<std::byte> &out, Token token)
{
	put_uleb(out, token.length);
	if (token.length != 0) {
		put_uleb(out, token.distance - 1U);
	}
}

void write(std::vector<std::byte> &out, const Override &change)
{
	out.push_back(static_cast<std::byte>(static_cast<unsigned>(change.boundary) |
					     (static_cast<unsigned>(change.method) << 2U)));
	if (change.counted()) {
		put_uleb(out, change.count);
	}
	if (change.method == Method::kDynamic) {
		put_uleb(out, change.header.size());
		for (auto value : change.header) {
			out.push_back(static_cast<std::byte>(value));
		}
	}
}

template<class Value> void write_changes(std::vector<std::byte> &out, const std::vector<Change<Value>> &entries)
{
	put_uleb(out, entries.size());
	std::uint64_t next = 0;
	for (const auto &entry : entries) {
		put_uleb(out, entry.at - next);
		write(out, entry.value);
		next = entry.at + 1;
	}
}

} // namespace

std::vector<std::byte> encode(const Recipe &recipe)
{
	std::vector<std::byte> out{static_cast<std::byte>(recipe.level)};
	write_changes(out, recipe.tokens);
	write_changes(out, recipe.blocks);
	out.push_back(static_cast<std::byte>(recipe.tail));
	put_uleb(out, recipe.checkpoints.size());
	Checkpoint previous;
	for (const auto &point : recipe.checkpoints) {
		put_uleb(out, point.position - previous.position);
		put_uleb(out, point.position - point.block_start);
		const unsigned flags = static_cast<unsigned>(point.pending) |
				       ((point.inserted - point.position) << 1U) | (point.bit << 2U);
		out.push_back(static_cast<std::byte>(flags));
		put_uleb(out, point.length);
		put_uleb(out, point.position - point.source);
		put_uleb(out, point.base >> 15U);
		put_uleb(out, point.emissions - previous.emissions);
		put_uleb(out, point.blocks - previous.blocks);
		previous = point;
	}
	return out;
}

std::optional<Recipe> decode(coding::Bytes bytes, std::uint64_t size, bool &reserved)
{
	reserved = !bytes.empty() && bytes.front() >= std::byte{10};
	if (reserved || bytes.empty() || bytes.front() == std::byte{} || size >= kPlainLimit) {
		return std::nullopt;
	}
	Recipe result;
	result.level = static_cast<int>(bytes.front());
	Reader reader(bytes.subspan(1));
	if (!reader.changes(result.tokens, size) || !reader.changes(result.blocks, size)) {
		return std::nullopt;
	}
	const auto tail = reader.byte();
	const auto count = reader.number();
	if (!tail || !count || *count > size || *count > reader.left() / 8 || (result.level < 4 && *count != 0)) {
		return std::nullopt;
	}
	result.tail = static_cast<unsigned>(*tail);
	result.checkpoints.reserve(*count);
	Checkpoint point;
	for (std::uint64_t i = 0; i < *count; ++i) {
		if (!reader.advance(point, size)) {
			return std::nullopt;
		}
		result.checkpoints.push_back(point);
	}
	if (reader.left() != 0) {
		return std::nullopt;
	}
	return result;
}

} // namespace recipe

RecipeKind check_recipe(std::span<const std::byte> recipe, std::uint64_t plain_size)
{
	bool reserved = false;
	if (recipe::decode(recipe, plain_size, reserved)) {
		return RecipeKind::kValid;
	}
	return reserved ? RecipeKind::kReserved : RecipeKind::kMalformed;
}

} // namespace weld::detail::deflate
