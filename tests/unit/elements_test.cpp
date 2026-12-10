#include "core/parallel.hpp"
#include "engine/memory_io.hpp"
#include "exe/elements.hpp"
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
#include <span>
#include <string>
#include <vector>

namespace {

using weld_test::Bytes;

Bytes read_case(const std::string &name)
{
	std::ifstream file(std::filesystem::path(WELD_TEST_DATA_DIR) / "exe" / name, std::ios::binary);
	const std::vector<char> chars{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	Bytes bytes(chars.size());
	std::ranges::transform(chars, bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
	return bytes;
}

const std::vector<std::string> &kinds()
{
	static const std::vector<std::string> kNames = {
		"pe-base.exe",          "elf-pie-base.elf",         "arm64-pe-base.exe", "arm64-elf-pie-base.elf",
		"macho-base.macho",     "universal-base.macho",     "x86-pe-base.exe",   "x86-elf-pie-base.elf",
		"arm-elf-pie-base.elf", "riscv64-elf-pie-base.elf", "wasm-base.wasm",    "dex-base.dex",
		"cil-base.dll"};
	return kNames;
}

// Text like a tar header's, which holds none of the formats' magic numbers.
Bytes filler(std::size_t size, std::uint32_t seed)
{
	Bytes bytes = weld_test::random_bytes(size, seed, 26);
	for (std::byte &b : bytes) {
		b = static_cast<std::byte>(std::to_integer<unsigned>(b) + 'a');
	}
	return bytes;
}

struct Bundle {
	Bytes data;
	std::vector<weld::detail::Element> elements;
};

// The files one after another, each after some filler, as an archive that does not compress them holds them.
Bundle bundle(const std::vector<std::string> &files, std::uint32_t seed)
{
	Bundle out;
	for (const std::string &name : files) {
		const Bytes pad = filler(100 + ((seed * 37U) % 400), seed);
		out.data.insert(out.data.end(), pad.begin(), pad.end());
		const Bytes file = read_case(name);
		out.elements.push_back(
			{.offset = out.data.size(), .length = file.size(), .format = weld::detail::ExeFormat::kPe});
		out.data.insert(out.data.end(), file.begin(), file.end());
		++seed;
	}
	const Bytes tail = filler(1000, seed);
	out.data.insert(out.data.end(), tail.begin(), tail.end());
	return out;
}

TEST(Elements, ExtentOfEachTestExecutableIsItsSize)
{
	for (const std::string &name : kinds()) {
		const Bytes file = read_case(name);
		ASSERT_FALSE(file.empty()) << name;
		Bytes padded = file;
		const Bytes tail = filler(777, 3);
		padded.insert(padded.end(), tail.begin(), tail.end());
		EXPECT_EQ(weld::detail::executable_extent(padded), file.size()) << name;
	}
}

TEST(Elements, FindsEachExecutableOfABundleOnce)
{
	const Bundle b = bundle(kinds(), 11);
	const std::vector<weld::detail::Element> found = weld::detail::find_elements(b.data);
	ASSERT_EQ(found.size(), b.elements.size());
	for (std::size_t i = 0; i < found.size(); ++i) {
		EXPECT_EQ(found[i].offset, b.elements[i].offset) << kinds()[i];
		EXPECT_EQ(found[i].length, b.elements[i].length) << kinds()[i];
	}
	weld::detail::Workers workers(4);
	EXPECT_EQ(weld::detail::find_elements(b.data, &workers), found);
	EXPECT_TRUE(weld::detail::find_elements(filler(1 << 16, 5)).empty());
}

TEST(Elements, ExecutablesBackToBackAreFoundApart)
{
	for (const char *name : {"wasm-base.wasm", "wasm-padded-base.wasm", "dex-base.dex", "elf-pie-base.elf"}) {
		const Bytes file = read_case(name);
		Bytes twice = file;
		twice.insert(twice.end(), file.begin(), file.end());
		const std::vector<weld::detail::Element> found = weld::detail::find_elements(twice);
		ASSERT_EQ(found.size(), 2U) << name;
		EXPECT_EQ(found[0].length, file.size()) << name;
		EXPECT_EQ(found[1].offset, file.size()) << name;
	}
}

TEST(Elements, BundlesOfEditedExecutablesRoundTripWithAPatchPerExecutable)
{
	const std::vector<std::string> olds = {"pe-base.exe", "elf-pie-base.elf", "dex-base.dex", "x86-pe-base.exe",
					       "cil-base.dll"};
	// The executables move about and change; the filler between them changes too.
	const std::vector<std::string> news = {"elf-pie-edited.elf", "pe-edited.exe", "cil-edited.dll",
					       "dex-edited.dex", "x86-pe-edited.exe"};
	const Bundle old_bundle = bundle(olds, 1);
	const Bundle new_bundle = bundle(news, 2);

	weld::DiffOptions options;
	options.threads = 1;
	const std::expected<std::vector<std::byte>, weld::Error> patch =
		weld::diff(old_bundle.data, new_bundle.data, options);
	ASSERT_TRUE(patch.has_value());
	const std::expected<weld::PatchInfo, weld::Error> info = weld::inspect(*patch);
	ASSERT_TRUE(info.has_value());
	EXPECT_TRUE(info->executable_aware);
	EXPECT_GE(info->executable_elements, 2U);

	options.executable_aware = false;
	const std::expected<std::vector<std::byte>, weld::Error> general =
		weld::diff(old_bundle.data, new_bundle.data, options);
	ASSERT_TRUE(general.has_value());
	EXPECT_LT(patch->size(), general->size());

	for (const int threads : {4, 20}) {
		weld::DiffOptions more;
		more.threads = threads;
		const std::expected<std::vector<std::byte>, weld::Error> again =
			weld::diff(old_bundle.data, new_bundle.data, more);
		ASSERT_TRUE(again.has_value()) << threads;
		EXPECT_EQ(*again, *patch) << threads;
	}
	for (const int threads : {1, 4}) {
		const std::expected<std::vector<std::byte>, weld::Error> rebuilt =
			weld::apply(old_bundle.data, *patch, {.threads = threads});
		ASSERT_TRUE(rebuilt.has_value()) << threads;
		EXPECT_EQ(*rebuilt, new_bundle.data) << threads;
	}
	weld::detail::SpanOld old_file{old_bundle.data};
	weld::detail::SpanSource source{*patch};
	Bytes rebuilt;
	auto write = [&](std::span<const std::byte> data) {
		rebuilt.insert(rebuilt.end(), data.begin(), data.end());
		return true;
	};
	ASSERT_TRUE(weld::detail::apply_buffered(weld::detail::old_reader(old_file), weld::detail::patch_reader(source),
						 weld::detail::writer(write), {}, {}, weld::detail::kSmallBuffers));
	EXPECT_EQ(rebuilt, new_bundle.data);
}

TEST(Elements, AnOldFileWithoutTheListedExecutablesIsRefused)
{
	const Bundle old_bundle = bundle({"pe-base.exe", "elf-pie-base.elf"}, 1);
	const Bundle new_bundle = bundle({"pe-edited.exe", "elf-pie-edited.elf"}, 1);
	const std::expected<std::vector<std::byte>, weld::Error> patch =
		weld::diff(old_bundle.data, new_bundle.data, {});
	ASSERT_TRUE(patch.has_value());
	ASSERT_TRUE(weld::inspect(*patch)->executable_aware);
	Bytes other = old_bundle.data;
	for (const weld::detail::Element &element : old_bundle.elements) {
		std::ranges::fill(std::span(other).subspan(static_cast<std::size_t>(element.offset), 4), std::byte{0});
	}
	const std::expected<std::vector<std::byte>, weld::Error> rebuilt =
		weld::apply(other, *patch, {.verify_old = false});
	ASSERT_FALSE(rebuilt.has_value());
	EXPECT_EQ(rebuilt.error().code, weld::ErrorCode::kOldMismatch);
}

} // namespace
