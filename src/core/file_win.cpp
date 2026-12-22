#include <windows.h>
#include <winioctl.h>

#include <cstddef>

#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/parallel.hpp"

#include <weld/error.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::intptr_t kInvalid = -1;
constexpr DWORD kMaxIo = DWORD{1} << 30;

HANDLE native(std::intptr_t handle) noexcept
{
	return reinterpret_cast<HANDLE>(handle);
}

std::error_code last_error() noexcept
{
	return {static_cast<int>(GetLastError()), std::system_category()};
}

// The system's text for the error in UTF-8; std::system_category's message() gives the ANSI code page's.
std::string message_of(std::error_code error)
{
	wchar_t *text = nullptr;
	const DWORD length = error.category() != std::system_category()
				     ? 0
				     : FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
							      FORMAT_MESSAGE_IGNORE_INSERTS,
						      nullptr, static_cast<DWORD>(error.value()), 0,
						      reinterpret_cast<wchar_t *>(&text), 0, nullptr);
	if (length == 0) {
		return error.message();
	}
	std::wstring_view wide(text, length);
	while (!wide.empty() && (wide.back() == L'\r' || wide.back() == L'\n' || wide.back() == L' ')) {
		wide.remove_suffix(1);
	}
	std::string out(static_cast<std::size_t>(WideCharToMultiByte(
				CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr)),
			'\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(),
			    static_cast<int>(out.size()), nullptr, nullptr);
	LocalFree(text);
	return out;
}

// Absolute paths with the \\?\ prefix are not limited to MAX_PATH characters.
std::wstring long_path(const std::filesystem::path &path)
{
	std::wstring text = std::filesystem::absolute(path).lexically_normal().wstring();
	if (text.starts_with(LR"(\\?\)")) {
		return text;
	}
	if (text.starts_with(LR"(\\)")) {
		return LR"(\\?\UNC\)" + text.substr(2);
	}
	return LR"(\\?\)" + text;
}

Error out_of_memory() noexcept
{
	return make_error(ErrorCode::kOutOfMemory, 0, "out of memory");
}

// Renaming through the handle saves MoveFileExW's second open of the file by name.
bool rename_open_file(HANDLE file, const std::wstring &destination, bool replace)
{
	const std::size_t name_bytes = destination.size() * sizeof(wchar_t);
	std::vector<std::byte> buffer(offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t));
	auto *info = new (buffer.data()) FILE_RENAME_INFO{};
	info->ReplaceIfExists = replace ? TRUE : FALSE;
	info->FileNameLength = static_cast<DWORD>(name_bytes);
	std::memcpy(static_cast<void *>(info->FileName), destination.c_str(), name_bytes + sizeof(wchar_t));
	return SetFileInformationByHandle(file, FileRenameInfo, info, static_cast<DWORD>(buffer.size())) != FALSE;
}

} // namespace

Error system_error(std::string_view what, const std::filesystem::path &path, std::error_code error) noexcept
{
	Error out;
	try {
		std::string detail(what);
		detail += ' ';
		detail += path_text(path);
		detail += ": ";
		detail += message_of(error);
		out = Error{.code = ErrorCode::kIo, .offset = 0, .detail = std::move(detail)};
	} catch (const std::exception &) {
		out = make_error(ErrorCode::kIo, 0, what);
	}
	out.system_error = system_code(error);
	return out;
}

InputFile::InputFile(std::intptr_t handle, std::uint64_t size, std::filesystem::path path) noexcept
	: handle_(handle), size_(size), path_(std::move(path))
{
}

InputFile::InputFile(InputFile &&other) noexcept
	: handle_(std::exchange(other.handle_, kInvalid)),
	  size_(other.size_),
	  path_(std::move(other.path_)),
	  error_(other.error_)
{
}

InputFile::~InputFile()
{
	if (handle_ != kInvalid) {
		CloseHandle(native(handle_));
	}
}

