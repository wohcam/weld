#include <weld/weld.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
	[[maybe_unused]] const auto info = weld::inspect(std::as_bytes(std::span(data, size)));
	return 0;
}
