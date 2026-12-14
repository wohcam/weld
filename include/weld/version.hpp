#pragma once

#include "config.hpp" // IWYU pragma: export
#include "weld/version.h"

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <string_view>
#endif
#endif

namespace weld {

WELD_EXPORT inline constexpr int kVersionMajor = WELD_VERSION_MAJOR;
WELD_EXPORT inline constexpr int kVersionMinor = WELD_VERSION_MINOR;
WELD_EXPORT inline constexpr int kVersionPatch = WELD_VERSION_PATCH;
// major * 10000 + minor * 100 + patch.
WELD_EXPORT inline constexpr int kVersionNumber = WELD_VERSION_NUMBER;
// The version of the patch format weld writes.
WELD_EXPORT inline constexpr int kFormatVersion = WELD_FORMAT_VERSION;

WELD_EXPORT [[nodiscard]] std::string_view version() noexcept;

} // namespace weld
