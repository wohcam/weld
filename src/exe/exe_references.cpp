#include "exe/exe_references.hpp"

#include "core/parallel.hpp"
#include "exe/arm64.hpp"
#include "exe/cil.hpp"
#include "exe/dex.hpp"
#include "exe/exe_image.hpp"
#include "exe/leb.hpp"
#include "exe/riscv.hpp"
#include "exe/thumb.hpp"
#include "exe/wasm.hpp"
#include "exe/x86_decode.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

constexpr std::uint8_t kPcRelSdata4 = 0x1B;
constexpr std::uint8_t kUdata4 = 0x03;
constexpr std::uint8_t kDataRelSdata4 = 0x3B;
constexpr std::uint64_t kUnwindChained = 4;
constexpr std::uint64_t kUnwindHandlers = 3;
// The most bytes an unwind info's header, codes and fields take, and an ARM64 one's.
constexpr std::uint64_t kUnwindSpan = 4 + (2 * 256) + 12;
constexpr std::uint64_t kArm64UnwindSpan = 8 + (4 * (0xFFFF + 0xFF)) + 8;

// One view of the file is cut into at most this many pieces, of at least this many items or bytes each.
constexpr std::size_t kMaxPieces = 128;
constexpr std::size_t kItemGrain = 512;
constexpr std::uint64_t kCodeGrain = std::uint64_t{16} << 10;
// The finder's sorts split into parts of at least this many values: the applier's finder threads spin between jobs,
// so a split pays for itself on far fewer values than sort_on assumes.
constexpr std::size_t kSortGrain = 4096;
// A cut in the code that is not at a function start is a guess at an instruction boundary. The sweep from before
// the cut must meet the sweep from the guess within this many bytes of it, else the earlier piece sweeps on.
constexpr std::uint64_t kMeet = 256;
// A view of items read through the window ends before a gap of more bytes than this between them, which take longer
// to read than another view.
constexpr std::uint64_t kGap = std::uint64_t{64} << 10;
// An ARM64 low-12 instruction pairs with an ADRP at most this many instructions before it, and a RISC-V one with an
// AUIPC at most as many bytes before it; an ARM ADD of the PC with an LDR (literal) at most kLiteralReach bytes before.
constexpr std::uint64_t kPairWindow = 64;
constexpr std::uint64_t kPairReach = kPairWindow * 4;
constexpr std::uint64_t kLiteralReach = 64;
// Thumb-2 and RISC-V code is read in blocks of this many bytes from each code section's start, each from its own
// start: their instructions have 2 or 4 bytes, and a block cannot know where the one before it ended.
constexpr std::uint64_t kBlock = std::uint64_t{16} << 10;

std::int64_t sign_extend32(std::uint64_t v) noexcept
{
	return static_cast<std::int32_t>(static_cast<std::uint32_t>(v));
}

std::int64_t sign_extend31(std::uint64_t v) noexcept
{
	return static_cast<std::int64_t>((v & 0x3FFFFFFFU) - (v & 0x40000000U));
}

template<bool Mode32> Instruction decode_fast(const std::byte *code) noexcept
{
	if constexpr (Mode32) {
		return decode_instruction32_15(code);
	} else {
		return decode_instruction_15(code);
	}
}

// The taken-bytes bitmap for one piece covering [lo, hi). Interior bitmap bytes belong exclusively to this piece and
// use plain loads/stores; only the boundary bytes that can share a byte with a neighbour piece use atomic operations.
class TakenSlice {
public:
	TakenSlice(std::span<std::byte> bits, bool shared, std::uint64_t lo = 0, std::uint64_t hi = 0) noexcept
		: bits_(bits),
		  shared_(shared),
		  safe_lo_(shared ? static_cast<std::size_t>((lo + 7) >> 3U) : 0),
		  safe_hi_(shared ? static_cast<std::size_t>(hi >> 3U) : bits.size())
	{
	}

	bool claim(std::uint64_t at, unsigned width) noexcept
	{
		const auto i = static_cast<std::size_t>(at >> 3U);
		const unsigned mask = ((1U << width) - 1U) << (at & 7U);
		const unsigned lo_mask = mask & 0xFFU;
		const unsigned hi_mask = mask >> 8U;
		if (!shared_ || (i >= safe_lo_ && (hi_mask == 0 ? i < safe_hi_ : i + 1 < safe_hi_))) {
			const auto lo = std::to_integer<unsigned>(bits_[i]);
			if ((lo & lo_mask) != 0) {
				return false;
			}
			if (hi_mask != 0) {
				const auto hi = std::to_integer<unsigned>(bits_[i + 1]);
				if ((hi & hi_mask) != 0) {
					return false;
				}
				bits_[i + 1] = static_cast<std::byte>(hi | hi_mask);
			}
			bits_[i] = static_cast<std::byte>(lo | lo_mask);
			return true;
		}
		if (any(at, width)) {
			return false;
		}
		mark(at, width);
		return true;
	}

	bool any(std::uint64_t at, unsigned width) const noexcept
	{
		const auto i = static_cast<std::size_t>(at >> 3U);
		const unsigned mask = ((1U << width) - 1U) << (at & 7U);
		const unsigned high = mask >> 8U;
		return (get(i) & mask & 0xFFU) != 0 || (high != 0 && (get(i + 1) & high) != 0);
	}

	void mark(std::uint64_t at, unsigned width) noexcept
	{
		const auto i = static_cast<std::size_t>(at >> 3U);
		const unsigned mask = ((1U << width) - 1U) << (at & 7U);
		set(i, mask & 0xFFU);
		if ((mask >> 8U) != 0) {
			set(i + 1, mask >> 8U);
		}
	}

private:
	bool owned(std::size_t i) const noexcept { return !shared_ || (i >= safe_lo_ && i < safe_hi_); }

	unsigned get(std::size_t i) const noexcept
	{
		return std::to_integer<unsigned>(
			owned(i) ? bits_[i] : std::atomic_ref<std::byte>(bits_[i]).load(std::memory_order_relaxed));
	}

	void set(std::size_t i, unsigned mask) noexcept
	{
		const auto bits = static_cast<std::byte>(mask);
		if (owned(i)) {
			bits_[i] |= bits;
			return;
		}
		std::atomic_ref<std::byte> word(bits_[i]);
		std::byte seen = word.load(std::memory_order_relaxed);
		while (!word.compare_exchange_weak(seen, seen | bits, std::memory_order_relaxed)) {
		}
	}

	std::span<std::byte> bits_;
	bool shared_;
	std::size_t safe_lo_;
	std::size_t safe_hi_;
};

// The fields one thread finds, handed to the sink a batch at a time.
class Batch {
public:
	explicit Batch(const ReferenceSink &sink) noexcept : sink_(sink) {}

	void add(const Reference &r)
	{
		refs_[count_] = r;
		if (++count_ == refs_.size()) {
			flush();
		}
	}

	void flush()
	{
		if (count_ != 0) {
			sink_(std::span<const Reference>(refs_).first(count_));
			count_ = 0;
		}
	}

private:
	const ReferenceSink &sink_;
	std::array<Reference, kReferenceBatch> refs_{};
	std::size_t count_ = 0;
};

// Values that threads gather a few at a time into a vector with room for all of them.
class Gather {
public:
	explicit Gather(std::vector<std::uint64_t> &into, std::mutex &mutex) noexcept : into_(into), mutex_(mutex) {}

	void add(std::uint64_t value)
	{
		values_[count_] = value;
		if (++count_ == values_.size()) {
			flush();
		}
	}

	void flush()
	{
		if (count_ != 0) {
			const std::scoped_lock lock(mutex_);
			into_.insert(into_.end(), values_.begin(),
				     values_.begin() + static_cast<std::ptrdiff_t>(count_));
			count_ = 0;
		}
	}

private:
	std::vector<std::uint64_t> &into_;
	std::mutex &mutex_;
	std::array<std::uint64_t, kReferenceBatch> values_{};
	std::size_t count_ = 0;
};

// Batch and Gather live on the stack inside guarded mapped reads where a SIGBUS longjmps out without unwinding.
static_assert(std::is_trivially_destructible_v<Batch>);
static_assert(std::is_trivially_destructible_v<Gather>);

// Where a piece of a sweep through code begins, and what the sweeps near its start passed.
struct Cut {
	std::uint64_t at = 0;
	// Where its fields begin: at, or where the sweep before it met the sweep from the guess.
	std::uint64_t from = 0;
	bool guessed = false;
	bool valid = true;
	// Instruction starts within kMeet bytes after at, of the sweep from at, and after the next cut, of the sweep
	// from at going on.
	std::array<std::uint64_t, kMeet / 64> head{};
	std::array<std::uint64_t, kMeet / 64> tail{};
};

// An offset past the end of every file.
constexpr std::uint64_t kNowhere = ~std::uint64_t{0};

void mark(std::array<std::uint64_t, kMeet / 64> &bits, std::uint64_t offset) noexcept
{
	bits.at(static_cast<std::size_t>(offset / 64)) |= std::uint64_t{1} << (offset % 64);
}

// The finder's rules are part of the patch format: which fields it finds, and which of two overlapping fields it
// keeps, decide the old file that executable-aware patches were made against. They are found in rank order, table by
// table, then the code, then words of data, and a field that overlaps one found before it loses to it. Within one
// table or section the fields run on threads in pieces that cannot overlap each other, so the order there does not
// matter.
class Finder {
public:
	Finder(const Image &image, ExeFile &file, std::span<std::byte> taken, TableBudget &budget,
	       const ReferenceSink &found, Workers *workers) noexcept
		: image_(image),
		  file_(file),
		  size_(file.size()),
		  workers_(workers != nullptr && workers->count() > 1 ? workers : nullptr),
		  taken_(taken),
		  budget_(budget),
		  found_(found)
	{
	}

