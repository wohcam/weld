#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <string_view>
#endif

namespace weld::detail {

Error make_error(ErrorCode code, std::uint64_t offset, std::string_view detail) noexcept;

} // namespace weld::detail
