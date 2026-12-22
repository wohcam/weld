#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#endif

// GCC rejects a system header included after import std, which <immintrin.h> would be in most translation units, so
// only MSVC's front end, which accepts it, uses the intrinsic.
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#elif defined(_MSC_VER) && defined(_M_ARM64)
#include <intrin.h>
#endif

namespace weld::detail {

inline void spin_pause() noexcept
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
	_mm_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
	__yield();
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ volatile("yield");
#endif
}

// The hardware threads the process may run on when first asked, at least 1. On Linux that is its CPU affinity, which
// containers and taskset narrow.
unsigned hardware_threads() noexcept;

inline unsigned thread_count(int requested) noexcept
{
	if (requested > 0) {
		return static_cast<unsigned>(requested);
	}
	return hardware_threads();
}

// How many pauses a waiting thread that spins makes before it sleeps.
inline constexpr int kSpins = 1 << 11;

inline void spin_step(int step) noexcept
{
	for (int p = 0; p < step; ++p) {
		spin_pause();
	}
}

// Returns once value is no longer old: after up to spins pauses with exponential backoff, then asleep.
inline void await_change(const std::atomic<unsigned> &value, unsigned old, int spins) noexcept
{
	for (int done = 0, step = 1; done < spins; done += step, step = std::min(step * 2, 16)) {
		if (value.load(std::memory_order_acquire) != old) {
			return;
		}
		spin_step(step);
	}
	while (value.load(std::memory_order_acquire) == old) {
		value.wait(old, std::memory_order_acquire);
	}
}

// A thread that runs body until asked to stop, or none when the system cannot start one.
template<class Body> std::jthread thread_of(Body body) noexcept
{
	try {
		return std::jthread(std::move(body));
	} catch (const std::exception &) {
		return {};
	}
}

// A group of threads that run one job at a time: run() hands out the indices of a job to the workers and the
// caller, returns when every index is done, and rethrows the first exception. Results must go to storage that no
// two indices share. When the system cannot start all the threads asked for, it runs on those that started.
class Workers {
public:
	// kSpin: between jobs the threads, and the caller waiting for them, spin for a while before they sleep, when there
	// are no more threads than hardware threads. On some systems each sleeping thread takes tens of microseconds to
	// wake, which every job of a run of short ones would pay.
	enum class Wait : std::uint8_t { kSleep, kSpin };

	explicit Workers(unsigned threads, Wait wait = Wait::kSleep)
		: failures_(std::max(1U, threads)), spins_(spins(threads, wait))
	{
		workers_.reserve(threads - 1);
		for (std::size_t slot = 1; slot < threads && start(slot); ++slot) {
		}
	}

	// As Workers(threads, wait), but the threads start on a thread of their own while the caller goes on. Until the
	// first run() of more than one index, which waits for them, count() is threads.
	Workers(unsigned threads, std::defer_lock_t /*defer*/, Wait wait = Wait::kSleep)
		: failures_(std::max(1U, threads)), spins_(spins(threads, wait))
	{
		workers_.reserve(threads - 1);
		if (threads <= 1) {
			return;
		}
		planned_ = threads;
		try {
			starter_ = std::jthread([this, threads] {
				for (std::size_t slot = 1; slot < threads && start(slot); ++slot) {
				}
			});
		} catch (const std::exception &) {
			planned_ = 0;
			for (std::size_t slot = 1; slot < threads && start(slot); ++slot) {
			}
		}
	}

	Workers(const Workers &) = delete;
	Workers &operator=(const Workers &) = delete;

	~Workers()
	{
		started();
		stop_.store(true, std::memory_order_relaxed);
		generation_.fetch_add(1, std::memory_order_release);
		generation_.notify_all();
	}

	unsigned count() const noexcept
	{
		return planned_ != 0 ? planned_ : static_cast<unsigned>(workers_.size() + 1);
	}

	// Called between jobs, while every worker is idle. It may throw on allocation failure, as construction does;
	// a failed thread start keeps the workers that did start.
	void grow(unsigned threads)
	{
		started();
		if (threads <= count()) {
			return;
		}
		failures_.resize(threads);
		workers_.reserve(threads - 1);
		for (std::size_t slot = count(); slot < threads && start(slot); ++slot) {
		}
	}

