#include "test_data.hpp"
#include "format/zstd_decoder.hpp"

#include <gtest/gtest.h>
#include <zstd.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace {

using weld::detail::ZstdBuild;
using weld_test::Bytes;

// WELD_TEST_ZSTD_BUILD=portable or bmi2 runs every test of this program through that build of the decoder, where
// the CPU runs it.
bool choose_build() noexcept
{
	const char *name = std::getenv("WELD_TEST_ZSTD_BUILD");
	if (name == nullptr) {
		return false;
	}
	const ZstdBuild build = std::string_view(name) == "bmi2" ? ZstdBuild::kBmi2 : ZstdBuild::kPortable;
	return weld::detail::use_zstd_build(build);
}

const bool kBuildChosen = choose_build();

std::vector<ZstdBuild> supported_builds()
{
	std::vector<ZstdBuild> builds{ZstdBuild::kPortable};
	if (weld::detail::zstd_build_supported(ZstdBuild::kBmi2)) {
		builds.push_back(ZstdBuild::kBmi2);
	}
	return builds;
}

constexpr int kWindowLog = 20;

Bytes compress(const Bytes &data)
{
	Bytes frame(ZSTD_compressBound(data.size()));
	ZSTD_CCtx *context = ZSTD_createCCtx();
	ZSTD_CCtx_setParameter(context, ZSTD_c_compressionLevel, 19);
	ZSTD_CCtx_setParameter(context, ZSTD_c_windowLog, kWindowLog);
	ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
	frame.resize(ZSTD_compress2(context, frame.data(), frame.size(), data.data(), data.size()));
	ZSTD_freeCCtx(context);
	return frame;
}

// Decompresses frame through one build, handing it piece bytes of input and of output space at a time; nullopt if
// the build reports an error or makes no progress, after which it would get the same buffers again.
std::optional<Bytes> decode(ZstdBuild build, std::span<const std::byte> frame, std::size_t capacity, std::size_t piece)
{
	const weld::detail::ZstdDecoder &decoder = weld::detail::zstd_decoder(build);
	Bytes workspace(weld::detail::zstd_stream_size(std::size_t{1} << kWindowLog));
	ZSTD_DStream *stream = decoder.init_static(workspace.data(), workspace.size());
	if (stream == nullptr || ZSTD_isError(decoder.set_parameter(stream, ZSTD_d_windowLogMax, kWindowLog)) != 0) {
		return std::nullopt;
	}
	Bytes out(capacity);
	ZSTD_outBuffer output{out.data(), 0, 0};
	ZSTD_inBuffer input{frame.data(), 0, 0};
	for (;;) {
		output.size = std::min(capacity, output.pos + piece);
		input.size = std::min(frame.size(), input.pos + piece);
		const std::size_t out_before = output.pos;
		const std::size_t in_before = input.pos;
		const std::size_t result = decoder.decompress(stream, &output, &input);
		if (ZSTD_isError(result) != 0) {
			return std::nullopt;
		}
		if (result == 0) {
			out.resize(output.pos);
			return out;
		}
		if (output.pos == out_before && input.pos == in_before) {
			return std::nullopt;
		}
	}
}

TEST(ZstdDecoder, ChoosesTheBmi2BuildOnWindowsWhereTheCpuRunsIt)
{
	const bool bmi2 = weld::detail::zstd_build_supported(ZstdBuild::kBmi2);
	RecordProperty("bmi2", bmi2 ? "yes" : "no");
	if (kBuildChosen) {
		GTEST_SKIP() << "a build was chosen for this run";
	}
#ifdef _WIN32
	const ZstdBuild expected = bmi2 ? ZstdBuild::kBmi2 : ZstdBuild::kPortable;
#else
	const ZstdBuild expected = ZstdBuild::kPortable;
#endif
	EXPECT_EQ(weld::detail::zstd_decoder().build, expected);
	ASSERT_TRUE(weld::detail::use_zstd_build(ZstdBuild::kPortable));
	EXPECT_EQ(weld::detail::zstd_decoder().build, ZstdBuild::kPortable);
	EXPECT_EQ(weld::detail::use_zstd_build(ZstdBuild::kBmi2), bmi2);
	EXPECT_EQ(weld::detail::zstd_decoder().build, bmi2 ? ZstdBuild::kBmi2 : ZstdBuild::kPortable);
	ASSERT_TRUE(weld::detail::use_zstd_build(std::nullopt));
	EXPECT_EQ(weld::detail::zstd_decoder().build, expected);
}

TEST(ZstdDecoder, EveryBuildDecodesTheSame)
{
	Bytes data = weld_test::random_bytes(200000, 1, 16);
	const Bytes noise = weld_test::random_bytes(100000, 2);
	data.insert(data.end(), noise.begin(), noise.end());
	const Bytes text = weld_test::mutate(data, 3, 64);
	data.insert(data.end(), text.begin(), text.end());
	const Bytes frame = compress(data);
	for (const ZstdBuild build : supported_builds()) {
		for (const std::size_t piece : {std::size_t{7}, std::size_t{4096}, frame.size() + data.size()}) {
			EXPECT_EQ(decode(build, frame, data.size(), piece), data)
				<< static_cast<int>(build) << " " << piece;
		}
	}
}

TEST(ZstdDecoder, EveryBuildRejectsTheSameCorruptFrames)
{
	const std::vector<ZstdBuild> builds = supported_builds();
	const Bytes data = weld_test::mutate(weld_test::random_bytes(3000, 4, 4), 5, 16);
	const Bytes frame = compress(data);
	for (std::size_t bit = 0; bit < frame.size() * 8; ++bit) {
		Bytes corrupt = frame;
		corrupt[bit / 8] ^= static_cast<std::byte>(1U << (bit % 8));
		const std::optional<Bytes> expected = decode(builds.front(), corrupt, data.size() * 2, 64);
		for (const ZstdBuild build : std::span(builds).subspan(1)) {
			EXPECT_EQ(decode(build, corrupt, data.size() * 2, 64), expected)
				<< static_cast<int>(build) << " " << bit;
		}
	}
	for (std::size_t size = 0; size < frame.size(); ++size) {
		for (const ZstdBuild build : builds) {
			EXPECT_FALSE(decode(build, std::span(frame).first(size), data.size(), 64).has_value()) << size;
		}
	}
}

TEST(ZstdDecoder, StreamSizeFitsEveryBuild)
{
	for (const ZstdBuild build : supported_builds()) {
		for (unsigned log = 10; log <= 24; ++log) {
			const std::size_t size = weld::detail::zstd_stream_size(std::size_t{1} << log);
			EXPECT_GE(size, ZSTD_estimateDStreamSize(std::size_t{1} << log));
			Bytes workspace(size);
			EXPECT_NE(weld::detail::zstd_decoder(build).init_static(workspace.data(), workspace.size()),
				  nullptr)
				<< static_cast<int>(build) << " " << log;
		}
	}
}

} // namespace
