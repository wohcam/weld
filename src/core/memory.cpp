#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/sysctl.h>
#endif
#endif

#include "core/memory.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <system_error>
#endif

namespace weld::detail {
namespace {

// Linux cgroup v1 reports PAGE_COUNTER_MAX (~2^63 - 4096) when no limit is configured.
constexpr std::uint64_t kUnlimitedThreshold = std::uint64_t{1} << 62;

class PathBuf {
public:
	bool assign(std::string_view root) noexcept
	{
		while (!root.empty() && (root.back() == '/' || root.back() == '\\')) {
			root.remove_suffix(1);
		}
		if (root.empty() || root.size() >= buf_.size()) {
			return false;
		}
		std::memcpy(buf_.data(), root.data(), root.size());
		len_ = root.size();
		buf_[len_] = '\0';
		return true;
	}

	bool push(std::string_view segment) noexcept
	{
		if (segment.empty() || len_ + 1 + segment.size() >= buf_.size()) {
			return false;
		}
		buf_[len_] = '/';
		std::memcpy(buf_.data() + len_ + 1, segment.data(), segment.size());
		len_ += 1 + segment.size();
		buf_[len_] = '\0';
		return true;
	}

	void restore(std::size_t saved) noexcept
	{
		len_ = saved;
		buf_[len_] = '\0';
	}

	std::size_t size() const noexcept { return len_; }
	const char *c_str() const noexcept { return buf_.data(); }

private:
	static constexpr std::size_t kCapacity = 1024;
	std::array<char, kCapacity> buf_{};
	std::size_t len_ = 0;
};

std::size_t read_file_into(const char *path, std::span<char> out) noexcept
{
#ifdef _WIN32
	HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return 0;
	}
	DWORD got = 0;
	const BOOL ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr);
	CloseHandle(file);
	return ok != 0 ? static_cast<std::size_t>(got) : 0;
#else
	const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return 0;
	}
	const ssize_t got = ::read(fd, out.data(), out.size());
	::close(fd);
	return got > 0 ? static_cast<std::size_t>(got) : 0;
#endif
}

std::uint64_t read_limit_at(PathBuf &dir, std::string_view file_name) noexcept
{
	const std::size_t saved = dir.size();
	if (!dir.push(file_name)) {
		return 0;
	}
	std::array<char, 64> raw{};
	const std::size_t n = read_file_into(dir.c_str(), raw);
	dir.restore(saved);
	std::string_view text(raw.data(), n);
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
		text.remove_suffix(1);
	}
	if (text.empty()) {
		return 0;
	}
	std::uint64_t limit = 0;
	const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), limit);
	if (err != std::errc{} || end != text.data() + text.size() || limit >= kUnlimitedThreshold) {
		return 0;
	}
	return limit;
}

void fold_min(std::uint64_t &best, std::uint64_t candidate) noexcept
{
	if (candidate != 0 && (best == 0 || candidate < best)) {
		best = candidate;
	}
}

void walk_cgroup_hierarchy(PathBuf base, std::string_view rel_path, std::string_view file_name,
			   std::uint64_t &best) noexcept
{
	std::size_t scan = 0;
	while (scan < rel_path.size()) {
		const std::size_t slash = rel_path.find('/', scan);
		const std::string_view seg = slash == std::string_view::npos ? rel_path.substr(scan)
									     : rel_path.substr(scan, slash - scan);
		if (seg == "." || seg == "..") {
			return;
		}
		if (slash == std::string_view::npos) {
			break;
		}
		scan = slash + 1;
	}

	fold_min(best, read_limit_at(base, file_name));
	std::size_t pos = 0;
	while (pos < rel_path.size()) {
		const std::size_t slash = rel_path.find('/', pos);
		const std::string_view seg = slash == std::string_view::npos ? rel_path.substr(pos)
									     : rel_path.substr(pos, slash - pos);
		if (!seg.empty()) {
			if (!base.push(seg)) {
				return;
			}
			fold_min(best, read_limit_at(base, file_name));
		}
		if (slash == std::string_view::npos) {
			break;
		}
		pos = slash + 1;
	}
}

bool has_memory_controller(std::string_view controllers) noexcept
{
	std::size_t pos = 0;
	while (pos <= controllers.size()) {
		const std::size_t comma = controllers.find(',', pos);
		const std::string_view item = comma == std::string_view::npos ? controllers.substr(pos)
									      : controllers.substr(pos, comma - pos);
		if (item == "memory") {
			return true;
		}
		if (comma == std::string_view::npos) {
			break;
		}
		pos = comma + 1;
	}
	return false;
}