std::expected<InputFile, Error> InputFile::open(const std::filesystem::path &path) noexcept
{
	try {
		HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
					  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			return std::unexpected(system_error("cannot open", path, last_error()));
		}
		LARGE_INTEGER size{};
		if (GetFileSizeEx(file, &size) == FALSE) {
			const std::error_code error = last_error();
			CloseHandle(file);
			return std::unexpected(system_error("cannot read the size of", path, error));
		}
		return InputFile(reinterpret_cast<std::intptr_t>(file), static_cast<std::uint64_t>(size.QuadPart),
				 path);
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::optional<std::size_t> InputFile::read_some(std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	if (offset >= size_ || buffer.empty()) {
		return 0;
	}
	OVERLAPPED at{};
	at.Offset = static_cast<DWORD>(offset);
	at.OffsetHigh = static_cast<DWORD>(offset >> 32U);
	DWORD read = 0;
	const auto length = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), kMaxIo));
	if (ReadFile(native(handle_), buffer.data(), length, &read, &at) == FALSE) {
		if (GetLastError() == ERROR_HANDLE_EOF) {
			return 0;
		}
		error_ = last_error();
		return std::nullopt;
	}
	return read;
}

bool InputFile::read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	while (!buffer.empty()) {
		const std::optional<std::size_t> read = read_some(offset, buffer);
		if (!read) {
			return false;
		}
		if (*read == 0) {
			error_ = std::make_error_code(std::errc::io_error);
			return false;
		}
		offset += *read;
		buffer = buffer.subspan(*read);
	}
	return true;
}

Error InputFile::error() const noexcept
{
	return system_error("cannot read", path_, error_);
}

namespace {

// The system ends a view on one thread, which takes longer for a large file than reading it does. Adjacent views of this
// size can end side by side.
constexpr std::size_t kViewSize = std::size_t{8} << 20;
constexpr unsigned kUnmapThreads = 8;

// Ends views of kViewSize bytes, or less for the last, that lie one after another.
void unmap_views(std::span<std::byte> views) noexcept
{
	const std::size_t count = (views.size() + kViewSize - 1) / kViewSize;
	std::atomic<std::size_t> next{0};
	const auto unmap = [&] {
		for (std::size_t i = next++; i < count; i = next++) {
			UnmapViewOfFile(&views[i * kViewSize]);
		}
	};
	std::array<std::jthread, kUnmapThreads - 1> threads;
	for (std::jthread &thread : std::span(threads).first(std::min(threads.size(), count - 1))) {
		thread = thread_of(unmap);
	}
	unmap();
}

// Maps size bytes in views, or returns nullptr where the system does not place them one after another.
std::byte *map_views(HANDLE mapping, std::size_t size) noexcept
{
	void *const room = VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
	if (room == nullptr) {
		return nullptr;
	}
	// Another thread can take the addresses once they are free; the views then fail.
	VirtualFree(room, 0, MEM_RELEASE);
	auto *const views = static_cast<std::byte *>(room);
	for (std::size_t at = 0; at < size; at += kViewSize) {
		const auto offset = static_cast<std::uint64_t>(at);
		if (MapViewOfFileEx(mapping, FILE_MAP_READ, static_cast<DWORD>(offset >> 32U),
				    static_cast<DWORD>(offset), std::min(kViewSize, size - at),
				    views + at) == nullptr) {
			if (at != 0) {
				unmap_views({views, at});
			}
			return nullptr;
		}
	}
	return views;
}

// The whole file, in several views when it is large, or no bytes when the system cannot map it.
std::pair<std::span<std::byte>, bool> map_file(HANDLE file, std::uint64_t size, std::error_code &error) noexcept
{
	HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
	if (mapping == nullptr) {
		error = last_error();
		return {};
	}
	const auto length = static_cast<std::size_t>(size);
	std::byte *view = length > kViewSize ? map_views(mapping, length) : nullptr;
	const bool pieces = view != nullptr;
	if (!pieces) {
		view = static_cast<std::byte *>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
		error = last_error();
	}
	CloseHandle(mapping);
	return {{view, view != nullptr ? length : 0}, pieces};
}

} // namespace

MappedFile::MappedFile(MappedFile &&other) noexcept
	: view_(std::exchange(other.view_, {})), pieces_(other.pieces_), ahead_(std::move(other.ahead_))
{
}

MappedFile::~MappedFile()
{
	if (view_.empty()) {
		return;
	}
	ahead_ = {};
	if (pieces_) {
		unmap_views(view_);
	} else {
		UnmapViewOfFile(view_.data());
	}
}

