#pragma once

#include "config.hpp" // IWYU pragma: export

#ifndef WELD_MODULE
#if WELD_IMPORT_STD
import std;
#else
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#endif
#endif

namespace weld {

// The old file: its size as an unsigned integer, and reads that fill the whole buffer from an offset or return false.
// read returns exactly bool, as a sink does.
WELD_EXPORT template<class T>
concept OldSource = requires(T &source, std::uint64_t offset, std::span<std::byte> buffer) {
	{ source.size() } -> std::unsigned_integral;
	requires !std::same_as<decltype(source.size()), bool>;
	{ source.read(offset, buffer) } -> std::same_as<bool>;
};

// The patch, read front to back: returns exactly a std::optional<std::size_t>, the number of bytes read into the
// buffer, 0 at the end, or no value when reading failed.
WELD_EXPORT template<class T>
concept PatchSource = std::invocable<T &, std::span<std::byte>> &&
		      std::same_as<std::invoke_result_t<T &, std::span<std::byte>>, std::optional<std::size_t>>;

// The output, written in order: returns false when writing failed. It returns exactly bool, so that a count of bytes
// or -1 does not read as success.
WELD_EXPORT template<class T>
concept Sink = std::invocable<T &, std::span<const std::byte>> &&
	       std::same_as<std::invoke_result_t<T &, std::span<const std::byte>>, bool>;

namespace detail {

struct OldReader {
	void *context = nullptr;
	bool (*size)(void *context, std::uint64_t &size) noexcept = nullptr;
	bool (*read)(void *context, std::uint64_t offset, std::span<std::byte> buffer) noexcept = nullptr;
};

struct PatchReader {
	void *context = nullptr;
	std::optional<std::size_t> (*read)(void *context, std::span<std::byte> buffer) noexcept = nullptr;
};

struct Writer {
	void *context = nullptr;
	bool (*write)(void *context, std::span<const std::byte> data) noexcept = nullptr;
};

template<class T> bool old_size(void *context, std::uint64_t &size) noexcept
{
	try {
		size = static_cast<std::uint64_t>(static_cast<T *>(context)->size());
		return true;
	} catch (...) {
		return false;
	}
}

template<class T> bool read_old(void *context, std::uint64_t offset, std::span<std::byte> buffer) noexcept
{
	try {
		return static_cast<T *>(context)->read(offset, buffer);
	} catch (...) {
		return false;
	}
}

template<class T> std::optional<std::size_t> read_patch(void *context, std::span<std::byte> buffer) noexcept
{
	try {
		return std::optional<std::size_t>((*static_cast<T *>(context))(buffer));
	} catch (...) {
		return std::nullopt;
	}
}

template<class T> bool write_out(void *context, std::span<const std::byte> data) noexcept
{
	try {
		return (*static_cast<T *>(context))(data);
	} catch (...) {
		return false;
	}
}

template<OldSource T> OldReader old_reader(T &source) noexcept
{
	return {static_cast<void *>(std::addressof(source)), &old_size<T>, &read_old<T>};
}

template<PatchSource T> PatchReader patch_reader(T &source) noexcept
{
	return {static_cast<void *>(std::addressof(source)), &read_patch<T>};
}

template<Sink T> Writer writer(T &sink) noexcept
{
	return {static_cast<void *>(std::addressof(sink)), &write_out<T>};
}

} // namespace detail
} // namespace weld