	bool pe_tables()
	{
		relocated(std::uint64_t{0} - image_.base);
		if (file_.failed()) {
			return false;
		}
		std::vector<std::uint64_t> unwinds;
		const bool arm64 = isa_of(image_.format) == Isa::kArm64;
		const std::uint64_t stride = arm64 ? 8 : 12;
		const std::uint64_t span = arm64 ? kArm64UnwindSpan : kUnwindSpan;
		const std::uint64_t entries = image_.pdata.size / stride;
		if (!reserve(unwinds, entries, TableBudget::kEntry)) {
			return false;
		}
		unwinds.resize(static_cast<std::size_t>(entries));
		const std::uint64_t pdata = image_.pdata.offset;
		each_strided(unwinds.size(), pdata, stride, stride,
			     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
				     for (std::size_t e = from; e < to; ++e) {
					     const std::uint64_t entry = pdata + (stride * e);
					     if (arm64) {
						     absolute(src, out, taken, entry, 4, Kind::kPdata, 0);
						     const std::uint64_t unwind = src.le(entry + 4, 4);
						     unwinds[e] = (unwind & 3U) == 0 ? unwind : kNowhere;
						     if ((unwind & 3U) == 0) {
							     absolute(src, out, taken, entry + 4, 4, Kind::kPdata, 0);
						     }
						     continue;
					     }
					     for (unsigned k = 0; k < 3; ++k) {
						     absolute(src, out, taken, entry + (std::uint64_t{4} * k), 4,
							      Kind::kPdata, 0);
					     }
					     unwinds[e] = src.le(entry + 8, 4) & ~std::uint64_t{1};
				     }
			     });
		if (file_.failed()) {
			return false;
		}
		sort_on(workers_, std::span(unwinds), [](std::uint64_t v) { return v; }, kSortGrain);
		const auto [first, last] = std::ranges::unique(unwinds);
		unwinds.erase(first, last);
		// The unwind infos in the rules' order, by RVA, as file offsets.
		for_all(unwinds.size(), [&](std::size_t i) {
			const std::optional<std::uint64_t> o = to_offset(image_, unwinds[i]);
			unwinds[i] = o && fits(*o, 4) ? *o : kNowhere;
		});
		std::erase(unwinds, kNowhere);
		// Pieces cut by offset run side by side only when the offsets come in the same order as the RVAs; otherwise
		// two pieces could reach the same bytes, and which takes them would depend on the threads.
		const bool in_order = std::ranges::is_sorted(unwinds);
		// A piece may begin at an unwind info at or past every field of those before it in the view.
		const auto reach = [&](std::uint64_t o, const FileView &view) {
			if (arm64) {
				const std::optional<std::uint64_t> handler = xdata_handler(view, o);
				return handler ? *handler + 8 : o;
			}
			const std::uint64_t flags = view.le(o, 1) >> 3U;
			const std::uint64_t after = o + 4 + (2 * ((view.le(o + 2, 1) + 1) & ~std::uint64_t{1}));
			if ((flags & kUnwindChained) != 0) {
				return after + 12;
			}
			return (flags & kUnwindHandlers) != 0 ? after + 8 : o;
		};
		const auto process_unwind = [&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
			const std::uint64_t o = unwinds[i];
			if (arm64) {
				if (const std::optional<std::uint64_t> handler = xdata_handler(src, o)) {
					absolute(src, out, taken, *handler, 4, Kind::kUnwind, 0);
					absolute(src, out, taken, *handler + 4, 4, Kind::kUnwind, 0);
				}
				return;
			}
			const std::uint64_t flags = src.le(o, 1) >> 3U;
			const std::uint64_t codes = src.le(o + 2, 1);
			const std::uint64_t after = o + 4 + (2 * ((codes + 1) & ~std::uint64_t{1}));
			if ((flags & kUnwindChained) != 0) {
				for (unsigned k = 0; k < 3; ++k) {
					absolute(src, out, taken, after + (std::uint64_t{4} * k), 4, Kind::kUnwind, 0);
				}
			} else if ((flags & kUnwindHandlers) != 0) {
				absolute(src, out, taken, after, 4, Kind::kUnwind, 0);
				absolute(src, out, taken, after + 4, 4, Kind::kUnwind, 0);
			}
		};
		if (file_.in_memory() && !unwinds.empty()) {
			const FileView view = file_.view(0, size_);
			const std::size_t n = unwinds.size();
			const std::size_t want =
				in_order ? std::min(pieces_wanted(), std::max<std::size_t>(1, n / kItemGrain)) : 1;
			std::array<std::size_t, kMaxPieces + 1> cuts{};
			std::size_t pieces = 0;
			cuts[0] = 0;
			if (!file_.guard_read([&] {
				    for (std::size_t p = 1; p < want; ++p) {
					    std::size_t cut = p * n / want;
					    if (cut <= cuts[pieces]) {
						    continue;
					    }
					    // Only unwind infos starting within span bytes before unwinds[cut]
					    // can reach into it.
					    while (cut < n) {
						    std::uint64_t max_reach = 0;
						    for (std::size_t j = cut;
							 j > cuts[pieces] && unwinds[cut] - unwinds[j - 1] < span;
							 --j) {
							    max_reach =
								    std::max(max_reach, reach(unwinds[j - 1], view));
						    }
						    if (unwinds[cut] >= max_reach) {
							    break;
						    }
						    ++cut;
					    }
					    if (cut < n) {
						    cuts[++pieces] = cut;
					    }
				    }
			    })) {
				return false;
			}
			cuts[++pieces] = n;
			run(pieces, [&](std::size_t k, Batch &out) {
				const std::uint64_t slice_lo = unwinds[cuts[k]];
				const std::uint64_t slice_hi = k + 1 < pieces ? unwinds[cuts[k + 1]] : size_;
				TakenSlice taken(taken_, workers_ != nullptr, slice_lo, slice_hi);
				for (std::size_t i = cuts[k]; i < cuts[k + 1]; ++i) {
					process_unwind(view, i, out, taken);
				}
			});
			return !file_.failed();
		}
		each(
			unwinds.size(), [&](std::size_t i) { return unwinds[i]; },
			[&](std::size_t i) { return std::min(unwinds[i] + span, size_); },
			[&, fields = std::uint64_t{0}](std::size_t i, const FileView &view) mutable {
				fields = std::max(fields, reach(unwinds[i - 1], view));
				return in_order && unwinds[i] >= fields;
			},
			process_unwind);
		return !file_.failed();
	}

	void elf_tables()
	{
		relocated(0);
		if (file_.failed()) {
			return;
		}
		// The values of the symbols defined in a section, other than thread-local ones. An ELF32 entry holds the
		// value, size, type and section index at 4, 8, 12 and 14, an ELF64 one at 8, 16, 4 and 6.
		const unsigned pointer = pointer_of(image_.format);
		const bool wide = pointer == 8;
		const std::uint64_t symbol_size = wide ? 24 : 16;
		for (const Range symbols : {image_.dynamic_symbols, image_.symbols}) {
			each_strided(static_cast<std::size_t>(symbols.size / symbol_size), symbols.offset, symbol_size,
				     symbol_size,
				     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
					     for (std::size_t i = from; i < to; ++i) {
						     const std::uint64_t entry = symbols.offset + (symbol_size * i);
						     const std::uint64_t index = src.le(entry + (wide ? 6 : 14), 2);
						     if (index != 0 && index < 0xFF00 &&
							 (src.le(entry + (wide ? 4 : 12), 1) & 0xFU) != 6) {
							     symbol(src, out, taken, entry + (wide ? 8 : 4), pointer,
								    src.le(entry + (wide ? 16 : 8), pointer));
						     }
					     }
				     });
			if (file_.failed()) {
				return;
			}
		}
		// An ELF64 RELA entry's r_offset and r_addend, and an ELF32 REL entry's r_offset.
		const std::uint64_t relocation_size = wide ? 24 : 8;
		for (const Section &s : image_.sections) {
			if (!s.rela) {
				continue;
			}
			each_strided(static_cast<std::size_t>(s.size / relocation_size), s.offset, relocation_size,
				     relocation_size,
				     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
					     for (std::size_t i = from; i < to; ++i) {
						     const std::uint64_t r = s.offset + (relocation_size * i);
						     absolute(src, out, taken, r, pointer, Kind::kRela, 0);
						     if (wide) {
							     absolute(src, out, taken, r + 16, 8, Kind::kRela, 0);
						     }
					     }
				     });
			if (file_.failed()) {
				return;
			}
		}
		const Range hdr = image_.eh_frame_hdr;
		if (hdr.size < 12 || file_.le(hdr.offset, 1) != 1 || file_.le(hdr.offset + 1, 1) != kPcRelSdata4 ||
		    file_.le(hdr.offset + 2, 1) != kUdata4 || file_.le(hdr.offset + 3, 1) != kDataRelSdata4) {
			return;
		}
		{
			Batch out(found_);
			TakenSlice taken(taken_, false);
			pc_relative(file_, out, taken, hdr.offset + 4, Kind::kEhHdr, false);
			out.flush();
		}
		const std::optional<std::uint64_t> base = to_address(image_, hdr.offset);
		if (!base) {
			return;
		}
		const std::uint64_t count = std::min(file_.le(hdr.offset + 8, 4), (hdr.size - 12) / 8);
		const std::uint64_t table = hdr.offset + 12;
		each_strided(static_cast<std::size_t>(count), table, 8, 8,
			     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
				     for (std::size_t i = from; i < to; ++i) {
					     for (unsigned k = 0; k < 2; ++k) {
						     const std::uint64_t at =
							     table + (std::uint64_t{8} * i) + (std::uint64_t{4} * k);
						     const std::uint64_t value = src.le(at, 4);
						     const std::uint64_t target =
							     *base + static_cast<std::uint64_t>(sign_extend32(value));
						     if (is_target(image_, target)) {
							     keep(out, taken,
								  {.location = at,
								   .target = target,
								   .bias = *base,
								   .value = value,
								   .kind = Kind::kEhHdr});
						     }
					     }
				     }
			     });
	}

	// CIE pointers, pc_begin when it is pc-relative sdata4 (the usual form), and LSDA pointers in that form or
	// udata4.
	bool eh_frame()
	{
		const Range eh = image_.eh_frame;
		if (eh.size < 8) {
			return true;
		}
		const std::uint64_t end = eh.offset + eh.size;
		const Section *eh_sec = image_.by_offset.count == 0
						? nullptr
						: indexed_section(image_, image_.by_offset, eh.offset,
								  [](const Section &x) { return x.offset; });
		const bool direct_addr = eh_sec != nullptr && eh.offset >= eh_sec->offset &&
					 eh.size <= eh_sec->size - (eh.offset - eh_sec->offset);
		const std::uint64_t eh_bias = direct_addr ? eh_sec->address - eh_sec->offset : 0;

		std::vector<Cie> cies;
		std::mutex mutex;
		std::array<std::uint64_t, kMaxPieces + 1> cuts{};
		if (file_.in_memory()) {
			const FileView view = file_.view(eh.offset, eh.size);
			const std::size_t want = pieces_wanted();
			const std::uint64_t byte_grain = std::max<std::uint64_t>(1, eh.size / want);
			struct CieSpan {
				std::uint64_t offset = 0;
				std::uint64_t body = 0;
				std::uint64_t next = 0;
			};
			std::array<CieSpan, 64> cie_batch{};
			std::uint64_t fde_count = 0;
			std::size_t pieces = 0;
			cuts[0] = eh.offset;
			std::uint64_t next_cut = eh.offset + byte_grain;
			std::uint64_t r = eh.offset;
			bool done = false;
			while (!done && r + 8 <= end) {
				std::size_t cie_n = 0;
				if (!file_.guard_read([&] {
					    while (r + 8 <= end) {
						    const std::uint64_t length = view.le(r, 4);
						    if (length == 0 || length == 0xFFFFFFFF || length > end - r - 4) {
							    done = true;
							    break;
						    }
						    const std::uint64_t body = r + 4;
						    const std::uint64_t next = body + length;
						    const std::uint64_t id = view.le(body, 4);
						    if (id == 0 && cie_n == cie_batch.size()) {
							    break;
						    }
						    if (r >= next_cut && pieces + 1 < want) {
							    cuts[++pieces] = r;
							    next_cut = r + byte_grain;
						    }
						    if (id == 0) {
							    cie_batch[cie_n++] = {r, body, next};
						    } else if (id <= body - eh.offset) {
							    ++fde_count;
						    }
						    r = next;
					    }
				    })) {
					return false;
				}
				if (cie_n != 0) {
					if (!budget_.take(cie_n, TableBudget::kCie)) {
						return false;
					}
					for (std::size_t i = 0; i < cie_n; ++i) {
						cies.push_back(
							cie(cie_batch[i].offset, cie_batch[i].body, cie_batch[i].next));
					}
					if (file_.failed()) {
						return false;
					}
				}
			}
			if (!reserve(fde_starts_, fde_count, TableBudget::kEntry)) {
				return false;
			}
			if (r == eh.offset) {
				return !file_.failed();
			}
			cuts[++pieces] = r;
			run(pieces, [&](std::size_t k, Batch &out) {
				TakenSlice taken(taken_, workers_ != nullptr, cuts[k], cuts[k + 1]);
				Gather starts(fde_starts_, mutex);
				const Cie *last_cie = nullptr;
				for (std::uint64_t at = cuts[k]; at < cuts[k + 1];) {
					const std::uint64_t body = at + 4;
					const std::uint64_t next = body + view.le(at, 4);
					fde(view, cies, body, next, view.le(body, 4), direct_addr, eh_bias, last_cie,
					    out, taken, starts);
					at = next;
				}
				starts.flush();
			});
			return !file_.failed();
		}

		std::uint64_t cie_count = 0;
		std::uint64_t fde_count = 0;
		for_each_record([&](std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t id) {
			++(id == 0 ? cie_count : fde_count);
		});
		if (file_.failed()) {
			return false;
		}
		if (!reserve(cies, cie_count, TableBudget::kCie) ||
		    !reserve(fde_starts_, fde_count, TableBudget::kEntry)) {
			return false;
		}
		// A CIE comes before the FDEs that use it, so every FDE finds its CIE among all of them.
		for_each_record([&](std::uint64_t o, std::uint64_t body, std::uint64_t next, std::uint64_t id) {
			if (id == 0) {
				cies.push_back(cie(o, body, next));
			}
		});
		if (file_.failed()) {
			return false;
		}
		for (std::uint64_t o = eh.offset; o + 8 <= end;) {
			const FileView view = file_.view(o, end - o);
			std::size_t records = 0;
			std::uint64_t r = o;
			bool done = false;
			if (!file_.guard_read([&] {
				    while (r + 8 <= end && view.holds(r, 4)) {
					    const std::uint64_t length = view.le(r, 4);
					    if (length == 0 || length == 0xFFFFFFFF || length > end - r - 4) {
						    done = true;
						    break;
					    }
					    // The id is read even when the length leaves no room for it.
					    if (!view.holds(r, std::max<std::uint64_t>(length, 4) + 4)) {
						    break;
					    }
					    ++records;
					    r += length + 4;
				    }
			    })) {
				return false;
			}
			if (r == o && !done) {
				// A record longer than a view.
				const std::uint64_t body = o + 4;
				const std::uint64_t next = body + file_.le(o, 4);
				Batch out(found_);
				TakenSlice taken(taken_, false);
				Gather starts(fde_starts_, mutex);
				const Cie *last_cie = nullptr;
				fde(file_, cies, body, next, file_.le(body, 4), direct_addr, eh_bias, last_cie, out,
				    taken, starts);
				out.flush();
				starts.flush();
				if (file_.failed()) {
					return false;
				}
				o = next;
				continue;
			}
			const std::size_t want = pieces_wanted();
			const std::size_t grain = std::max(kItemGrain, (records / want) + 1);
			std::size_t pieces = 0;
			std::size_t in_piece = 0;
			cuts[0] = o;
			if (!file_.guard_read([&] {
				    for (std::uint64_t at = o; at < r; at += view.le(at, 4) + 4) {
					    if (++in_piece > grain && pieces + 1 < want) {
						    cuts[++pieces] = at;
						    in_piece = 1;
					    }
				    }
			    })) {
				return false;
			}
			cuts[++pieces] = r;
			run(
				pieces,
				[&](std::size_t k, Batch &out) {
					TakenSlice taken(taken_, workers_ != nullptr, cuts[k], cuts[k + 1]);
					Gather starts(fde_starts_, mutex);
					const Cie *last_cie = nullptr;
					for (std::uint64_t at = cuts[k]; at < cuts[k + 1];) {
						const std::uint64_t body = at + 4;
						const std::uint64_t next = body + view.le(at, 4);
						fde(view, cies, body, next, view.le(body, 4), direct_addr, eh_bias,
						    last_cie, out, taken, starts);
						at = next;
					}
					starts.flush();
				},
				[&] {
					if (!done && r + 8 <= end) {
						read_ahead(r, end - r);
					}
				});
			if (file_.failed()) {
				return false;
			}
			if (done) {
				break;
			}
			o = r;
		}
		return !file_.failed();
	}

	template<bool Mode32> bool code()
	{
		std::vector<std::uint64_t> starts;
		if (!function_starts(starts) || file_.failed()) {
			return false;
		}
		const std::span<const Section> sections = image_.sections;
		const auto swept = [](const Section &s) {
			return s.code && s.size != 0;
		};
		for (std::size_t i = 0; i < sections.size(); ++i) {
			const Section &s = sections[i];
			if (!swept(s)) {
				continue;
			}
			const std::span<const Section> rest = sections.subspan(i + 1);
			const auto later = std::ranges::find_if(rest, swept);
			const Section *after = later != rest.end() ? &*later : nullptr;
			for (std::uint64_t pos = s.offset; pos < s.offset + s.size;) {
				const FileView view = file_.view(pos, s.offset + s.size - pos);
				pos = sweep<Mode32>(view, s, starts, pos, after);
				if (file_.failed()) {
					return false;
				}
			}
		}
		return true;
	}

	// Each ARM64 code section, a word at a time from its start, in pieces that each first read up to
	// kPairReach bytes before them for the ADRP state.
	bool code_arm64()
	{
		for (const Section &s : image_.sections) {
			if (!s.code || s.size < 4) {
				continue;
			}
			const std::uint64_t end = s.offset + (s.size & ~std::uint64_t{3});
			for (std::uint64_t pos = s.offset; pos < end;) {
				const std::uint64_t warm = pos - std::min(pos - s.offset, kPairReach);
				const FileView view = file_.view(warm, end - warm);
				const std::uint64_t stop =
					s.offset + ((std::min(end, view.end()) - s.offset) & ~std::uint64_t{3});
				if (stop <= pos || view.begin() > warm) {
					Batch out(found_);
					TakenSlice taken(taken_, false);
					arm64_piece(file_, s, warm, pos, pos + 4, out, taken);
					out.flush();
					pos += 4;
					if (file_.failed()) {
						return false;
					}
					continue;
				}
				const std::size_t want = pieces_wanted();
				const std::uint64_t grain =
					std::max<std::uint64_t>(kCodeGrain, ((stop - pos) / want) + 1) &
					~std::uint64_t{3};
				std::array<std::uint64_t, kMaxPieces + 1> cuts{};
				std::size_t pieces = 0;
				cuts[0] = pos;
				for (std::uint64_t at = pos + grain; at < stop && pieces + 1 < want; at += grain) {
					cuts[++pieces] = at;
				}
				cuts[++pieces] = stop;
				run(
					pieces,
					[&](std::size_t k, Batch &out) {
						TakenSlice taken(taken_, workers_ != nullptr, cuts[k], cuts[k + 1]);
						const std::uint64_t from =
							cuts[k] - std::min(cuts[k] - warm, kPairReach);
						arm64_piece(view, s, from, cuts[k], cuts[k + 1], out, taken);
					},
					[&] {
						if (stop < end) {
							const std::uint64_t ahead =
								stop - std::min(stop - s.offset, kPairReach);
							read_ahead(ahead, end - ahead);
						}
					});
				if (file_.failed()) {
					return false;
				}
				pos = stop;
			}
		}
		return true;
	}

	// The two words of each ARM .ARM.exidx entry: the function, and the unwind table entry when the second word is
	// neither 1 nor an inline entry (bit 31 set).
	void arm_exidx()
	{
		const Range x = image_.exidx;
		each_strided(static_cast<std::size_t>(x.size / 8), x.offset, 8, 8,
			     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
				     for (std::size_t i = from; i < to; ++i) {
					     const std::uint64_t entry = x.offset + (std::uint64_t{8} * i);
					     prel31(src, out, taken, entry);
					     const std::uint64_t second = src.le(entry + 4, 4);
					     if (second != 1 && (second & 0x80000000U) == 0) {
						     prel31(src, out, taken, entry + 4);
					     }
				     }
			     });
	}

	// Each code section of Thumb-2 or RISC-V code in blocks of kBlock bytes, which block(src, section, from, until,
	// out, taken) reads, finding fields only inside [from, until).
	template<class Block> bool code_blocks(const Block &block)
	{
		for (const Section &s : image_.sections) {
			if (!s.code || s.size < 4) {
				continue;
			}
			const std::uint64_t end = s.offset + s.size;
			for (std::uint64_t pos = s.offset; pos < end;) {
				const FileView view = file_.view(pos, end - pos);
				std::uint64_t stop = pos;
				while (stop < end && std::min(end, stop + kBlock) <= view.end() &&
				       view.begin() <= pos) {
					stop = std::min(end, stop + kBlock);
				}
				if (stop == pos) {
					const std::uint64_t next = std::min(end, pos + kBlock);
					Batch out(found_);
					TakenSlice taken(taken_, false);
					block(file_, s, pos, next, out, taken);
					out.flush();
					if (file_.failed()) {
						return false;
					}
					pos = next;
					continue;
				}
				const std::uint64_t blocks = (stop - pos + kBlock - 1) / kBlock;
				const auto pieces =
					static_cast<std::size_t>(std::min<std::uint64_t>(pieces_wanted(), blocks));
				std::array<std::uint64_t, kMaxPieces + 1> cuts{};
				for (std::size_t k = 0; k < pieces; ++k) {
					cuts[k] = pos + (blocks * k / pieces * kBlock);
				}
				cuts[pieces] = stop;
				run(
					pieces,
					[&](std::size_t k, Batch &out) {
						TakenSlice taken(taken_, workers_ != nullptr, cuts[k], cuts[k + 1]);
						for (std::uint64_t b = cuts[k]; b < cuts[k + 1]; b += kBlock) {
							block(view, s, b, std::min(cuts[k + 1], b + kBlock), out,
							      taken);
						}
					},
					[&] {
						if (stop < end) {
							read_ahead(stop, end - stop);
						}
					});
				if (file_.failed()) {
					return false;
				}
				pos = stop;
			}
		}
		return true;
	}

	// The halfwords of a Thumb-2 block from from: a halfword whose top 5 bits are 11101, 11110 or 11111 starts an
	// instruction of 4 bytes, which must end in the block. A BL, B.W, BLX or B<c>.W is a field, and so is a B, B<c>,
	// CBZ, CBNZ, LDR (literal) or ADR of 2 bytes whose 4-byte word ends in the block. An ADD of the PC to a
	// register that an LDR (literal) loaded at most kLiteralReach bytes before makes the literal, when it lies in the
	// block, a field whose anchor is the ADD's address plus 4.
	template<class Src>
	void thumb_block(Src &src, const Section &s, std::uint64_t from, std::uint64_t until, Batch &out,
			 TakenSlice &taken)
	{
		struct Loaded {
			std::uint64_t at = 0;
			std::uint64_t literal = 0;
		};
		std::array<Loaded, 16> loaded{};
		std::uint32_t live = 0;
		const auto load = [&](unsigned r, std::uint64_t at, std::uint64_t literal) {
			loaded.at(r) = {.at = at, .literal = literal};
			live |= std::uint32_t{1} << r;
		};
		for (std::uint64_t o = from; o + 2 <= until;) {
			const auto half = static_cast<std::uint32_t>(src.le(o, 2));
			const std::uint64_t address = s.address + (o - s.offset);
			// A literal's place from the address of its LDR, Align(PC, 4) plus the offset, as a file offset.
			const auto literal_at = [&](std::int64_t offset) {
				return o + ((((address + 4) & ~std::uint64_t{3}) + static_cast<std::uint64_t>(offset)) -
					    address);
			};
			if (!thumb::is_wide(half)) {
				const std::optional<Kind> narrow = thumb::narrow_kind(half);
				if (narrow && until - o >= 4) {
					const auto w = static_cast<std::uint32_t>(src.le(o, 4));
					const std::uint64_t target = thumb::target_of(*narrow, w, address);
					if (code_target(target) && own_address(s, o)) {
						keep(out, taken,
						     {.location = o,
						      .target = target,
						      .value = w,
						      .kind = *narrow,
						      .pc_relative = true,
						      .bits = 16});
					}
				}
				if ((half & 0xF800U) == 0x4800U) {
					load((half >> 8U) & 7U, o, literal_at((half & 0xFFU) * 4));
				} else if ((half & 0xFF78U) == 0x4478U) {
					const unsigned r = (half & 7U) | ((half >> 4U) & 8U);
					const Loaded &l = loaded.at(r);
					if ((live & (std::uint32_t{1} << r)) != 0 && o - l.at <= kLiteralReach &&
					    l.literal >= from && l.literal <= until && until - l.literal >= 4) {
						const std::uint64_t value = src.le(l.literal, 4);
						const std::uint64_t anchor = address + 4;
						const std::uint64_t target =
							anchor + static_cast<std::uint64_t>(sign_extend32(value));
						if (is_target(image_, target)) {
							keep(out, taken,
							     {.location = l.literal,
							      .target = target,
							      .bias = anchor,
							      .value = value,
							      .kind = Kind::kArmLiteral});
						}
					}
					live &= ~(std::uint32_t{1} << r);
				}
				o += 2;
				continue;
			}
			if (until - o < 4) {
				break;
			}
			const auto w = static_cast<std::uint32_t>(src.le(o, 4));
			if ((w & 0xFF7FU) == 0xF85FU) {
				const std::int64_t offset = (w >> 16U) & 0xFFFU;
				load(w >> 28U, o, literal_at((w & 0x80U) != 0 ? offset : -offset));
			}
			Kind kind = Kind::kThumb24;
			if (thumb::is_branch24(w)) {
				kind = Kind::kThumb24;
			} else if (thumb::is_blx(w)) {
				kind = Kind::kThumbBlx;
			} else if (thumb::is_branch20(w)) {
				kind = Kind::kThumb20;
			} else {
				o += 4;
				continue;
			}
			const std::uint64_t target = thumb::target_of(kind, w, address);
			if (code_target(target) && own_address(s, o)) {
				keep(out, taken,
				     {.location = o, .target = target, .value = w, .kind = kind, .pc_relative = true});
			}
			o += 4;
		}
	}

	// The parcels of a RISC-V block from from: a parcel whose low 2 bits are 3 starts an instruction of 4 bytes, which
	// must end in the block. JAL and the conditional branches are fields, and so are C.J, C.BEQZ and C.BNEZ when their
	// 4-byte word ends in the block. A register holds an AUIPC's upper address
	// from the AUIPC that writes it until an instruction writes it again, a jump ends every one, or it is kPairReach
	// bytes old; an I-type or S-type instruction of the kinds above based on such a register names the upper address
	// plus its offset, and is a field, and so is the AUIPC, with the first such instruction's target.
	template<class Src>
	void riscv_block(Src &src, const Section &s, std::uint64_t from, std::uint64_t until, Batch &out,
			 TakenSlice &taken)
	{
		struct Held {
			std::uint64_t at = 0;
			std::uint64_t upper = 0;
			std::uint32_t word = 0;
			bool kept = false;
		};
		std::array<Held, 32> held{};
		std::uint32_t live = 0;
		const auto forget = [&](unsigned r) {
			live &= ~(std::uint32_t{1} << r);
		};
		for (std::uint64_t o = from; o + 2 <= until;) {
			const auto parcel = static_cast<std::uint32_t>(src.le(o, 2));
			if (!riscv::is_wide(parcel)) {
				// A compressed instruction's destination: rd' in bits 2 to 4 for quadrant 0, rd' in bits 7 to 9
				// for quadrant 1's arithmetic, rd in bits 7 to 11 otherwise; C.J, C.JR and C.JALR jump.
				const unsigned quadrant = parcel & 3U;
				const unsigned op = parcel >> 13U;
				if (quadrant == 0) {
					forget(8 + ((parcel >> 2U) & 7U));
				} else if (quadrant == 1 && op == 4) {
					forget(8 + ((parcel >> 7U) & 7U));
				} else {
					forget((parcel >> 7U) & 31U);
				}
				if ((quadrant == 1 && op == 5) || (quadrant == 2 && op == 4 && (parcel & 0x7CU) == 0)) {
					live = 0;
				}
				if (until - o >= 4 && (riscv::is_jump11(parcel) || riscv::is_branch8(parcel))) {
					const Kind kind = riscv::is_jump11(parcel) ? Kind::kRvJump11 : Kind::kRvBranch8;
					const auto w = static_cast<std::uint32_t>(src.le(o, 4));
					const std::uint64_t target =
						riscv::target_of(kind, w, s.address + (o - s.offset));
					if (code_target(target) && own_address(s, o)) {
						keep(out, taken,
						     {.location = o,
						      .target = target,
						      .value = w,
						      .kind = kind,
						      .pc_relative = true,
						      .bits = 16});
					}
				}
				o += 2;
				continue;
			}
			if (until - o < 4) {
				break;
			}
			const auto w = static_cast<std::uint32_t>(src.le(o, 4));
			const std::uint64_t address = s.address + (o - s.offset);
			const auto field = [&](Kind kind) {
				const std::uint64_t target = riscv::target_of(kind, w, address);
				if (code_target(target) && own_address(s, o)) {
					keep(out, taken,
					     {.location = o,
					      .target = target,
					      .value = w,
					      .kind = kind,
					      .pc_relative = true});
				}
			};
			if (riscv::is_jal(w)) {
				field(Kind::kRvJal);
				live = 0;
			} else if (riscv::is_branch(w)) {
				field(Kind::kRvBranch);
			} else if (riscv::is_auipc(w)) {
				const unsigned r = riscv::rd(w);
				if (r != 0) {
					held.at(r) = {.at = o,
						      .upper = riscv::target_of(Kind::kRvAuipc, w, address),
						      .word = w};
					live |= std::uint32_t{1} << r;
				}
			} else if (riscv::is_low_i(w) || riscv::is_low_s(w)) {
				const Kind kind = riscv::is_low_i(w) ? Kind::kRvLowI : Kind::kRvLowS;
				const unsigned base = riscv::rs1(w);
				Held &h = held.at(base);
				if ((live & (std::uint32_t{1} << base)) != 0 && o - h.at <= kPairReach) {
					const std::uint64_t target = h.upper + riscv::target_of(kind, w, 0);
					if (code_target(target)) {
						if (!h.kept && own_address(s, h.at)) {
							keep(out, taken,
							     {.location = h.at,
							      .target = target,
							      .value = h.word,
							      .kind = Kind::kRvAuipc,
							      .pc_relative = true});
						}
						if (own_address(s, o)) {
							keep(out, taken,
							     {.location = o,
							      .target = target,
							      .value = w,
							      .kind = kind,
							      .pc_relative = true,
							      .pair = static_cast<std::int16_t>(
								      -static_cast<std::int64_t>((o - h.at) / 2))});
						}
						h.kept = true;
					}
				}
				if (kind == Kind::kRvLowI) {
					forget(riscv::rd(w));
					if (riscv::opcode(w) == 0x67U) {
						live = 0;
					}
				}
			} else if (riscv::opcode(w) != 0x23U && riscv::opcode(w) != 0x27U) {
				forget(riscv::rd(w));
			}
			o += 4;
		}
	}

	// Mach-O: the rebased pointers, of the rebase opcodes and of the chains of fixups, the symbols' values and
	// __unwind_info, whose offsets count from the header's address.
	bool macho_tables()
	{
		relocated(0);
		if (file_.failed()) {
			return false;
		}
		const std::span<const ChainedPlace> places = image_.chained;
		each(
			places.size(), [&](std::size_t i) { return places[i].offset; },
			[&](std::size_t i) { return places[i].offset + 8; },
			[&](std::size_t i, const FileView &) { return places[i].offset - places[i - 1].offset >= 8; },
			[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
				chained(src, out, taken, places[i]);
			});
		if (file_.failed()) {
			return false;
		}
		const Range symbols = image_.symbols;
		each_strided(static_cast<std::size_t>(symbols.size / 16), symbols.offset, 16, 16,
			     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
				     for (std::size_t i = from; i < to; ++i) {
					     const std::uint64_t entry = symbols.offset + (std::uint64_t{16} * i);
					     if (src.le(entry + 5, 1) != 0) {
						     symbol(src, out, taken, entry + 8, 8, 0);
					     }
				     }
			     });
		if (file_.failed()) {
			return false;
		}
		unwind_info();
		return !file_.failed();
	}

	// A pointer of a chain of fixups: its target in its low 36 bits (formats 2 and 6), or for the ARM64e formats 1, 9
	// and 12 in its low 43 bits, or 32 when bit 63 marks it authenticated; formats 2 and 1 hold an address, the
	// others the offset from the header.
	template<class Src> void chained(Src &src, Batch &out, TakenSlice &taken, const ChainedPlace &place)
	{
		const std::uint64_t word = src.le(place.offset, 8);
		const bool arm64e = place.format != 2 && place.format != 6;
		const bool authenticated = arm64e && (word >> 63U) != 0;
		unsigned bits = 36;
		if (arm64e) {
			bits = authenticated ? 32 : 43;
		}
		const std::uint64_t bias = place.format == 2 || (place.format == 1 && !authenticated) ? 0 : image_.base;
		const std::uint64_t target = (word & ((std::uint64_t{1} << bits) - 1)) + bias;
		if (is_target(image_, target)) {
			keep(out, taken,
			     {.location = place.offset,
			      .target = target,
			      .bias = bias,
			      .value = word,
			      .width = 8,
			      .kind = Kind::kChained,
			      .bits = static_cast<std::uint8_t>(bits)});
		}
	}

	// The function offsets of __unwind_info version 1: the personalities, the first-level index entries, the LSDA
	// index between the first and the last entry's, and the entries of each second-level page that an entry before
	// the last names: regular ones (kind 2), and compressed ones (kind 3), whose low 24 bits count from the index
	// entry's function.
	void unwind_info()
	{
		const Range u = image_.unwind_info;
		if (u.size < 28 || file_.le(u.offset, 4) != 1) {
			return;
		}
		const std::uint64_t end = u.offset + u.size;
		const auto inside = [&](std::uint64_t at, std::uint64_t count) {
			return at >= u.offset && at <= end && count <= end - at;
		};
		Batch out(found_);
		TakenSlice taken(taken_, false);
		const std::uint64_t base = image_.base;
		const auto field = [&](std::uint64_t at) {
			if (inside(at, 4)) {
				absolute(file_, out, taken, at, 4, Kind::kUnwind, base);
			}
		};
		const std::uint64_t personalities = u.offset + file_.le(u.offset + 12, 4);
		for (std::uint64_t i = 0; i < file_.le(u.offset + 16, 4) && inside(personalities + (4 * i), 4); ++i) {
			field(personalities + (4 * i));
		}
		const std::uint64_t index = u.offset + file_.le(u.offset + 20, 4);
		const std::uint64_t entries = index <= end ? std::min(file_.le(u.offset + 24, 4), (end - index) / 12)
							   : 0;
		// Index entries may share a second-level page, so the pages give at most a quarter of the section's bytes
		// in entries in all.
		std::uint64_t left = u.size / 4;
		for (std::uint64_t i = 0; i < entries; ++i) {
			const std::uint64_t entry = index + (12 * i);
			const std::uint64_t function = base + file_.le(entry, 4);
			field(entry);
			const std::uint64_t page = u.offset + file_.le(entry + 4, 4);
			if (i + 1 == entries || file_.le(entry + 4, 4) == 0 || !inside(page, 8)) {
				continue;
			}
			const std::uint64_t kind = file_.le(page, 4);
			const std::uint64_t first = page + file_.le(page + 4, 2);
			const std::uint64_t count = file_.le(page + 6, 2);
			for (std::uint64_t k = 0; kind == 2 && k < count && inside(first + (8 * k), 8) && left != 0;
			     ++k) {
				--left;
				field(first + (8 * k));
			}
			for (std::uint64_t k = 0; kind == 3 && k < count && inside(first + (4 * k), 4) && left != 0;
			     ++k) {
				--left;
				const std::uint64_t at = first + (4 * k);
				const std::uint64_t value = file_.le(at, 4);
				const std::uint64_t target = function + (value & 0xFFFFFFU);
				if (is_target(image_, target)) {
					keep(out, taken,
					     {.location = at,
					      .target = target,
					      .bias = function,
					      .value = value,
					      .kind = Kind::kUnwind24,
					      .bits = 24});
				}
			}
		}
		if (entries != 0) {
			const std::uint64_t lsda = u.offset + file_.le(index + 8, 4);
			const std::uint64_t lsda_end = u.offset + file_.le(index + (12 * (entries - 1)) + 8, 4);
			for (std::uint64_t at = lsda; at < lsda_end && inside(at, 8); at += 8) {
				field(at);
				field(at + 4);
			}
		}
		out.flush();
	}

	// Aligned words of data of a pointer's size whose value is an address.
	void data_words()
	{
		const unsigned width = pointer_of(image_.format);
		const Kind kind = width == 8 ? Kind::kData64 : Kind::kData32;
		std::uint64_t target_lo = image_.target_lo;
		std::uint64_t target_span = image_.target_span;
		if (target_span == 0 && !image_.address_ranges.empty()) {
			std::uint64_t lo = std::numeric_limits<std::uint64_t>::max();
			std::uint64_t hi = 0;
			for (const Range &r : image_.address_ranges) {
				if (r.size == 0) {
					continue;
				}
				lo = std::min(lo, r.offset);
				hi = std::max(hi, r.offset + r.size);
			}
			if (hi > lo) {
				target_lo = lo;
				target_span = hi - lo;
			}
		}
		if (target_span == 0) {
			return;
		}
		for (const Section &s : image_.sections) {
			if (!s.allocated || s.code || s.size < width || s.name != SectionName::kOther) {
				continue;
			}
			const std::uint64_t first = (s.offset + width - 1) / width * width;
			const std::uint64_t end = s.offset + s.size;
			const auto count = static_cast<std::size_t>(end >= first ? (end - first) / width : 0);
			each_strided(count, first, width, width,
				     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
					     for (std::size_t i = from; i < to; ++i) {
						     const std::uint64_t at = first + (std::uint64_t{width} * i);
						     const std::uint64_t value = src.le(at, width);
						     if (value - target_lo < target_span && is_target(image_, value)) {
							     keep(out, taken,
								  {.location = at,
								   .target = value,
								   .value = value,
								   .width = static_cast<std::uint8_t>(width),
								   .kind = kind});
						     }
					     }
				     });
			if (file_.failed()) {
				return;
			}
		}
	}

	// A WebAssembly module: the indexes in its sections, function bodies and names, and the memory addresses in its
	// expressions and data. Returns false when the lists of bodies and segments need more than the budget.
	bool wasm_module()
	{
		std::vector<Range> bodies;
		if (!wasm_bodies(bodies)) {
			return false;
		}
		std::vector<Segment> segments;
		bool listed = true;
		// The other sections are read on this thread while the workers read the bodies, whose bytes they do not share.
		const auto others = [&] {
			Batch out(found_);
			TakenSlice taken(taken_, workers_ != nullptr, size_, 0);
			listed = wasm_sections(out, taken, segments);
			wasm_names(out, taken);
			out.flush();
		};
		if (file_.in_memory() && workers_ != nullptr && !bodies.empty()) {
			// Pieces of about as many bytes each: a module's bodies range from a few bytes to many KiB.
			const FileView view = file_.view(0, size_);
			const std::uint64_t total = bodies.back().offset + bodies.back().size - bodies.front().offset;
			const std::size_t want = pieces_wanted();
			const std::uint64_t grain = std::max<std::uint64_t>(kCodeGrain, total / want);
			std::array<std::size_t, kMaxPieces + 1> cuts{};
			std::size_t pieces = 0;
			for (std::size_t i = 1; i < bodies.size() && pieces + 1 < want; ++i) {
				if (bodies[i].offset - bodies[cuts[pieces]].offset >= grain) {
					cuts[++pieces] = i;
				}
			}
			cuts[++pieces] = bodies.size();
			run(
				pieces,
				[&](std::size_t k, Batch &out) {
					const Range &last = bodies[cuts[k + 1] - 1];
					TakenSlice taken(taken_, true, bodies[cuts[k]].offset, last.offset + last.size);
					for (std::size_t i = cuts[k]; i < cuts[k + 1]; ++i) {
						wasm_body(view, bodies[i], out, taken);
					}
				},
				others);
		} else {
			// A body's fields are words that may reach up to 7 bytes past its end.
			each(
				bodies.size(), [&](std::size_t i) { return bodies[i].offset; },
				[&](std::size_t i) { return std::min(size_, bodies[i].offset + bodies[i].size + 7); },
				[](std::size_t, const FileView &) { return true; },
				[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
					wasm_body(src, bodies[i], out, taken);
				});
			others();
		}
		if (!listed || file_.failed()) {
			return false;
		}
		each(
			segments.size(), [&](std::size_t i) { return segments[i].offset; },
			[&](std::size_t i) { return segments[i].offset + segments[i].size; },
			[](std::size_t, const FileView &) { return true; },
			[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
				const Segment &g = segments[i];
				for (std::uint64_t k = (4 - (g.address & 3U)) & 3U; k + 4 <= g.size; k += 4) {
					absolute(src, out, taken, g.offset + k, 4, Kind::kData32, 0);
				}
			});
		return !file_.failed();
	}

	// A DEX file: the indexes and offsets in its header, pools, class definitions and the items its map lists, and the
	// indexes in its code. Returns false when the list of code items needs more than the budget.
	bool dex_file()
	{
		std::vector<Range> items;
		{
			Batch out(found_);
			TakenSlice taken(taken_, false);
			for (std::uint64_t at = 0x34; at < 0x70; at += 8) {
				dex_index(file_, out, taken, dex::Space::kOffset, at, 4);
			}
			for (std::uint64_t i = 0; i < image_.dex.map.count; ++i) {
				dex_index(file_, out, taken, dex::Space::kOffset, image_.dex.map.offset + (12 * i) + 8,
					  4);
			}
			out.flush();
		}
		dex_pools();
		if (file_.failed()) {
			return false;
		}
		{
			Batch out(found_);
			TakenSlice taken(taken_, false);
			dex_tables(out, taken);
			const bool listed = dex_code_items(items);
			out.flush();
			if (!listed || file_.failed()) {
				return false;
			}
		}
		// An item's last fields are words that may reach up to 3 bytes past its end.
		each(
			items.size(), [&](std::size_t i) { return items[i].offset; },
			[&](std::size_t i) { return std::min(size_, items[i].offset + items[i].size + 3); },
			[](std::size_t, const FileView &) { return true; },
			[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
				dex_code(src, items[i], out, taken);
			});
		return !file_.failed();
	}

	// The .NET metadata of a PE image: the RVAs and entry point token of its CLI header, the heap offsets, indexes and
	// RVAs of its metadata tables, and the tokens of its methods' IL. Returns false when the list of method bodies
	// needs more than the budget.
	bool cil_metadata()
	{
		const CliMetadata &m = image_.cli;
		const std::uint64_t tokens = cil::base(cil::Space::kToken);
		std::vector<std::uint64_t> starts;
		{
			Batch out(found_);
			TakenSlice taken(taken_, false);
			const std::uint64_t header = m.header.offset;
			for (const std::uint64_t at : std::array<std::uint64_t, 5>{8, 24, 32, 48, 64}) {
				absolute(file_, out, taken, header + at, 4, Kind::kRva, 0);
			}
			cil_index(file_, out, taken, tokens, header + 20, 4);
			for (unsigned t = 0; t < cil::kTables; ++t) {
				if (!cil_rows(out, taken, t, starts)) {
					return false;
				}
			}
			out.flush();
			if (file_.failed()) {
				return false;
			}
		}
		std::vector<Range> bodies;
		if (!cil_bodies(starts, bodies)) {
			return false;
		}
		each(
			bodies.size(), [&](std::size_t i) { return bodies[i].offset; },
			[&](std::size_t i) { return bodies[i].offset + bodies[i].size; },
			[](std::size_t, const FileView &) { return true; },
			[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
				cil_body(src, bodies[i], out, taken);
			});
		return !file_.failed();
	}

