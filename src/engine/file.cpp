#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/types.hpp"
#include "engine/memory_io.hpp"
#include "format/format.hpp"

#include <weld/error.hpp>
#include <weld/file.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

struct PatchFile {
	InputFile *file = nullptr;
	std::uint64_t offset = 0;
	bool failed = false;

	std::optional<std::size_t> operator()(std::span<std::byte> buffer) noexcept
	{
		const std::optional<std::size_t> read = file->read_some(offset, buffer);
		if (read) {
			offset += *read;
		}
		failed = !read;
		return read;
	}
};

struct OldFile {
	InputFile *file = nullptr;
	bool failed = false;

	std::uint64_t size() const noexcept { return file->size(); }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
	{
		failed = !file->read(offset, buffer);
		return !failed;
	}
};

struct NewFile {
	OutputFile *file = nullptr;
	bool failed = false;

	bool operator()(std::span<const std::byte> data) noexcept
	{
		failed = !file->write(data);
		return !failed;
	}
};

bool same_file(const std::filesystem::path &a, const std::filesystem::path &b) noexcept
{
	std::error_code error;
	return std::filesystem::equivalent(a, b, error) && !error;
}

std::expected<void, Error> check_output(const std::filesystem::path &output, const std::filesystem::path &first,
					const std::filesystem::path &second) noexcept
{
	std::error_code error;
	if (!std::filesystem::exists(output, error)) {
		return {};
	}
	if (same_file(output, first) || same_file(output, second)) {
		return std::unexpected(
			make_error(ErrorCode::kInvalidArgument, 0, "the output is one of the input files"));
	}
	return {};
}

// Replaces a generic read or write failure with the system message of the file that failed. A failed write comes
// first: written on another thread, the new file can fail first and the reads go on until the decoder notices.
Error explain(Error error, const OldFile &old_file, const PatchFile &patch, const NewFile &out) noexcept
{
	if (error.code != ErrorCode::kIo) {
		return error;
	}
	const std::uint64_t offset = error.offset;
	if (out.failed) {
		error = out.file->error();
	} else if (old_file.failed) {
		error = old_file.file->error();
	} else if (patch.failed) {
		error = patch.file->error();
	}
	error.offset = offset;
	return error;
}

// What a diff that drops its inputs' pages as it goes counts them as against its budget: about what its threads read
// between two drops.
constexpr std::uint64_t kTrimmedInputs = std::uint64_t{64} << 20;

// While it lives, takes two mapped files' pages out of the process's resident memory every few milliseconds, so that
// reading them through holds only what was read since.
class Trimmer {
public:
	Trimmer(const MappedFile &first, const MappedFile &second)
		: thread_([&first, &second](const std::stop_token &stop) {
			  constexpr auto kPeriod = std::chrono::milliseconds(4);
			  while (!stop.stop_requested()) {
				  first.drop_resident();
				  second.drop_resident();
				  std::this_thread::sleep_for(kPeriod);
			  }
		  })
	{
	}

private:
	std::jthread thread_;
};

#if defined(__linux__) || defined(_WIN32)
// A mapped old file makes an executable-aware patch faster on Windows but any other slower: faulting the file in there
// costs more than reading it in large blocks.
bool worth_mapping([[maybe_unused]] InputFile &patch) noexcept
{
#ifdef _WIN32
	PatchFile header{&patch};
	const std::expected<PatchInfo, Error> info = inspect(patch_reader(header));
	return info && info->executable_aware;
#else
	return true;
#endif
}
#endif

