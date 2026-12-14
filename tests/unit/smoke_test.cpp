#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace {

// Declared only: the concepts look at the calls, not at what they do.
struct Old {
	std::uint64_t size() const;
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const;
};

struct CountingOld {
	std::uint64_t size() const;
	int read(std::uint64_t offset, std::span<std::byte> buffer) const;
};

struct SignedOld {
	std::int64_t size() const;
	bool read(std::uint64_t offset, std::span<std::byte> buffer) const;
};

} // namespace

// A callback that returns a count or a status rather than bool is refused at compile time.
static_assert(weld::OldSource<Old> && !weld::OldSource<CountingOld> && !weld::OldSource<SignedOld>);
static_assert(weld::PatchSource<std::optional<std::size_t> (*)(std::span<std::byte>)> &&
	      !weld::PatchSource<std::ptrdiff_t (*)(std::span<std::byte>)> &&
	      !weld::PatchSource<bool (*)(std::span<std::byte>)>);
static_assert(weld::Sink<bool (*)(std::span<const std::byte>)> &&
	      !weld::Sink<std::size_t (*)(std::span<const std::byte>)> &&
	      !weld::Sink<int (*)(std::span<const std::byte>)>);

TEST(Version, MatchesProjectVersion)
{
	EXPECT_EQ(weld::version(), WELD_TEST_VERSION);
}
