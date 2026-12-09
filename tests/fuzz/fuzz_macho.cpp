#include "exe_fuzz.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	const int thin = fuzz_executable(data, size, "\xCF\xFA\xED\xFE");
	return thin == 0 ? 0 : fuzz_executable(data, size, "\xCA\xFE\xBA\xBE");
}
