#include "engine/memory_io.hpp"
#include "test_data.hpp"

#include <weld/weld.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <ostream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using weld_test::Bytes;

enum class Damage : std::uint8_t { kNone, kHalf, kHeaders, kBadHeader, kBadSections, kFlipped, kRandom, kEmpty };

// A pair of the files in tests/data/exe, one of them damaged.
struct Case {
	std::string name;
	std::string old_file;
	std::string new_file;
	// Moved code that the differ must code as an executable-aware patch.
	bool aware = false;
	Damage damage = Damage::kNone;
	bool damage_old = false;

	friend std::ostream &operator<<(std::ostream &os, const Case &c) { return os << c.name; }
};

std::vector<Case> cases()
{
	using Kind = std::pair<const char *, const char *>;
	const Kind kinds[] = {{"pe", ".exe"},
			      {"elf-pie", ".elf"},
			      {"elf-exec", ".elf"},
			      {"arm64-pe", ".exe"},
			      {"arm64-elf-pie", ".elf"},
			      {"arm64-elf-exec", ".elf"},
			      {"macho", ".macho"},
			      {"arm64-macho", ".macho"},
			      {"arm64-macho-chained", ".macho"},
			      {"universal", ".macho"},
			      {"x86-pe", ".exe"},
			      {"x86-elf-pie", ".elf"},
			      {"x86-elf-exec", ".elf"},
			      {"arm-elf-pie", ".elf"},
			      {"arm-elf-exec", ".elf"},
			      {"riscv64-elf-pie", ".elf"},
			      {"riscv64-elf-exec", ".elf"},
			      {"wasm", ".wasm"},
			      {"wasm-padded", ".wasm"},
			      {"dex", ".dex"},
			      {"cil", ".dll"},
			      {"cil-x64", ".dll"}};
	std::vector<Case> out;
	for (const auto &[kind, suffix] : kinds) {
		// The ARM64 programs, the x86 PE file and the fixed-address ARM file are small enough that their general
		// patch codes inserted functions as well, and the WebAssembly ones a function placed first, which adds 1 to
		// every function index.
		const std::string_view k = kind;
		const bool wasm = k.starts_with("wasm");
		const bool small = k.starts_with("arm64") || k == "universal" || k == "x86-pe" || k == "arm-elf-exec" ||
				   wasm;
		for (const char *edit : {"shifted", "inserted", "removed", "edited", "moved", "mixed"}) {
			const std::string_view name = edit;
			out.push_back({.name = std::string(kind) + "-" + edit,
				       .old_file = std::string(kind) + "-base" + suffix,
				       .new_file = std::string(kind) + "-" + edit + suffix,
				       .aware = (name == "shifted" && !wasm) || (name == "inserted" && !small) ||
						name == "edited"});
		}
	}
	out.push_back({.name = "elf-pie-separate-code",
		       .old_file = "elf-pie-base.elf",
		       .new_file = "elf-pie-separate-code.elf",
		       .aware = true});
	const std::pair<const char *, Damage> damages[] = {
		{"truncated-half", Damage::kHalf},  {"truncated-headers", Damage::kHeaders},
		{"bad-header", Damage::kBadHeader}, {"bad-sections", Damage::kBadSections},
		{"flipped", Damage::kFlipped},      {"random", Damage::kRandom},
		{"empty", Damage::kEmpty}};
	for (const auto &[kind, suffix] : std::span(kinds).first(2)) {
		for (const auto &[how, damage] : damages) {
			for (const bool damage_old : {true, false}) {
				out.push_back(
					{.name = std::string(kind) + "-" + how + (damage_old ? "-as-old" : "-as-new"),
					 .old_file = std::string(kind) + "-base" + suffix,
					 .new_file = std::string(kind) + "-mixed" + suffix,
					 .damage = damage,
					 .damage_old = damage_old});
			}
		}
	}
	out.push_back({.name = "mixed-formats", .old_file = "pe-base.exe", .new_file = "elf-pie-mixed.elf"});
	return out;
}