#if defined(__linux__) || defined(_WIN32)
// Rebuilds the chunks side by side from the whole patch in memory, old mapped and the output mapped, when the patch
// suits that. Returns false, having written nothing, when it does not. The mappings are gone when this returns.
std::expected<bool, Error> apply_side_by_side(InputFile &old_input, InputFile &patch_input, OutputFile &output,
					      const ApplyOptions &options, const FileOptions &file_options) noexcept
{
	const unsigned threads = thread_count(options.threads);
	if (threads < 2 || !file_options.map_old || patch_input.size() == 0) {
		return false;
	}
	PatchFile header_source{&patch_input};
	const std::expected<PatchInfo, Error> info = inspect(patch_reader(header_source));
	if (!info || info->chunks < 2) {
		return false;
	}
	// The patch is read whole rather than mapped: a mapping would fault, unguarded, were the file cut short. Its bytes
	// count against the limit, and the plan must fit in what is left.
	const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit : default_apply_memory_limit();
	if (patch_input.size() >= limit) {
		return false;
	}
	ApplyOptions within = options;
	within.memory_limit = limit - patch_input.size();
	std::vector<std::byte> patch;
	try {
		patch.resize(static_cast<std::size_t>(patch_input.size()));
	} catch (const std::exception &) {
		return false;
	}
	if (!patch_input.read(0, patch)) {
		return std::unexpected(patch_input.error());
	}
	std::optional<MappedFile> mapped;
	ReadGuard guard = nullptr;
	if (old_input.size() != 0) {
		if (!install_read_guard()) {
			return false;
		}
		std::expected<MappedFile, Error> old_map = MappedFile::open(old_input);
		if (!old_map) {
			return false;
		}
		mapped.emplace(std::move(*old_map));
		guard = guard_mapped_read;
	}
	struct Output {
		OutputFile *file = nullptr;
		bool failed = false;
	} out{&output};
	const OutputTarget target{
		.context = &out,
		.make = [](void *context, std::uint64_t size) noexcept -> std::expected<std::span<std::byte>, Error> {
			auto *o = static_cast<Output *>(context);
			std::expected<std::span<std::byte>, Error> room = o->file->map(size);
			o->failed = !room;
			return room;
		},
		.reuse = output.resumed()};
	std::expected<bool, Error> applied = apply_parallel(mapped ? mapped->bytes() : std::span<const std::byte>{},
							    guard, patch, target, within, threads);
	{
		// Ending a large mapping takes a while, so old's ends on a thread of its own while the output's does.
		std::jthread unmap_old;
		if (mapped) {
			try {
				unmap_old = std::jthread([&mapped] { mapped.reset(); });
			} catch (const std::exception &) {
				mapped.reset();
			}
		}
		output.unmap();
	}
	// With the patch in memory, any other failed read is of the mapped old file, which shrank under the mapping.
	if (!applied && applied.error().code == ErrorCode::kIo && !out.failed) {
		old_input.fail(std::make_error_code(std::errc::io_error));
		Error error = old_input.error();
		error.offset = applied.error().offset;
		return std::unexpected(std::move(error));
	}
	return applied;
}
#endif

// Applies through the reader, or with old mapped into memory where that is asked for and supported. Any mapping is
// gone when this returns, so before the output is renamed.
std::expected<void, Error> apply_files([[maybe_unused]] InputFile &old_input, OldFile &old_source,
				       PatchFile &patch_source, NewFile &sink, const ApplyThreads &threads,
				       const ApplyOptions &options,
				       [[maybe_unused]] const FileOptions &file_options) noexcept
{
#if defined(__linux__) || defined(_WIN32)
	if (file_options.map_old && old_input.size() != 0 && worth_mapping(*patch_source.file) &&
	    install_read_guard()) {
		if (const std::expected<MappedFile, Error> mapped = MappedFile::open(old_input); mapped) {
			std::expected<void, Error> applied = apply_in_memory(mapped->bytes(),
									     patch_reader(patch_source), writer(sink),
									     options, threads, guard_mapped_read);
			// A read of the mapping that fails goes through no file object: the file shrank under it, which a read
			// through the file reports as an I/O error.
			if (!applied && applied.error().code == ErrorCode::kIo && !patch_source.failed &&
			    !sink.failed) {
				old_input.fail(std::make_error_code(std::errc::io_error));
				old_source.failed = true;
			}
			return applied;
		}
	}
#endif
	return apply_buffered(old_reader(old_source), patch_reader(patch_source), writer(sink), options, threads);
}

} // namespace
} // namespace weld::detail