std::expected<MappedFile, Error> MappedFile::open(const std::filesystem::path &path, bool ahead) noexcept
{
	std::expected<InputFile, Error> file = InputFile::open(path);
	if (!file) {
		return std::unexpected(std::move(file.error()));
	}
	if (file->size() == 0) {
		return MappedFile({});
	}
	std::error_code error;
	const auto [view, pieces] = map_file(native(file->handle()), file->size(), error);
	if (view.empty()) {
		return std::unexpected(system_error("cannot map", path, error));
	}
	MappedFile mapped(view, pieces);
	if (ahead) {
		// It takes as long for a file the system has cached, which needs none of it, so nothing waits for it.
		mapped.ahead_ = thread_of([view](const std::stop_token &stop) {
			for (std::size_t at = 0; at < view.size() && !stop.stop_requested(); at += kViewSize) {
				WIN32_MEMORY_RANGE_ENTRY range{&view[at], std::min(kViewSize, view.size() - at)};
				PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
			}
		});
	}
	return mapped;
}

void drop_resident(std::span<const std::byte> mapped) noexcept
{
	// Unlocking pages that are not locked takes them out of the working set. VirtualUnlock reads the range only.
	if (!mapped.empty()) {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
		VirtualUnlock(const_cast<std::byte *>(mapped.data()), mapped.size());
	}
}

std::expected<MappedFile, Error> MappedFile::open(const InputFile &file) noexcept
{
	std::error_code error;
	const auto [view, pieces] = map_file(native(file.handle()), file.size(), error);
	if (view.empty()) {
		return std::unexpected(make_error(ErrorCode::kIo, 0, "cannot map the old file"));
	}
	return MappedFile(view, pieces);
}

namespace {

// The mapping a guarded read on this thread may fault in. The exception filter reads it from here: clang-cl 22
// crashes compiling a filter that refers to the arguments of the function holding the __try block.
constinit thread_local std::span<const std::byte> guarded_mapping; // NOLINT(*-avoid-non-const-global-variables)

// A page of a mapped file that cannot be read raises EXCEPTION_IN_PAGE_ERROR, whose second parameter is the address.
int in_mapped_page(const EXCEPTION_POINTERS *exception) noexcept
{
	const EXCEPTION_RECORD &record = *exception->ExceptionRecord;
	if (record.ExceptionCode != EXCEPTION_IN_PAGE_ERROR || record.NumberParameters < 2) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	const std::uintptr_t address = record.ExceptionInformation[1];
	const auto begin = reinterpret_cast<std::uintptr_t>(guarded_mapping.data());
	return address >= begin && address - begin < guarded_mapping.size() ? EXCEPTION_EXECUTE_HANDLER
									    : EXCEPTION_CONTINUE_SEARCH;
}

bool read_guarded(void (*read)(void *context), void *context) noexcept
{
	__try {
		read(context);
	} __except (in_mapped_page(GetExceptionInformation())) {
		return false;
	}
	return true;
}

} // namespace

bool install_read_guard() noexcept
{
	return true;
}

bool guard_mapped_read(std::span<const std::byte> mapped, void (*read)(void *context), void *context) noexcept
{
	guarded_mapping = mapped;
	const bool read_all = read_guarded(read, context);
	guarded_mapping = {};
	return read_all;
}

bool populate_for_write(std::span<std::byte> /*bytes*/) noexcept
{
	return false;
}

OutputFile::OutputFile(std::intptr_t handle, std::filesystem::path temporary, std::filesystem::path destination,
		       bool overwrite, bool flush) noexcept
	: handle_(handle),
	  temporary_(std::move(temporary)),
	  destination_(std::move(destination)),
	  overwrite_(overwrite),
	  flush_(flush)
{
}

OutputFile::OutputFile(OutputFile &&other) noexcept
	: handle_(std::exchange(other.handle_, kInvalid)),
	  temporary_(std::move(other.temporary_)),
	  destination_(std::move(other.destination_)),
	  overwrite_(other.overwrite_),
	  flush_(other.flush_),
	  keep_(other.keep_),
	  resumed_(other.resumed_),
	  error_(other.error_),
	  mapped_(std::exchange(other.mapped_, {}))
{
	other.temporary_.clear();
}

OutputFile::~OutputFile()
{
	unmap();
	if (handle_ != kInvalid) {
		CloseHandle(native(handle_));
	}
	if (!temporary_.empty() && !keep_) {
		try {
			DeleteFileW(long_path(temporary_).c_str());
		} catch (const std::exception &) {
			DeleteFileW(temporary_.c_str());
		}
	}
}