	template<class Work> void run(std::size_t count, const Work &work)
	{
		run(count, work, [] {});
	}

	// As run(count, work), with the calling thread doing first() before it takes indices. first must not throw.
	template<class Work, class First> void run(std::size_t count, const Work &work, const First &first)
	{
		if (count > 1) {
			started();
		}
		if (count <= 1 || workers_.empty()) {
			first();
			for (std::size_t i = 0; i < count; ++i) {
				work(i);
			}
			return;
		}
		context_ = &work;
		call_ = [](const void *context, std::size_t i) {
			(*static_cast<const Work *>(context))(i);
		};
		count_ = count;
		next_.store(0, std::memory_order_relaxed);
		std::ranges::fill(failures_, nullptr);
		active_.store(static_cast<unsigned>(workers_.size()), std::memory_order_relaxed);
		generation_.fetch_add(1, std::memory_order_release);
		generation_.notify_all();
		first();
		take(0);
		for (unsigned left = active_.load(std::memory_order_acquire); left != 0;
		     left = active_.load(std::memory_order_acquire)) {
			await_change(active_, left, spins_);
		}
		for (const std::exception_ptr &failure : failures_) {
			if (failure) {
				std::rethrow_exception(failure);
			}
		}
	}

private:
	static int spins(unsigned threads, Wait wait) noexcept
	{
		return wait == Wait::kSpin && threads <= hardware_threads() ? kSpins : 0;
	}

	void started()
	{
		if (starter_.joinable()) {
			starter_.join();
			planned_ = 0;
		}
	}

	bool start(std::size_t slot) noexcept
	{
		try {
			// A worker added after earlier jobs must begin at the current generation. Starting it at zero
			// could make it take an already completed job while the next job is being published.
			workers_.emplace_back([this, slot, generation = generation_.load(std::memory_order_relaxed)] {
				serve(slot, generation);
			});
			return true;
		} catch (const std::exception &) {
			return false;
		}
	}

	void take(std::size_t slot) noexcept
	{
		try {
			for (std::size_t i = next_.fetch_add(1); i < count_; i = next_.fetch_add(1)) {
				call_(context_, i);
			}
		} catch (...) {
			failures_[slot] = std::current_exception();
			next_.store(count_);
		}
	}

	void serve(std::size_t slot, unsigned seen) noexcept
	{
		for (;;) {
			await_change(generation_, seen, spins_);
			seen = generation_.load(std::memory_order_acquire);
			if (stop_.load(std::memory_order_relaxed)) {
				return;
			}
			take(slot);
			if (active_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
				active_.notify_one();
			}
		}
	}

	std::vector<std::exception_ptr> failures_;
	int spins_;
	const void *context_ = nullptr;
	void (*call_)(const void *, std::size_t) = nullptr;
	std::size_t count_ = 0;
	std::atomic<std::size_t> next_{0};
	// The workers that have not finished the current job.
	std::atomic<unsigned> active_{0};
	std::atomic<unsigned> generation_{0};
	std::atomic<bool> stop_{false};
	unsigned planned_ = 0;
	std::jthread starter_;
	// Last, so that the threads join before the members they use are destroyed.
	std::vector<std::jthread> workers_;
};

// A fixed group of threads that run each step together and can meet at barriers inside it. Steps of a few
// microseconds are common, so the members spin for a while before they sleep: longer while the team leaves hardware
// threads free, and not at all when there are more members than hardware threads, when a spinning member would keep
// the one it waits for from running. Steps must not throw.
class Team {
public:
	unsigned size() const noexcept { return size_; }

