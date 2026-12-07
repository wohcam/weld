#ifdef __linux__
#include <sched.h>
#endif

#include "core/parallel.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <thread>
#endif

namespace weld::detail {

// Each apply asks, and finding the count is a system call that costs about as much as applying a small patch, so
// the first answer stands for the rest of the process.
unsigned hardware_threads() noexcept
{
	static const unsigned kThreads = [] {
#ifdef __linux__
		cpu_set_t allowed{};
		if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
			return static_cast<unsigned>(std::max(1, CPU_COUNT(&allowed)));
		}
#endif
		return std::max(1U, std::thread::hardware_concurrency());
	}();
	return kThreads;
}

} // namespace weld::detail
