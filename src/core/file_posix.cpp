#include <fcntl.h>
#include <setjmp.h> // NOLINT(modernize-deprecated-headers): sigjmp_buf and sigsetjmp are POSIX, not in <csetjmp>.
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <sys/ucontext.h> // <ucontext.h> refuses to compile without _XOPEN_SOURCE.
#else
#include <ucontext.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>

#include "core/error.hpp"
#include "core/file_system.hpp"

#include <weld/error.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::intptr_t kInvalid = -1;
constexpr std::size_t kMaxIo = std::size_t{1} << 30;

int native(std::intptr_t handle) noexcept
{
	return static_cast<int>(handle);
}

std::error_code last_error() noexcept
{
	return {errno, std::system_category()};
}

Error out_of_memory() noexcept
{
	return make_error(ErrorCode::kOutOfMemory, 0, "out of memory");
}

// Renames from to to, failing with EEXIST when to exists, in one step where the system has a call for it; elsewhere it
// fails with ENOSYS and the caller checks first. Linux's renameat2 is reached through syscall, which every C library
// there has, where Android declares its wrapper only from API level 30.
int rename_new(const char *from, const char *to) noexcept
{
#if defined(__linux__) && defined(SYS_renameat2)
	constexpr unsigned kNoReplace = 1; // RENAME_NOREPLACE
	return static_cast<int>(syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, kNoReplace));
#elifdef __APPLE__
	return renameatx_np(AT_FDCWD, from, AT_FDCWD, to, RENAME_EXCL);
#else
	static_cast<void>(from);
	static_cast<void>(to);
	errno = ENOSYS;
	return -1;
#endif
}

// Makes a rename into the folder of path survive a crash.
std::expected<void, Error> flush_folder(const std::filesystem::path &path)
{
	return sync_folder(path.has_parent_path() ? path.parent_path() : ".");
}

} // namespace

std::expected<void, Error> sync_folder(const std::filesystem::path &folder) noexcept
{
	const int handle = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (handle < 0) {
		return std::unexpected(system_error("cannot flush", folder, last_error()));
	}
	// Some file systems cannot flush a folder and say so with EINVAL.
	const bool flushed = fsync(handle) == 0 || errno == EINVAL;
	const std::error_code error = last_error();
	close(handle);
	if (!flushed) {
		return std::unexpected(system_error("cannot flush", folder, error));
	}
	return {};
}

Error system_error(std::string_view what, const std::filesystem::path &path, std::error_code error) noexcept
{
	Error out;
	try {
		std::string detail(what);
		detail += ' ';
		detail += path_text(path);
		detail += ": ";
		detail += error.message();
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
		close(native(handle_));
	}
}

