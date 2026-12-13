#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/io.hpp>

#include "core/types.hpp" // IWYU pragma: export
#include "exe/cil.hpp"

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {

// What the rules need of a section's name.
enum class SectionName : std::uint8_t {
	kOther,
	kEhFrame,
	kEhFrameHdr,
	// Another name that starts with .eh_frame.
	kEhFrameOther,
	// A name that starts with .rela.
	kRela,
};

struct Section {
	std::uint64_t offset = 0;
	// Bytes of the section in the file; 0 for ELF SHT_NOBITS.
	std::uint64_t size = 0;
	// RVA for PE, virtual address for ELF.
	std::uint64_t address = 0;
	std::uint64_t memory_size = 0;
	SectionName name = SectionName::kOther;
	bool code = false;
	bool allocated = false;
	// The ELF relocations the rules read: SHT_RELA with 24-byte entries in ELF64 and SHT_REL with 8-byte entries in
	// ELF32, and SHT_RELR with entries of a pointer's size.
	bool rela = false;
	bool relr = false;
};

struct Range {
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
};

// A pointer that a Mach-O chain of fixups rebases, and the chain's pointer format.
struct ChainedPlace {
	std::uint64_t offset = 0;
	std::uint16_t format = 0;
};

// The allocated sections with file bytes, sorted by their file offsets or their addresses, when there are at most
// kIndexed of them and no two overlap; count is 0 otherwise. A lookup then finds the one section that holds a place
// by halves, which is the first section in order that holds it.
struct SectionIndex {
	static constexpr std::size_t kIndexed = 64;

	std::array<std::uint16_t, kIndexed> order{};
	std::size_t count = 0;
};

// The sections of a WebAssembly module that the rules read, and the sizes of its function and global index spaces,
// imports included.
struct WasmModule {
	Range imports;
	Range functions;
	Range globals;
	Range exports;
	Range start;
	Range elements;
	Range code;
	Range data;
	Range names;
	std::uint64_t function_count = 0;
	std::uint64_t global_count = 0;
};

// Entries of a table that starts at offset.
struct Table {
	std::uint64_t offset = 0;
	std::uint64_t count = 0;
};

// The tables of a DEX file that the rules read: the pools and class definitions its header names, which lie inside the
// file, and the items its map lists, which follow each other from the offset the map gives.
struct DexFile {
	Table strings;
	Table types;
	Table protos;
	Table fields;
	Table methods;
	Table classes;
	Table map;
	Table call_sites;
	Table method_handles;
	Table type_lists;
	Table annotation_set_refs;
	Table annotation_sets;
	Table class_data;
	Table code;
	Table debug_info;
	Table annotations;
	Table encoded_arrays;
	Table annotation_directories;
};

// The .NET metadata of a PE image that the rules read: its CLI header, the rows of each metadata table, the bytes of
// the indexes in them, and the sizes of the heaps that tokens and indexes name. present is false without them.
struct CliMetadata {
	bool present = false;
	// Whether the image has native code besides its IL.
	bool native = false;
	Range header;
	std::array<std::uint64_t, cil::kTables> table{};
	std::array<std::uint64_t, cil::kTables> rows{};
	std::array<std::uint8_t, cil::kTables> row_bytes{};
	std::array<std::uint8_t, cil::kTables> table_index{};
	std::array<std::uint8_t, cil::kFamilies> coded_index{};
	std::uint8_t string_index = 2;
	std::uint8_t guid_index = 2;
	std::uint8_t blob_index = 2;
	std::uint64_t strings = 0;
	std::uint64_t user_strings = 0;
	std::uint64_t blobs = 0;
};

// What the reference finder needs of an executable. Every file offset and size in it lies inside the file, so a
// reader may use them without checking again.
struct Image {
	ExeFormat format = ExeFormat::kPe;
	// PE ImageBase; for Mach-O the address of the segment that maps the start of the file; 0 for ELF.
	std::uint64_t base = 0;
	// Addresses a target may have: PE [SizeOfHeaders, SizeOfImage), ELF the PT_LOAD ranges.
	std::vector<Range> address_ranges;
	// Bounding interval [target_lo, target_lo + target_span) covering address_ranges for O(1) rejection.
	std::uint64_t target_lo = 0;
	std::uint64_t target_span = 0;
	// PE SizeOfImage. Code may also point at the headers: MSVC's switch code loads __ImageBase, RVA 0.
	std::uint64_t image_size = 0;
	// ELF ET_EXEC: code and data hold absolute addresses that no relocation records.
	bool fixed_address = false;
	std::vector<Section> sections;
	// Sorted file offsets of the places of a pointer's size that the loader relocates: PE DIR64 or HIGHLOW, ELF
	// RELATIVE and SHT_RELR, and Mach-O rebase opcodes.
	std::vector<std::uint64_t> relocated;
	// The symbol table: Mach-O nlist_64 entries or ELF .symtab, and ELF .dynsym.
	Range symbols;
	Range dynamic_symbols;
	// Mach-O: the rebased pointers of the chains of fixups in chain order, and __unwind_info.
	std::vector<ChainedPlace> chained;
	Range unwind_info;
	// PE RUNTIME_FUNCTION entries, 12 bytes each.
	Range pdata;
	// ARM .ARM.exidx entries, 8 bytes each.
	Range exidx;
	// 32-bit x86 ELF: the GOT's address, DT_PLTGOT, which position-independent code adds to its operands; 0 without.
	std::uint64_t got = 0;
	// The PE base relocation directory when it is used; size 0 otherwise.
	Range base_relocations;
	Range eh_frame;
	Range eh_frame_hdr;
	WasmModule wasm;
	DexFile dex;
	CliMetadata cli;
	SectionIndex by_offset;
	SectionIndex by_address;
	// Whether two sections with file bytes, each allocated or code, may share a byte of the file: set too when there
	// are more of them than a SectionIndex holds.
	bool shared_bytes = false;
};

enum class ImageError : std::uint8_t {
	// Not an executable of a format weld reads.
	kUnknownFormat,
	// A header or section lies outside the file.
	kOutsideFile,
	// The headers and tables need more memory than the budget allows.
	kBudget,
};

// The memory the rules hold for a file's headers and tables, in 8-byte units that the rules fix per record, so that
// a differ and an applier on any system count the same. take() refuses to go past the limit.
class TableBudget {
public:
	static constexpr std::uint64_t kSection = 5;
	static constexpr std::uint64_t kRange = 2;
	static constexpr std::uint64_t kEntry = 1;
	static constexpr std::uint64_t kCie = 2;

	explicit TableBudget(std::uint64_t limit = std::numeric_limits<std::uint64_t>::max()) noexcept : limit_(limit)
	{
	}

	bool take(std::uint64_t count, std::uint64_t units) noexcept
	{
		if (count > (limit_ - used_) / units) {
			return false;
		}
		used_ += count * units;
		return true;
	}
	std::uint64_t used() const noexcept { return used_; }

private:
	std::uint64_t limit_;
	std::uint64_t used_ = 0;
};

// width bytes at offset, little-endian; the caller has checked that they lie inside file.
inline std::uint64_t load_le(std::span<const std::byte> file, std::uint64_t offset, unsigned width) noexcept
{
	const std::byte *bytes = file.data() + static_cast<std::size_t>(offset);
	if (width == 4) {
		std::uint32_t value = 0;
		std::memcpy(&value, bytes, sizeof value);
		if constexpr (std::endian::native == std::endian::big) {
			value = std::byteswap(value);
		}
		return value;
	}
	if (width == 8) {
		std::uint64_t value = 0;
		std::memcpy(&value, bytes, sizeof value);
		if constexpr (std::endian::native == std::endian::big) {
			value = std::byteswap(value);
		}
		return value;
	}
	if (width == 2) {
		std::uint16_t value = 0;
		std::memcpy(&value, bytes, sizeof value);
		if constexpr (std::endian::native == std::endian::big) {
			value = std::byteswap(value);
		}
		return value;
	}
	if (width == 1) {
		return std::to_integer<std::uint64_t>(*bytes);
	}
	std::uint64_t value = 0;
	for (unsigned i = 0; i < width; ++i) {
		value |= std::to_integer<std::uint64_t>(bytes[i]) << (8U * i);
	}
	return value;
}

// Bytes of a file from begin on, in memory. Readers check that the bytes they read lie in it.
class FileView {
public:
	FileView() = default;
	FileView(std::span<const std::byte> bytes, std::uint64_t begin) noexcept : bytes_(bytes), begin_(begin) {}

	std::uint64_t begin() const noexcept { return begin_; }
	std::uint64_t end() const noexcept { return begin_ + bytes_.size(); }
	const std::byte *data() const noexcept { return bytes_.data(); }
	bool holds(std::uint64_t offset, std::uint64_t count) const noexcept
	{
		return offset >= begin_ && offset - begin_ <= bytes_.size() &&
		       count <= bytes_.size() - (offset - begin_);
	}
	std::span<const std::byte> bytes(std::uint64_t offset, std::size_t count) const noexcept
	{
		return bytes_.subspan(static_cast<std::size_t>(offset - begin_), count);
	}
	std::byte at(std::uint64_t offset) const noexcept { return bytes_[static_cast<std::size_t>(offset - begin_)]; }
	std::uint64_t le(std::uint64_t offset, unsigned width) const noexcept
	{
		return load_le(bytes_, offset - begin_, width);
	}

private:
	std::span<const std::byte> bytes_;
	std::uint64_t begin_ = 0;
};

// A file as the rules read it: whole in memory (optionally under a read guard), or through a window that a reader
// refills. A failed read leaves zeros in the window and is reported by failed().
class ExeFile {
public:
	// The longest read the rules make at once: an instruction.
	static constexpr std::size_t kMaxRead = 15;
	// A read of a few bytes fills only this much of the window: the parser's reads jump about the file, and
	// refilling a window of many MiB for each would cost more than the reads.
	static constexpr std::size_t kSmallLoad = std::size_t{64} << 10;
	static constexpr std::uint64_t kWhole = std::numeric_limits<std::uint64_t>::max();

	explicit ExeFile(std::span<const std::byte> file) noexcept : size_(file.size()), view_(file) {}
	// A mapped file read directly in place under guard: view() returns the mapped span directly, and small random
	// reads copy through window (which holds at least kMaxRead bytes).
	ExeFile(std::span<const std::byte> file, ReadGuard guard, std::span<std::byte> window) noexcept
		: mapped_(file),
		  guard_(guard),
		  size_(file.size()),
		  window_(guard != nullptr ? window : std::span<std::byte>{}),
		  view_(guard != nullptr ? std::span<const std::byte>{} : file)
	{
	}
	// window holds at least kMaxRead bytes.
	ExeFile(OldReader reader, std::uint64_t size, std::span<std::byte> window) noexcept
		: reader_(reader),
		  size_(size),
		  window_(window),
		  half_(window.size() >= 4 * kMaxRead ? std::min(window.size() / 2, kSharedView) : 0)
	{
	}
	// length bytes of whole from offset, which lie inside it, read as a file of their own through whole's window, so
	// that whole is not read while this is.
	ExeFile(const ExeFile &whole, std::uint64_t offset, std::uint64_t length) noexcept
		: reader_(whole.reader_),
		  mapped_(whole.mapped_.empty() ? whole.mapped_
						: whole.mapped_.subspan(static_cast<std::size_t>(offset),
									static_cast<std::size_t>(length))),
		  guard_(whole.guard_),
		  base_(whole.base_ + offset),
		  size_(length),
		  window_(whole.window_),
		  half_(whole.half_),
		  view_(whole.window_.empty() && whole.guard_ == nullptr
				? whole.view_.subspan(static_cast<std::size_t>(offset),
						      static_cast<std::size_t>(length))
				: std::span<const std::byte>{})
	{
	}
	ExeFile(const ExeFile &) = delete;
	ExeFile(ExeFile &&) = delete;
	ExeFile &operator=(const ExeFile &) = delete;
	ExeFile &operator=(ExeFile &&) = delete;
	~ExeFile() = default;

	std::uint64_t size() const noexcept { return size_; }
	bool fits(std::uint64_t offset, std::uint64_t count) const noexcept
	{
		return offset <= size_ && count <= size_ - offset;
	}
	bool failed() const noexcept { return failed_.load(std::memory_order_relaxed); }
	void mark_failed() noexcept { failed_.store(true, std::memory_order_relaxed); }
	bool guarded() const noexcept { return guard_ != nullptr; }

	// Runs fn under the read guard when backed by a guarded mapping; records failure and returns false on fault.
	template<class Fn> bool guard_read(const Fn &fn)
	{
		if (guard_ == nullptr) {
			fn();
			return true;
		}
		if (failed()) {
			return false;
		}
		struct Context {
			const Fn *fn = nullptr;
			std::exception_ptr failure;
		} ctx{&fn, nullptr};
		if (!guard_(
			    mapped_,
			    [](void *raw) {
				    auto *c = static_cast<Context *>(raw);
				    try {
					    (*c->fn)();
				    } catch (...) {
					    c->failure = std::current_exception();
				    }
			    },
			    &ctx)) {
			mark_failed();
			return false;
		}
		if (ctx.failure) {
			std::rethrow_exception(ctx.failure);
		}
		return true;
	}

	// count bytes at offset, at most kMaxRead of them; the caller has checked that they lie inside the file.
	std::span<const std::byte> bytes(std::uint64_t offset, std::size_t count) noexcept
	{
		if (offset < begin_ || offset - begin_ > view_.size() || count > view_.size() - (offset - begin_)) {
			load(offset, kSmallLoad);
		}
		return view_.subspan(static_cast<std::size_t>(offset - begin_), count);
	}
	std::byte at(std::uint64_t offset) noexcept { return bytes(offset, 1)[0]; }
	// width bytes at offset, little-endian; the caller has checked that they lie inside the file.
	std::uint64_t le(std::uint64_t offset, unsigned width) noexcept
	{
		return load_le(bytes(offset, width), 0, width);
	}
	// The most bytes one view holds.
	std::uint64_t view_size() const noexcept { return in_memory() ? size_ : part(0).size(); }
	bool in_memory() const noexcept { return window_.empty() || guard_ != nullptr; }
	// As much of the file from offset on as one view holds, offset lying inside the file: the whole file in memory,
	// or a part of the window filled from offset with up to most bytes, or the read ahead when it began at most
	// kMaxRead bytes before offset. The view lasts until the next read other than read_ahead().
	FileView view(std::uint64_t offset, std::uint64_t most = kWhole) noexcept;
	// Fills the part of the window that the current view does not use from offset with up to most bytes, for a
	// view() soon after, while the current view stays as it is. Nothing is read when the file is in memory or the
	// window is too small to share.
	void read_ahead(std::uint64_t offset, std::uint64_t most = kWhole) noexcept;

private:
	// A view of a window shared with a read ahead holds at most this much: the read of the next view overlaps the
	// work on this one, and the first read of each run of views is not overlapped.
	static constexpr std::size_t kSharedView = std::size_t{2} << 20;

	std::span<std::byte> part(unsigned which) const noexcept
	{
		return half_ == 0 ? window_ : window_.subspan(which * half_, half_);
	}
	std::span<const std::byte> fill(std::span<std::byte> into, std::uint64_t offset, std::size_t most) noexcept;
	void load(std::uint64_t offset, std::size_t most) noexcept;

	OldReader reader_{};
	std::span<const std::byte> mapped_;
	ReadGuard guard_ = nullptr;
	// Where the file starts in what reader_ reads.
	std::uint64_t base_ = 0;
	std::uint64_t size_;
	std::span<std::byte> window_;
	// Bytes of each of the window's two parts when a read ahead shares it, else 0.
	std::size_t half_ = 0;
	unsigned current_ = 0;
	std::span<const std::byte> view_;
	std::uint64_t begin_ = 0;
	std::span<const std::byte> ahead_;
	std::uint64_t ahead_begin_ = 0;
	std::atomic<bool> failed_{false};
};

// Parses the headers and the tables the finder reads. A table that points outside the file is left out.
std::expected<Image, ImageError> parse_image(ExeFile &file, TableBudget &budget);
std::expected<Image, ImageError> parse_image(std::span<const std::byte> file);

std::optional<std::uint64_t> to_offset_in_order(const Image &image, std::uint64_t address) noexcept;
std::optional<std::uint64_t> to_address_in_order(const Image &image, std::uint64_t offset) noexcept;

// The section of the index whose range from start(section) holds place, if any.
template<class Start>
const Section *indexed_section(const Image &image, const SectionIndex &index, std::uint64_t place,
			       const Start &start) noexcept
{
	const std::span<const std::uint16_t> order = std::span(index.order).first(index.count);
	const auto next =
		std::ranges::upper_bound(order, place, {}, [&](std::uint16_t i) { return start(image.sections[i]); });
	if (next == order.begin()) {
		return nullptr;
	}
	const Section &s = image.sections[*std::prev(next)];
	return place - start(s) < s.size ? &s : nullptr;
}

// The file offset of an address inside a section's file bytes.
inline std::optional<std::uint64_t> to_offset(const Image &image, std::uint64_t address) noexcept
{
	if (image.by_address.count == 0) {
		return to_offset_in_order(image, address);
	}
	const Section *s =
		indexed_section(image, image.by_address, address, [](const Section &x) { return x.address; });
	return s != nullptr ? std::optional(s->offset + (address - s->address)) : std::nullopt;
}

// The address of a file offset inside an allocated section's file bytes.
inline std::optional<std::uint64_t> to_address(const Image &image, std::uint64_t offset) noexcept
{
	if (image.by_offset.count == 0) {
		return to_address_in_order(image, offset);
	}
	const Section *s = indexed_section(image, image.by_offset, offset, [](const Section &x) { return x.offset; });
	return s != nullptr ? std::optional(s->address + (offset - s->offset)) : std::nullopt;
}

inline bool is_target(const Image &image, std::uint64_t address) noexcept
{
	if (image.target_span != 0) {
		if (address - image.target_lo >= image.target_span) {
			return false;
		}
		if (image.address_ranges.size() == 1) {
			return true;
		}
	}
	return std::ranges::any_of(image.address_ranges,
				   [&](const Range &r) { return address >= r.offset && address - r.offset < r.size; });
}

} // namespace weld::detail
