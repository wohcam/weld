#include "core/error.hpp"

#include <weld/error.hpp>

#if !WELD_IMPORT_STD
#include <cstdint>
#include <exception>
#include <new>
#include <stdexcept>
#include <string_view>
#include <system_error>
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

std::uint32_t system_code(std::error_code error) noexcept
{
#ifdef _WIN32
	// A code of the generic category stands for a failure no system call reported.
	return error.category() == std::system_category() ? static_cast<std::uint32_t>(error.value()) : 0;
#else
	// Both the system and the generic category hold errno values.
	return static_cast<std::uint32_t>(error.value());
#endif
}

Error caught_error(std::uint64_t offset) noexcept
{
	try {
		throw;
	} catch (const std::bad_alloc &) {
		return make_error(ErrorCode::kOutOfMemory, offset, "out of memory");
	} catch (const std::length_error &) {
		return make_error(ErrorCode::kOutOfMemory, offset, "out of memory");
	} catch (const std::system_error &error) {
		Error out = make_error(ErrorCode::kIo, offset, error.what());
		out.system_error = system_code(error.code());
		return out;
	} catch (const std::exception &error) {
		return make_error(ErrorCode::kInternal, offset, error.what());
	} catch (...) {
		return make_error(ErrorCode::kInternal, offset, "an exception that is not a std::exception");
	}
}

} // namespace weld::detail
