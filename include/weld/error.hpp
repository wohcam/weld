#pragma once

#include "config.hpp" // IWYU pragma: export

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <string>
#endif
#endif

namespace weld {

WELD_EXPORT enum class ErrorCode : std::uint8_t {
	kInvalidPatch = 1,
	kUnsupported,
	kLimits,
	kOldMismatch,
	kNewMismatch,
	kIo,
	kExists,
	kCancelled,
	kOutOfMemory,
	kInvalidArgument,
};

WELD_EXPORT struct Error {
	ErrorCode code = ErrorCode::kInvalidArgument;
	// Bytes of the patch read when the error was found; 0 when the patch is not involved.
	std::uint64_t offset = 0;
	std::string detail;
};

} // namespace weld