private:
	// The bytes of an active data segment of memory 0 and the memory address it places them at.
	struct Segment {
		std::uint64_t offset = 0;
		std::uint64_t size = 0;
		std::uint64_t address = 0;
	};

	struct Cie {
		std::uint64_t offset = 0;
		std::uint8_t fde = 0;
		std::uint8_t lsda = 0xFF;
		bool augmented = false;
	};

	template<class T> bool reserve(std::vector<T> &out, std::uint64_t count, std::uint64_t units)
	{
		if (!budget_.take(count, units)) {
			return false;
		}
		out.reserve(static_cast<std::size_t>(count));
		return true;
	}

	bool fits(std::uint64_t offset, std::uint64_t count) const noexcept
	{
		return offset <= size_ && count <= size_ - offset;
	}

	std::size_t pieces_wanted() const noexcept
	{
		return workers_ == nullptr ? 1 : std::min<std::size_t>(kMaxPieces, std::size_t{8} * workers_->count());
	}

	// Runs piece(k, batch) for k from 0 to count - 1, on the workers when there are any, while the calling thread
	// does first().
	template<class Piece, class First> void run(std::size_t count, const Piece &piece, const First &first)
	{
		const auto one = [&](std::size_t k) {
			Batch out(found_);
			if (file_.guard_read([&] { piece(k, out); })) {
				out.flush();
			}
		};
		if (workers_ != nullptr) {
			workers_->run(count, one, first);
		} else {
			first();
			for (std::size_t k = 0; k < count; ++k) {
				one(k);
			}
		}
	}

	template<class Piece> void run(std::size_t count, const Piece &piece)
	{
		run(count, piece, [] {});
	}

	// Reads up to most bytes from offset ahead of the view() that wants them, when the workers' pieces can run
	// meanwhile.
	void read_ahead(std::uint64_t offset, std::uint64_t most) noexcept
	{
		if (workers_ != nullptr) {
			file_.read_ahead(offset, most);
		}
	}

	// Items first to last - 1, and the bytes from the first's lo to their highest hi.
	struct Run {
		std::size_t last = 0;
		std::uint64_t bytes = 0;
	};

	// The items from first on that one view holds: lo not going down, hi within the view's bytes from lo(first) and,
	// when the file is read through the window, no item beginning more than kGap bytes after the end of those before.
	template<class Lo, class Hi>
	Run run_of(std::size_t first, std::size_t count, const Lo &lo, const Hi &hi) const noexcept
	{
		const std::uint64_t room = file_.view_size();
		const std::uint64_t gap = file_.in_memory() ? kNowhere : kGap;
		const std::uint64_t begin = lo(first);
		std::uint64_t end = hi(first);
		if (end - begin > room) {
			return {.last = first};
		}
		std::size_t last = first + 1;
		for (; last < count; ++last) {
			const std::uint64_t at = lo(last);
			if (at < lo(last - 1) || hi(last) - begin > room || (at > end && at - end > gap)) {
				break;
			}
			end = std::max(end, hi(last));
		}
		return {.last = last, .bytes = end - begin};
	}

	// Calls each(i) for i from 0 to count - 1, on the workers when there are many.
	template<class Each> void for_all(std::size_t count, const Each &each)
	{
		const std::size_t pieces = std::min(pieces_wanted(), (count / kItemGrain) + 1);
		run(pieces, [&](std::size_t k, Batch &) {
			for (std::size_t i = k * count / pieces; i < (k + 1) * count / pieces; ++i) {
				each(i);
			}
		});
	}

	// Finds the fields of items 0 to count - 1. Item i reads only the bytes from lo(i) to hi(i). A view holds a run
	// of items (run_of); it is cut into pieces that run at once, each beginning at an item for which split(i, view)
	// holds, a fresh copy of split being called for each item after the first of a view, in order. An item that fits
	// no view is read through the file on its own.
	template<class Lo, class Hi, class Split, class Item>
	void each(std::size_t count, const Lo &lo, const Hi &hi, const Split &split, const Item &item)
	{
		std::array<std::size_t, kMaxPieces + 1> cuts{};
		const std::size_t want = pieces_wanted();
		std::optional<Run> next;
		for (std::size_t first = 0; first < count;) {
			const Run here = next ? *next : run_of(first, count, lo, hi);
			next.reset();
			const std::size_t last = here.last;
			if (last == first) {
				Batch out(found_);
				TakenSlice taken(taken_, false);
				item(file_, first, out, taken);
				out.flush();
				if (file_.failed()) {
					return;
				}
				++first;
				continue;
			}
			FileView view = file_.view(lo(first), here.bytes);
			if (view.end() - lo(first) < here.bytes) {
				// The view came from a read ahead for another view.
				view = file_.view(lo(first), here.bytes);
			}
			const std::size_t grain = std::max(kItemGrain, ((last - first) / want) + 1);
			Split starts = split;
			std::size_t pieces = 0;
			cuts[0] = first;
			if (!file_.guard_read([&] {
				    for (std::size_t i = first + 1; i < last; ++i) {
					    if (starts(i, view) && i - cuts[pieces] >= grain && pieces + 1 < want) {
						    cuts[++pieces] = i;
					    }
				    }
			    })) {
				return;
			}
			cuts[++pieces] = last;
			run(
				pieces,
				[&](std::size_t k, Batch &out) {
					const std::uint64_t slice_lo = lo(cuts[k]);
					const std::uint64_t slice_hi = k + 1 < pieces ? lo(cuts[k + 1]) : size_;
					TakenSlice taken(taken_, workers_ != nullptr, slice_lo, slice_hi);
					for (std::size_t i = cuts[k]; i < cuts[k + 1]; ++i) {
						item(view, i, out, taken);
					}
				},
				[&] {
					if (last < count) {
						next = run_of(last, count, lo, hi);
						if (next->last != last) {
							read_ahead(lo(last), next->bytes);
						}
					}
				});
			if (file_.failed()) {
				return;
			}
			first = last;
		}
	}

	// Fast O(1)-partition version of each() for uniform non-overlapping strided tables: item i reads
	// [base + stride * i, base + stride * i + width).
	template<class RangeItem>
	void each_strided(std::size_t count, std::uint64_t base, std::uint64_t stride, std::uint64_t width,
			  const RangeItem &range_item)
	{
		if (count == 0) {
			return;
		}
		const std::uint64_t room = file_.view_size();
		if (room < width) {
			Batch out(found_);
			TakenSlice taken(taken_, false);
			range_item(file_, 0, count, out, taken);
			out.flush();
			return;
		}
		const std::uint64_t fit = ((room - width) / stride) + 1;
		const std::size_t want = pieces_wanted();
		std::array<std::size_t, kMaxPieces + 1> cuts{};
		for (std::size_t first = 0; first < count;) {
			const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(count - first, fit));
			const std::size_t last = first + take;
			const std::uint64_t begin = base + (stride * first);
			const std::uint64_t bytes = (stride * (take - 1)) + width;
			FileView view = file_.view(begin, bytes);
			if (view.end() - begin < bytes) {
				view = file_.view(begin, bytes);
			}
			const std::size_t pieces = std::min(want, std::max<std::size_t>(1, take / kItemGrain));
			for (std::size_t k = 0; k <= pieces; ++k) {
				cuts[k] = first + (k * take / pieces);
			}
			run(
				pieces,
				[&](std::size_t k, Batch &out) {
					const std::uint64_t slice_lo = base + (stride * cuts[k]);
					const std::uint64_t slice_hi = k + 1 < pieces ? base + (stride * cuts[k + 1])
										      : size_;
					TakenSlice taken(taken_, workers_ != nullptr, slice_lo, slice_hi);
					range_item(view, cuts[k], cuts[k + 1], out, taken);
				},
				[&] {
					if (last < count) {
						const auto next_take = static_cast<std::size_t>(
							std::min<std::uint64_t>(count - last, fit));
						read_ahead(base + (stride * last), (stride * (next_take - 1)) + width);
					}
				});
			if (file_.failed()) {
				return;
			}
			first = last;
		}
	}

	void relocated(std::uint64_t bias)
	{
		const std::span<const std::uint64_t> places = image_.relocated;
		if (places.empty()) {
			return;
		}
		const unsigned width = pointer_of(image_.format);
		const Kind kind = width == 8 ? Kind::kAbs64 : Kind::kAbs32;
		if (file_.in_memory()) {
			const FileView view = file_.view(0, size_);
			const std::size_t n = places.size();
			const std::size_t want = std::min(pieces_wanted(), std::max<std::size_t>(1, n / kItemGrain));
			std::array<std::size_t, kMaxPieces + 1> cuts{};
			std::size_t pieces = 0;
			cuts[0] = 0;
			for (std::size_t p = 1; p < want; ++p) {
				std::size_t cut = p * n / want;
				if (cut <= cuts[pieces]) {
					continue;
				}
				while (cut < n && places[cut] - places[cut - 1] < width) {
					++cut;
				}
				if (cut < n) {
					cuts[++pieces] = cut;
				}
			}
			cuts[++pieces] = n;
			run(pieces, [&](std::size_t k, Batch &out) {
				const std::uint64_t slice_lo = places[cuts[k]];
				const std::uint64_t slice_hi = k + 1 < pieces ? places[cuts[k + 1]] : size_;
				TakenSlice taken(taken_, workers_ != nullptr, slice_lo, slice_hi);
				for (std::size_t i = cuts[k]; i < cuts[k + 1]; ++i) {
					absolute(view, out, taken, places[i], width, kind, bias);
				}
			});
			return;
		}
		each(
			places.size(), [&](std::size_t i) { return places[i]; },
			[&](std::size_t i) { return places[i] + width; },
			[&](std::size_t i, const FileView &) { return places[i] - places[i - 1] >= width; },
			[&](auto &src, std::size_t i, Batch &out, TakenSlice &taken) {
				absolute(src, out, taken, places[i], width, kind, bias);
			});
	}

	// Calls record(offset, body, next, id) for each CIE and FDE of .eh_frame, as far as it is well formed.
	template<class Record> void for_each_record(const Record &record)
	{
		const Range eh = image_.eh_frame;
		std::uint64_t o = eh.offset;
		const std::uint64_t end = eh.offset + eh.size;
		while (o + 8 <= end) {
			const std::uint64_t length = file_.le(o, 4);
			if (length == 0 || length == 0xFFFFFFFF || length > end - o - 4) {
				break;
			}
			const std::uint64_t body = o + 4;
			const std::uint64_t next = body + length;
			const std::uint64_t id = file_.le(body, 4);
			if (id == 0 || id <= body - eh.offset) {
				record(o, body, next, id);
			}
			o = next;
		}
	}

	template<class Src>
	void fde(Src &src, std::span<const Cie> cies, std::uint64_t body, std::uint64_t next, std::uint64_t id,
		 bool direct_addr, std::uint64_t eh_bias, const Cie *&last_cie, Batch &out, TakenSlice &taken,
		 Gather &starts)
	{
		if (id == 0 || id > body - image_.eh_frame.offset) {
			return;
		}
		const auto addr_at = [&](std::uint64_t loc) noexcept -> std::optional<std::uint64_t> {
			return direct_addr ? std::optional<std::uint64_t>(loc + eh_bias) : to_address(image_, loc);
		};
		pc_relative_at(src, out, taken, body, addr_at(body), Kind::kEhFrame, true);
		const std::uint64_t cie_at = body - id;
		const Cie *c = last_cie != nullptr && last_cie->offset == cie_at ? last_cie : nullptr;
		if (c == nullptr) {
			const auto it = std::ranges::lower_bound(cies, cie_at, {}, &Cie::offset);
			if (it != cies.end() && it->offset == cie_at) {
				c = &*it;
				last_cie = c;
			}
		}
		if (c == nullptr || c->fde != kPcRelSdata4 || body + 12 > next) {
			return;
		}
		const std::optional<std::uint64_t> pc_addr = addr_at(body + 4);
		if (pc_addr) {
			starts.add(*pc_addr + static_cast<std::uint64_t>(sign_extend32(src.le(body + 4, 4))));
		}
		pc_relative_at(src, out, taken, body + 4, pc_addr, Kind::kEhFrame, false);
		const std::uint64_t p = skip_leb(src, body + 12, next);
		if (c->augmented && p + 4 <= next && src.le(p, 4) != 0) {
			if (c->lsda == kPcRelSdata4) {
				pc_relative_at(src, out, taken, p, addr_at(p), Kind::kEhFrame, false);
			} else if (c->lsda == kUdata4) {
				absolute(src, out, taken, p, 4, Kind::kEhFrame, 0);
			}
		}
	}

	// Where an ARM64 .xdata record at o, whose first 4 bytes lie inside the file, has its exception handler's two
	// fields, when it has a handler.
	template<class Src> std::optional<std::uint64_t> xdata_handler(Src &src, std::uint64_t o) const noexcept
	{
		const std::uint64_t header = src.le(o, 4);
		std::uint64_t epilogs = (header >> 22U) & 31U;
		std::uint64_t codes = (header >> 27U) & 31U;
		std::uint64_t after = o + 4;
		if (epilogs == 0 && codes == 0) {
			if (!fits(o, 8)) {
				return std::nullopt;
			}
			const std::uint64_t extended = src.le(o + 4, 4);
			epilogs = extended & 0xFFFFU;
			codes = (extended >> 16U) & 0xFFU;
			after += 4;
		}
		if ((header & (std::uint64_t{1} << 20U)) == 0) {
			return std::nullopt;
		}
		const std::uint64_t scopes = (header & (std::uint64_t{1} << 21U)) != 0 ? 0 : epilogs;
		return after + (4 * scopes) + (4 * codes);
	}

	// A symbol's value of width bytes, anchor 0, with a check of the 4 bytes before it and of its size.
	template<class Src>
	void symbol(Src &src, Batch &out, TakenSlice &taken, std::uint64_t location, unsigned width, std::uint64_t size)
	{
		const std::uint64_t value = src.le(location, width);
		if (is_target(image_, value)) {
			keep(out, taken,
			     {.location = location,
			      .target = value,
			      .value = value,
			      .width = static_cast<std::uint8_t>(width),
			      .kind = Kind::kSymbol,
			      .pair = symbol_check(src.le(location - 4, 4), size)});
		}
	}

	static void keep(Batch &out, TakenSlice &taken, const Reference &r)
	{
		if (!taken.claim(r.location, field_bytes(r.kind, r.width, r.bits))) {
			return;
		}
		out.add(r);
	}

	template<class Src>
	void absolute(Src &src, Batch &out, TakenSlice &taken, std::uint64_t location, unsigned width, Kind kind,
		      std::uint64_t bias)
	{
		if (!fits(location, width)) {
			return;
		}
		const std::uint64_t value = src.le(location, width);
		const std::uint64_t target = value + bias;
		if (is_target(image_, target)) {
			keep(out, taken,
			     {.location = location,
			      .target = target,
			      .bias = bias,
			      .value = value,
			      .width = static_cast<std::uint8_t>(width),
			      .kind = kind});
		}
	}

	// An ARM prel31 word: its low 31 bits, sign-extended, from its own address; bit 31 stays as it is.
	template<class Src> void prel31(Src &src, Batch &out, TakenSlice &taken, std::uint64_t location)
	{
		const std::optional<std::uint64_t> address = to_address(image_, location);
		if (!address || !fits(location, 4)) {
			return;
		}
		const std::uint64_t value = src.le(location, 4);
		const std::uint64_t target = *address + static_cast<std::uint64_t>(sign_extend31(value));
		if (is_target(image_, target)) {
			keep(out, taken,
			     {.location = location,
			      .target = target,
			      .value = value,
			      .kind = Kind::kPrel31,
			      .pc_relative = true,
			      .bits = 31});
		}
	}

	// A pc-relative sdata4 field: target = its own address + value.
	template<class Src>
	void pc_relative_at(Src &src, Batch &out, TakenSlice &taken, std::uint64_t location,
			    std::optional<std::uint64_t> address, Kind kind, bool negated)
	{
		if (!address || !fits(location, 4)) {
			return;
		}
		const std::uint64_t value = src.le(location, 4);
		const std::int64_t offset = sign_extend32(value);
		const std::uint64_t target = *address + static_cast<std::uint64_t>(negated ? -offset : offset);
		if (is_target(image_, target)) {
			keep(out, taken,
			     {.location = location,
			      .target = target,
			      .value = value,
			      .kind = kind,
			      .pc_relative = true,
			      .negated = negated});
		}
	}

	template<class Src>
	void pc_relative(Src &src, Batch &out, TakenSlice &taken, std::uint64_t location, Kind kind, bool negated)
	{
		pc_relative_at(src, out, taken, location, to_address(image_, location), kind, negated);
	}

	bool code_target(std::uint64_t target) const noexcept
	{
		return container_of(image_.format) == Container::kPe ? target < image_.image_size
								     : is_target(image_, target);
	}

	// Whether a pc-relative field of an instruction in section s may be kept: its offset maps back to no address or
	// to the one the sweep gives it, as it does unless sections share file bytes. Predicting old' anchors it at the
	// address its offset maps back to, so a field kept elsewhere would change under an empty map.
	bool own_address(const Section &s, std::uint64_t location) const noexcept
	{
		if (!image_.shared_bytes) {
			return true;
		}
		const std::optional<std::uint64_t> at = to_address(image_, location);
		return !at || *at == s.address + (location - s.offset);
	}

	bool function_starts(std::vector<std::uint64_t> &starts)
	{
		const std::uint64_t entries = image_.pdata.size / 12;
		if (!reserve(starts, entries + fde_starts_.size(), TableBudget::kEntry)) {
			return false;
		}
		const auto pdata_starts = static_cast<std::size_t>(entries);
		starts.resize(pdata_starts + fde_starts_.size());
		const std::uint64_t pdata = image_.pdata.offset;
		each_strided(pdata_starts, pdata, 12, 4,
			     [&](auto &src, std::size_t from, std::size_t to, Batch &, TakenSlice &) {
				     for (std::size_t e = from; e < to; ++e) {
					     starts[e] = to_offset(image_, src.le(pdata + (std::uint64_t{12} * e), 4))
								 .value_or(kNowhere);
				     }
			     });
		if (file_.failed()) {
			return false;
		}
		for_all(fde_starts_.size(), [&](std::size_t i) {
			starts[pdata_starts + i] = to_offset(image_, fde_starts_[i]).value_or(kNowhere);
		});
		// A PE file's exception directory is sorted by start, so its starts usually come in order already.
		if (!std::ranges::is_sorted(starts)) {
			sort_on(workers_, std::span(starts), [](std::uint64_t v) { return v; }, kSortGrain);
		}
		const auto [first, last] = std::ranges::unique(starts);
		starts.erase(first, last);
		if (!starts.empty() && starts.back() == kNowhere) {
			starts.pop_back();
		}
		return true;
	}

	// Sweeps from pos to the earlier of the section's end and where an instruction could run past the view, and
	// returns where it stopped, while the next view is read: within kMaxRead bytes of this one's end, or the code
	// section after, if any, when this one reaches the section's end. The sweep restarts at every function start, so
	// the code between two of them is a piece of its own; a long run without one is cut at guesses.
	template<bool Mode32>
	std::uint64_t sweep(const FileView &view, const Section &s, std::span<const std::uint64_t> starts,
			    std::uint64_t pos, const Section *after)
	{
		const std::uint64_t stop = std::min(s.offset + s.size, view.end());
		const std::size_t want = pieces_wanted();
		const std::uint64_t grain = std::max<std::uint64_t>(kCodeGrain, ((stop - pos) / want) + 1);
		std::array<Cut, kMaxPieces + 1> cuts{};
		std::size_t pieces = 0;
		cuts[0].at = pos;
		cuts[0].from = pos;
		bool guessed = false;
		for (std::uint64_t aim = pos + grain; aim < stop && pieces + 1 < want; aim += grain) {
			const auto start = std::ranges::lower_bound(starts, aim);
			Cut cut{.at = aim, .from = aim, .guessed = true};
			if (start != starts.end() && *start < stop && *start - aim < grain / 2) {
				cut = {.at = *start, .from = *start};
			}
			if (cut.at < cuts[pieces].at + kMeet ||
			    (cut.guessed && cut.at + kMeet + ExeFile::kMaxRead > stop)) {
				continue;
			}
			guessed = guessed || cut.guessed;
			cuts[++pieces] = cut;
		}
		++pieces;
		cuts[pieces].at = stop;
		if (guessed) {
			const std::span<Cut> cut_span = std::span(cuts).first(pieces + 1);
			if (!prove_guessed<Mode32>(view, starts, stop, cut_span)) {
				meet<Mode32>(view, s, starts, cut_span);
			}
			if (file_.failed()) {
				return stop;
			}
		}
		std::uint64_t reached = pos;
		const bool fixed_address = image_.fixed_address;
		run(
			pieces,
			[&](std::size_t k, Batch &out) {
				if (!cuts[k].valid) {
					return;
				}
				std::size_t next = k + 1;
				while (next < pieces && !cuts[next].valid) {
					++next;
				}
				const std::uint64_t until = next < pieces ? cuts[next].from : stop;
				TakenSlice taken(taken_, workers_ != nullptr, cuts[k].from, until);
				std::uint64_t end = 0;
				if (fixed_address) {
					end = walk<Mode32>(view, s, starts, cuts[k].from, until,
							   [&](std::uint64_t at, const Instruction &insn) {
								   instruction<true>(view, s, at, insn, out, taken);
							   });
				} else {
					end = walk<Mode32>(view, s, starts, cuts[k].from, until,
							   [&](std::uint64_t at, const Instruction &insn) {
								   instruction<false>(view, s, at, insn, out, taken);
							   });
				}
				if (next == pieces) {
					reached = end;
				}
			},
			[&] {
				if (stop < s.offset + s.size) {
					const std::uint64_t ahead = stop - ExeFile::kMaxRead;
					read_ahead(ahead, s.offset + s.size - ahead);
				} else if (after != nullptr) {
					read_ahead(after->offset, after->size);
				}
			});
		return reached;
	}

	// Proves each guessed cut's exact landing offset in O(kMeet) bytes by checking all 15 possible alignments
	// entering [cut.at - kMeet, cut.at). If every alignment converges to the same offset >= cut.at, no serial
	// sweep from earlier in the section can land elsewhere, so full-piece meet() is skipped for that cut.
	// Returns true when every guessed cut was proven.
	template<bool Mode32>
	bool prove_guessed(const FileView &view, std::span<const std::uint64_t> starts, std::uint64_t stop,
			   std::span<Cut> cuts)
	{
		const std::size_t pieces = cuts.size() - 1;
		const std::byte *base = view.data();
		const std::uint64_t view_begin = view.begin();
		const auto try_one = [&](std::size_t k) {
			Cut &cut = cuts[k];
			if (k == 0 || !cut.guessed) {
				return;
			}
			const std::uint64_t target = cut.at;
			if (target < cuts[k - 1].at + kMeet || target + ExeFile::kMaxRead > stop ||
			    target + ExeFile::kMaxRead > view.end()) {
				return;
			}
			const std::uint64_t start = target - kMeet;
			const auto st = std::ranges::lower_bound(starts, start);
			if (st != starts.end() && *st < target + ExeFile::kMaxRead) {
				return;
			}
			file_.guard_read([&] {
				const auto step_from = [&](std::uint64_t p) noexcept {
					const std::uint8_t len = decode_fast<Mode32>(base + (p - view_begin)).length;
					return p + (len != 0 ? len : std::uint8_t{1});
				};
				std::array<std::uint8_t, kMeet> seen{};
				std::uint64_t p = start;
				while (p < target) {
					seen[static_cast<std::size_t>(p - start)] = 1;
					p = step_from(p);
				}
				const std::uint64_t land = p;
				for (std::uint64_t d = 1; d < ExeFile::kMaxRead; ++d) {
					std::uint64_t q = start + d;
					while (q < target && seen[static_cast<std::size_t>(q - start)] == 0) {
						q = step_from(q);
					}
					if (q >= target && q != land) {
						return;
					}
					for (std::uint64_t m = start + d; m < q; m = step_from(m)) {
						seen[static_cast<std::size_t>(m - start)] = 1;
					}
				}
				cut.from = land;
				cut.valid = true;
				cut.guessed = false;
			});
		};
		if (workers_ != nullptr) {
			workers_->run(pieces, try_one);
		} else {
			for (std::size_t k = 1; k < pieces; ++k) {
				try_one(k);
			}
		}
		if (file_.failed()) {
			return true;
		}
		for (std::size_t k = 1; k < pieces; ++k) {
			if (cuts[k].guessed) {
				return false;
			}
		}
		return true;
	}

	// Sweeps each piece that begins at a guess, or is followed by one, far enough to find where the sweeps meet,
	// then sets each cut's from, or clears valid when the sweep before it is unknown or does not meet the guess.
	template<bool Mode32>
	void meet(const FileView &view, const Section &s, std::span<const std::uint64_t> starts, std::span<Cut> cuts)
	{
		const std::size_t pieces = cuts.size() - 1;
		const auto sweep_near = [&](std::size_t k) {
			Cut &cut = cuts[k];
			const bool tail = k + 1 < pieces && cuts[k + 1].guessed;
			if (!cut.guessed && !tail) {
				return;
			}
			const std::uint64_t next = cuts[k + 1].at;
			file_.guard_read([&] {
				walk<Mode32>(view, s, starts, cut.from, tail ? next + kMeet : cut.at + kMeet,
					     [&](std::uint64_t at, const Instruction &) {
						     if (cut.guessed && at - cut.at < kMeet) {
							     mark(cut.head, at - cut.at);
						     }
						     if (tail && at >= next && at - next < kMeet) {
							     mark(cut.tail, at - next);
						     }
					     });
			});
		};
		if (workers_ != nullptr) {
			workers_->run(pieces, sweep_near);
		} else {
			for (std::size_t k = 0; k < pieces; ++k) {
				sweep_near(k);
			}
		}
		if (file_.failed()) {
			return;
		}
		for (std::size_t k = 1; k < pieces; ++k) {
			Cut &cut = cuts[k];
			if (!cut.guessed) {
				continue;
			}
			cut.valid = false;
			for (std::size_t w = 0; cuts[k - 1].valid && w < cut.head.size(); ++w) {
				if (const std::uint64_t both = cuts[k - 1].tail[w] & cut.head[w]; both != 0) {
					cut.from =
						cut.at + (64 * w) + static_cast<std::uint64_t>(std::countr_zero(both));
					cut.valid = true;
					break;
				}
			}
		}
	}

	// Calls each(offset, instruction) for the instructions of the sweep from pos while it is before until, and
	// returns where it stopped: at until, or where the next instruction could run past the view.
	template<bool Mode32, class Each>
	std::uint64_t walk(const FileView &view, const Section &s, std::span<const std::uint64_t> starts,
			   std::uint64_t pos, std::uint64_t until, const Each &each) const
	{
		const std::uint64_t end = s.offset + s.size;
		const std::uint64_t view_begin = view.begin();
		const std::uint64_t view_end = view.end();
		const std::uint64_t view_safe = view_end >= ExeFile::kMaxRead ? view_end - ExeFile::kMaxRead + 1 : 0;
		const std::byte *base = view.data();
		auto next = std::ranges::upper_bound(starts, pos);
		while (pos < until) {
			while (next != starts.end() && *next <= pos) {
				++next;
			}
			const std::uint64_t limit = next != starts.end() ? std::min(end, *next) : end;
			const std::uint64_t fast_end = std::min({until, limit, view_safe});
			while (pos < fast_end) {
				const Instruction insn = decode_fast<Mode32>(base + (pos - view_begin));
				if (insn.length == 0) {
					++pos;
					continue;
				}
				if (pos + insn.length > limit) [[unlikely]] {
					break;
				}
				each(pos, insn);
				pos += insn.length;
			}
			if (pos >= until) {
				break;
			}
			if (pos >= limit) {
				continue;
			}
			const auto count =
				static_cast<std::size_t>(std::min<std::uint64_t>(limit - pos, ExeFile::kMaxRead));
			if (!view.holds(pos, count)) {
				break;
			}
			const Instruction insn = Mode32 ? decode_instruction32(view.bytes(pos, count))
							: decode_instruction(view.bytes(pos, count));
			if (insn.length == 0) {
				++pos;
				continue;
			}
			each(pos, insn);
			pos += insn.length;
		}
		return pos;
	}

	template<bool FixedAddress>
	void instruction(const FileView &view, const Section &s, std::uint64_t pos, const Instruction &insn, Batch &out,
			 TakenSlice &taken)
	{
		if (insn.field != 0) {
			const std::uint64_t address = s.address + (pos - s.offset);
			const std::uint64_t value = view.le(pos + insn.field, 4);
			const std::uint64_t target =
				address + insn.length + static_cast<std::uint64_t>(sign_extend32(value));
			if (code_target(target) && own_address(s, pos + insn.field)) {
				keep(out, taken,
				     {.location = pos + insn.field,
				      .target = target,
				      .value = value,
				      .pc_offset = static_cast<std::uint8_t>(insn.length - insn.field),
				      .kind = insn.branch ? Kind::kRel32 : Kind::kRip32,
				      .pc_relative = true});
			}
		}
		if constexpr (FixedAddress) {
			if (insn.immediate_size == 4) {
				absolute(view, out, taken, pos + insn.immediate, 4, Kind::kAbs32, 0);
			}
			if (insn.displacement32 != 0) {
				absolute(view, out, taken, pos + insn.displacement32, 4, Kind::kAbs32, 0);
			}
		} else if (image_.got != 0) {
			got_relative(view, s, pos, insn, out, taken);
		}
	}

	// In 32-bit x86 position-independent code, a disp32 that names an address when added to the GOT's, and the imm32
	// of an ADD to a register (81 /0, mod 3) that makes the GOT's address from the instruction's own address, or from
	// the one before it, where a POP took that address from a CALL.
	void got_relative(const FileView &view, const Section &s, std::uint64_t pos, const Instruction &insn,
			  Batch &out, TakenSlice &taken)
	{
		const std::uint64_t got = image_.got;
		if (insn.displacement32 != 0) {
			const std::uint64_t at = pos + insn.displacement32;
			const std::uint64_t value = view.le(at, 4);
			const std::uint64_t target = got + static_cast<std::uint64_t>(sign_extend32(value));
			if (is_target(image_, target)) {
				keep(out, taken,
				     {.location = at,
				      .target = target,
				      .bias = got,
				      .value = value,
				      .kind = Kind::kGotOff});
			}
		}
		if (insn.immediate_size == 4 && view.at(pos) == std::byte{0x81} &&
		    (std::to_integer<unsigned>(view.at(pos + 1)) & 0xF8U) == 0xC0U) {
			const std::uint64_t at = pos + insn.immediate;
			const std::uint64_t value = view.le(at, 4);
			const std::uint64_t address = s.address + (pos - s.offset);
			for (const std::uint64_t anchor : {address, address - 1}) {
				if (anchor + static_cast<std::uint64_t>(sign_extend32(value)) == got) {
					keep(out, taken,
					     {.location = at,
					      .target = got,
					      .bias = anchor,
					      .value = value,
					      .kind = Kind::kGotPc});
					break;
				}
			}
		}
	}

	// The ARM64 words of section s from warm up to until: from on, it keeps the fields; before, it only follows which
	// registers hold an ADRP's page. A register holds one from the ADRP that writes it until an instruction writes it
	// again, a B or BL ends every one, or it is kPairWindow instructions old. An ADD (immediate) or a load or store
	// (unsigned offset) based on a register that holds a page names the page plus its offset; the ADRP is kept with
	// the first one that does.
	template<class Src>
	void arm64_piece(Src &src, const Section &s, std::uint64_t warm, std::uint64_t from, std::uint64_t until,
			 Batch &out, TakenSlice &taken)
	{
		struct Held {
			std::uint64_t at = 0;
			std::uint64_t page = 0;
			std::uint32_t word = 0;
			bool kept = false;
		};
		std::array<Held, 32> held{};
		std::uint32_t live = 0;
		const auto forget = [&](unsigned r) {
			live &= ~(std::uint32_t{1} << r);
		};
		for (std::uint64_t o = warm; o < until; o += 4) {
			const auto w = static_cast<std::uint32_t>(src.le(o, 4));
			const std::uint64_t address = s.address + (o - s.offset);
			const bool keeping = o >= from;
			const auto field = [&](Kind kind) {
				if (!keeping) {
					return;
				}
				const std::uint64_t target = arm64::target_of(kind, w, address);
				if (code_target(target) && own_address(s, o)) {
					keep(out, taken,
					     {.location = o,
					      .target = target,
					      .value = w,
					      .kind = kind,
					      .pc_relative = true});
				}
			};
			if (arm64::is_branch26(w)) {
				field(Kind::kBranch26);
				live = 0;
			} else if (arm64::is_adrp(w)) {
				const unsigned r = arm64::rd(w);
				if (r != 31) {
					held.at(r) = {.at = o,
						      .page = arm64::target_of(Kind::kAdrp, w, address),
						      .word = w};
					live |= std::uint32_t{1} << r;
				}
			} else if (arm64::is_add_low12(w) || arm64::is_load_low12(w)) {
				const Kind kind = arm64::is_add_low12(w) ? Kind::kAddLow12 : Kind::kLoadLow12;
				const unsigned base = arm64::rn(w);
				Held &h = held.at(base);
				const std::uint64_t low = arm64::target_of(kind, w, address);
				if ((live & (std::uint32_t{1} << base)) != 0 && o - h.at <= kPairReach &&
				    low <= 0xFFF) {
					const std::uint64_t target = h.page + low;
					if (code_target(target)) {
						if (keeping) {
							if (!h.kept && own_address(s, h.at)) {
								keep(out, taken,
								     {.location = h.at,
								      .target = target,
								      .value = h.word,
								      .kind = Kind::kAdrp,
								      .pc_relative = true});
							}
							keep(out, taken,
							     {.location = o,
							      .target = target,
							      .value = w,
							      .kind = kind,
							      .pair = static_cast<std::int16_t>(
								      -static_cast<std::int64_t>((o - h.at) / 4))});
						}
						h.kept = true;
					}
				}
				if (kind == Kind::kAddLow12 || arm64::loads_general(w)) {
					forget(arm64::rd(w));
				}
			} else if (arm64::is_branch19(w)) {
				field(Kind::kBranch19);
				if (arm64::is_literal_load(w) && (w & 0x04000000U) == 0) {
					forget(arm64::rd(w));
				}
			} else if (arm64::is_branch14(w)) {
				field(Kind::kBranch14);
			} else if (arm64::is_adr(w)) {
				field(Kind::kAdr);
				forget(arm64::rd(w));
			} else {
				forget(arm64::rd(w));
			}
		}
	}

	// The LEB128 number n at location, of at most 8 bytes, as an index of space or a memory address: a field when it
	// is a target, in a word of 4 bytes, or 8 for a number of more than 4, that lies inside the file.
	template<class Src>
	void leb_field(Src &src, Batch &out, TakenSlice &taken, wasm::Space space, std::uint64_t location,
		       const leb::Number &n, bool is_signed)
	{
		const unsigned width = n.bytes <= 4 ? 4 : 8;
		if (n.bytes > 8 || (n.value >> kSpaceShift) != 0 || !fits(location, width)) {
			return;
		}
		const std::uint64_t bias = wasm::base(space);
		const std::uint64_t target = bias + n.value;
		if (!is_target(image_, target) || !taken.claim(location, n.bytes)) {
			return;
		}
		out.add({.location = location,
			 .target = target,
			 .bias = bias,
			 .value = src.le(location, width),
			 .width = static_cast<std::uint8_t>(width),
			 .kind = is_signed ? Kind::kSleb : Kind::kLeb,
			 .bits = static_cast<std::uint8_t>(8 * n.bytes)});
	}

	// The function bodies of a WebAssembly module's code section, as far as their sizes lie inside it.
	bool wasm_bodies(std::vector<Range> &bodies)
	{
		const Range code = image_.wasm.code;
		const std::uint64_t end = code.offset + code.size;
		std::uint64_t p = code.offset;
		const std::optional<leb::Number> count = code.size != 0 ? leb::read_unsigned(file_, p, end, 5)
									: std::nullopt;
		p += count ? count->bytes : 0;
		for (std::uint64_t i = 0; count && i < count->value; ++i) {
			const std::optional<leb::Number> size = leb::read_unsigned(file_, p, end, 5);
			if (!size || size->value > end - p - size->bytes) {
				break;
			}
			if (!budget_.take(1, TableBudget::kRange)) {
				return false;
			}
			p += size->bytes;
			bodies.push_back({.offset = p, .size = size->value});
			p += size->value;
		}
		return true;
	}

	// The sections of a WebAssembly module other than its code and names, and the list of the active segments of
	// memory 0 placed by an i32.const. A section's reading ends where it stops making sense.
	bool wasm_sections(Batch &out, TakenSlice &taken, std::vector<Segment> &segments)
	{
		const WasmModule &m = image_.wasm;
		std::uint64_t p = 0;
		std::uint64_t end = 0;
		bool ok = true;
		const auto field = [&](wasm::Space space, std::uint64_t at, const leb::Number &n, bool is_signed) {
			leb_field(file_, out, taken, space, at, n, is_signed);
		};
		const auto u = [&](unsigned most) -> std::uint64_t {
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, end, most)
								: std::nullopt;
			if (!n) {
				ok = false;
				return 0;
			}
			p += n->bytes;
			return n->value;
		};
		const auto byte = [&]() -> unsigned {
			if (!ok || p == end) {
				ok = false;
				return 0;
			}
			return std::to_integer<unsigned>(file_.at(p++));
		};
		const auto skip = [&](std::uint64_t bytes) {
			if (!ok || end - p < bytes) {
				ok = false;
				return;
			}
			p += bytes;
		};
		const auto index = [&](wasm::Space space) {
			const std::uint64_t at = p;
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, end, 5) : std::nullopt;
			if (!n) {
				ok = false;
				return;
			}
			p += n->bytes;
			field(space, at, *n, false);
		};
		const auto value_type = [&] {
			const unsigned b = byte();
			if ((b == 0x63 || b == 0x64) && ok) {
				const std::optional<leb::Number> heap = leb::read_signed(file_, p, end, 5);
				ok = heap.has_value();
				p += heap ? heap->bytes : 0;
			}
		};
		const auto limits = [&] {
			const unsigned flags = byte();
			const unsigned most = (flags & 4U) != 0 ? 10 : 5;
			u(most);
			if ((flags & 1U) != 0) {
				u(most);
			}
		};
		const auto expression = [&] {
			if (ok) {
				const std::optional<std::uint64_t> after =
					wasm::instructions(file_, p, end, true, field);
				ok = after.has_value();
				p = after.value_or(p);
			}
		};
		// The number of entries of a section.
		const auto open = [&](Range section) -> std::uint64_t {
			p = section.offset;
			end = section.offset + section.size;
			ok = section.size != 0;
			return u(5);
		};
		for (std::uint64_t i = 0, n = open(m.imports); i < n && ok; ++i) {
			skip(u(5));
			skip(u(5));
			switch (byte()) {
			case 0:
				index(wasm::Space::kType);
				break;
			case 1:
				value_type();
				limits();
				break;
			case 2:
				limits();
				break;
			case 3:
				value_type();
				byte();
				break;
			case 4:
				byte();
				u(5);
				break;
			default:
				ok = false;
				break;
			}
		}
		for (std::uint64_t i = 0, n = open(m.functions); i < n && ok; ++i) {
			index(wasm::Space::kType);
		}
		for (std::uint64_t i = 0, n = open(m.globals); i < n && ok; ++i) {
			value_type();
			byte();
			expression();
		}
		for (std::uint64_t i = 0, n = open(m.exports); i < n && ok; ++i) {
			skip(u(5));
			const unsigned kind = byte();
			if (kind == 0) {
				index(wasm::Space::kFunction);
			} else if (kind == 3) {
				index(wasm::Space::kGlobal);
			} else {
				u(5);
			}
		}
		p = m.start.offset;
		end = m.start.offset + m.start.size;
		ok = m.start.size != 0;
		index(wasm::Space::kFunction);
		for (std::uint64_t i = 0, n = open(m.elements); i < n && ok; ++i) {
			const std::uint64_t flags = u(5);
			if (flags > 7) {
				break;
			}
			if (flags == 2 || flags == 6) {
				u(5);
			}
			if ((flags & 1U) == 0) {
				expression();
			}
			if (flags == 1 || flags == 2 || flags == 3) {
				byte();
			} else if (flags >= 5) {
				value_type();
			}
			for (std::uint64_t k = 0, count = u(5); k < count && ok; ++k) {
				if (flags < 4) {
					index(wasm::Space::kFunction);
				} else {
					expression();
				}
			}
		}
		for (std::uint64_t i = 0, n = open(m.data); i < n && ok; ++i) {
			const std::uint64_t flags = u(5);
			std::optional<std::uint64_t> address;
			if (flags == 0 || flags == 2) {
				const std::uint64_t memory = flags == 2 ? u(5) : 0;
				const std::uint64_t at = p;
				expression();
				const std::optional<leb::Number> value = ok && file_.at(at) == std::byte{0x41}
										 ? leb::read_signed(file_, at + 1, p, 5)
										 : std::nullopt;
				if (memory == 0 && value && at + 2 + value->bytes == p && (value->value >> 31U) == 0) {
					address = value->value;
				}
			} else if (flags != 1) {
				break;
			}
			const std::uint64_t length = u(5);
			if (ok && address && length > 0) {
				if (!budget_.take(1, TableBudget::kRange + TableBudget::kEntry)) {
					return false;
				}
				segments.push_back(
					{.offset = p, .size = std::min(length, end - p), .address = *address});
			}
			skip(length);
		}
		return true;
	}

	// The locals and instructions of a function body.
	template<class Src> void wasm_body(Src &src, Range body, Batch &out, TakenSlice &taken)
	{
		std::uint64_t p = body.offset;
		const std::uint64_t end = body.offset + body.size;
		const std::optional<leb::Number> groups = leb::read_unsigned(src, p, end, 5);
		if (!groups) {
			return;
		}
		p += groups->bytes;
		for (std::uint64_t i = 0; i < groups->value; ++i) {
			const std::optional<leb::Number> count = leb::read_unsigned(src, p, end, 5);
			if (!count || end - p == count->bytes) {
				return;
			}
			p += count->bytes;
			const auto type = std::to_integer<unsigned>(src.at(p++));
			if (type == 0x63 || type == 0x64) {
				const std::optional<leb::Number> heap = leb::read_signed(src, p, end, 5);
				if (!heap) {
					return;
				}
				p += heap->bytes;
			}
		}
		wasm::instructions(src, p, end, false,
				   [&](wasm::Space space, std::uint64_t at, const leb::Number &n, bool is_signed) {
					   leb_field(src, out, taken, space, at, n, is_signed);
				   });
	}

	// The name section's function, type and global names, and the functions of its local and label names.
	void wasm_names(Batch &out, TakenSlice &taken)
	{
		const Range names = image_.wasm.names;
		std::uint64_t p = names.offset;
		const std::uint64_t names_end = names.offset + names.size;
		std::uint64_t end = names_end;
		bool ok = true;
		const auto u = [&]() -> std::uint64_t {
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, end, 5) : std::nullopt;
			if (!n) {
				ok = false;
				return 0;
			}
			p += n->bytes;
			return n->value;
		};
		const auto name = [&] {
			const std::uint64_t length = u();
			if (!ok || end - p < length) {
				ok = false;
				return;
			}
			p += length;
		};
		const auto index = [&](wasm::Space space) {
			const std::uint64_t at = p;
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, end, 5) : std::nullopt;
			if (!n) {
				ok = false;
				return;
			}
			p += n->bytes;
			leb_field(file_, out, taken, space, at, *n, false);
		};
		while (p < names_end) {
			end = names_end;
			ok = true;
			const auto id = std::to_integer<unsigned>(file_.at(p++));
			const std::uint64_t size = u();
			if (!ok || size > end - p) {
				return;
			}
			const std::uint64_t next = p + size;
			end = next;
			if (id == 1 || id == 4 || id == 7) {
				wasm::Space space = wasm::Space::kFunction;
				if (id != 1) {
					space = id == 4 ? wasm::Space::kType : wasm::Space::kGlobal;
				}
				for (std::uint64_t i = 0, n = u(); i < n && ok; ++i) {
					index(space);
					name();
				}
			} else if (id == 2 || id == 3) {
				for (std::uint64_t i = 0, n = u(); i < n && ok; ++i) {
					index(wasm::Space::kFunction);
					for (std::uint64_t k = 0, count = u(); k < count && ok; ++k) {
						u();
						name();
					}
				}
			}
			p = next;
		}
	}

	// The little-endian index of bytes bytes, 1 to 4, at location: a field of space in a word of 4 bytes that lies
	// inside the file, when the index is a target and, for an offset, not 0.
	template<class Src>
	void dex_index(Src &src, Batch &out, TakenSlice &taken, dex::Space space, std::uint64_t location,
		       unsigned bytes)
	{
		if (!fits(location, 4)) {
			return;
		}
		const std::uint64_t value = src.le(location, bytes);
		const std::uint64_t bias = dex::base(space);
		if ((space == dex::Space::kOffset && value == 0) || !is_target(image_, bias + value) ||
		    !taken.claim(location, bytes)) {
			return;
		}
		out.add({.location = location,
			 .target = bias + value,
			 .bias = bias,
			 .value = src.le(location, 4),
			 .width = 4,
			 .kind = Kind::kIndex,
			 .bits = static_cast<std::uint8_t>(8 * bytes)});
	}

	// A uleb128 number n at location, of at most 4 bytes: a field of space when its value less adjust is a target and
	// not an offset of 0, in a word of 4 bytes inside the file. With delta, the value is the distance from the index
	// before, the target before, which anchors it.
	void dex_leb(Batch &out, TakenSlice &taken, dex::Space space, std::uint64_t location, const leb::Number &n,
		     std::uint64_t adjust = 0, std::optional<std::uint64_t> before = std::nullopt)
	{
		if (n.bytes > 4 || n.value < adjust || (space == dex::Space::kOffset && n.value == 0) ||
		    !fits(location, 4)) {
			return;
		}
		const std::uint64_t bias = before.value_or(dex::base(space) - adjust);
		const std::uint64_t target = bias + n.value;
		if ((target >> kSpaceShift) != static_cast<std::uint8_t>(space) || !is_target(image_, target) ||
		    !taken.claim(location, n.bytes)) {
			return;
		}
		out.add({.location = location,
			 .target = target,
			 .bias = bias,
			 .value = file_.le(location, 4),
			 .width = 4,
			 .kind = before ? Kind::kLebDelta : Kind::kLeb,
			 .bits = static_cast<std::uint8_t>(8 * n.bytes)});
	}

	// A column of a DEX table: its offset in an entry, its space and its bytes.
	struct DexColumn {
		std::uint64_t at = 0;
		dex::Space space = dex::Space::kOffset;
		unsigned bytes = 4;
	};

	// The pools and class definitions of a DEX file, a table at a time, each on the workers in pieces of whole entries.
	void dex_pools()
	{
		using dex::Space;
		const DexFile &d = image_.dex;
		const auto table = [&](Table t, std::uint64_t stride, std::initializer_list<DexColumn> columns) {
			each_strided(static_cast<std::size_t>(t.count), t.offset, stride, stride,
				     [&](auto &src, std::size_t from, std::size_t to, Batch &out, TakenSlice &taken) {
					     for (std::size_t i = from; i < to; ++i) {
						     for (const DexColumn &c : columns) {
							     dex_index(src, out, taken, c.space,
								       t.offset + (stride * i) + c.at, c.bytes);
						     }
					     }
				     });
		};
		table(d.strings, 4, {{.at = 0, .space = Space::kOffset}});
		table(d.types, 4, {{.at = 0, .space = Space::kString}});
		table(d.protos, 12,
		      {{.at = 0, .space = Space::kString},
		       {.at = 4, .space = Space::kType},
		       {.at = 8, .space = Space::kOffset}});
		table(d.fields, 8,
		      {{.at = 0, .space = Space::kType, .bytes = 2},
		       {.at = 2, .space = Space::kType, .bytes = 2},
		       {.at = 4, .space = Space::kString}});
		table(d.methods, 8,
		      {{.at = 0, .space = Space::kType, .bytes = 2},
		       {.at = 2, .space = Space::kProto, .bytes = 2},
		       {.at = 4, .space = Space::kString}});
		table(d.classes, 32,
		      {{.at = 0, .space = Space::kType},
		       {.at = 8, .space = Space::kType},
		       {.at = 12, .space = Space::kOffset},
		       {.at = 16, .space = Space::kString},
		       {.at = 20, .space = Space::kOffset},
		       {.at = 24, .space = Space::kOffset},
		       {.at = 28, .space = Space::kOffset}});
	}

	// The tables of a DEX file other than its code, read on this thread. The reading of a section of the map ends
	// where an item does not lie inside the file or stops making sense.
	void dex_tables(Batch &out, TakenSlice &taken)
	{
		using dex::Space;
		const DexFile &d = image_.dex;
		const auto index = [&](Space space, std::uint64_t at, unsigned bytes) {
			dex_index(file_, out, taken, space, at, bytes);
		};
		for (std::uint64_t i = 0; i < d.call_sites.count && fits(d.call_sites.offset + (4 * i), 4); ++i) {
			index(Space::kOffset, d.call_sites.offset + (4 * i), 4);
		}
		for (std::uint64_t i = 0; i < d.method_handles.count && fits(d.method_handles.offset + (8 * i), 8);
		     ++i) {
			const std::uint64_t at = d.method_handles.offset + (8 * i);
			index(file_.le(at, 2) < 4 ? Space::kField : Space::kMethod, at + 4, 2);
		}
		// Lists of 4-byte or 2-byte entries after a 4-byte count, each list starting at a multiple of 4.
		const auto lists = [&](Table table, unsigned entry, Space space) {
			std::uint64_t at = table.offset;
			for (std::uint64_t i = 0; i < table.count && fits(at, 4); ++i) {
				const std::uint64_t count = file_.le(at, 4);
				if (!fits(at + 4, count * entry)) {
					return;
				}
				for (std::uint64_t k = 0; k < count; ++k) {
					index(space, at + 4 + (entry * k), entry);
				}
				at = (at + 4 + (count * entry) + 3) & ~std::uint64_t{3};
			}
		};
		lists(d.type_lists, 2, Space::kType);
		lists(d.annotation_set_refs, 4, Space::kOffset);
		lists(d.annotation_sets, 4, Space::kOffset);
		const auto directories = [&] {
			std::uint64_t at = d.annotation_directories.offset;
			for (std::uint64_t i = 0; i < d.annotation_directories.count && fits(at, 16); ++i) {
				index(Space::kOffset, at, 4);
				const std::array<std::uint64_t, 3> counts = {file_.le(at + 4, 4), file_.le(at + 8, 4),
									     file_.le(at + 12, 4)};
				at += 16;
				for (unsigned list = 0; list < 3; ++list) {
					if (!fits(at, counts[list] * 8)) {
						return;
					}
					for (std::uint64_t k = 0; k < counts[list]; ++k, at += 8) {
						index(list == 0 ? Space::kField : Space::kMethod, at, 4);
						index(Space::kOffset, at + 4, 4);
					}
				}
			}
		};
		directories();
		dex_class_data(out, taken);
		dex_debug_info(out, taken);
		dex_values(out, taken);
	}

	// The items of class_data: the indexes of fields and methods, the first of each list as it is and the others as
	// distances from the one before, and the offsets of methods' code.
	void dex_class_data(Batch &out, TakenSlice &taken)
	{
		const Table table = image_.dex.class_data;
		std::uint64_t p = table.offset;
		bool ok = true;
		const auto u = [&]() -> std::optional<leb::Number> {
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, size_, 5) : std::nullopt;
			ok = n.has_value();
			p += n ? n->bytes : 0;
			return n;
		};
		for (std::uint64_t i = 0; i < table.count && ok; ++i) {
			std::array<std::uint64_t, 4> counts{};
			for (std::uint64_t &count : counts) {
				count = u().value_or(leb::Number{}).value;
			}
			for (unsigned list = 0; list < 4 && ok; ++list) {
				const dex::Space space = list < 2 ? dex::Space::kField : dex::Space::kMethod;
				std::uint64_t index = dex::base(space);
				for (std::uint64_t k = 0; k < counts[list] && ok; ++k) {
					const std::uint64_t at = p;
					const std::optional<leb::Number> diff = u();
					if (!diff) {
						break;
					}
					dex_leb(out, taken, space, at, *diff, 0,
						k == 0 ? std::nullopt : std::optional(index));
					index += diff->value;
					u();
					if (list >= 2) {
						const std::uint64_t code = p;
						if (const std::optional<leb::Number> offset = u()) {
							dex_leb(out, taken, dex::Space::kOffset, code, *offset);
						}
					}
				}
			}
		}
	}

	// The items of debug_info: the string and type indexes plus 1 that name parameters, locals and files.
	void dex_debug_info(Batch &out, TakenSlice &taken)
	{
		const Table table = image_.dex.debug_info;
		std::uint64_t p = table.offset;
		bool ok = true;
		const auto u = [&]() -> std::optional<leb::Number> {
			const std::optional<leb::Number> n = ok ? leb::read_unsigned(file_, p, size_, 5) : std::nullopt;
			ok = n.has_value();
			p += n ? n->bytes : 0;
			return n;
		};
		const auto plus_one = [&](dex::Space space) {
			const std::uint64_t at = p;
			if (const std::optional<leb::Number> n = u(); n && n->value != 0) {
				dex_leb(out, taken, space, at, *n, 1);
			}
		};
		for (std::uint64_t i = 0; i < table.count && ok; ++i) {
			u();
			const std::uint64_t parameters = u().value_or(leb::Number{}).value;
			for (std::uint64_t k = 0; k < parameters && ok; ++k) {
				plus_one(dex::Space::kString);
			}
			while (ok && p < size_) {
				const auto op = std::to_integer<unsigned>(file_.at(p++));
				if (op == 0) {
					break;
				}
				if (op == 1 || op == 5 || op == 6) {
					u();
				} else if (op == 2) {
					const std::optional<leb::Number> n = leb::read_signed(file_, p, size_, 5);
					ok = n.has_value();
					p += n ? n->bytes : 0;
				} else if (op == 3 || op == 4) {
					u();
					plus_one(dex::Space::kString);
					plus_one(dex::Space::kType);
					if (op == 4) {
						plus_one(dex::Space::kString);
					}
				} else if (op == 9) {
					plus_one(dex::Space::kString);
				}
			}
		}
	}

	// The items of annotations and encoded arrays: the indexes of their encoded values.
	void dex_values(Batch &out, TakenSlice &taken)
	{
		std::uint64_t p = image_.dex.annotations.offset;
		for (std::uint64_t i = 0; i < image_.dex.annotations.count && p < size_; ++i) {
			++p;
			if (!dex_annotation(out, taken, p, 0)) {
				break;
			}
		}
		p = image_.dex.encoded_arrays.offset;
		for (std::uint64_t i = 0; i < image_.dex.encoded_arrays.count; ++i) {
			if (!dex_array(out, taken, p, 0)) {
				break;
			}
		}
	}

	static constexpr unsigned kValueDepth = 32;

	// An encoded_annotation at p: a type index, a count and pairs of a string index and an encoded value.
	bool dex_annotation(Batch &out, TakenSlice &taken, std::uint64_t &p, unsigned depth)
	{
		const std::uint64_t at = p;
		const std::optional<leb::Number> type = leb::read_unsigned(file_, p, size_, 5);
		if (!type) {
			return false;
		}
		p += type->bytes;
		dex_leb(out, taken, dex::Space::kType, at, *type);
		const std::optional<leb::Number> count = leb::read_unsigned(file_, p, size_, 5);
		if (!count) {
			return false;
		}
		p += count->bytes;
		for (std::uint64_t k = 0; k < count->value; ++k) {
			const std::uint64_t name_at = p;
			const std::optional<leb::Number> name = leb::read_unsigned(file_, p, size_, 5);
			if (!name) {
				return false;
			}
			p += name->bytes;
			dex_leb(out, taken, dex::Space::kString, name_at, *name);
			if (!dex_value(out, taken, p, depth + 1)) {
				return false;
			}
		}
		return true;
	}

	// An encoded_array at p: a count and as many encoded values.
	bool dex_array(Batch &out, TakenSlice &taken, std::uint64_t &p, unsigned depth)
	{
		const std::optional<leb::Number> count = leb::read_unsigned(file_, p, size_, 5);
		if (!count) {
			return false;
		}
		p += count->bytes;
		for (std::uint64_t k = 0; k < count->value; ++k) {
			if (!dex_value(out, taken, p, depth + 1)) {
				return false;
			}
		}
		return true;
	}

	// An encoded_value at p: its byte, then as its type gives; an index of a pool has as many bytes as the byte's top 3
	// bits plus 1.
	bool dex_value(Batch &out, TakenSlice &taken, std::uint64_t &p, unsigned depth)
	{
		if (p >= size_ || depth > kValueDepth) {
			return false;
		}
		const auto b = std::to_integer<unsigned>(file_.at(p++));
		const unsigned type = b & 0x1FU;
		const unsigned bytes = (b >> 5U) + 1;
		dex::Space space = dex::Space::kOffset;
		switch (type) {
		case 0x00:
		case 0x02:
		case 0x03:
		case 0x04:
		case 0x06:
		case 0x10:
		case 0x11:
			break;
		case 0x15:
			space = dex::Space::kProto;
			break;
		case 0x16:
			space = dex::Space::kMethodHandle;
			break;
		case 0x17:
			space = dex::Space::kString;
			break;
		case 0x18:
			space = dex::Space::kType;
			break;
		case 0x19:
		case 0x1B:
			space = dex::Space::kField;
			break;
		case 0x1A:
			space = dex::Space::kMethod;
			break;
		case 0x1C:
			return dex_array(out, taken, p, depth);
		case 0x1D:
			return dex_annotation(out, taken, p, depth);
		case 0x1E:
		case 0x1F:
			return true;
		default:
			return false;
		}
		if (!fits(p, bytes)) {
			return false;
		}
		if (space != dex::Space::kOffset && bytes <= 4) {
			dex_index(file_, out, taken, space, p, bytes);
		}
		p += bytes;
		return true;
	}

	// The code items, each from a multiple of 4 bytes: a 16-byte header, its code units, and after its try items
	// its handlers. The list ends at an item that does not lie inside the file.
	bool dex_code_items(std::vector<Range> &items)
	{
		const Table table = image_.dex.code;
		std::uint64_t at = table.offset;
		for (std::uint64_t i = 0; i < table.count && fits(at, 16); ++i) {
			const std::uint64_t tries = file_.le(at + 6, 2);
			std::uint64_t end = at + 16 + (2 * file_.le(at + 12, 4));
			if (tries != 0) {
				end = ((end + 3) & ~std::uint64_t{3}) + (8 * tries);
				std::optional<leb::Number> n = leb::read_unsigned(file_, end, size_, 5);
				const std::uint64_t handlers = n ? n->value : 0;
				end += n ? n->bytes : 0;
				for (std::uint64_t h = 0; h < handlers && n; ++h) {
					n = leb::read_signed(file_, end, size_, 5);
					if (!n) {
						break;
					}
					end += n->bytes;
					const bool catch_all = n->value == 0 || (n->value >> 63U) != 0;
					const std::uint64_t typed = (n->value >> 63U) != 0 ? 0 - n->value : n->value;
					for (std::uint64_t k = 0; k < (2 * typed) + (catch_all ? 1 : 0) && n; ++k) {
						n = leb::read_unsigned(file_, end, size_, 5);
						end += n ? n->bytes : 0;
					}
				}
				if (!n) {
					return true;
				}
			}
			if (end > size_) {
				return true;
			}
			if (!budget_.take(1, TableBudget::kRange)) {
				return false;
			}
			items.push_back({.offset = at, .size = end - at});
			at = (end + 3) & ~std::uint64_t{3};
		}
		return true;
	}

	// A code item: the offset of its debug info, the pool indexes of its instructions and the type indexes of its
	// handlers. The instructions are read from the first code unit up to the first that does not fit.
	template<class Src> void dex_code(Src &src, Range item, Batch &out, TakenSlice &taken)
	{
		using dex::Space;
		dex_index(src, out, taken, Space::kOffset, item.offset + 8, 4);
		const std::uint64_t units = src.le(item.offset + 12, 4);
		const std::uint64_t code = item.offset + 16;
		for (std::uint64_t u = 0; u < units;) {
			const std::uint64_t at = code + (2 * u);
			const auto unit = static_cast<unsigned>(src.le(at, 2));
			if ((unit & 0xFFU) == 0 && unit >= 0x100 && unit <= 0x300) {
				if (units - u < 4) {
					break;
				}
				const std::uint64_t length =
					dex::payload_units(unit, src.le(at + 2, 2), src.le(at + 4, 4));
				if (length > units - u) {
					break;
				}
				u += length;
				continue;
			}
			const dex::Format f = dex::format(unit & 0xFFU);
			if (f.units > units - u) {
				break;
			}
			if (f.index != Space::kOffset) {
				dex_index(src, out, taken, f.index, at + 2,
					  f.units == 3 && (unit & 0xFFU) == 0x1B ? 4 : 2);
				if ((unit & 0xFFU) == 0xFA || (unit & 0xFFU) == 0xFB) {
					dex_index(src, out, taken, Space::kProto, at + 6, 2);
				}
			}
			u += f.units;
		}
		const std::uint64_t tries = src.le(item.offset + 6, 2);
		if (tries == 0) {
			return;
		}
		std::uint64_t p = ((code + (2 * units) + 3) & ~std::uint64_t{3}) + (8 * tries);
		const std::uint64_t end = item.offset + item.size;
		std::optional<leb::Number> n = leb::read_unsigned(src, p, end, 5);
		const std::uint64_t handlers = n ? n->value : 0;
		p += n ? n->bytes : 0;
		for (std::uint64_t h = 0; h < handlers && n; ++h) {
			n = leb::read_signed(src, p, end, 5);
			if (!n) {
				return;
			}
			p += n->bytes;
			// An sleb c: |c| typed catches, then a catch-all address when c is at most 0.
			const bool catch_all = n->value == 0 || (n->value >> 63U) != 0;
			const std::uint64_t typed = (n->value >> 63U) != 0 ? 0 - n->value : n->value;
			for (std::uint64_t k = 0; k < typed && n; ++k) {
				const std::uint64_t type_at = p;
				n = leb::read_unsigned(src, p, end, 5);
				if (!n) {
					return;
				}
				p += n->bytes;
				if (n->bytes <= 4 && fits(type_at, 4) &&
				    is_target(image_, dex::base(Space::kType) + n->value) &&
				    taken.claim(type_at, n->bytes)) {
					out.add({.location = type_at,
						 .target = dex::base(Space::kType) + n->value,
						 .bias = dex::base(Space::kType),
						 .value = src.le(type_at, 4),
						 .width = 4,
						 .kind = Kind::kLeb,
						 .bits = static_cast<std::uint8_t>(8 * n->bytes)});
				}
				n = leb::read_unsigned(src, p, end, 5);
				p += n ? n->bytes : 0;
			}
			if (catch_all && n) {
				n = leb::read_unsigned(src, p, end, 5);
				p += n ? n->bytes : 0;
			}
		}
	}

	// The little-endian number of bytes bytes at location, not 0, plus bias: an index field in a word of 4 bytes inside
	// the file when that is a target.
	template<class Src>
	void cil_index(Src &src, Batch &out, TakenSlice &taken, std::uint64_t bias, std::uint64_t location,
		       unsigned bytes)
	{
		if (!fits(location, 4)) {
			return;
		}
		const std::uint64_t value = src.le(location, bytes);
		if (value == 0 || !is_target(image_, bias + value) || !taken.claim(location, bytes)) {
			return;
		}
		out.add({.location = location,
			 .target = bias + value,
			 .bias = bias,
			 .value = src.le(location, 4),
			 .width = 4,
			 .kind = Kind::kIndex,
			 .bits = static_cast<std::uint8_t>(8 * bytes)});
	}

	// The cells of metadata table t: heap offsets, indexes of tables and coded indexes, and RVAs, whose MethodDef ones
	// are also the method bodies' offsets, listed in starts.
	bool cil_rows(Batch &out, TakenSlice &taken, unsigned t, std::vector<std::uint64_t> &starts)
	{
		const CliMetadata &m = image_.cli;
		const cil::TableSpec &spec = cil::kTableSpecs.at(t);
		const std::uint64_t tokens = cil::base(cil::Space::kToken);
		for (std::uint64_t r = 0; r < m.rows.at(t); ++r) {
			std::uint64_t at = m.table.at(t) + (r * m.row_bytes.at(t));
			for (unsigned c = 0; c < spec.count; ++c) {
				const cil::ColumnSpec column = spec.columns.at(c);
				switch (column.column) {
				case cil::Column::kFixed1:
					at += 1;
					break;
				case cil::Column::kFixed2:
					at += 2;
					break;
				case cil::Column::kFixed4:
					at += 4;
					break;
				case cil::Column::kRva:
					absolute(file_, out, taken, at, 4, Kind::kRva, 0);
					if (t == 0x06) {
						const std::optional<std::uint64_t> body =
							to_offset(image_, file_.le(at, 4));
						if (body && file_.le(at, 4) != 0) {
							if (!budget_.take(1, TableBudget::kEntry)) {
								return false;
							}
							starts.push_back(*body);
						}
					}
					at += 4;
					break;
				case cil::Column::kString:
					cil_index(file_, out, taken, cil::base(cil::Space::kStrings), at,
						  m.string_index);
					at += m.string_index;
					break;
				case cil::Column::kGuid:
					at += m.guid_index;
					break;
				case cil::Column::kBlob:
					cil_index(file_, out, taken, cil::base(cil::Space::kBlob), at, m.blob_index);
					at += m.blob_index;
					break;
				case cil::Column::kTable:
					cil_index(file_, out, taken, tokens + (std::uint64_t{column.of} << 24U), at,
						  m.table_index.at(column.of));
					at += m.table_index.at(column.of);
					break;
				case cil::Column::kCoded:
					cil_coded(out, taken, column.of, at);
					at += m.coded_index.at(column.of);
					break;
				}
			}
		}
		return true;
	}

	// A coded index of a family at location: its tag in its low bits names a table, the rest is a row of it, not 0.
	void cil_coded(Batch &out, TakenSlice &taken, unsigned family, std::uint64_t location)
	{
		const cil::FamilySpec &spec = cil::kFamilySpecs.at(family);
		const unsigned bytes = image_.cli.coded_index.at(family);
		if (!fits(location, 4)) {
			return;
		}
		const std::uint64_t value = file_.le(location, bytes);
		const std::uint64_t tag = value & ((std::uint64_t{1} << spec.bits) - 1);
		const std::uint64_t row = value >> spec.bits;
		if (tag >= spec.count || spec.tables.at(tag) >= cil::kTables || row == 0) {
			return;
		}
		const std::uint64_t bias = cil::base(cil::Space::kToken) + (std::uint64_t{spec.tables.at(tag)} << 24U);
		if (!is_target(image_, bias + row) || !taken.claim(location, bytes)) {
			return;
		}
		out.add({.location = location,
			 .target = bias + row,
			 .bias = bias,
			 .value = file_.le(location, 4),
			 .width = 4,
			 .kind = Kind::kCoded,
			 .bits = static_cast<std::uint8_t>(8 * bytes),
			 .pair = static_cast<std::int16_t>(spec.bits)});
	}

	// The method bodies at starts, sorted: a tiny one is its header byte and code; a fat one its 12-byte header,
	// code and, when its flags have 8, the sections after it, each from the next multiple of 4, while the one before
	// has 0x80 in its kind. A body that does not lie inside the file, does not start as either, or starts inside the
	// one before is left out.
	bool cil_bodies(std::vector<std::uint64_t> &starts, std::vector<Range> &bodies)
	{
		std::ranges::sort(starts);
		std::uint64_t kept = 0;
		for (const std::uint64_t s : starts) {
			if (s < kept || !fits(s, 1)) {
				continue;
			}
			const auto first = std::to_integer<unsigned>(file_.at(s));
			std::uint64_t end = 0;
			if ((first & 3U) == 2) {
				end = s + 1 + (first >> 2U);
			} else if ((first & 3U) == 3 && fits(s, 12) && (file_.le(s, 2) >> 12U) == 3) {
				end = s + 12 + file_.le(s + 4, 4);
				for (bool more = (file_.le(s, 2) & 8U) != 0; more;) {
					const std::uint64_t section = (end + 3) & ~std::uint64_t{3};
					if (!fits(section, 4)) {
						end = kNowhere;
						break;
					}
					const auto kind = std::to_integer<unsigned>(file_.at(section));
					const std::uint64_t data = (kind & 0x40U) != 0 ? file_.le(section + 1, 3)
										       : file_.le(section + 1, 1);
					end = section + std::max<std::uint64_t>(data, 4);
					more = (kind & 0x80U) != 0;
				}
			} else {
				continue;
			}
			if (end > size_) {
				continue;
			}
			if (!budget_.take(1, TableBudget::kRange)) {
				return false;
			}
			bodies.push_back({.offset = s, .size = end - s});
			kept = end;
		}
		return true;
	}

	// The tokens of a method body: its local signature, its IL instructions' token operands, and its exception
	// clauses' classes. The IL is read from its start up to an opcode it does not know or an operand past its end.
	template<class Src> void cil_body(Src &src, Range body, Batch &out, TakenSlice &taken)
	{
		const std::uint64_t tokens = cil::base(cil::Space::kToken);
		const auto first = std::to_integer<unsigned>(src.at(body.offset));
		const bool fat = (first & 3U) == 3;
		const std::uint64_t code = body.offset + (fat ? 12 : 1);
		const std::uint64_t code_end = fat ? code + src.le(body.offset + 4, 4) : code + (first >> 2U);
		if (fat) {
			cil_index(src, out, taken, tokens, body.offset + 8, 4);
		}
		for (std::uint64_t q = code; q < code_end;) {
			const auto op = std::to_integer<unsigned>(src.at(q++));
			cil::Operand operand = cil::Operand::kBad;
			if (op != 0xFE) {
				operand = cil::operand(op);
			} else if (q < code_end) {
				operand = cil::operand_fe(std::to_integer<unsigned>(src.at(q++)));
			}
			std::uint64_t bytes = 0;
			switch (operand) {
			case cil::Operand::kNone:
				break;
			case cil::Operand::k1:
				bytes = 1;
				break;
			case cil::Operand::k2:
				bytes = 2;
				break;
			case cil::Operand::k4:
			case cil::Operand::kToken:
				bytes = 4;
				break;
			case cil::Operand::k8:
				bytes = 8;
				break;
			case cil::Operand::kSwitch:
				bytes = code_end - q >= 4 ? 4 + (4 * src.le(q, 4)) : 5;
				break;
			case cil::Operand::kBad:
				return;
			}
			if (bytes > code_end - q) {
				break;
			}
			if (operand == cil::Operand::kToken) {
				cil_index(src, out, taken, tokens, q, 4);
			}
			q += bytes;
		}
		if (!fat || (src.le(body.offset, 2) & 8U) == 0) {
			return;
		}
		const std::uint64_t end = body.offset + body.size;
		for (std::uint64_t section = (code_end + 3) & ~std::uint64_t{3}; section < end;) {
			const auto kind = std::to_integer<unsigned>(src.at(section));
			const bool wide = (kind & 0x40U) != 0;
			const std::uint64_t data = wide ? src.le(section + 1, 3) : src.le(section + 1, 1);
			const std::uint64_t clause = wide ? 24 : 12;
			const std::uint64_t stop = section + std::max<std::uint64_t>(data, 4);
			if ((kind & 1U) != 0) {
				for (std::uint64_t c = section + 4; c + clause <= stop; c += clause) {
					if (src.le(c, wide ? 4 : 2) == 0) {
						cil_index(src, out, taken, tokens, c + clause - 4, 4);
					}
				}
			}
			if ((kind & 0x80U) == 0) {
				break;
			}
			section = (stop + 3) & ~std::uint64_t{3};
		}
	}

	Cie cie(std::uint64_t o, std::uint64_t body, std::uint64_t next) noexcept
	{
		Cie c{.offset = o};
		std::uint64_t p = body + 5;
		const std::uint64_t aug = p;
		while (p < next && file_.at(p) != std::byte{0}) {
			++p;
		}
		const std::uint64_t aug_end = p++;
		p = skip_leb(file_, p, next);
		p = skip_leb(file_, p, next);
		++p;
		c.augmented = aug < aug_end && file_.at(aug) == std::byte{'z'};
		if (!c.augmented) {
			return c;
		}
		p = skip_leb(file_, p, next);
		for (std::uint64_t at = aug + 1; at < aug_end && p < next; ++at) {
			const auto letter = std::to_integer<char>(file_.at(at));
			if (letter == 'R') {
				c.fde = std::to_integer<std::uint8_t>(file_.at(p++));
			} else if (letter == 'L') {
				c.lsda = std::to_integer<std::uint8_t>(file_.at(p++));
			} else if (letter == 'P') {
				const auto enc = std::to_integer<std::uint8_t>(file_.at(p++));
				const unsigned form = enc & 0x0FU;
				p += form == 0x03 || form == 0x0B || (form == 0 && pointer_of(image_.format) == 4) ? 4U
														   : 8U;
			} else {
				break;
			}
		}
		return c;
	}

	template<class Src> static std::uint64_t skip_leb(Src &src, std::uint64_t p, std::uint64_t end) noexcept
	{
		while (p < end && (std::to_integer<std::uint8_t>(src.at(p)) & 0x80U) != 0) {
			++p;
		}
		return p + 1;
	}

	const Image &image_;
	ExeFile &file_;
	std::uint64_t size_;
	Workers *workers_;
	std::span<std::byte> taken_;
	TableBudget &budget_;
	const ReferenceSink &found_;
	std::vector<std::uint64_t> fde_starts_;
};

} // namespace