	// Runs step(member) on every member, the calling leader as member 0, and returns when all are done.
	template<class Step> void run(const Step &step)
	{
		if (size_ == 1) {
			step(0U);
			return;
		}
		context_ = &step;
		call_ = [](const void *context, unsigned member) {
			(*static_cast<const Step *>(context))(member);
		};
		pending_.store(size_ - 1, std::memory_order_relaxed);
		round_.fetch_add(1, std::memory_order_release);
		round_.notify_all();
		step(0U);
		for (unsigned left = pending_.load(std::memory_order_acquire); left != 0;
		     left = pending_.load(std::memory_order_acquire)) {
			await_change(pending_, left, spins_);
		}
	}

	void barrier() noexcept
	{
		const unsigned phase = phase_.load(std::memory_order_acquire);
		if (arrived_.fetch_add(1, std::memory_order_acq_rel) + 1 == size_) {
			arrived_.store(0, std::memory_order_relaxed);
			phase_.store(phase + 1, std::memory_order_release);
			phase_.notify_all();
			return;
		}
		await_change(phase_, phase, spins_);
	}

	// Runs body(team) on one thread of workers while up to size - 1 others serve as the team's members.
	template<class Body> static void with(Workers &workers, unsigned size, const Body &body)
	{
		Team team(std::max(1U, std::min(size, workers.count())));
		workers.run(team.size_, [&](std::size_t member) {
			if (member == 0) {
				const Release release{team};
				body(team);
			} else {
				team.serve(static_cast<unsigned>(member));
			}
		});
	}

private:
	struct Release {
		explicit Release(Team &owner) noexcept : team(owner) {}
		Release(const Release &) = delete;
		Release &operator=(const Release &) = delete;
		~Release()
		{
			team.stop_.store(true, std::memory_order_relaxed);
			team.round_.fetch_add(1, std::memory_order_release);
			team.round_.notify_all();
		}

		Team &team;
	};

	explicit Team(unsigned size) noexcept : size_(size), spins_(spins(size)) {}

	static int spins(unsigned size) noexcept
	{
		constexpr int kFreeSpins = 1 << 14;
		const unsigned hardware = hardware_threads();
		if (size < hardware) {
			return kFreeSpins;
		}
		return size == hardware ? kSpins : 0;
	}

	void serve(unsigned member) noexcept
	{
		for (unsigned seen = 0;;) {
			await_change(round_, seen, spins_);
			seen = round_.load(std::memory_order_acquire);
			if (stop_.load(std::memory_order_relaxed)) {
				return;
			}
			call_(context_, member);
			if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
				pending_.notify_one();
			}
		}
	}

	unsigned size_;
	int spins_;
	const void *context_ = nullptr;
	void (*call_)(const void *, unsigned) = nullptr;
	std::atomic<unsigned> round_{0};
	std::atomic<bool> stop_{false};
	std::atomic<unsigned> pending_{0};
	std::atomic<unsigned> arrived_{0};
	std::atomic<unsigned> phase_{0};
};

// Sorts items by key, on the workers when there are many: a part of at least twice serial items splits in two. The
// keys must differ, so that the order does not depend on how the work was split.
template<class T, class Key>
void sort_on(Workers *workers, std::span<T> items, const Key &key, std::size_t serial = std::size_t{1} << 15)
{
	constexpr std::size_t kMaxParts = 128;
	constexpr std::size_t kSamples = 9;
	if (workers == nullptr || workers->count() == 1 || items.size() < 2 * serial) {
		std::ranges::sort(items, {}, key);
		return;
	}
	std::array<std::span<T>, kMaxParts> parts{};
	std::array<std::span<T>, kMaxParts> halves{};
	parts[0] = items;
	std::size_t count = 1;
	const std::size_t want = std::min<std::size_t>(kMaxParts, std::size_t{4} * workers->count());
	while (count * 2 <= want && items.size() / count >= 2 * serial) {
		workers->run(count, [&](std::size_t i) {
			const std::span<T> part = parts[i];
			// Repeated keys can leave a part small or empty, which is not split again.
			if (part.size() < 2 * serial) {
				halves[2 * i] = part;
				halves[(2 * i) + 1] = {};
				return;
			}
			std::array<std::remove_cvref_t<std::invoke_result_t<const Key &, const T &>>, kSamples> sample{};
			for (std::size_t j = 0; j < kSamples; ++j) {
				sample[j] = std::invoke(key, part[j * (part.size() - 1) / (kSamples - 1)]);
			}
			std::ranges::nth_element(sample, sample.begin() + (kSamples / 2));
			const auto pivot = sample[kSamples / 2];
			const auto middle = std::partition(part.begin(), part.end(),
							   [&](const T &x) { return std::invoke(key, x) < pivot; });
			const auto left = static_cast<std::size_t>(middle - part.begin());
			halves[2 * i] = part.first(left);
			halves[(2 * i) + 1] = part.subspan(left);
		});
		count *= 2;
		parts = halves;
	}
	workers->run(count, [&](std::size_t i) { std::ranges::sort(parts[i], {}, key); });
}

