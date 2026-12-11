#include "core/parallel.hpp"

#ifdef __linux__
#include "engine/memory_io.hpp"

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

#include <fstream>
#include <optional>
#include <string>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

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

TEST(Workers, GrowBetweenJobsAndReuseEverySlot)
{
	for (unsigned round = 0; round < 200; ++round) {
		weld::detail::Workers workers(1);
		std::atomic<int> done{0};
		workers.run(17, [&](std::size_t) { ++done; });
		EXPECT_EQ(done.load(), 17);
		for (unsigned count : {4U, 2U, 8U}) {
			workers.grow(count);
			EXPECT_GE(workers.count(), 1U);
			EXPECT_LE(workers.count(), 8U);
			done = 0;
			workers.run(1024, [&](std::size_t) { ++done; });
			EXPECT_EQ(done.load(), 1024);
		}
	}
}

// clang-cl's AddressSanitizer with -fsanitize=fuzzer-no-link stops the process at a breakpoint when a
// std::runtime_error is thrown, even in a program that only throws and catches one.
constexpr bool kThrowingStopsTheProcess =
#if defined(_WIN32) && defined(__clang__) && defined(__SANITIZE_ADDRESS__)
	__has_feature(coverage_sanitizer);
#else
	false;
#endif

TEST(Workers, GrowAfterAThrowingJob)
{
	if (kThrowingStopsTheProcess) {
		GTEST_SKIP() << "an exception stops the process in this build";
	}
	weld::detail::Workers workers(4);
	EXPECT_THROW(workers.run(64,
				 [](std::size_t index) {
					 if (index == 0) {
						 throw std::runtime_error("worker failed");
					 }
				 }),
		     std::runtime_error);
	workers.grow(8);
	std::atomic<unsigned> completed{0};
	workers.run(1024, [&](std::size_t) { ++completed; });
	EXPECT_EQ(completed.load(), 1024U);
}

// Pools whose threads spin between jobs run every index, whether started at once or on a thread of their own, and
// are destroyed while their threads may still spin.
TEST(Workers, SpinBetweenJobs)
{
	using weld::detail::Workers;
	for (int round = 0; round < 200; ++round) {
		Workers now(4, Workers::Wait::kSpin);
		Workers deferred(4, std::defer_lock, Workers::Wait::kSpin);
		for (Workers *workers : {&now, &deferred}) {
			for (const std::size_t count : {std::size_t{64}, std::size_t{1}, std::size_t{1024}}) {
				std::atomic<std::size_t> done{0};
				workers->run(count, [&](std::size_t) { ++done; });
				EXPECT_EQ(done.load(), count);
			}
		}
	}
}

TEST(Workers, SpinningPoolRethrows)
{
	if (kThrowingStopsTheProcess) {
		GTEST_SKIP() << "an exception stops the process in this build";
	}
	weld::detail::Workers workers(4, weld::detail::Workers::Wait::kSpin);
	EXPECT_THROW(workers.run(64,
				 [](std::size_t index) {
					 if (index == 5) {
						 throw std::runtime_error("worker failed");
					 }
				 }),
		     std::runtime_error);
	std::atomic<unsigned> completed{0};
	workers.run(1024, [&](std::size_t) { ++completed; });
	EXPECT_EQ(completed.load(), 1024U);
}

// Keys in a scrambled order over a narrow range and over a wide one, and keys that put a far larger one at every
// place the sort samples, so that its first splits are lopsided.
TEST(SortOn, SortsAsOneThreadDoes)
{
	constexpr std::uint64_t kCount = 300000;
	constexpr std::uint64_t kStep = (kCount - 1) / 8;
	weld::detail::Workers workers(6);
	for (const int shape : {0, 1, 2}) {
		std::vector<std::uint64_t> keys(kCount);
		for (std::uint64_t i = 0; i < kCount; ++i) {
			keys[i] = i * 7919 % kCount;
			if (shape == 1) {
				keys[i] = i * 0x9E3779B97F4A7C15ULL;
			} else if (shape == 2 && i % kStep == 0) {
				keys[i] = (kCount + i) << 20U;
			}
		}
		std::vector<std::uint64_t> expected = keys;
		std::ranges::sort(expected);
		weld::detail::sort_on(&workers, std::span(keys), [](std::uint64_t k) { return k; });
		EXPECT_EQ(keys, expected) << shape;
	}
}

