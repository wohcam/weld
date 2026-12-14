#pragma once

#include "config.hpp" // IWYU pragma: export

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <string>
#include <string_view>
#endif
#endif

namespace weld {

WELD_EXPORT enum class ErrorCode : std::uint8_t {
	kInvalidPatch = 1,
	kUnsupported = 2,
	kLimits = 3,
	kOldMismatch = 4,
	kNewMismatch = 5,
	// A read or write failed: of a file, or of a callable, which a callable that throws counts as.
	kIo = 6,
	kExists = 7,
	kCancelled = 8,
	kOutOfMemory = 9,
	kInvalidArgument = 10,
	// weld_set_allocator while calls run or memory weld allocated is held.
	kBusy = 11,
	// An exception inside weld that is neither out of memory nor an I/O error.
	kInternal = 12,
};

// The members leave no tail padding, which a std::expected could otherwise lay out differently from one compile to
// another.
WELD_EXPORT struct Error {
	ErrorCode code = ErrorCode::kInternal;
	// The code of the system call that failed, GetLastError's on Windows and errno elsewhere, or 0 when none did.
	std::uint32_t system_error = 0;
	// Bytes of the patch read when the error was found; 0 when the patch is not involved.
	std::uint64_t offset = 0;
	std::string detail;
};

// A short description of the code, as weld_error_name gives in C, or "unknown error" for a value weld does not know.
WELD_EXPORT [[nodiscard]] std::string_view error_name(ErrorCode code) noexcept;

} // namespace weld
