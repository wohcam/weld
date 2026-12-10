#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#include "core/types.hpp" // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#endif

namespace weld::detail {

class Workers;

// An executable inside a larger file: length bytes from offset, of a format weld reads.
struct Element {
	std::uint64_t offset = 0;
	std::uint64_t length = 0;
	ExeFormat format = ExeFormat::kPe;

	friend bool operator==(const Element &, const Element &) = default;
};

// How long the executable that starts data is, as its headers say, or 0 when data does not start with one whose
// headers and contents lie inside data.
std::uint64_t executable_extent(std::span<const std::byte> data) noexcept;

// The executables inside data, in order: each starts with its format's magic, is as long as its headers say and
// parses as a file of that length; one that starts inside another found before it is left out.
std::vector<Element> find_elements(std::span<const std::byte> data, Workers *workers = nullptr);

} // namespace weld::detail
