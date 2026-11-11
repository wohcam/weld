#pragma once

#include "config.hpp" // IWYU pragma: export

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <string_view>
#endif
#endif

namespace weld {

WELD_EXPORT [[nodiscard]] std::string_view version() noexcept;

} // namespace weld
