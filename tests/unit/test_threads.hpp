#pragma once

#include "engine/memory_io.hpp"

#include <array>
#include <optional>

namespace weld_test {

// Every way apply can use threads: none besides the calling one, decompressing ahead, writing behind, and both, the
// writer for any size of new file.
inline constexpr std::array<weld::detail::ApplyThreads, 4> kEveryThreading{{
	{.decompress = false, .write_from = std::nullopt},
	{.decompress = true, .write_from = std::nullopt},
	{.decompress = false, .write_from = 0},
	{.decompress = true, .write_from = 0},
}};

} // namespace weld_test
