#include "core/error.hpp"

#include <weld/error.hpp>

#if !WELD_IMPORT_STD
#include <cstdint>
#include <new>
#include <string_view>
#endif

namespace weld::detail {

Error make_error(ErrorCode code, std::uint64_t offset, std::string_view detail) noexcept
{
	Error error{.code = code, .offset = offset, .detail = {}};
	try {
		error.detail = detail;
	} catch (const std::bad_alloc &) {
		error.detail.clear();
	}
	return error;
}

} // namespace weld::detail
