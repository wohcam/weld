#include <weld/file.hpp>
#include <weld/weld.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <expected>
#include <format>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr int kFailure = 1;
constexpr int kUsage = 2;

constexpr std::string_view kHelp = R"(Usage:
  weld diff <old> <new> <patch>    write a patch that turns old into new
  weld apply <old> <patch> <new>   rebuild new from old and the patch
  weld apply --in-place <file> <patch>
                                   rebuild new over old in its place, journaled so that it can go on after a crash
  weld info <patch>                show what a patch holds
  weld verify <patch>              check a patch as far as it can be without old

Options:
  --force           replace an existing output file
  --fast            diff quickly through a hash index, for a larger patch
  --max             diff slowly for the smallest patch, with LZMA2 unless --codec says otherwise
  --codec NAME      how diff compresses: zstd, lzma2, lz4 or raw (default zstd)
  --level N         compression level for diff, 1 to 22 (default 3 with --fast, 22 with --max, else 19)
  --window-log N    window or dictionary log for diff, 10 to 31 (default 23)
  --threads N       threads for diff and apply, 0 for every core (default 0)
  --memory MIB      MiB diff aims to stay within (a target, not a ceiling) and apply may use, 0 for default
                    (default 0)
  --no-exe          diff codes executables the general way only
  --no-streams      diff codes the compressed streams of zip and gzip members as they are
  --no-map-old      apply reads old without a memory mapping (Linux only)
  --resume          apply keeps an unfinished new file as <new>.weld-partial and goes on from it
  --scratch-budget MIB
                    the most disk an in-place apply's journal may take, 0 for no limit (default 0)
  --flush           apply flushes what it writes to disk before it reports success, and at each step in place
  --old PATH        verify also rebuilds the new file from this old file, keeping nothing
  --version         print the version
  --help            print this help
)";

struct Arguments {
	std::string command;
	std::vector<std::string> paths;
	std::string old;
	weld::DiffOptions diff;
	bool codec_given = false;
	weld::ApplyOptions apply;
	weld::FileOptions file;
	bool in_place = false;
	weld::InPlaceOptions in_place_options;
};

int usage(std::string_view problem)
{
	std::println(stderr, "weld: {}", problem);
	std::println(stderr, "Run 'weld --help' for usage.");
	return kUsage;
}

int failure(const weld::Error &error)
{
	std::println(stderr, "weld: {}", error.detail.empty() ? "failed" : error.detail);
	return kFailure;
}

bool parse_int(std::string_view text, int &value)
{
	const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
	return error == std::errc{} && end == text.data() + text.size();
}

std::string hex(std::span<const std::byte> hash)
{
	std::string text;
	for (const std::byte b : hash) {
		text += std::format("{:02x}", static_cast<unsigned>(b));
	}
	return text;
}

std::string_view format_name(weld::ExecutableFormat format)
{
	switch (format) {
	case weld::ExecutableFormat::kPe:
		return "PE";
	case weld::ExecutableFormat::kElf:
		return "ELF";
	case weld::ExecutableFormat::kMachO:
		return "Mach-O";
	case weld::ExecutableFormat::kWasm:
		return "WebAssembly";
	case weld::ExecutableFormat::kDex:
		return "DEX";
	case weld::ExecutableFormat::kNone:
		break;
	}
	return "none";
}

std::string_view instruction_set_name(weld::InstructionSet set)
{
	switch (set) {
	case weld::InstructionSet::kX64:
		return "x86-64";
	case weld::InstructionSet::kArm64:
		return "ARM64";
	case weld::InstructionSet::kX86:
		return "x86";
	case weld::InstructionSet::kArm:
		return "ARM (Thumb-2)";
	case weld::InstructionSet::kRiscV64:
		return "RISC-V 64";
	case weld::InstructionSet::kWasm:
		return "WebAssembly";
	case weld::InstructionSet::kDalvik:
		return "Dalvik";
	case weld::InstructionSet::kNone:
		break;
	}
	return "none";
}

int info(const std::expected<weld::PatchInfo, weld::Error> &info)
{
	if (!info) {
		return failure(info.error());
	}
	std::println("version           {}", info->version);
	std::println("old size          {}", info->old_size);
	std::println("old BLAKE3-{}    {}", info->hash_size * 8, hex(std::span(info->old_hash).first(info->hash_size)));
	std::println("new size          {}", info->new_size);
	std::println("new BLAKE3-{}    {}", info->hash_size * 8, hex(std::span(info->new_hash).first(info->hash_size)));
	std::println("chunks            {}", info->chunks);
	std::println("apply memory      {}", info->memory);
	std::println("executable-aware  {}", info->executable_aware ? "yes" : "no");
	if (info->executable_aware) {
		std::println("executable rules  {}", info->executable_rules);
		if (info->executable_elements > 1) {
			std::println("executables       {} inside old, the first {} {}", info->executable_elements,
				     format_name(info->executable_format), instruction_set_name(info->instruction_set));
		} else {
			std::println("old format        {} {}", format_name(info->executable_format),
				     instruction_set_name(info->instruction_set));
		}
		std::println("map blocks        {}", info->map_blocks);
		std::println("changed fields    {}", info->changed_fields);
	}
	if (info->compressed_streams != 0) {
		std::println("rebuilt streams   {}", info->compressed_streams);
	}
	return 0;
}