namespace weld {

std::expected<PatchInfo, Error> inspect_file(const std::filesystem::path &patch) noexcept
{
	return detail::guarded([&]() -> std::expected<PatchInfo, Error> {
		std::expected<detail::InputFile, Error> file = detail::InputFile::open(patch);
		if (!file) {
			return std::unexpected(std::move(file.error()));
		}
		detail::PatchFile source{&*file};
		std::expected<PatchInfo, Error> info = inspect(source);
		if (!info && source.failed) {
			return std::unexpected(file->error());
		}
		return info;
	});
}

std::expected<PatchInfo, Error> verify_file(const std::filesystem::path &patch, const std::filesystem::path &old_file,
					    const ApplyOptions &options) noexcept
{
	return detail::guarded([&]() -> std::expected<PatchInfo, Error> {
		if (options.threads < 0) {
			return std::unexpected(
				detail::make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
		}
		std::expected<detail::InputFile, Error> patch_input = detail::InputFile::open(patch);
		if (!patch_input) {
			return std::unexpected(std::move(patch_input.error()));
		}
		detail::PatchFile source{&*patch_input};
		if (old_file.empty()) {
			std::expected<PatchInfo, Error> info = verify(source, options);
			if (!info && source.failed) {
				return std::unexpected(patch_input->error());
			}
			return info;
		}
		std::expected<detail::InputFile, Error> old_input = detail::InputFile::open(old_file);
		if (!old_input) {
			return std::unexpected(std::move(old_input.error()));
		}
		detail::OldFile old_source{&*old_input};
		auto discard = [](std::span<const std::byte> /*data*/) noexcept {
			return true;
		};
		const unsigned threads = detail::thread_count(options.threads);
		std::expected<void, Error> applied = detail::apply_buffered(
			detail::old_reader(old_source), detail::patch_reader(source), detail::writer(discard), options,
			threads > 1 ? detail::apply_threads(patch_input->size(), threads) : detail::ApplyThreads{}, {});
		if (!applied) {
			const detail::NewFile none{};
			return std::unexpected(detail::explain(std::move(applied.error()), old_source, source, none));
		}
		detail::PatchFile header{&*patch_input};
		return inspect(header);
	});
}

std::expected<void, Error> apply_file(const std::filesystem::path &old_file, const std::filesystem::path &patch,
				      const std::filesystem::path &new_file, const ApplyOptions &options,
				      const FileOptions &file_options) noexcept
{
	return detail::guarded([&]() -> std::expected<void, Error> {
		if (std::expected<void, Error> checked = detail::check_output(new_file, old_file, patch); !checked) {
			return checked;
		}
		std::expected<detail::InputFile, Error> old_input = detail::InputFile::open(old_file);
		if (!old_input) {
			return std::unexpected(std::move(old_input.error()));
		}
		std::expected<detail::InputFile, Error> patch_input = detail::InputFile::open(patch);
		if (!patch_input) {
			return std::unexpected(std::move(patch_input.error()));
		}
		std::expected<detail::OutputFile, Error> output = detail::OutputFile::create(
			new_file, file_options.overwrite, file_options.flush, file_options.resume);
		if (!output) {
			return std::unexpected(std::move(output.error()));
		}
		if (options.threads < 0) {
			return std::unexpected(
				detail::make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
		}
#if defined(__linux__) || defined(_WIN32)
		std::expected<bool, Error> parallel =
			detail::apply_side_by_side(*old_input, *patch_input, *output, options, file_options);
		if (!parallel) {
			return std::unexpected(std::move(parallel.error()));
		}
		if (*parallel) {
			return output->commit();
		}
#endif
		const unsigned threads = detail::thread_count(options.threads);
		detail::OldFile old_source{&*old_input};
		detail::PatchFile patch_source{&*patch_input};
		detail::NewFile sink{&*output};
		std::expected<void, Error> applied = detail::apply_files(
			*old_input, old_source, patch_source, sink,
			threads > 1 ? detail::apply_threads(patch_input->size(), threads) : detail::ApplyThreads{},
			options, file_options);
		if (!applied) {
			return std::unexpected(
				detail::explain(std::move(applied.error()), old_source, patch_source, sink));
		}
		return output->commit();
	});
}

std::expected<void, Error> diff_file(const std::filesystem::path &old_file, const std::filesystem::path &new_file,
				     const std::filesystem::path &patch, const DiffOptions &options,
				     const FileOptions &file_options) noexcept
{
	return detail::guarded([&]() -> std::expected<void, Error> {
		if (std::expected<void, Error> checked = detail::check_output(patch, old_file, new_file); !checked) {
			return checked;
		}
		// With a budget the inputs are mapped without reading them ahead and their pages dropped as diff goes. Inputs
		// larger together than the budget bound the search too.
		std::uint64_t new_size = 0;
		bool bounded = false;
		if (options.memory_budget != 0) {
			const std::expected<detail::InputFile, Error> old_input = detail::InputFile::open(old_file);
			const std::expected<detail::InputFile, Error> new_input = detail::InputFile::open(new_file);
			if (old_input && new_input) {
				new_size = new_input->size();
				bounded = old_input->size() + new_size > options.memory_budget;
			}
		}
		const bool dropped = options.memory_budget != 0;
		std::expected<detail::MappedFile, Error> old_data = detail::MappedFile::open(old_file, !dropped);
		if (!old_data) {
			return std::unexpected(std::move(old_data.error()));
		}
		std::expected<detail::MappedFile, Error> new_data = detail::MappedFile::open(new_file, !dropped);
		if (!new_data) {
			return std::unexpected(std::move(new_data.error()));
		}
		std::expected<detail::OutputFile, Error> output =
			detail::OutputFile::create(patch, file_options.overwrite, file_options.flush);
		if (!output) {
			return std::unexpected(std::move(output.error()));
		}
		const auto run = [&]() -> std::expected<std::vector<std::byte>, Error> {
			if (!dropped) {
				return detail::diff(old_data->bytes(), new_data->bytes(), options, {});
			}
			std::optional<detail::Trimmer> trimmer;
			try {
				trimmer.emplace(*old_data, *new_data);
			} catch (...) {
				return std::unexpected(detail::caught_error());
			}
			detail::DiffLayout layout;
			layout.inputs_held = detail::kTrimmedInputs;
			layout.release = detail::drop_resident;
			if (bounded) {
				layout.bounded = true;
				// Chunks small enough that every thread building one at once holds a small share of the budget.
				layout.chunk_size = std::min(detail::chunk_size_for(new_size),
							     std::max(detail::kMinChunk,
								      std::bit_floor(options.memory_budget / 256)));
			}
			return detail::diff(old_data->bytes(), new_data->bytes(), options, layout);
		};
		std::expected<std::vector<std::byte>, Error> made = run();
		if (!made) {
			return std::unexpected(std::move(made.error()));
		}
		if (!output->write(*made)) {
			return std::unexpected(output->error());
		}
		return output->commit();
	});
}

} // namespace weld
