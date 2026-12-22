#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/parallel.hpp"
#include "core/types.hpp" // IWYU pragma: export
#include "match/matcher.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <span>
#include <stop_token>
#include <vector>
#endif

namespace weld::detail {

// The copies that make new_data from old_data, in new order and apart, found at samples of both instead of at every
// position: first the long runs the two share, then what lies between them, for which old is expected to go on where the
// run before left it. The same for any number of workers. Incomplete once stop asks for it.
std::vector<Copy> quick_copies(std::span<const std::byte> old_data, std::span<const std::byte> new_data,
			       Workers &workers, const std::stop_token &stop);

// The first step of that alone, for runs of at least so many bytes.
SampledRuns quick_runs(std::span<const std::byte> old_data, std::span<const std::byte> new_data, std::size_t least,
		       Workers &workers);

} // namespace weld::detail