// Values with many repeats, split down to parts of a few values or not at all.
TEST(SortOn, SplitsSmallPartsAsAskedAndSortsAsOneThreadDoes)
{
	weld::detail::Workers workers(6, weld::detail::Workers::Wait::kSpin);
	for (const std::size_t serial : {std::size_t{1}, std::size_t{16}, std::size_t{4096}}) {
		for (const std::uint64_t count : {0U, 1U, 7U, 5000U, 70000U}) {
			std::vector<std::uint64_t> values(count);
			for (std::uint64_t i = 0; i < count; ++i) {
				values[i] = i * 7919 % 977;
			}
			std::vector<std::uint64_t> expected = values;
			std::ranges::sort(expected);
			weld::detail::sort_on(&workers, std::span(values), [](std::uint64_t v) { return v; }, serial);
			EXPECT_EQ(values, expected) << serial << " " << count;
		}
	}
}

// The same keys through a spare buffer that holds a copy of them and the split's counts, through one a byte too small,
// which sorts in place, and through one that starts off the keys' alignment.
TEST(SortThrough, SortsAsOneThreadDoes)
{
	constexpr std::uint64_t kCount = 300000;
	constexpr std::uint64_t kStep = (kCount - 1) / 8;
	weld::detail::Workers workers(6);
	const std::size_t counts = workers.count() * std::min<std::size_t>(128, std::size_t{4} * workers.count());
	const std::size_t fits = (kCount * sizeof(std::uint64_t)) + (counts * sizeof(std::size_t));
	for (const int shape : {0, 1, 2}) {
		std::vector<std::uint64_t> keys(kCount);
		for (std::uint64_t i = 0; i < kCount; ++i) {
			keys[i] = i * 7919 % kCount;
			if (shape == 1) {
				keys[i] = i * 0x9E3779B97F4A7C15ULL;
			} else if (shape == 2 && i % kStep == 0) {
				keys[i] = (kCount + i) << 20U;
			}
		}
		std::vector<std::uint64_t> expected = keys;
		std::ranges::sort(expected);
		for (const std::size_t spare : {fits, fits - 1, fits + 7}) {
			std::vector<std::uint64_t> sorted = keys;
			std::vector<std::byte> buffer(spare + 1);
			const std::span<std::byte> through =
				std::span(buffer).subspan(spare == fits + 7 ? 1 : 0, spare);
			weld::detail::sort_through(&workers, std::span(sorted), through,
						   [](std::uint64_t k) { return k; });
			EXPECT_EQ(sorted, expected) << shape << " " << spare;
		}
	}
}

// Fewer keys than a split takes, close together, spread over all 64 bits and with one far out, sorted whole through
// a spare that holds a copy, off the keys' alignment or one byte too small for it, on workers and on none.
TEST(SortThrough, SortsFewKeysAsOneThreadDoes)
{
	weld::detail::Workers workers(6, weld::detail::Workers::Wait::kSpin);
	for (const int shape : {0, 1, 2}) {
		for (const std::uint64_t count : {0U, 1U, 2U, 7U, 5000U, 60000U}) {
			std::vector<std::uint64_t> keys(count);
			for (std::uint64_t i = 0; i < count; ++i) {
				keys[i] = shape == 1 ? i * 0x9E3779B97F4A7C15ULL : 1000 + (i * 7919 % (count + 1));
			}
			if (shape == 2 && count > 1) {
				keys[count / 2] = std::uint64_t{1} << 63U;
			}
			std::vector<std::uint64_t> expected = keys;
			std::ranges::sort(expected);
			const std::size_t fits = count * sizeof(std::uint64_t);
			for (weld::detail::Workers *on : {&workers, static_cast<weld::detail::Workers *>(nullptr)}) {
				for (const std::size_t offset : {std::size_t{0}, std::size_t{1}}) {
					for (const std::size_t spare : {fits + 7, fits == 0 ? 0 : fits - 1}) {
						std::vector<std::uint64_t> sorted = keys;
						std::vector<std::byte> buffer(spare + offset);
						weld::detail::sort_through(on, std::span(sorted),
									   std::span(buffer).subspan(offset, spare),
									   [](std::uint64_t k) { return k; });
						EXPECT_EQ(sorted, expected) << shape << " " << count << " " << spare;
					}
				}
			}
		}
	}
}

