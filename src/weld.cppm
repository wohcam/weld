module;

#include <weld/config.hpp>

#if !WELD_IMPORT_STD
#include <string_view>
#endif

export module weld;

#if WELD_IMPORT_STD
import std;
#endif

#define WELD_MODULE
#undef WELD_EXPORT
#define WELD_EXPORT export

extern "C++" {
#include "weld/weld.hpp"
}
