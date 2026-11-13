#include "parallel.hpp"

#ifdef __linux__
#include "memory_io.hpp"

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdint>
#include <fstream>
#include <string>
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>

namespace {

// Each pool is destroyed while its threads are still waking from the end of its job.
TEST(Workers, DestroyedRightAfterAJob)
{
	for (int round = 0; round < 500; ++round) {
		weld::detail::Workers workers(8);
		std::atomic<int> done{0};
		workers.run(8, [&](std::size_t) { ++done; });
		EXPECT_EQ(done.load(), 8);
	}
}

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
// An address space limit that leaves room for about two thread stacks makes thread creation fail partway.
TEST(Workers, RunOnTheThreadsThatStart)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			pthread_attr_t attributes{};
			std::size_t stack = 0;
			pthread_getattr_default_np(&attributes);
			pthread_attr_getstacksize(&attributes, &stack);
			std::uint64_t mapped = 0;
			{
				std::ifstream status("/proc/self/status");
				for (std::string line; std::getline(status, line);) {
					if (line.starts_with("VmSize:")) {
						mapped = std::stoull(line.substr(7)) << 10;
					}
				}
			}
			rlimit limit{};
			getrlimit(RLIMIT_AS, &limit);
			limit.rlim_cur = mapped + (stack * 5 / 2);
			setrlimit(RLIMIT_AS, &limit);
			weld::detail::Workers workers(16);
			std::atomic<int> done{0};
			workers.run(100, [&](std::size_t) { ++done; });
			_exit(workers.count() > 1 && workers.count() < 16 && done == 100 ? 0 : 1);
		},
		testing::ExitedWithCode(0), "");
}
#endif

#ifdef __linux__
// Confined to one hardware thread, as in a container or under taskset, apply runs on one thread and the default
// thread count is 1.
TEST(HardwareThreads, FollowTheAffinity)
{
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(
		{
			const int cpu = sched_getcpu();
			cpu_set_t one{};
			CPU_SET(static_cast<std::size_t>(cpu < 0 ? 0 : cpu), &one);
			sched_setaffinity(0, sizeof(one), &one);
			const weld::detail::ApplyThreads threads = weld::detail::apply_threads(std::uint64_t{1} << 30);
			const bool confined = weld::detail::hardware_threads() == 1 && weld::detail::thread_count(0) == 1 &&
					      !threads.decompress && !threads.write_from;
			_exit(confined ? 0 : 1);
		},
		testing::ExitedWithCode(0), "");
}
#endif

} // namespace