// The calling thread does its own job once, before the indices, which all run.
TEST(Workers, RunAFirstJobOnTheCallingThread)
{
	weld::detail::Workers workers(4);
	for (const std::size_t count : {std::size_t{0}, std::size_t{1}, std::size_t{100}}) {
		std::atomic<std::size_t> done{0};
		std::size_t firsts = 0;
		std::size_t done_before = 0;
		const std::thread::id caller = std::this_thread::get_id();
		bool on_caller = false;
		workers.run(
			count, [&](std::size_t) { ++done; },
			[&] {
				++firsts;
				on_caller = std::this_thread::get_id() == caller;
				done_before = done.load();
			});
		EXPECT_EQ(firsts, 1U);
		EXPECT_TRUE(on_caller);
		EXPECT_EQ(done.load(), count);
		if (count <= 1) {
			EXPECT_EQ(done_before, 0U);
		}
	}
}

// Workers that start on a thread of their own count as asked for until a job of more than one index waits for them,
// and run a job of one index on the caller before then. Half the pools are destroyed while they may still be starting.
TEST(Workers, StartWhileTheCallerGoesOn)
{
	const std::thread::id caller = std::this_thread::get_id();
	for (int round = 0; round < 200; ++round) {
		weld::detail::Workers workers(8, std::defer_lock);
		EXPECT_EQ(workers.count(), 8U);
		if (round % 2 == 0) {
			continue;
		}
		bool on_caller = false;
		workers.run(1, [&](std::size_t) { on_caller = std::this_thread::get_id() == caller; });
		EXPECT_TRUE(on_caller);
		EXPECT_EQ(workers.count(), 8U);
		std::atomic<int> done{0};
		workers.run(64, [&](std::size_t) { ++done; });
		EXPECT_EQ(done.load(), 64);
		EXPECT_GE(workers.count(), 1U);
		EXPECT_LE(workers.count(), 8U);
	}
	weld::detail::Workers one(1, std::defer_lock);
	EXPECT_EQ(one.count(), 1U);
	std::atomic<int> done{0};
	one.run(5, [&](std::size_t) { ++done; });
	EXPECT_EQ(done.load(), 5);
}

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
// An address space limit that leaves room for about two thread stacks makes thread creation fail partway.
TEST(Workers, RunOnTheThreadsThatStart)
{
	// QEMU's user-mode emulation accepts an address space limit but ignores it, as it would bind the emulator too.
	rlimit before{};
	getrlimit(RLIMIT_AS, &before);
	rlimit probe = before;
	probe.rlim_cur = before.rlim_cur == RLIM_INFINITY ? rlim_t{1} << 46 : before.rlim_cur - 1;
	setrlimit(RLIMIT_AS, &probe);
	rlimit seen{};
	getrlimit(RLIMIT_AS, &seen);
	setrlimit(RLIMIT_AS, &before);
	if (seen.rlim_cur != probe.rlim_cur) {
		GTEST_SKIP() << "address space limits have no effect here";
	}
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	for (const int how : {0, 1, 2}) {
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
				std::optional<weld::detail::Workers> workers;
				if (how == 2) {
					workers.emplace(16U, std::defer_lock);
				} else {
					workers.emplace(how == 1 ? 1U : 16U);
				}
				if (how == 1) {
					workers->grow(16);
				}
				std::atomic<int> done{0};
				workers->run(100, [&](std::size_t) { ++done; });
				_exit(workers->count() > 1 && workers->count() < 16 && done == 100 ? 0 : 1);
			},
			testing::ExitedWithCode(0), "");
	}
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
			const bool confined = weld::detail::hardware_threads() == 1 &&
					      weld::detail::thread_count(0) == 1 && !threads.decompress &&
					      !threads.write_from;
			_exit(confined ? 0 : 1);
		},
		testing::ExitedWithCode(0), "");
}
#endif

} // namespace