std::expected<OutputFile, Error> OutputFile::create(const std::filesystem::path &destination, bool overwrite,
						    bool flush, bool keep) noexcept
{
	try {
		std::error_code error;
		if (!overwrite && std::filesystem::exists(destination, error)) {
			return std::unexpected(
				make_error(ErrorCode::kExists, 0, path_text(destination) + " already exists"));
		}
		if (keep) {
			std::filesystem::path kept = destination;
			kept += L".weld-partial";
			HANDLE file = CreateFileW(long_path(kept).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0,
						  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE) {
				return std::unexpected(system_error("cannot open", kept, last_error()));
			}
			const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
			LARGE_INTEGER size{};
			OutputFile output(reinterpret_cast<std::intptr_t>(file), std::move(kept), destination,
					  overwrite, flush);
			output.keep_ = true;
			output.resumed_ = existed && GetFileSizeEx(file, &size) != FALSE && size.QuadPart > 0;
			return output;
		}
		const std::wstring stem =
			destination.filename().wstring() + L".weld-" + std::to_wstring(GetCurrentProcessId());
		for (int attempt = 0; attempt < 100; ++attempt) {
			std::filesystem::path temporary =
				destination.parent_path() / (stem + L"-" + std::to_wstring(attempt) + L".tmp");
			HANDLE file = CreateFileW(long_path(temporary).c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
						  0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file != INVALID_HANDLE_VALUE) {
				return OutputFile(reinterpret_cast<std::intptr_t>(file), std::move(temporary),
						  destination, overwrite, flush);
			}
			if (GetLastError() != ERROR_FILE_EXISTS) {
				return std::unexpected(system_error("cannot create", temporary, last_error()));
			}
		}
		return std::unexpected(make_error(
			ErrorCode::kIo, 0, "cannot find a free temporary name beside " + path_text(destination)));
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

bool OutputFile::write(std::span<const std::byte> data) noexcept
{
	if (resumed_) {
		if (SetEndOfFile(native(handle_)) == FALSE) {
			error_ = last_error();
			return false;
		}
		resumed_ = false;
	}
	while (!data.empty()) {
		DWORD written = 0;
		const auto length = static_cast<DWORD>(std::min<std::size_t>(data.size(), kMaxIo));
		if (WriteFile(native(handle_), data.data(), length, &written, nullptr) == FALSE || written == 0) {
			error_ = last_error();
			return false;
		}
		data = data.subspan(written);
	}
	return true;
}

// Extending the file allocates its clusters, so a full disk fails here rather than on a write through the mapping.
std::expected<std::span<std::byte>, Error> OutputFile::map(std::uint64_t size) noexcept
{
	LARGE_INTEGER end{};
	end.QuadPart = static_cast<LONGLONG>(size);
	const LARGE_INTEGER start{};
	if (SetFilePointerEx(native(handle_), end, nullptr, FILE_BEGIN) == FALSE ||
	    SetEndOfFile(native(handle_)) == FALSE ||
	    SetFilePointerEx(native(handle_), start, nullptr, FILE_BEGIN) == FALSE) {
		error_ = last_error();
		return std::unexpected(error());
	}
	HANDLE mapping = CreateFileMappingW(native(handle_), nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32U),
					    static_cast<DWORD>(size), nullptr);
	if (mapping == nullptr) {
		error_ = last_error();
		return std::unexpected(error());
	}
	void *view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(size));
	if (view == nullptr) {
		error_ = last_error();
	}
	CloseHandle(mapping);
	if (view == nullptr) {
		return std::unexpected(error());
	}
	mapped_ = {static_cast<std::byte *>(view), static_cast<std::size_t>(size)};
	return mapped_;
}

void OutputFile::unmap() noexcept
{
	if (mapped_.data() != nullptr) {
		if (flush_) {
			FlushViewOfFile(mapped_.data(), 0);
		}
		UnmapViewOfFile(mapped_.data());
		mapped_ = {};
	}
}