// Sorts items by key, an unsigned integer, through scratch, which holds as many: a pass for each byte of the keys' bits
// above the least of them, so that keys close together take few passes.
template<class T, class Key> void radix_sort_into(std::span<T> src, T *dst, const Key &key)
{
	using K = std::remove_cvref_t<std::invoke_result_t<const Key &, const T &>>;
	static_assert(std::is_unsigned_v<K> && std::is_trivially_copyable_v<T>);
	if (src.empty()) {
		return;
	}
	if (src.size() == 1) {
		std::construct_at(dst, src[0]);
		return;
	}
	K least = std::invoke(key, src[0]);
	K most = least;
	for (const T &x : src) {
		const K v = std::invoke(key, x);
		least = std::min(least, v);
		most = std::max(most, v);
	}
	T *from = src.data();
	T *to = dst;
	for (int shift = 0; shift < std::bit_width(most - least); shift += 8) {
		const auto digit = [&](const T &x) {
			return static_cast<std::size_t>(((std::invoke(key, x) - least) >> shift) & 0xFFU);
		};
		std::array<std::size_t, 256> at{};
		for (const T &x : std::span(from, src.size())) {
			++at[digit(x)];
		}
		std::size_t total = 0;
		for (std::size_t &n : at) {
			total += std::exchange(n, total);
		}
		for (const T &x : std::span(from, src.size())) {
			std::construct_at(to + at[digit(x)]++, x);
		}
		std::swap(from, to);
	}
	if (from != dst) {
		std::ranges::copy(std::span(from, src.size()), dst);
	}
}

template<class T, class Key> void radix_sort(std::span<T> items, T *scratch, const Key &key)
{
	using K = std::remove_cvref_t<std::invoke_result_t<const Key &, const T &>>;
	static_assert(std::is_unsigned_v<K> && std::is_trivially_copyable_v<T>);
	if (items.size() < 2) {
		return;
	}
	K least = std::invoke(key, items[0]);
	K most = least;
	for (const T &x : items) {
		const K v = std::invoke(key, x);
		least = std::min(least, v);
		most = std::max(most, v);
	}
	T *from = items.data();
	T *to = scratch;
	for (int shift = 0; shift < std::bit_width(most - least); shift += 8) {
		const auto digit = [&](const T &x) {
			return static_cast<std::size_t>(((std::invoke(key, x) - least) >> shift) & 0xFFU);
		};
		std::array<std::size_t, 256> at{};
		for (const T &x : std::span(from, items.size())) {
			++at[digit(x)];
		}
		std::size_t total = 0;
		for (std::size_t &n : at) {
			total += std::exchange(n, total);
		}
		for (const T &x : std::span(from, items.size())) {
			std::construct_at(to + at[digit(x)]++, x);
		}
		std::swap(from, to);
	}
	if (from != items.data()) {
		std::ranges::copy(std::span(from, items.size()), items.begin());
	}
}