Bytes read_case(const std::string &name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

std::uint64_t get(const Bytes &bytes, std::size_t at, std::size_t width)
{
	std::uint64_t value = 0;
	for (std::size_t i = 0; i < width; ++i) {
		value |= static_cast<std::uint64_t>(bytes.at(at + i)) << (8 * i);
	}
	return value;
}

void put(Bytes &bytes, std::size_t at, std::size_t width, std::uint64_t value)
{
	for (std::size_t i = 0; i < width; ++i) {
		bytes.at(at + i) = static_cast<std::byte>(value >> (8 * i));
	}
}

// A header field that points past the end, a section whose file bytes lie past the end, and the rest as named.
Bytes damaged(Bytes bytes, Damage damage, std::uint32_t seed)
{
	const bool pe = bytes.at(0) == std::byte{'M'};
	switch (damage) {
	case Damage::kNone:
		break;
	case Damage::kHalf:
		bytes.resize(bytes.size() / 2);
		break;
	case Damage::kHeaders:
		bytes.resize(300);
		break;
	case Damage::kBadHeader:
		if (pe) {
			put(bytes, 0x3C, 4, 0xFFFFFFF0);
		} else {
			put(bytes, 0x28, 8, bytes.size() + 0x1000);
		}
		break;
	case Damage::kBadSections:
		if (pe) {
			const auto header = static_cast<std::size_t>(get(bytes, 0x3C, 4));
			put(bytes, header + 24 + static_cast<std::size_t>(get(bytes, header + 20, 2)) + 20, 4,
			    0x7FFFFFF0);
		} else {
			put(bytes, static_cast<std::size_t>(get(bytes, 0x28, 8)) + 64 + 24, 8, std::uint64_t{1} << 62);
		}
		break;
	case Damage::kFlipped: {
		std::mt19937 rng(seed);
		for (std::size_t flip = 0; flip < bytes.size() / 100; ++flip) {
			bytes[rng() % bytes.size()] ^= static_cast<std::byte>(1U << (rng() % 8));
		}
		break;
	}
	case Damage::kRandom:
		bytes = weld_test::random_bytes(bytes.size(), seed);
		break;
	case Damage::kEmpty:
		bytes.clear();
		break;
	}
	return bytes;
}

// Applies through small buffers, so that the reference finder reads old through a window of a few KiB.
std::optional<Bytes> apply_through_window(const Bytes &old_data, const Bytes &patch)
{
	weld::detail::SpanOld old_file{old_data};
	weld::detail::SpanSource source{patch};
	Bytes rebuilt;
	auto write = [&](std::span<const std::byte> data) {
		rebuilt.insert(rebuilt.end(), data.begin(), data.end());
		return true;
	};
	if (!weld::detail::apply_buffered(weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
					  weld::detail::writer(write), {}, {}, weld::detail::kSmallBuffers)) {
		return std::nullopt;
	}
	return rebuilt;
}

class ExeCases : public testing::TestWithParam<Case> {};

TEST_P(ExeCases, RoundTripsWithTheSamePatchForAnyThreadCount)
{
	const Case &c = GetParam();
	Bytes old_data = read_case(c.old_file);
	Bytes new_data = read_case(c.new_file);
	ASSERT_FALSE(old_data.empty() || new_data.empty());
	Bytes &target = c.damage_old ? old_data : new_data;
	target = damaged(std::move(target), c.damage, 5);

	const auto patch = weld::diff(old_data, new_data, {.threads = 1});
	ASSERT_TRUE(patch) << patch.error().detail;
	EXPECT_EQ(weld::apply(old_data, *patch), new_data);
	EXPECT_EQ(apply_through_window(old_data, *patch), new_data);
	for (const int threads : {2, 32}) {
		const auto other = weld::diff(old_data, new_data, {.threads = threads});
		ASSERT_TRUE(other) << threads;
		EXPECT_EQ(*other, *patch) << threads;
	}
	const auto general = weld::diff(old_data, new_data, {.threads = 1, .executable_aware = false});
	ASSERT_TRUE(general);
	const bool aware = weld::inspect(*patch)->executable_aware;
	EXPECT_TRUE(aware || !c.aware);
	if (aware) {
		EXPECT_LT(patch->size(), general->size());
	} else {
		EXPECT_EQ(*patch, *general);
	}
}

INSTANTIATE_TEST_SUITE_P(Generated, ExeCases, testing::ValuesIn(cases()), [](const testing::TestParamInfo<Case> &test) {
	std::string name = test.param.name;
	std::ranges::replace(name, '-', '_');
	return name;
});

} // namespace
