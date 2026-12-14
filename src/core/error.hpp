#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <expected>
#include <string_view>
#include <system_error>
#include <type_traits>
#endif

namespace weld::detail {

Error make_error(ErrorCode code, std::uint64_t offset, std::string_view detail) noexcept;

// The code of the failed system call that error holds, GetLastError's on Windows and errno elsewhere, or 0 when none
// did.
std::uint32_t system_code(std::error_code error) noexcept;

// The error for the exception being handled, so it is called only in a catch block: kOutOfMemory for std::bad_alloc
// (std::bad_array_new_length among them) and std::length_error, kIo with its system code for std::system_error
// (std::filesystem::filesystem_error among them), and kInternal for anything else.
Error caught_error(std::uint64_t offset = 0) noexcept;

// Runs body, which returns a std::expected of an Error, and turns an exception it lets out into caught_error's.
template<class Body> std::invoke_result_t<const Body &> guarded(const Body &body) noexcept
{
	try {
		return body();
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

} // namespace weld::detail