// Partitions items in-place in parallel across all workers into [< pivot | >= pivot], returning the count < pivot.
template<class T, class K, class Key>
std::size_t parallel_partition(Workers &workers, std::span<T> items, K pivot, const Key &key)
{
	constexpr std::size_t kMaxChunks = 64;
	const std::size_t chunks = std::min<std::size_t>(workers.count(), kMaxChunks);
	const std::size_t n = items.size();
	std::array<std::size_t, kMaxChunks> lt_counts{};
	workers.run(chunks, [&](std::size_t c) {
		const std::size_t begin = c * n / chunks;
		const std::size_t end = (c + 1) * n / chunks;
		std::size_t count = 0;
		for (std::size_t i = begin; i < end; ++i) {
			if (std::invoke(key, items[i]) < pivot) {
				++count;
			}
		}
		lt_counts[c] = count;
	});
	std::size_t total_lt = 0;
	for (std::size_t c = 0; c < chunks; ++c) {
		total_lt += lt_counts[c];
	}
	if (total_lt == 0 || total_lt == n) {
		return total_lt;
	}
	const std::span<T> left = items.first(total_lt);
	const std::span<T> right = items.subspan(total_lt);
	std::array<std::size_t, kMaxChunks> r_start{};
	std::array<std::size_t, kMaxChunks> r_len{};
	std::array<std::size_t, kMaxChunks> l_start{};
	std::array<std::size_t, kMaxChunks> l_len{};
	workers.run(chunks * 2, [&](std::size_t task) {
		if (task < chunks) {
			const std::size_t c = task;
			const std::size_t begin = c * left.size() / chunks;
			const std::size_t end = (c + 1) * left.size() / chunks;
			const auto mid = std::partition(left.begin() + static_cast<std::ptrdiff_t>(begin),
							left.begin() + static_cast<std::ptrdiff_t>(end),
							[&](const T &x) { return std::invoke(key, x) < pivot; });
			const auto mid_idx = static_cast<std::size_t>(mid - left.begin());
			r_start[c] = mid_idx;
			r_len[c] = end - mid_idx;
		} else {
			const std::size_t c = task - chunks;
			const std::size_t begin = c * right.size() / chunks;
			const std::size_t end = (c + 1) * right.size() / chunks;
			const auto mid = std::partition(right.begin() + static_cast<std::ptrdiff_t>(begin),
							right.begin() + static_cast<std::ptrdiff_t>(end),
							[&](const T &x) { return std::invoke(key, x) < pivot; });
			const auto mid_idx = static_cast<std::size_t>(mid - right.begin());
			l_start[c] = begin;
			l_len[c] = mid_idx - begin;
		}
	});
	std::array<std::size_t, kMaxChunks + 1> r_off{};
	std::array<std::size_t, kMaxChunks + 1> l_off{};
	for (std::size_t c = 0; c < chunks; ++c) {
		r_off[c + 1] = r_off[c] + r_len[c];
		l_off[c + 1] = l_off[c] + l_len[c];
	}
	if (r_off[chunks] != 0) {
		workers.run(chunks, [&](std::size_t c) {
			std::size_t rem = r_len[c];
			if (rem == 0) {
				return;
			}
			std::size_t pos = r_off[c];
			T *src = left.data() + r_start[c];
			std::size_t j = 0;
			while (j < chunks && l_off[j + 1] <= pos) {
				++j;
			}
			while (rem > 0) {
				const std::size_t take = std::min(rem, l_off[j + 1] - pos);
				std::swap_ranges(src, src + take, right.data() + l_start[j] + (pos - l_off[j]));
				src += take;
				pos += take;
				rem -= take;
				++j;
			}
		});
	}
	return total_lt;
}

inline constexpr std::size_t kSortMaxChunks = 64;
inline constexpr std::size_t kSortRadixBuckets = 256;
// What sort_through needs of spare beside a copy of items of T to split them by radix: every chunk's count of keys in
// each range, and room to align the copy and the counts.
template<class T>
inline constexpr std::size_t kSortCountBytes =
	(kSortMaxChunks * kSortRadixBuckets * sizeof(std::size_t)) + alignof(T) + alignof(std::size_t);

