#if WELD_CONSUMER_IMPORT_STD
import std;
#else
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#endif

import weld;

namespace {

struct OldFile {
	std::span<const std::byte> data;

	std::uint64_t size() const { return data.size(); }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const
	{
		std::ranges::copy(data.subspan(static_cast<std::size_t>(offset), buffer.size()), buffer.begin());
		return true;
	}
};

} // namespace

int main()
{
	std::vector<std::byte> old_data(5000);
	std::vector<std::byte> new_data(6000);
	for (std::size_t i = 0; i < new_data.size(); ++i) {
		new_data[i] = static_cast<std::byte>((i * 7) % 251);
	}
	std::copy_n(new_data.begin() + 1000, old_data.size(), old_data.begin());

	std::vector<std::byte> patch;
	const auto made = weld::diff(old_data, new_data, [&](std::span<const std::byte> data) {
		patch.insert(patch.end(), data.begin(), data.end());
		return true;
	});
	const auto info = weld::inspect(patch);
	if (!made || !info || info->new_size != new_data.size()) {
		return 1;
	}

	std::span<const std::byte> unread(patch);
	std::vector<std::byte> rebuilt;
	const auto applied = weld::apply(
		OldFile{old_data},
		[&](std::span<std::byte> buffer) -> std::optional<std::size_t> {
			const std::size_t count = std::min(buffer.size(), unread.size());
			std::ranges::copy(unread.first(count), buffer.begin());
			unread = unread.subspan(count);
			return count;
		},
		[&](std::span<const std::byte> data) {
			rebuilt.insert(rebuilt.end(), data.begin(), data.end());
			return true;
		});
	return applied && rebuilt == new_data && !weld::version().empty() ? 0 : 1;
}