bool for_each_reference(const Image &image, ExeFile &file, std::span<std::byte> taken, TableBudget &budget,
			const ReferenceSink &found, Workers *workers)
{
	Finder finder(image, file, taken, budget, found, workers);
	switch (container_of(image.format)) {
	case Container::kPe:
		if (!finder.pe_tables() || (image.cli.present && !finder.cil_metadata())) {
			return false;
		}
		// The code of an image of IL alone holds no native instructions to read.
		if (image.cli.present && !image.cli.native) {
			return true;
		}
		break;
	case Container::kMachO:
		if (!finder.macho_tables() || !finder.eh_frame()) {
			return false;
		}
		break;
	case Container::kElf:
		if (!finder.eh_frame()) {
			return false;
		}
		finder.elf_tables();
		finder.arm_exidx();
		break;
	case Container::kWasm:
		return finder.wasm_module();
	case Container::kDex:
		return finder.dex_file();
	}
	switch (isa_of(image.format)) {
	case Isa::kX64:
		if (!finder.code<false>()) {
			return false;
		}
		break;
	case Isa::kX86:
		if (!finder.code<true>()) {
			return false;
		}
		break;
	case Isa::kArm:
		if (!finder.code_blocks(
			    [&](auto &src, const Section &s, std::uint64_t from, std::uint64_t until, Batch &out,
				TakenSlice &bits) { finder.thumb_block(src, s, from, until, out, bits); })) {
			return false;
		}
		break;
	case Isa::kRiscV64:
		if (!finder.code_blocks(
			    [&](auto &src, const Section &s, std::uint64_t from, std::uint64_t until, Batch &out,
				TakenSlice &bits) { finder.riscv_block(src, s, from, until, out, bits); })) {
			return false;
		}
		break;
	case Isa::kArm64:
		if (!finder.code_arm64()) {
			return false;
		}
		break;
	case Isa::kWasm:
	case Isa::kDalvik:
		break;
	}
	if (image.fixed_address) {
		finder.data_words();
	}
	return true;
}

std::vector<Reference> find_references(const Image &image, std::span<const std::byte> file, Workers *workers,
				       ReferenceState *state)
{
	std::vector<Reference> refs;
	// Code holds about this many. Growing them stops every thread.
	refs.reserve(file.size() / 16);
	std::mutex mutex;
	ExeFile view(file);
	std::vector<std::byte> taken(static_cast<std::size_t>(taken_bytes(file.size())));
	TableBudget budget;
	const auto add = [&](std::span<const Reference> batch) {
		const std::scoped_lock lock(mutex);
		refs.insert(refs.end(), batch.begin(), batch.end());
	};
	const bool complete = for_each_reference(image, view, taken, budget, ReferenceSink(add), workers);
	if (state != nullptr) {
		state->complete = complete;
		state->budget = budget;
		if (image.base_relocations.size != 0) {
			state->taken = std::move(taken);
		}
	}
	sort_on(workers, std::span(refs), &Reference::location);
	return refs;
}

} // namespace weld::detail