std::expected<void, Error> OutputFile::commit() noexcept
{
	try {
		if (flush_ && FlushFileBuffers(native(handle_)) == FALSE) {
			return std::unexpected(system_error("cannot write", temporary_, last_error()));
		}
		if (!rename_open_file(native(handle_), long_path(destination_), overwrite_)) {
			if (GetLastError() == ERROR_ALREADY_EXISTS) {
				return std::unexpected(
					make_error(ErrorCode::kExists, 0, path_text(destination_) + " already exists"));
			}
			return std::unexpected(system_error("cannot rename to", destination_, last_error()));
		}
		temporary_.clear();
		CloseHandle(native(std::exchange(handle_, kInvalid)));
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

Error OutputFile::error() const noexcept
{
	return system_error("cannot write", temporary_, error_);
}

UpdateFile::UpdateFile(std::intptr_t handle, std::uint64_t size, std::filesystem::path path) noexcept
	: handle_(handle), size_(size), path_(std::move(path))
{
}

UpdateFile::UpdateFile(UpdateFile &&other) noexcept
	: handle_(std::exchange(other.handle_, kInvalid)),
	  size_(other.size_),
	  path_(std::move(other.path_)),
	  error_(other.error_),
	  mapped_(std::exchange(other.mapped_, {}))
{
}

UpdateFile::~UpdateFile()
{
	unmap();
	if (handle_ != kInvalid) {
		CloseHandle(native(handle_));
	}
}

std::expected<UpdateFile, Error> UpdateFile::open(const std::filesystem::path &path, bool create) noexcept
{
	try {
		HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
					  create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			return std::unexpected(system_error("cannot open", path, last_error()));
		}
		LARGE_INTEGER size{};
		if (GetFileSizeEx(file, &size) == FALSE) {
			const std::error_code error = last_error();
			CloseHandle(file);
			return std::unexpected(system_error("cannot read the size of", path, error));
		}
		return UpdateFile(reinterpret_cast<std::intptr_t>(file), static_cast<std::uint64_t>(size.QuadPart),
				  path);
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

bool UpdateFile::read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	while (!buffer.empty()) {
		OVERLAPPED at{};
		at.Offset = static_cast<DWORD>(offset);
		at.OffsetHigh = static_cast<DWORD>(offset >> 32U);
		DWORD read = 0;
		const auto length = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), kMaxIo));
		if (ReadFile(native(handle_), buffer.data(), length, &read, &at) == FALSE || read == 0) {
			error_ = read == 0 && GetLastError() == ERROR_HANDLE_EOF
					 ? std::make_error_code(std::errc::io_error)
					 : last_error();
			return false;
		}
		offset += read;
		buffer = buffer.subspan(read);
	}
	return true;
}

bool UpdateFile::write(std::uint64_t offset, std::span<const std::byte> data) noexcept
{
	while (!data.empty()) {
		OVERLAPPED at{};
		at.Offset = static_cast<DWORD>(offset);
		at.OffsetHigh = static_cast<DWORD>(offset >> 32U);
		DWORD written = 0;
		const auto length = static_cast<DWORD>(std::min<std::size_t>(data.size(), kMaxIo));
		if (WriteFile(native(handle_), data.data(), length, &written, &at) == FALSE || written == 0) {
			error_ = last_error();
			return false;
		}
		offset += written;
		data = data.subspan(written);
		size_ = std::max(size_, offset);
	}
	return true;
}

bool UpdateFile::resize(std::uint64_t size) noexcept
{
	LARGE_INTEGER end{};
	end.QuadPart = static_cast<LONGLONG>(size);
	if (SetFilePointerEx(native(handle_), end, nullptr, FILE_BEGIN) == FALSE ||
	    SetEndOfFile(native(handle_)) == FALSE) {
		error_ = last_error();
		return false;
	}
	size_ = size;
	return true;
}

bool UpdateFile::sync() noexcept
{
	if (FlushFileBuffers(native(handle_)) == FALSE) {
		error_ = last_error();
		return false;
	}
	return true;
}

std::expected<std::span<const std::byte>, Error> UpdateFile::map() noexcept
{
	if (size_ == 0) {
		return std::span<const std::byte>{};
	}
	HANDLE mapping = CreateFileMappingW(native(handle_), nullptr, PAGE_READONLY, 0, 0, nullptr);
	if (mapping == nullptr) {
		error_ = last_error();
		return std::unexpected(error("map"));
	}
	void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
	if (view == nullptr) {
		error_ = last_error();
	}
	CloseHandle(mapping);
	if (view == nullptr) {
		return std::unexpected(error("map"));
	}
	mapped_ = {static_cast<const std::byte *>(view), static_cast<std::size_t>(size_)};
	return mapped_;
}

void UpdateFile::unmap() noexcept
{
	if (mapped_.data() != nullptr) {
		UnmapViewOfFile(mapped_.data());
		mapped_ = {};
	}
}

