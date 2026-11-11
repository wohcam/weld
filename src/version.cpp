#include <weld/version.hpp>

#if !WELD_IMPORT_STD
#include <string_view>
#endif

namespace weld {

std::string_view version() noexcept
{
	return WELD_VERSION;
}

} // namespace weld