std::uint64_t detect_physical_memory() noexcept
{
#ifdef _WIN32
	MEMORYSTATUSEX status{};
	status.dwLength = sizeof(status);
	return GlobalMemoryStatusEx(&status) != 0 ? status.ullTotalPhys : 0;
#elifdef __APPLE__
	std::uint64_t bytes = 0;
	std::size_t len = sizeof(bytes);
	return ::sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0) == 0 && len == sizeof(bytes) ? bytes : 0;
#else
	std::uint64_t total = 0;
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
	const long pages = ::sysconf(_SC_PHYS_PAGES);
	const long page_size = ::sysconf(_SC_PAGESIZE);
	if (pages > 0 && page_size > 0) {
		const auto p = static_cast<std::uint64_t>(pages);
		const auto s = static_cast<std::uint64_t>(page_size);
		total = p > std::numeric_limits<std::uint64_t>::max() / s ? std::numeric_limits<std::uint64_t>::max()
									  : p * s;
	}
#elif defined(CTL_HW) && (defined(HW_PHYSMEM64) || defined(HW_PHYSMEM))
	int mib[2] = {CTL_HW,
#ifdef HW_PHYSMEM64
		      HW_PHYSMEM64
#else
		      HW_PHYSMEM
#endif
	};
	std::uint64_t phys = 0;
	std::size_t len = sizeof(phys);
	if (::sysctl(mib, 2, &phys, &len, nullptr, 0) == 0 && len > 0) {
		total = phys;
	}
#endif
#ifdef __linux__
	if (total != 0) {
		std::array<char, 4096> proc_buf{};
		const std::size_t n = read_file_into("/proc/self/cgroup", proc_buf);
		const std::uint64_t cgroup = cgroup_memory_limit("/sys/fs/cgroup", {proc_buf.data(), n});
		if (cgroup != 0 && cgroup < total) {
			total = cgroup;
		}
	}
#endif
	return total;
#endif
}

} // namespace

std::uint64_t cgroup_memory_limit(std::string_view cgroup_root, std::string_view proc_cgroup) noexcept
{
	PathBuf v2_root;
	if (!v2_root.assign(cgroup_root)) {
		return 0;
	}
	PathBuf v1_root = v2_root;
	const bool have_v1 = v1_root.push("memory");

	std::uint64_t best = 0;
	fold_min(best, read_limit_at(v2_root, "memory.max"));
	if (have_v1) {
		fold_min(best, read_limit_at(v1_root, "memory.limit_in_bytes"));
	}

	std::size_t pos = 0;
	while (pos < proc_cgroup.size()) {
		const std::size_t nl = proc_cgroup.find('\n', pos);
		std::string_view line = nl == std::string_view::npos ? proc_cgroup.substr(pos)
								     : proc_cgroup.substr(pos, nl - pos);
		if (!line.empty() && line.back() == '\r') {
			line.remove_suffix(1);
		}
		if (line.starts_with("0::")) {
			walk_cgroup_hierarchy(v2_root, line.substr(3), "memory.max", best);
		} else if (have_v1) {
			const std::size_t c1 = line.find(':');
			const std::size_t c2 = c1 == std::string_view::npos ? std::string_view::npos
									    : line.find(':', c1 + 1);
			if (c2 != std::string_view::npos && has_memory_controller(line.substr(c1 + 1, c2 - c1 - 1))) {
				walk_cgroup_hierarchy(v1_root, line.substr(c2 + 1), "memory.limit_in_bytes", best);
			}
		}
		if (nl == std::string_view::npos) {
			break;
		}
		pos = nl + 1;
	}
	return best;
}

std::uint64_t physical_memory_bytes() noexcept
{
	static const std::uint64_t kBytes = detect_physical_memory();
	return kBytes;
}

std::uint64_t default_apply_memory_limit() noexcept
{
	constexpr std::uint64_t kFallback = std::uint64_t{512} << 20;
	constexpr std::uint64_t kFloor = std::uint64_t{64} << 20;
	constexpr auto kMaxAddressable = static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max() / 2U);
	const std::uint64_t total = physical_memory_bytes();
	const std::uint64_t limit = total == 0 ? kFallback : std::max(kFloor, (total / 4U) * 3U);
	return std::min(limit, kMaxAddressable);
}

} // namespace weld::detail