std::expected<InputFile, Error> InputFile::open(const std::filesystem::path &path) noexcept
{
	try {
		// Without O_NONBLOCK, opening a FIFO waits for a writer. It changes nothing for a regular file.
		const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (file < 0) {
			return std::unexpected(system_error("cannot open", path, last_error()));
		}
		struct stat status{};
		if (fstat(file, &status) != 0) {
			const std::error_code error = last_error();
			close(file);
			return std::unexpected(system_error("cannot read", path, error));
		}
		if (!S_ISREG(status.st_mode)) {
			close(file);
			return std::unexpected(
				system_error("cannot read", path, std::make_error_code(std::errc::invalid_argument)));
		}
		return InputFile(file, static_cast<std::uint64_t>(status.st_size), path);
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::optional<std::size_t> InputFile::read_some(std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	if (offset >= size_ || buffer.empty()) {
		return 0;
	}
	for (;;) {
		const ssize_t read = pread(native(handle_), buffer.data(), std::min(buffer.size(), kMaxIo),
					   static_cast<off_t>(offset));
		if (read >= 0) {
			return static_cast<std::size_t>(read);
		}
		if (errno != EINTR) {
			error_ = last_error();
			return std::nullopt;
		}
	}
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

MappedFile::MappedFile(MappedFile &&other) noexcept : view_(std::exchange(other.view_, {})), pieces_(other.pieces_) {}

MappedFile::~MappedFile()
{
	if (!view_.empty()) {
		munmap(view_.data(), view_.size());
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
#ifdef MAP_POPULATE
	const int populate = ahead ? MAP_POPULATE : 0;
#else
	static_cast<void>(ahead);
	const int populate = 0;
#endif
	void *view = mmap(nullptr, file->size(), PROT_READ, MAP_PRIVATE | populate, native(file->handle()), 0);
	if (view == MAP_FAILED) {
		return std::unexpected(system_error("cannot map", path, last_error()));
	}
	return MappedFile({static_cast<std::byte *>(view), static_cast<std::size_t>(file->size())});
}

void drop_resident(std::span<const std::byte> mapped) noexcept
{
	const auto page = static_cast<std::uintptr_t>(sysconf(_SC_PAGESIZE));
	const auto begin = (reinterpret_cast<std::uintptr_t>(mapped.data()) + page - 1) & ~(page - 1);
	const auto end = (reinterpret_cast<std::uintptr_t>(mapped.data()) + mapped.size()) & ~(page - 1);
	if (begin < end) {
		// NOLINTNEXTLINE(performance-no-int-to-ptr): the pages of a mapping the caller holds.
		madvise(reinterpret_cast<void *>(begin), end - begin, MADV_DONTNEED);
	}
}

#ifdef __linux__
std::expected<MappedFile, Error> MappedFile::open(const InputFile &file) noexcept
{
	void *view = mmap(nullptr, file.size(), PROT_READ, MAP_PRIVATE, native(file.handle()), 0);
	if (view == MAP_FAILED) {
		return std::unexpected(make_error(ErrorCode::kIo, 0, "cannot map the old file"));
	}
	return MappedFile({static_cast<std::byte *>(view), static_cast<std::size_t>(file.size())});
}

namespace {

// A signal handler can only reach its state through globals.
// NOLINTBEGIN(*-avoid-non-const-global-variables)
constinit thread_local std::atomic<sigjmp_buf *> guard_jump{nullptr};
constinit thread_local std::uintptr_t guard_begin = 0;
constinit thread_local std::uintptr_t guard_end = 0;
struct sigaction previous_bus{};
// NOLINTEND(*-avoid-non-const-global-variables)

// Hands the signal on as the system would have delivered it to the previous disposition.
void pass_on(int signal, siginfo_t *info, void *context) noexcept
{
	// The kernel raises a fault itself (si_code above 0); kill, raise and sigqueue do not.
	const bool fault = info->si_code > 0;
	const struct sigaction previous = previous_bus;
	if ((previous.sa_flags & SA_SIGINFO) == 0 &&
	    (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN)) {
		if (previous.sa_handler == SIG_IGN && !fault) {
			return;
		}
		// The default action ends the process, and so does a fault while SIGBUS is ignored. A fault repeats when
		// the handler returns; a sent signal stays pending until then, as SIGBUS is blocked here.
		std::signal(SIGBUS, SIG_DFL);
		if (!fault) {
			std::raise(SIGBUS);
		}
		return;
	}
	if ((static_cast<unsigned>(previous.sa_flags) & SA_RESETHAND) != 0) {
		previous_bus.sa_handler = SIG_DFL;
		previous_bus.sa_flags = 0;
	}
	sigset_t mask{};
	pthread_sigmask(SIG_BLOCK, &previous.sa_mask, &mask);
	if ((previous.sa_flags & SA_NODEFER) != 0) {
		sigset_t bus{};
		sigemptyset(&bus);
		sigaddset(&bus, SIGBUS);
		pthread_sigmask(SIG_UNBLOCK, &bus, nullptr);
	}
	if ((previous.sa_flags & SA_SIGINFO) != 0) {
		previous.sa_sigaction(signal, info, context);
	} else {
		previous.sa_handler(signal);
	}
	pthread_sigmask(SIG_SETMASK, &mask, nullptr);
}

extern "C" void on_bus(int signal, siginfo_t *info, void *context)
{
	const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
	sigjmp_buf *jump = guard_jump.load();
	if (jump != nullptr && info->si_code > 0 && address >= guard_begin && address < guard_end) {
		guard_jump = nullptr;
		// The jump keeps the handler's signal mask, which can block SIGBUS (an interposed sigaction, as under
		// ThreadSanitizer, blocks every signal), so put back the mask of the read that faulted first.
		pthread_sigmask(SIG_SETMASK, &static_cast<const ucontext_t *>(context)->uc_sigmask, nullptr);
		siglongjmp(*jump, 1);
	}
	pass_on(signal, info, context);
}

} // namespace

bool install_read_guard() noexcept
{
	static const bool kInstalled = [] {
		struct sigaction action{};
		action.sa_sigaction = on_bus;
		// Hosts such as Go and the JVM run threads whose stacks only fit a handler on the alternate stack.
		action.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&action.sa_mask);
		return sigaction(SIGBUS, &action, &previous_bus) == 0;
	}();
	return kInstalled;
}

// The handler restores the signal mask before it jumps, so sigsetjmp need not save it, which costs a system call per
// guarded read.
bool guard_mapped_read(std::span<const std::byte> mapped, void (*read)(void *context), void *context) noexcept
{
	sigjmp_buf jump;
	if (sigsetjmp(jump, 0) != 0) {
		return false;
	}
	guard_begin = reinterpret_cast<std::uintptr_t>(mapped.data());
	guard_end = guard_begin + mapped.size();
	guard_jump = &jump;
	read(context);
	guard_jump = nullptr;
	return true;
}

namespace {

constexpr std::size_t kHugePage = std::size_t{2} << 20;

#ifdef __SANITIZE_ADDRESS__
constexpr bool kAddressSanitizer = true;
#elifdef __has_feature
constexpr bool kAddressSanitizer = __has_feature(address_sanitizer);
#else
constexpr bool kAddressSanitizer = false;
#endif

std::size_t page_rounded(std::size_t size) noexcept
{
	const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
	return (size + page - 1) / page * page;
}

} // namespace

std::byte *map_huge(std::size_t size) noexcept
{
	// AddressSanitizer checks the bounds of heap buffers, not of mappings.
	if (kAddressSanitizer || size > std::numeric_limits<std::size_t>::max() - (2 * kHugePage)) {
		return nullptr;
	}
	const std::size_t length = page_rounded(size);
	void *mapped = mmap(nullptr, length + kHugePage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mapped == MAP_FAILED) {
		return nullptr;
	}
	auto *base = static_cast<std::byte *>(mapped);
	const std::size_t lead = (kHugePage - (reinterpret_cast<std::uintptr_t>(base) % kHugePage)) % kHugePage;
	if (lead > 0) {
		munmap(base, lead);
	}
	munmap(base + lead + length, kHugePage - lead);
	// Without transparent huge pages the call fails and the mapping keeps small pages.
	madvise(base + lead, length, MADV_HUGEPAGE);
	return base + lead;
}

void unmap_huge(std::byte *memory, std::size_t size) noexcept
{
	munmap(memory, page_rounded(size));
}
#endif

bool populate_for_write([[maybe_unused]] std::span<std::byte> bytes) noexcept
{
#ifdef MADV_POPULATE_WRITE
	return madvise(bytes.data(), bytes.size(), MADV_POPULATE_WRITE) == 0;
#else
	return false;
#endif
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
		close(native(handle_));
	}
	if (!temporary_.empty() && !keep_) {
		unlink(temporary_.c_str());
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
			kept += ".weld-partial";
			const int file = ::open(kept.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
			if (file < 0) {
				return std::unexpected(system_error("cannot open", kept, last_error()));
			}
			struct stat status{};
			OutputFile output(file, std::move(kept), destination, overwrite, flush);
			output.keep_ = true;
			output.resumed_ = fstat(file, &status) == 0 && status.st_size > 0;
			return output;
		}
		const std::string stem = destination.filename().string() + ".weld-" + std::to_string(getpid());
		for (int attempt = 0; attempt < 100; ++attempt) {
			std::filesystem::path temporary =
				destination.parent_path() / (stem + "-" + std::to_string(attempt) + ".tmp");
			const int file = ::open(temporary.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
			if (file >= 0) {
				return OutputFile(file, std::move(temporary), destination, overwrite, flush);
			}
			if (errno != EEXIST) {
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
		if (ftruncate(native(handle_), 0) != 0) {
			error_ = last_error();
			return false;
		}
		resumed_ = false;
	}
	while (!data.empty()) {
		const ssize_t written = ::write(native(handle_), data.data(), std::min(data.size(), kMaxIo));
		if (written < 0 && errno == EINTR) {
			continue;
		}
		if (written <= 0) {
			error_ = written < 0 ? last_error() : std::make_error_code(std::errc::io_error);
			return false;
		}
		data = data.subspan(static_cast<std::size_t>(written));
	}
	return true;
}

// The blocks are allocated first, so a full disk fails here rather than as a fault on a write through the mapping.
std::expected<std::span<std::byte>, Error> OutputFile::map(std::uint64_t size) noexcept
{
	if (resumed_ && ftruncate(native(handle_), static_cast<off_t>(size)) != 0) {
		error_ = last_error();
		return std::unexpected(error());
	}
#ifdef __linux__
	int result = posix_fallocate(native(handle_), 0, static_cast<off_t>(size));
	if (result == EOPNOTSUPP || result == EINVAL) {
		result = ftruncate(native(handle_), static_cast<off_t>(size)) == 0 ? 0 : errno;
	}
#else
	const int result = ftruncate(native(handle_), static_cast<off_t>(size)) == 0 ? 0 : errno;
#endif
	if (result != 0) {
		error_ = std::error_code(result, std::generic_category());
		return std::unexpected(error());
	}
	void *view =
		mmap(nullptr, static_cast<std::size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED, native(handle_), 0);
	if (view == MAP_FAILED) {
		error_ = last_error();
		return std::unexpected(error());
	}
	mapped_ = {static_cast<std::byte *>(view), static_cast<std::size_t>(size)};
	return mapped_;
}

void OutputFile::unmap() noexcept
{
	if (mapped_.data() != nullptr) {
		if (flush_) {
			msync(mapped_.data(), mapped_.size(), MS_SYNC);
		}
		munmap(mapped_.data(), mapped_.size());
		mapped_ = {};
	}
}

std::expected<void, Error> OutputFile::commit() noexcept
{
	try {
		if (flush_ && fsync(native(handle_)) != 0) {
			return std::unexpected(system_error("cannot write", temporary_, last_error()));
		}
		// Network file systems and quotas can report a failed write first here.
		if (close(native(std::exchange(handle_, kInvalid))) != 0) {
			return std::unexpected(system_error("cannot write", temporary_, last_error()));
		}
		int result = 0;
		if (overwrite_) {
			result = rename(temporary_.c_str(), destination_.c_str());
		} else {
			result = rename_new(temporary_.c_str(), destination_.c_str());
			// Some file systems cannot rename without replacing; check first there.
			if (result != 0 && (errno == EINVAL || errno == ENOSYS)) {
				std::error_code error;
				if (std::filesystem::exists(destination_, error)) {
					errno = EEXIST;
				} else {
					result = rename(temporary_.c_str(), destination_.c_str());
				}
			}
		}
		if (result != 0) {
			if (errno == EEXIST) {
				return std::unexpected(
					make_error(ErrorCode::kExists, 0, path_text(destination_) + " already exists"));
			}
			return std::unexpected(system_error("cannot rename to", destination_, last_error()));
		}
		temporary_.clear();
		if (flush_) {
			return flush_folder(destination_);
		}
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
		close(native(handle_));
	}
}

std::expected<UpdateFile, Error> UpdateFile::open(const std::filesystem::path &path, bool create) noexcept
{
	try {
		const int handle = ::open(path.c_str(), O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0), 0644);
		if (handle < 0) {
			return std::unexpected(system_error("cannot open", path, last_error()));
		}
		// Another process that rewrites the file in place holds the same lock.
		struct stat status{};
		if (flock(handle, LOCK_EX | LOCK_NB) != 0 || fstat(handle, &status) != 0) {
			const std::error_code error = last_error();
			close(handle);
			return std::unexpected(system_error("cannot open", path, error));
		}
		return UpdateFile(handle, static_cast<std::uint64_t>(status.st_size), path);
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

bool UpdateFile::read(std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	while (!buffer.empty()) {
		const ssize_t read = pread(native(handle_), buffer.data(), std::min(buffer.size(), kMaxIo),
					   static_cast<off_t>(offset));
		if (read < 0 && errno == EINTR) {
			continue;
		}
		if (read <= 0) {
			error_ = read < 0 ? last_error() : std::make_error_code(std::errc::io_error);
			return false;
		}
		offset += static_cast<std::uint64_t>(read);
		buffer = buffer.subspan(static_cast<std::size_t>(read));
	}
	return true;
}

bool UpdateFile::write(std::uint64_t offset, std::span<const std::byte> data) noexcept
{
	while (!data.empty()) {
		const ssize_t written =
			pwrite(native(handle_), data.data(), std::min(data.size(), kMaxIo), static_cast<off_t>(offset));
		if (written < 0 && errno == EINTR) {
			continue;
		}
		if (written <= 0) {
			error_ = written < 0 ? last_error() : std::make_error_code(std::errc::io_error);
			return false;
		}
		offset += static_cast<std::uint64_t>(written);
		data = data.subspan(static_cast<std::size_t>(written));
		size_ = std::max(size_, offset);
	}
	return true;
}

bool UpdateFile::resize(std::uint64_t size) noexcept
{
#ifdef __linux__
	if (size > size_) {
		const int result =
			posix_fallocate(native(handle_), static_cast<off_t>(size_), static_cast<off_t>(size - size_));
		if (result == 0) {
			size_ = size;
			return true;
		}
		if (result != EOPNOTSUPP && result != EINVAL) {
			error_ = std::error_code(result, std::generic_category());
			return false;
		}
	}
#endif
	if (ftruncate(native(handle_), static_cast<off_t>(size)) != 0) {
		error_ = last_error();
		return false;
	}
	size_ = size;
	return true;
}

bool UpdateFile::sync() noexcept
{
	if (fsync(native(handle_)) != 0) {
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
	void *view = mmap(nullptr, static_cast<std::size_t>(size_), PROT_READ, MAP_SHARED, native(handle_), 0);
	if (view == MAP_FAILED) {
		error_ = last_error();
		return std::unexpected(error("map"));
	}
	mapped_ = {static_cast<const std::byte *>(view), static_cast<std::size_t>(size_)};
	return mapped_;
}

void UpdateFile::unmap() noexcept
{
	if (mapped_.data() != nullptr) {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): munmap takes the mapping's address as it was made.
		munmap(const_cast<std::byte *>(mapped_.data()), mapped_.size());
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

std::expected<std::uint64_t, Error> entry_attributes(const std::filesystem::path &path) noexcept
{
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0) {
		return std::unexpected(system_error("cannot read the attributes of", path, last_error()));
	}
	if (S_ISLNK(status.st_mode)) {
		return 0;
	}
	return kPermissionsStated | (static_cast<std::uint64_t>(status.st_mode) & kPermissions);
}

std::expected<void, Error> set_entry_attributes(const std::filesystem::path &path, std::uint64_t attributes) noexcept
{
	if ((attributes & kPermissionsStated) == 0) {
		return {};
	}
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0) {
		return std::unexpected(system_error("cannot read the attributes of", path, last_error()));
	}
	if (S_ISLNK(status.st_mode) ||
	    (static_cast<std::uint64_t>(status.st_mode) & kPermissions) == (attributes & kPermissions)) {
		return {};
	}
	if (chmod(path.c_str(), static_cast<mode_t>(attributes & kPermissions)) != 0) {
		return std::unexpected(system_error("cannot set the permissions of", path, last_error()));
	}
	return {};
}

std::expected<EntryType, Error> entry_type(const std::filesystem::path &path) noexcept
{
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0) {
		if (errno == ENOENT || errno == ENOTDIR) {
			return EntryType::kNone;
		}
		return std::unexpected(system_error("cannot read", path, last_error()));
	}
	if (S_ISLNK(status.st_mode)) {
		return EntryType::kLink;
	}
	if (S_ISDIR(status.st_mode)) {
		return EntryType::kFolder;
	}
	return S_ISREG(status.st_mode) ? EntryType::kFile : EntryType::kOther;
}

std::expected<std::vector<Hole>, Error> file_holes(const std::filesystem::path &path) noexcept
{
	try {
		std::vector<Hole> holes;
#ifdef __linux__
		const int handle = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		struct stat status{};
		if (handle < 0 || fstat(handle, &status) != 0) {
			const std::error_code error = last_error();
			if (handle >= 0) {
				close(handle);
			}
			return std::unexpected(system_error("cannot read", path, error));
		}
		const auto size = static_cast<std::uint64_t>(status.st_size);
		for (std::uint64_t at = 0; at < size;) {
			const off_t data = lseek(handle, static_cast<off_t>(at), SEEK_DATA);
			if (data < 0) {
				// ENXIO: no data from here on; EINVAL: the file system does not say where data is.
				if (errno == ENXIO) {
					holes.push_back({at, size - at});
				}
				break;
			}
			const auto start = static_cast<std::uint64_t>(data);
			if (start > at) {
				holes.push_back({at, start - at});
			}
			const off_t hole = lseek(handle, data, SEEK_HOLE);
			if (hole < 0) {
				break;
			}
			at = static_cast<std::uint64_t>(hole);
		}
		close(handle);
#else
		static_cast<void>(path);
#endif
		return holes;
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> punch_holes(const std::filesystem::path &path, std::span<const Hole> holes) noexcept
{
#ifdef __linux__
	if (holes.empty()) {
		return {};
	}
	const int handle = ::open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	if (handle < 0) {
		return std::unexpected(system_error("cannot open", path, last_error()));
	}
	for (const Hole &hole : holes) {
		if (fallocate(handle, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(hole.offset),
			      static_cast<off_t>(hole.length)) != 0) {
			const std::error_code error = last_error();
			close(handle);
			// A file system without holes keeps the zeros as they are.
			if (error == std::errc::operation_not_supported) {
				return {};
			}
			return std::unexpected(system_error("cannot make holes in", path, error));
		}
	}
	close(handle);
#else
	static_cast<void>(path);
	static_cast<void>(holes);
#endif
	return {};
}

std::expected<std::uint64_t, Error> file_size_at(const std::filesystem::path &path) noexcept
{
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0) {
		return std::unexpected(system_error("cannot read the size of", path, last_error()));
	}
	return static_cast<std::uint64_t>(status.st_size);
}

std::expected<std::string, Error> link_target(const std::filesystem::path &path) noexcept
{
	try {
		std::string target(256, '\0');
		for (;;) {
			const ssize_t length = readlink(path.c_str(), target.data(), target.size());
			if (length < 0) {
				return std::unexpected(system_error("cannot read the link", path, last_error()));
			}
			if (static_cast<std::size_t>(length) < target.size()) {
				target.resize(static_cast<std::size_t>(length));
				return target;
			}
			target.resize(target.size() * 2);
		}
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> make_link(const std::filesystem::path &path, std::string_view target,
				     bool /*folder*/) noexcept
{
	try {
		if (symlink(std::string(target).c_str(), path.c_str()) != 0) {
			return std::unexpected(system_error("cannot make the link", path, last_error()));
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<std::int64_t, Error> modified_time(const std::filesystem::path &path) noexcept
{
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0) {
		return std::unexpected(system_error("cannot read the time of", path, last_error()));
	}
#ifdef __APPLE__
	const auto &modified = status.st_mtimespec;
#else
	const auto &modified = status.st_mtim;
#endif
	return (static_cast<std::int64_t>(modified.tv_sec) * 1'000'000'000) + modified.tv_nsec;
}

std::expected<void, Error> set_modified_time(const std::filesystem::path &path, std::int64_t nanoseconds) noexcept
{
	constexpr std::int64_t kSecond = 1'000'000'000;
	const std::int64_t below = nanoseconds % kSecond < 0 ? 1 : 0;
	std::array<timespec, 2> times{};
	times[0].tv_nsec = UTIME_OMIT;
	times[1].tv_sec = static_cast<std::time_t>((nanoseconds / kSecond) - below);
	times[1].tv_nsec = static_cast<long>((nanoseconds % kSecond) + (below * kSecond));
	if (utimensat(AT_FDCWD, path.c_str(), times.data(), AT_SYMLINK_NOFOLLOW) != 0) {
		return std::unexpected(system_error("cannot set the time of", path, last_error()));
	}
	return {};
}

std::expected<void, Error> rename_entry(const std::filesystem::path &from, const std::filesystem::path &to,
					bool flush) noexcept
{
	try {
		int result = rename_new(from.c_str(), to.c_str());
		// Some file systems cannot rename without replacing; check first there.
		if (result != 0 && (errno == EINVAL || errno == ENOSYS)) {
			struct stat status{};
			if (lstat(to.c_str(), &status) == 0) {
				errno = EEXIST;
			} else {
				result = rename(from.c_str(), to.c_str());
			}
		}
		if (result != 0) {
			if (errno == EEXIST) {
				return std::unexpected(
					make_error(ErrorCode::kExists, 0, path_text(to) + " already exists"));
			}
			return std::unexpected(system_error("cannot rename to", to, last_error()));
		}
		if (flush) {
			if (std::expected<void, Error> synced = flush_folder(from); !synced) {
				return synced;
			}
			return flush_folder(to);
		}
		return {};
	} catch (const std::exception &) {
		return std::unexpected(out_of_memory());
	}
}

std::expected<void, Error> remove_entry(const std::filesystem::path &path) noexcept
{
	struct stat status{};
	if (lstat(path.c_str(), &status) != 0 ||
	    (S_ISDIR(status.st_mode) ? rmdir(path.c_str()) : unlink(path.c_str())) != 0) {
		return std::unexpected(system_error("cannot remove", path, last_error()));
	}
	return {};
}

} // namespace weld::detail
