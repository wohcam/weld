#pragma once

#include <weld/config.hpp> // IWYU pragma: export

#ifdef __linux__
#include "core/file_system.hpp"
#endif

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <span>
#ifdef __linux__
#include <type_traits>
#endif
#endif

namespace weld::detail {

template<class T> class Array {
public:
	Array() = default;
	Array(const Array &) = delete;
	Array(Array &&) = delete;
	Array &operator=(const Array &) = delete;
	Array &operator=(Array &&) = delete;
	~Array()
	{
#ifdef __linux__
		if constexpr (std::is_same_v<T, std::byte>) {
			if (mapped_ != nullptr) {
				unmap_huge(mapped_, size_);
			}
		}
#endif
	}

	// A byte array of map_from bytes or more is mapped on its own on Linux where it can be. The first zeroed elements
	// are zero.
	bool allocate(std::uint64_t count, [[maybe_unused]] std::size_t map_from, std::uint64_t zeroed = 0) noexcept
	{
		if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
			return false;
		}
		size_ = static_cast<std::size_t>(count);
#ifdef __linux__
		if constexpr (std::is_same_v<T, std::byte>) {
			if (size_ != 0 && size_ >= map_from) {
				mapped_ = map_huge(size_);
				if (mapped_ != nullptr) {
					return true;
				}
			}
		}
#endif
		data_.reset(size_ == 0 ? nullptr : new (std::nothrow) T[size_]);
		if (data_ != nullptr) {
			std::fill_n(data_.get(), std::min<std::uint64_t>(zeroed, size_), T{});
		}
		return size_ == 0 || data_ != nullptr;
	}
	std::span<T> span() const noexcept { return {mapped_ != nullptr ? mapped_ : data_.get(), size_}; }

private:
	std::unique_ptr<T[]> data_;
	T *mapped_ = nullptr;
	std::size_t size_ = 0;
};

using Buffer = Array<std::byte>;

} // namespace weld::detail