// As sort_on, for unsigned keys, through spare when it holds a copy of items, and when there are many, the counts of
// a split into ranges of keys: every pass then runs on all the workers, where sort_on's first splits run on one or a
// few, and each range is sorted by radix_sort.
template<class T, class Key>
void sort_through_impl(Workers *workers, std::span<T> items, std::span<std::byte> spare, const Key &key, unsigned depth)
{
	static_assert(std::is_trivially_copyable_v<T>);
	using K = std::remove_cvref_t<std::invoke_result_t<const Key &, const T &>>;
	constexpr std::size_t kSerial = std::size_t{1} << 15;
	constexpr std::size_t kMaxParts = 128;
	constexpr std::size_t kOversample = 8;
	const std::size_t chunks = workers == nullptr ? 1 : std::min<std::size_t>(workers->count(), kSortMaxChunks);
	const std::size_t buckets = std::min<std::size_t>(kMaxParts, std::size_t{4} * chunks);
	void *copy_at = spare.data();
	std::size_t room = spare.size();
	if (std::align(alignof(T), items.size_bytes(), copy_at, room) == nullptr) {
		if (workers != nullptr && chunks > 1 && items.size() >= 2 * kSerial && depth < 4 &&
		    spare.size() >= kSerial * sizeof(T)) {
			constexpr std::size_t kPivSamples = 65;
			std::array<K, kPivSamples> sample{};
			for (std::size_t i = 0; i < kPivSamples; ++i) {
				sample[i] = std::invoke(key, items[i * (items.size() - 1) / (kPivSamples - 1)]);
			}
			std::ranges::nth_element(sample, sample.begin() + (kPivSamples / 2));
			const K pivot = sample[kPivSamples / 2];
			const std::size_t mid = parallel_partition(*workers, items, pivot, key);
			if (mid > 0 && mid < items.size()) {
				sort_through_impl(workers, items.first(mid), spare, key, depth + 1);
				sort_through_impl(workers, items.subspan(mid), spare, key, depth + 1);
				return;
			}
		}
		sort_on(workers, items, key);
		return;
	}
	T *const copy = static_cast<T *>(copy_at);
	const auto chunk = [&](std::size_t c) {
		const std::size_t begin = c * items.size() / chunks;
		return items.subspan(begin, ((c + 1) * items.size() / chunks) - begin);
	};

	// Fast MSB 256-bucket radix partition: zero binary searches per element when keys are roughly balanced.
	if (chunks > 1 && items.size() >= 2 * kSerial) {
		void *radix_counts_at = static_cast<std::byte *>(copy_at) + items.size_bytes();
		std::size_t radix_room = room - items.size_bytes();
		if (std::align(alignof(std::size_t), chunks * kSortRadixBuckets * sizeof(std::size_t), radix_counts_at,
			       radix_room) != nullptr) {
			std::array<std::pair<K, K>, kSortMaxChunks> bounds{};
			workers->run(chunks, [&](std::size_t c) {
				K lo = std::numeric_limits<K>::max();
				K hi = 0;
				for (const T &x : chunk(c)) {
					const K v = std::invoke(key, x);
					lo = std::min(lo, v);
					hi = std::max(hi, v);
				}
				bounds[c] = {lo, hi};
			});
			K least = std::numeric_limits<K>::max();
			K most = 0;
			for (std::size_t c = 0; c < chunks; ++c) {
				least = std::min(least, bounds[c].first);
				most = std::max(most, bounds[c].second);
			}
			const int bits = std::bit_width(most - least);
			if (bits == 0) {
				return;
			}
			const int shift = bits > 8 ? bits - 8 : 0;
			const std::span<std::size_t> counts(static_cast<std::size_t *>(radix_counts_at),
							    chunks * kSortRadixBuckets);
			std::ranges::uninitialized_fill(counts, std::size_t{0});
			workers->run(chunks, [&](std::size_t c) {
				const std::span<std::size_t> row =
					counts.subspan(c * kSortRadixBuckets, kSortRadixBuckets);
				for (const T &x : chunk(c)) {
					++row[static_cast<std::size_t>(((std::invoke(key, x) - least) >> shift) &
								       0xFFU)];
				}
			});
			std::array<std::size_t, kSortRadixBuckets + 1> starts{};
			std::size_t total = 0;
			std::size_t largest = 0;
			for (std::size_t b = 0; b < kSortRadixBuckets; ++b) {
				starts[b] = total;
				std::size_t bucket_n = 0;
				for (std::size_t c = 0; c < chunks; ++c) {
					const std::size_t n = counts[(c * kSortRadixBuckets) + b];
					counts[(c * kSortRadixBuckets) + b] = total;
					total += n;
					bucket_n += n;
				}
				largest = std::max(largest, bucket_n);
			}
			starts[kSortRadixBuckets] = total;
			if (largest <= std::max<std::size_t>(kSerial, (items.size() / chunks) * 2)) {
				workers->run(chunks, [&](std::size_t c) {
					const std::span<std::size_t> row =
						counts.subspan(c * kSortRadixBuckets, kSortRadixBuckets);
					for (const T &x : chunk(c)) {
						const auto b = static_cast<std::size_t>(
							((std::invoke(key, x) - least) >> shift) & 0xFFU);
						std::construct_at(copy + row[b]++, x);
					}
				});
				workers->run(kSortRadixBuckets, [&](std::size_t b) {
					const std::span<T> part(copy + starts[b], starts[b + 1] - starts[b]);
					radix_sort_into(part, items.data() + starts[b], key);
				});
				return;
			}
		}
	}

	void *counts_at = nullptr;
	if (chunks > 1 && items.size() >= 2 * kSerial) {
		counts_at = static_cast<std::byte *>(copy_at) + items.size_bytes();
		room -= items.size_bytes();
		counts_at = std::align(alignof(std::size_t), chunks * buckets * sizeof(std::size_t), counts_at, room);
	}
	if (counts_at == nullptr) {
		if (items.size() >= 2 * kSerial) {
			sort_on(workers, items, key);
		} else {
			radix_sort(items, copy, key);
		}
		return;
	}
	const std::span<std::size_t> counts(static_cast<std::size_t *>(counts_at), chunks * buckets);
	std::ranges::uninitialized_fill(counts, std::size_t{0});
	std::array<K, kMaxParts * kOversample> sample{};
	const std::span<K> sampled = std::span(sample).first(buckets * kOversample);
	for (std::size_t j = 0; j < sampled.size(); ++j) {
		sampled[j] = std::invoke(key, items[j * (items.size() - 1) / (sampled.size() - 1)]);
	}
	std::ranges::sort(sampled);
	std::array<K, kMaxParts> splitters{};
	for (std::size_t b = 1; b < buckets; ++b) {
		splitters[b - 1] = sampled[b * kOversample];
	}
	const std::span<const K> cuts = std::span(splitters).first(buckets - 1);
	const auto bucket_of = [&](const T &x) {
		return static_cast<std::size_t>(std::ranges::upper_bound(cuts, std::invoke(key, x)) - cuts.begin());
	};
	workers->run(chunks, [&](std::size_t c) {
		const std::span<std::size_t> row = counts.subspan(c * buckets, buckets);
		for (const T &x : chunk(c)) {
			++row[bucket_of(x)];
		}
	});
	std::array<std::size_t, kMaxParts + 1> starts{};
	std::size_t total = 0;
	for (std::size_t b = 0; b < buckets; ++b) {
		starts[b] = total;
		for (std::size_t c = 0; c < chunks; ++c) {
			const std::size_t n = counts[(c * buckets) + b];
			counts[(c * buckets) + b] = total;
			total += n;
		}
	}
	starts[buckets] = total;
	workers->run(chunks, [&](std::size_t c) {
		const std::span<std::size_t> row = counts.subspan(c * buckets, buckets);
		for (const T &x : chunk(c)) {
			std::construct_at(copy + row[bucket_of(x)]++, x);
		}
	});
	workers->run(buckets, [&](std::size_t b) {
		const std::span<T> part(copy + starts[b], starts[b + 1] - starts[b]);
		radix_sort_into(part, items.data() + starts[b], key);
	});
}

template<class T, class Key>
void sort_through(Workers *workers, std::span<T> items, std::span<std::byte> spare, const Key &key)
{
	sort_through_impl(workers, items, spare, key, 0);
}

} // namespace weld::detail
