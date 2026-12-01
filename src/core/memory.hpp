#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <cstdint>
#include <string_view>
#endif

namespace weld::detail {

// Smallest active cgroup v2 or v1 byte limit along the slice paths in proc_cgroup under cgroup_root, or 0 when none
// applies. Allocates no heap memory.
std::uint64_t cgroup_memory_limit(std::string_view cgroup_root, std::string_view proc_cgroup) noexcept;

// Total physical RAM (clamped to any Linux cgroup limit), or 0 when the system does not report one.
std::uint64_t physical_memory_bytes() noexcept;

// Default heap ceiling for ApplyOptions::memory_limit == 0: three quarters of physical memory, or 512 MiB when
// unknown.
std::uint64_t default_apply_memory_limit() noexcept;

} // namespace weld::detail
