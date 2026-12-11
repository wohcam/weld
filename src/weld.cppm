module;

#include <weld/config.hpp>

#if !WELD_IMPORT_STD
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#endif

export module weld;

#if WELD_IMPORT_STD
import std;
#endif

#define WELD_MODULE
#undef WELD_EXPORT
#define WELD_EXPORT export

// MSVC emits C5244 on angle-bracket includes inside a module purview.
extern "C++" {
#include "weld/weld.hpp"
}