Error UpdateFile::error(std::string_view what) const noexcept
{
	try {
		return system_error(std::string("cannot ") + std::string(what), path_, error_);
	} catch (const std::exception &) {
		return make_error(ErrorCode::kIo, 0, what);
	}
}

// Windows flushes no folder on its own; a rename that must survive a crash is written through instead.
std::expected<void, Error> sync_folder(const std::filesystem::path & /*folder*/) noexcept
{
	return {};
}

namespace {

constexpr DWORD kStyles = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
// What SetFileAttributesW accepts besides kStyles, kept as they are.
constexpr DWORD kKept = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE |
			FILE_ATTRIBUTE_TEMPORARY;

std::expected<DWORD, Error> attributes_of(const std::filesystem::path &path)
{
	const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES) {
		return std::unexpected(system_error("cannot read the attributes of", path, last_error()));
	}
	return attributes;
}

bool set_attributes(const std::filesystem::path &path, DWORD attributes)
{
	return SetFileAttributesW(long_path(path).c_str(), attributes == 0 ? FILE_ATTRIBUTE_NORMAL : attributes) !=
	       FALSE;
}

} // namespace

std::expected<std::uint64_t, Error> entry_attributes(const std::filesystem::path &path) noexcept
{
	try {
		const std::expected<DWORD, Error> attributes = attributes_of(path);
		if (!attributes) {
			return std::unexpected(attributes.error());
		}
		if ((*attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			return 0;
		}
		std::uint64_t out = kWindowsStated;
		out |= (*attributes & FILE_ATTRIBUTE_READONLY) != 0 ? kReadOnly : 0;
		out |= (*attributes & FILE_ATTRIBUTE_HIDDEN) != 0 ? kHidden : 0;
		out |= (*attributes & FILE_ATTRIBUTE_SYSTEM) != 0 ? kSystem : 0;
		return out;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> set_entry_attributes(const std::filesystem::path &path, std::uint64_t attributes) noexcept
{
	try {
		if ((attributes & kWindowsStated) == 0) {
			return {};
		}
		const std::expected<DWORD, Error> now = attributes_of(path);
		if (!now) {
			return std::unexpected(now.error());
		}
		if ((*now & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			return {};
		}
		DWORD wanted = *now & kKept;
		wanted |= (attributes & kReadOnly) != 0 ? FILE_ATTRIBUTE_READONLY : 0;
		wanted |= (attributes & kHidden) != 0 ? FILE_ATTRIBUTE_HIDDEN : 0;
		wanted |= (attributes & kSystem) != 0 ? FILE_ATTRIBUTE_SYSTEM : 0;
		if ((*now & (kKept | kStyles)) != wanted && !set_attributes(path, wanted)) {
			return std::unexpected(system_error("cannot set the attributes of", path, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<EntryType, Error> entry_type(const std::filesystem::path &path) noexcept
{
	try {
		WIN32_FIND_DATAW data{};
		HANDLE found = FindFirstFileW(long_path(path).c_str(), &data);
		if (found == INVALID_HANDLE_VALUE) {
			const DWORD error = GetLastError();
			if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
				return EntryType::kNone;
			}
			return std::unexpected(system_error("cannot read", path, last_error()));
		}
		FindClose(found);
		const bool folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
			if (data.dwReserved0 == IO_REPARSE_TAG_SYMLINK) {
				return EntryType::kLink;
			}
			if (folder) {
				return EntryType::kOther;
			}
		}
		return folder ? EntryType::kFolder : EntryType::kFile;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<std::uint64_t, Error> file_size_at(const std::filesystem::path &path) noexcept
{
	try {
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (GetFileAttributesExW(long_path(path).c_str(), GetFileExInfoStandard, &data) == FALSE) {
			return std::unexpected(system_error("cannot read the size of", path, last_error()));
		}
		return (std::uint64_t{data.nFileSizeHigh} << 32U) | data.nFileSizeLow;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

namespace {

// The symbolic link form of REPARSE_DATA_BUFFER, which the user-mode headers do not declare.
struct LinkReparse {
	ULONG tag;
	USHORT data_length;
	USHORT reserved;
	USHORT substitute_offset;
	USHORT substitute_length;
	USHORT print_offset;
	USHORT print_length;
	ULONG flags;
};

class Handle {
public:
	explicit Handle(HANDLE handle) noexcept : handle_(handle) {}
	Handle(const Handle &) = delete;
	Handle &operator=(const Handle &) = delete;
	~Handle()
	{
		if (handle_ != INVALID_HANDLE_VALUE) {
			CloseHandle(handle_);
		}
	}
	HANDLE get() const noexcept { return handle_; }

private:
	HANDLE handle_;
};

// Opens the entry at path itself, a link or a folder too, for access.
HANDLE open_entry(const std::filesystem::path &path, DWORD access)
{
	return CreateFileW(long_path(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			   nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

// 100-nanosecond ticks from 1601 to 1970.
constexpr std::int64_t kEpochTicks = 116'444'736'000'000'000;

} // namespace

std::expected<std::vector<Hole>, Error> file_holes(const std::filesystem::path &path) noexcept
{
	try {
		std::vector<Hole> holes;
		const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES) {
			return std::unexpected(system_error("cannot read", path, last_error()));
		}
		if ((attributes & FILE_ATTRIBUTE_SPARSE_FILE) == 0) {
			return holes;
		}
		const Handle file(CreateFileW(long_path(path).c_str(), GENERIC_READ,
					      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
					      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
		LARGE_INTEGER size{};
		if (file.get() == INVALID_HANDLE_VALUE || GetFileSizeEx(file.get(), &size) == FALSE) {
			return std::unexpected(system_error("cannot read", path, last_error()));
		}
		FILE_ALLOCATED_RANGE_BUFFER query{};
		query.Length.QuadPart = size.QuadPart;
		std::array<FILE_ALLOCATED_RANGE_BUFFER, 64> ranges{};
		std::uint64_t at = 0;
		for (;;) {
			DWORD bytes = 0;
			const BOOL done = DeviceIoControl(file.get(), FSCTL_QUERY_ALLOCATED_RANGES, &query,
							  sizeof(query), ranges.data(), sizeof(ranges), &bytes,
							  nullptr);
			if (done == FALSE && GetLastError() != ERROR_MORE_DATA) {
				return std::unexpected(system_error("cannot read the holes of", path, last_error()));
			}
			const std::size_t count = bytes / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
			for (std::size_t i = 0; i < count; ++i) {
				const auto start = static_cast<std::uint64_t>(ranges[i].FileOffset.QuadPart);
				if (start > at) {
					holes.push_back({at, start - at});
				}
				at = start + static_cast<std::uint64_t>(ranges[i].Length.QuadPart);
			}
			if (done != FALSE || count == 0) {
				break;
			}
			query.FileOffset.QuadPart = static_cast<LONGLONG>(at);
			query.Length.QuadPart = size.QuadPart - static_cast<LONGLONG>(at);
		}
		const auto end = static_cast<std::uint64_t>(size.QuadPart);
		if (at < end) {
			holes.push_back({at, end - at});
		}
		return holes;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> punch_holes(const std::filesystem::path &path, std::span<const Hole> holes) noexcept
{
	try {
		if (holes.empty()) {
			return {};
		}
		const Handle file(CreateFileW(long_path(path).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
					      FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
		DWORD bytes = 0;
		if (file.get() == INVALID_HANDLE_VALUE ||
		    DeviceIoControl(file.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes, nullptr) == FALSE) {
			return std::unexpected(system_error("cannot make holes in", path, last_error()));
		}
		for (const Hole &hole : holes) {
			FILE_ZERO_DATA_INFORMATION zero{};
			zero.FileOffset.QuadPart = static_cast<LONGLONG>(hole.offset);
			zero.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(hole.offset + hole.length);
			if (DeviceIoControl(file.get(), FSCTL_SET_ZERO_DATA, &zero, sizeof(zero), nullptr, 0, &bytes,
					    nullptr) == FALSE) {
				return std::unexpected(system_error("cannot make holes in", path, last_error()));
			}
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<std::string, Error> link_target(const std::filesystem::path &path) noexcept
{
	try {
		const Handle link(open_entry(path, FILE_READ_ATTRIBUTES));
		if (link.get() == INVALID_HANDLE_VALUE) {
			return std::unexpected(system_error("cannot open", path, last_error()));
		}
		std::vector<std::byte> buffer(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
		DWORD size = 0;
		if (DeviceIoControl(link.get(), FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer.data(),
				    static_cast<DWORD>(buffer.size()), &size, nullptr) == FALSE) {
			return std::unexpected(system_error("cannot read the link", path, last_error()));
		}
		LinkReparse head{};
		if (size < sizeof(head)) {
			return std::unexpected(
				make_error(ErrorCode::kIo, 0, path_text(path) + " is not a symbolic link"));
		}
		std::memcpy(&head, buffer.data(), sizeof(head));
		const bool print = head.print_length != 0;
		const std::size_t offset = print ? head.print_offset : head.substitute_offset;
		const std::size_t length = print ? head.print_length : head.substitute_length;
		if (head.tag != IO_REPARSE_TAG_SYMLINK || sizeof(head) + offset + length > size) {
			return std::unexpected(
				make_error(ErrorCode::kIo, 0, path_text(path) + " is not a symbolic link"));
		}
		std::wstring target(length / sizeof(wchar_t), L'\0');
		std::memcpy(target.data(), buffer.data() + sizeof(head) + offset, target.size() * sizeof(wchar_t));
		std::ranges::replace(target, L'\\', L'/');
		const std::u8string text = std::filesystem::path(target).u8string();
		std::string out(text.size(), '\0');
		std::ranges::transform(text, out.begin(), [](char8_t c) { return static_cast<char>(c); });
		return out;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> make_link(const std::filesystem::path &path, std::string_view target, bool folder) noexcept
{
	try {
		std::u8string text(target.size(), u8'\0');
		std::ranges::transform(target, text.begin(), [](char c) { return static_cast<char8_t>(c); });
		std::wstring native = std::filesystem::path(text).wstring();
		std::ranges::replace(native, L'/', L'\\');
		const DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE |
				    (folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
		if (CreateSymbolicLinkW(long_path(path).c_str(), native.c_str(), flags) == FALSE) {
			return std::unexpected(system_error("cannot make the link", path, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<std::int64_t, Error> modified_time(const std::filesystem::path &path) noexcept
{
	try {
		const Handle file(open_entry(path, FILE_READ_ATTRIBUTES));
		FILETIME written{};
		if (file.get() == INVALID_HANDLE_VALUE ||
		    GetFileTime(file.get(), nullptr, nullptr, &written) == FALSE) {
			return std::unexpected(system_error("cannot read the time of", path, last_error()));
		}
		const auto ticks = static_cast<std::int64_t>((std::uint64_t{written.dwHighDateTime} << 32U) |
							     written.dwLowDateTime);
		return (ticks - kEpochTicks) * 100;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> set_modified_time(const std::filesystem::path &path, std::int64_t nanoseconds) noexcept
{
	try {
		const Handle file(open_entry(path, FILE_WRITE_ATTRIBUTES));
		const std::int64_t ticks = kEpochTicks + (nanoseconds / 100) - (nanoseconds % 100 < 0 ? 1 : 0);
		FILETIME written{};
		written.dwLowDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks));
		written.dwHighDateTime = static_cast<DWORD>(static_cast<std::uint64_t>(ticks) >> 32U);
		if (file.get() == INVALID_HANDLE_VALUE ||
		    SetFileTime(file.get(), nullptr, nullptr, &written) == FALSE) {
			return std::unexpected(system_error("cannot set the time of", path, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> rename_entry(const std::filesystem::path &from, const std::filesystem::path &to,
					bool flush) noexcept
{
	try {
		if (MoveFileExW(long_path(from).c_str(), long_path(to).c_str(), flush ? MOVEFILE_WRITE_THROUGH : 0) ==
		    FALSE) {
			if (GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS) {
				return std::unexpected(
					make_error(ErrorCode::kExists, 0, path_text(to) + " already exists"));
			}
			return std::unexpected(system_error("cannot rename to", to, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> remove_entry(const std::filesystem::path &path) noexcept
{
	try {
		const std::expected<DWORD, Error> attributes = attributes_of(path);
		if (!attributes) {
			return std::unexpected(attributes.error());
		}
		const std::wstring name = long_path(path);
		if ((*attributes & FILE_ATTRIBUTE_READONLY) != 0) {
			set_attributes(path, *attributes & (kKept | kStyles) & ~DWORD{FILE_ATTRIBUTE_READONLY});
		}
		const bool removed = (*attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
					     ? RemoveDirectoryW(name.c_str()) != FALSE
					     : DeleteFileW(name.c_str()) != FALSE;
		if (!removed) {
			return std::unexpected(system_error("cannot remove", path, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

} // namespace weld::detail
