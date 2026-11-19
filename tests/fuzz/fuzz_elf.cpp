#include "exe_fuzz.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	return fuzz_executable(data, size,
			       "\x7F"
			       "ELF");
}
