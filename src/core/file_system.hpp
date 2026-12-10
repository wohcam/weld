#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/error.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#endif

namespace weld::detail {

// A file opened for reading at offsets. Failed reads keep the system error for the message.
class InputFile {
public:
	static std::expected<InputFile, Error> open(const std::filesystem::path &path) noexcept;

	InputFile(const InputFile &) = delete;
	InputFile(InputFile &&other) noexcept;
	InputFile &operator=(const InputFile &) = delete;
	InputFile &operator=(InputFile &&) = delete;
	~InputFile();

	std::uint64_t size() const noexcept { return size_; }
	// Reads up to buffer.size() bytes; 0 at the end of the file.
	std::optional<std::size_t> read_some(std::uint64_t offset, std::span<std::byte> buffer) noexcept;
	bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept;
	// "cannot read <path>: <system message>" after a failed read.
	Error error() const noexcept;
	// Records a failed read that did not go through read() or read_some().
	void fail(std::error_code error) noexcept { error_ = error; }
	std::intptr_t handle() const noexcept { return handle_; }

private:
	InputFile(std::intptr_t handle, std::uint64_t size, std::filesystem::path path) noexcept;

	std::intptr_t handle_;
	std::uint64_t size_;
	std::filesystem::path path_;
	std::error_code error_;
};

// Takes the whole pages of mapped, which must lie in a read-only file mapping, out of the process's resident memory.
void drop_resident(std::span<const std::byte> mapped) noexcept;

// A whole file mapped read-only into memory.
class MappedFile {
public:
	// Reads the file ahead unless ahead is false.
	static std::expected<MappedFile, Error> open(const std::filesystem::path &path, bool ahead = true) noexcept;
#if defined(__linux__) || defined(_WIN32)
	// Maps a file that is open and not empty, without reading it ahead.
	static std::expected<MappedFile, Error> open(const InputFile &file) noexcept;
#endif

	MappedFile(const MappedFile &) = delete;
	MappedFile(MappedFile &&other) noexcept;
	MappedFile &operator=(const MappedFile &) = delete;
	MappedFile &operator=(MappedFile &&) = delete;
	~MappedFile();

	std::span<const std::byte> bytes() const noexcept { return view_; }
	// Takes the file's pages out of the process's resident memory; reading them again faults them back in from the
	// file system's cache.
	void drop_resident() const noexcept { weld::detail::drop_resident(view_); }

private:
	explicit MappedFile(std::span<std::byte> view) noexcept : view_(view) {}

	std::span<std::byte> view_;
};

// A new file written under a temporary name beside its destination; commit() renames it into place, and the
// destructor deletes it if commit() did not succeed.
class OutputFile {
public:
	// With keep, the file is destination's name with ".weld-partial" added, opened as it is when it is there, and
	// kept when it is not committed.
	static std::expected<OutputFile, Error> create(const std::filesystem::path &destination, bool overwrite,
						       bool flush, bool keep = false) noexcept;

	OutputFile(const OutputFile &) = delete;
	OutputFile(OutputFile &&other) noexcept;
	OutputFile &operator=(const OutputFile &) = delete;
	OutputFile &operator=(OutputFile &&) = delete;
	~OutputFile();

	bool write(std::span<const std::byte> data) noexcept;
	// Gives the file size bytes, with the room for them on disk, and maps them for writing in place of write().
	std::expected<std::span<std::byte>, Error> map(std::uint64_t size) noexcept;
	// Ends the mapping, if there is one, flushing it first when the file is to be flushed. commit() requires it.
	void unmap() noexcept;
	std::expected<void, Error> commit() noexcept;
	// "cannot write <path>: <system message>" after a failed write.
	Error error() const noexcept;
	// Whether a kept file held bytes when it was opened. A write empties it first; map keeps what fits.
	bool resumed() const noexcept { return resumed_; }

private:
	OutputFile(std::intptr_t handle, std::filesystem::path temporary, std::filesystem::path destination,
		   bool overwrite, bool flush) noexcept;

	std::intptr_t handle_;
	std::filesystem::path temporary_;
	std::filesystem::path destination_;
	bool overwrite_;
	bool flush_;
	bool keep_ = false;
	bool resumed_ = false;
	std::error_code error_;
	std::span<std::byte> mapped_;
};

// A file read and written at offsets by this process alone, such as a file rebuilt in place or its journal.
class UpdateFile {
public:
	// Opens the file for reading and writing; with create, makes it when it is not there.
	static std::expected<UpdateFile, Error> open(const std::filesystem::path &path, bool create) noexcept;

	UpdateFile(const UpdateFile &) = delete;
	UpdateFile(UpdateFile &&other) noexcept;
	UpdateFile &operator=(const UpdateFile &) = delete;
	UpdateFile &operator=(UpdateFile &&) = delete;
	~UpdateFile();

	std::uint64_t size() const noexcept { return size_; }
	bool read(std::uint64_t offset, std::span<std::byte> buffer) noexcept;
	bool write(std::uint64_t offset, std::span<const std::byte> data) noexcept;
	// Not while the file is mapped. A larger size has its room on disk, where the system can say so.
	bool resize(std::uint64_t size) noexcept;
	// Flushes what was written, and the file's size, to the disk.
	bool sync() noexcept;
	// Maps the whole file for reading, until unmap() or the end of the object. Writes show through the mapping.
	std::expected<std::span<const std::byte>, Error> map() noexcept;
	void unmap() noexcept;
	// "cannot <what> <path>: <system message>" after a failed call.
	Error error(std::string_view what) const noexcept;

private:
	UpdateFile(std::intptr_t handle, std::uint64_t size, std::filesystem::path path) noexcept;

	std::intptr_t handle_;
	std::uint64_t size_;
	std::filesystem::path path_;
	std::error_code error_;
	std::span<const std::byte> mapped_;
};

// Makes the files created in folder, renamed into it or out of it survive a crash, where the system needs that.
std::expected<void, Error> sync_folder(const std::filesystem::path &folder) noexcept;

Error system_error(std::string_view what, const std::filesystem::path &path, std::error_code error) noexcept;

#if defined(__linux__) || defined(_WIN32)
// Readies guard_mapped_read and returns whether it can guard reads. On Linux the first call installs a SIGBUS handler
// for the process that ends a fault inside guard_mapped_read and hands every other SIGBUS to the handler that was in
// place before.
bool install_read_guard() noexcept;

// Runs read(context) and returns false when read touches a page of mapped, a mapped file, that cannot be read, as when
// the file was truncated under the mapping or its disk failed. install_read_guard() must have succeeded, and read must
// not leave anything to destroy when it is cut short.
bool guard_mapped_read(std::span<const std::byte> mapped, void (*read)(void *context), void *context) noexcept;
#endif

// Faults bytes in for writing in one call, as writing to each of their pages would. Returns false when the system
// cannot, for example when bytes do not start on a page.
bool populate_for_write(std::span<std::byte> bytes) noexcept;

#ifdef __linux__
// Maps size bytes of zeroed memory on their own, from a 2 MiB boundary and asking for transparent huge pages.
// Returns nullptr when it cannot, and always under AddressSanitizer; unmap_huge takes the same size back.
std::byte *map_huge(std::size_t size) noexcept;
void unmap_huge(std::byte *memory, std::size_t size) noexcept;
#endif

} // namespace weld::detail