int run(std::span<char *> argv)
{
	Arguments arguments;
	for (std::size_t i = 1; i < argv.size(); ++i) {
		const std::string_view argument = argv[i];
		if (argument == "--help" || argument == "-h") {
			std::print("{}", kHelp);
			return 0;
		}
		if (argument == "--version") {
			std::println("weld {}", weld::version());
			return 0;
		}
		if (argument == "--force") {
			arguments.file.overwrite = true;
		} else if (argument == "--no-map-old") {
			arguments.file.map_old = false;
		} else if (argument == "--resume") {
			arguments.file.resume = true;
		} else if (argument == "--in-place") {
			arguments.in_place = true;
		} else if (argument == "--flush") {
			arguments.file.flush = true;
			arguments.in_place_options.flush = true;
		} else if (argument == "--scratch-budget") {
			int mib = 0;
			if (i + 1 == argv.size() || !parse_int(argv[i + 1], mib) || mib < 0) {
				return usage("--scratch-budget needs a number of MiB");
			}
			arguments.in_place_options.scratch_budget = static_cast<std::uint64_t>(mib) << 20;
			++i;
		} else if (argument == "--no-exe") {
			arguments.diff.executable_aware = false;
		} else if (argument == "--no-streams") {
			arguments.diff.transform_streams = false;
		} else if (argument == "--fast") {
			arguments.diff.profile = weld::Profile::kFast;
		} else if (argument == "--max") {
			arguments.diff.profile = weld::Profile::kMax;
		} else if (argument == "--level" || argument == "--window-log" || argument == "--threads") {
			int *value = &arguments.diff.threads;
			if (argument == "--level") {
				value = &arguments.diff.level;
			} else if (argument == "--window-log") {
				value = &arguments.diff.window_log;
			}
			if (i + 1 == argv.size() || !parse_int(argv[i + 1], *value)) {
				return usage(std::format("{} needs a number", argument));
			}
			++i;
		} else if (argument == "--codec") {
			constexpr std::array<std::pair<std::string_view, weld::Codec>, 4> kCodecs{
				{{"zstd", weld::Codec::kZstd},
				 {"lzma2", weld::Codec::kLzma2},
				 {"lz4", weld::Codec::kLz4},
				 {"raw", weld::Codec::kRaw}}};
			std::optional<weld::Codec> codec;
			for (const auto &[name, value] : kCodecs) {
				if (i + 1 < argv.size() && name == argv[i + 1]) {
					codec = value;
				}
			}
			if (!codec) {
				return usage("--codec needs zstd, lzma2, lz4 or raw");
			}
			arguments.diff.codec = *codec;
			arguments.codec_given = true;
			++i;
		} else if (argument == "--old") {
			if (i + 1 == argv.size()) {
				return usage("--old needs a file name");
			}
			arguments.old = argv[++i];
		} else if (argument == "--memory") {
			int mib = 0;
			if (i + 1 == argv.size() || !parse_int(argv[i + 1], mib) || mib < 0) {
				return usage("--memory needs a number of MiB");
			}
			const auto bytes = static_cast<std::uint64_t>(mib) << 20;
			arguments.diff.memory_budget = bytes;
			arguments.apply.memory_limit = bytes;
			++i;
		} else if (argument.starts_with("--")) {
			return usage(std::format("unknown option {}", argument));
		} else if (arguments.command.empty()) {
			arguments.command = argument;
		} else {
			arguments.paths.emplace_back(argument);
		}
	}

	std::size_t needed = 3;
	if (arguments.command == "info" || arguments.command == "verify") {
		needed = 1;
	} else if (arguments.in_place) {
		needed = 2;
	}
	if (arguments.in_place && arguments.command != "apply") {
		return usage("--in-place is an option of apply");
	}
	if (arguments.command != "diff" && arguments.command != "apply" && arguments.command != "info" &&
	    arguments.command != "verify") {
		return usage(arguments.command.empty() ? "no command"
						       : std::format("unknown command {}", arguments.command));
	}
	if (arguments.paths.size() != needed) {
		return usage(
			std::format("{} takes {} file {}", arguments.command, needed, needed == 1 ? "name" : "names"));
	}
	if (arguments.command == "info") {
		return info(weld::inspect_file(arguments.paths[0]));
	}
	if (arguments.diff.profile == weld::Profile::kMax && !arguments.codec_given) {
		arguments.diff.codec = weld::Codec::kLzma2;
	}
	arguments.apply.threads = arguments.diff.threads;
	if (arguments.command == "verify") {
		return info(weld::verify_file(arguments.paths[0], arguments.old, arguments.apply));
	}
	if (arguments.in_place) {
		const std::expected<void, weld::Error> result = weld::apply_in_place(
			arguments.paths[0], arguments.paths[1], arguments.apply, arguments.in_place_options);
		return result ? 0 : failure(result.error());
	}
	const std::expected<void, weld::Error> result =
		arguments.command == "diff" ? weld::diff_file(arguments.paths[0], arguments.paths[1],
							      arguments.paths[2], arguments.diff, arguments.file)
					    : weld::apply_file(arguments.paths[0], arguments.paths[1],
							       arguments.paths[2], arguments.apply, arguments.file);
	return result ? 0 : failure(result.error());
}

} // namespace

int main(int argc, char **argv)
{
	try {
		return run({argv, static_cast<std::size_t>(argc)});
	} catch (const std::exception &error) {
		std::fputs("weld: ", stderr);
		std::fputs(error.what(), stderr);
		std::fputs("\n", stderr);
		return kFailure;
	}
}
