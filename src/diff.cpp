#include <zstd.h>

#include "encoder.hpp"
#include "format.hpp"
#include "memory_io.hpp"
#include "matcher.hpp"
#include "suffix_array.hpp"

#include <weld/error.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <limits>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

Error cancelled() noexcept
{
	return make_error(ErrorCode::kCancelled, 0, "cancelled");
}

template<class Index>
std::vector<Copy> find_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data)
{
	std::vector<Index> sa(old_data.size());
	build_suffix_array<Index>(old_data, sa);
	Workers one(1);
	const auto ranges = prefix_ranges<Index>(old_data, sa, one);
	return match<Index>(old_data, sa, ranges, new_data, nullptr, LiteralPricing::kPlain);
}

struct Compare {
	std::span<const std::byte> expected;

	bool operator()(std::span<const std::byte> data) noexcept
	{
		if (data.size() > expected.size() || !std::ranges::equal(data, expected.first(data.size()))) {
			return false;
		}
		expected = expected.subspan(data.size());
		return true;
	}
};

std::expected<std::vector<std::byte>, Error> make_patch(std::span<const std::byte> old_data,
							std::span<const std::byte> new_data, const DiffOptions &options)
{
	if (options.level < 1 || options.level > ZSTD_maxCLevel()) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, "the compression level is out of range"));
	}
	if (std::cmp_less(options.window_log, kMinWindowLog) || std::cmp_greater(options.window_log, kMaxWindowLog)) {
		return std::unexpected(make_error(ErrorCode::kInvalidArgument, 0, "the window log is out of range"));
	}
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	const std::vector<Copy> copies = old_data.size() < std::numeric_limits<std::uint32_t>::max()
						 ? find_copies<std::uint32_t>(old_data, new_data)
						 : find_copies<std::uint64_t>(old_data, new_data);
	if (options.stop.stop_requested()) {
		return std::unexpected(cancelled());
	}
	std::expected<std::vector<std::byte>, Error> patch =
		encode(old_data, new_data, copies, {.level = options.level, .window_log = options.window_log});
	if (!patch) {
		return patch;
	}

	SpanOld old_file{old_data};
	SpanSource source{*patch};
	Compare compare{new_data};
	ApplyOptions check;
	check.memory_limit = std::numeric_limits<std::uint64_t>::max();
	check.verify_old = false;
	check.stop = options.stop;
	std::expected<void, Error> applied = apply(old_reader(old_file), patch_reader(source), writer(compare), check);
	if (!applied) {
		if (applied.error().code == ErrorCode::kCancelled) {
			return std::unexpected(std::move(applied.error()));
		}
		return std::unexpected(
			make_error(ErrorCode::kNewMismatch, 0, "the patch does not rebuild the new file"));
	}
	return patch;
}

} // namespace

std::expected<void, Error> diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data, Writer out,
				const DiffOptions &options) noexcept
{
	std::expected<std::vector<std::byte>, Error> patch = weld::diff(old_data, new_data, options);
	if (!patch) {
		return std::unexpected(std::move(patch.error()));
	}
	if (!out.write(out.context, *patch)) {
		return std::unexpected(make_error(ErrorCode::kIo, 0, "writing the patch failed"));
	}
	return {};
}

} // namespace weld::detail

namespace weld {

std::expected<std::vector<std::byte>, Error>
diff(std::span<const std::byte> old_data, std::span<const std::byte> new_data, const DiffOptions &options) noexcept
{
	try {
		return detail::make_patch(old_data, new_data, options);
	} catch (const std::exception &) {
		return std::unexpected(detail::make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
}

} // namespace weld
