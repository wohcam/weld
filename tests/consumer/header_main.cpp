#include <weld/weld.hpp>

#include <cstddef>
#include <optional>
#include <span>

int main()
{
	auto sink = [](std::span<const std::byte>) { return true; };
	auto source = [](std::span<std::byte>) -> std::optional<std::size_t> { return 0; };
	static_assert(weld::Sink<decltype(sink)> && weld::PatchSource<decltype(source)>);
	const weld::ApplyOptions options;
	return options.verify_old && !weld::version().empty() ? 0 : 1;
}
