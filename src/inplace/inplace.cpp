#include "inplace/inplace.hpp"

#include "core/error.hpp"
#include "core/file_system.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/parallel.hpp"
#include "core/progress.hpp"
#include "core/types.hpp"
#include "core/varint.hpp"
#include "engine/chunk_reader.hpp"
#include "engine/memory_io.hpp"
#include "exe/exe_predict.hpp"
#include "format/codecs.hpp"
#include "format/format.hpp"

#include <weld/error.hpp>
#include <weld/file.hpp>
#include <weld/io.hpp>
#include <weld/patch.hpp>

#include <zstd.h>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#endif

namespace weld::detail {
namespace {

// "WELDJRNL" read as a little-endian number.
constexpr std::uint64_t kMagic = 0x4C4E'524A'444C'4557;
constexpr std::uint64_t kJournalVersion = 1;
// The journal's fixed fields, then its checksum.
constexpr std::size_t kHeadFields = 112;
constexpr std::size_t kHead = 144;
constexpr int kJournalLevel = 3;
// A record's kind, chunk and slot length, the slot's check and the record's own.
constexpr std::size_t kRecordFields = 24;
constexpr std::size_t kRecordSize = kRecordFields + 32;

enum class Record : std::uint64_t { kReady = 1, kSlot = 2, kDone = 3 };

void put(std::vector<std::byte> &out, std::uint64_t value)
{
	for (unsigned i = 0; i < 8; ++i) {
		out.push_back(static_cast<std::byte>(value >> (8 * i)));
	}
}

std::uint64_t get(std::span<const std::byte> in, std::size_t at) noexcept
{
	std::uint64_t value = 0;
	for (unsigned i = 0; i < 8; ++i) {
		value |= static_cast<std::uint64_t>(in[at + i]) << (8 * i);
	}
	return value;
}

ChunkHash hash_at(std::span<const std::byte> bytes, std::size_t at) noexcept
{
	ChunkHash hash{};
	std::ranges::copy(bytes.subspan(at, hash.size()), hash.begin());
	return hash;
}

std::uint64_t add(std::uint64_t a, std::uint64_t b) noexcept
{
	return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

struct Range {
	std::uint64_t begin = 0;
	std::uint64_t end = 0;
};

// Sorts ranges and joins those that touch.
void merge(std::vector<Range> &ranges)
{
	std::ranges::sort(ranges, {}, &Range::begin);
	std::size_t kept = 0;
	for (std::size_t i = 0; i < ranges.size(); ++i) {
		if (kept != 0 && ranges[i].begin <= ranges[kept - 1].end) {
			ranges[kept - 1].end = std::max(ranges[kept - 1].end, ranges[i].end);
		} else {
			ranges[kept++] = ranges[i];
		}
	}
	ranges.resize(kept);
}

// Calls visit with each part of sorted, separate ranges that lies inside within, in order.
template<class Visit> void for_each_inside(std::span<const Range> ranges, Range within, const Visit &visit)
{
	for (auto it = std::ranges::upper_bound(ranges, within.begin, {}, &Range::end);
	     it != ranges.end() && it->begin < within.end; ++it) {
		visit(Range{std::max(it->begin, within.begin), std::min(it->end, within.end)});
	}
}

Range written_by(const Header &header, std::uint64_t chunk) noexcept
{
	const std::uint64_t begin = chunk * header.chunk_size;
	return {begin, begin + header.chunk_length(chunk)};
}

// Old bytes kept apart from the file: sorted, separate ranges, and their bytes one after another.
struct Saved {
	std::vector<Range> ranges;
	std::vector<std::uint64_t> at;
	std::vector<std::byte> data;

	void index()
	{
		at.resize(ranges.size());
		std::uint64_t total = 0;
		for (std::size_t i = 0; i < ranges.size(); ++i) {
			at[i] = total;
			total += ranges[i].end - ranges[i].begin;
		}
	}

	// Copies the saved bytes among old's bytes from offset over out.
	void put_over(std::uint64_t offset, std::span<std::byte> out) const noexcept
	{
		const auto first = std::ranges::upper_bound(ranges, offset, {}, &Range::end);
		for (auto it = first; it != ranges.end() && it->begin < offset + out.size(); ++it) {
			const std::uint64_t begin = std::max(it->begin, offset);
			const std::uint64_t end = std::min(it->end, offset + out.size());
			const std::uint64_t from =
				at[static_cast<std::size_t>(it - ranges.begin())] + (begin - it->begin);
			std::memcpy(out.data() + (begin - offset), data.data() + from,
				    static_cast<std::size_t>(end - begin));
		}
	}
};

// Runs read, which reads old, through guard when there is one; false when a page of old could not be read.
bool read_old(std::span<const std::byte> old, ReadGuard guard, void (*read)(void *context), void *context) noexcept
{
	if (guard == nullptr) {
		read(context);
		return true;
	}
	return guard(old, read, context);
}

// Fills saved with the old bytes of its ranges.
bool fill(Saved &saved, std::span<const std::byte> old, ReadGuard guard)
{
	saved.index();
	saved.data.resize(saved.ranges.empty() ? 0
					       : static_cast<std::size_t>(saved.at.back() + saved.ranges.back().end -
									  saved.ranges.back().begin));
	struct Job {
		Saved *saved = nullptr;
		std::span<const std::byte> old;
	} job{&saved, old};
	return read_old(
		old, guard,
		[](void *context) {
			const auto *j = static_cast<const Job *>(context);
			for (std::size_t i = 0; i < j->saved->ranges.size(); ++i) {
				const Range r = j->saved->ranges[i];
				std::memcpy(j->saved->data.data() + j->saved->at[i], j->old.data() + r.begin,
					    static_cast<std::size_t>(r.end - r.begin));
			}
		},
		&job);
}

// Where copies of each chunk read old, as sorted, separate ranges. The sections must have been checked.
std::vector<std::vector<Range>> chunk_reads(const DecodedPatch &patch)
{
	std::vector<std::vector<Range>> reads(patch.chunks.size());
	for (std::size_t c = 0; c < patch.chunks.size(); ++c) {
		Control entries(patch.sections[c][kControl], 0, patch.header.old_size, patch.header.chunk_length(c));
		while (!entries.at_end()) {
			const std::optional<Entry> entry = entries.next();
			if (!entry) {
				break;
			}
			if (entry->copy != 0) {
				reads[c].push_back({entry->old_pos, entry->old_pos + entry->copy});
			}
		}
		merge(reads[c]);
	}
	return reads;
}

// The order the chunks are written in, and the old bytes saved before the first write because a chunk written earlier
// overwrites them before a later one reads them. Each step writes a chunk that no chunk still to write reads, or when
// every one is read so, the one read least, its bytes those readers read saved first.
struct Order {
	std::vector<std::uint64_t> chunks;
	std::vector<Range> saved;
	// The most bytes any chunk reads from where it is written itself.
	std::uint64_t slot = 0;
};

Order order_chunks(const Header &header, std::span<const std::vector<Range>> reads)
{
	const std::size_t count = reads.size();
	struct Edge {
		std::uint64_t target = 0;
		std::uint64_t reader = 0;
		std::uint64_t bytes = 0;
	};
	std::vector<Edge> edges;
	Order order;
	for (std::size_t j = 0; j < count; ++j) {
		std::uint64_t self = 0;
		for (const Range &r : reads[j]) {
			if (r.begin >= header.new_size) {
				continue;
			}
			const std::uint64_t last = (std::min(r.end, header.new_size) - 1) / header.chunk_size;
			for (std::uint64_t i = r.begin / header.chunk_size; i <= last; ++i) {
				const Range w = written_by(header, i);
				const std::uint64_t bytes = std::min(r.end, w.end) - std::max(r.begin, w.begin);
				if (i == j) {
					self += bytes;
				} else {
					edges.push_back({i, j, bytes});
				}
			}
		}
		order.slot = std::max(order.slot, self);
	}
	std::ranges::sort(edges, [](const Edge &a, const Edge &b) {
		return a.target != b.target ? a.target < b.target : a.reader < b.reader;
	});
	std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> readers(count);
	std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> targets(count);
	for (std::size_t e = 0; e < edges.size();) {
		Edge sum = edges[e];
		for (++e; e < edges.size() && edges[e].target == sum.target && edges[e].reader == sum.reader; ++e) {
			sum.bytes += edges[e].bytes;
		}
		readers[sum.target].emplace_back(sum.reader, sum.bytes);
		targets[sum.reader].emplace_back(sum.target, sum.bytes);
	}
	std::vector<std::uint64_t> pending(count);
	std::set<std::pair<std::uint64_t, std::uint64_t>> next;
	for (std::size_t i = 0; i < count; ++i) {
		for (const auto &[reader, bytes] : readers[i]) {
			pending[i] += bytes;
		}
		next.emplace(pending[i], i);
	}
	std::vector<bool> written(count);
	order.chunks.reserve(count);
	while (!next.empty()) {
		const auto [read, i] = *next.begin();
		next.erase(next.begin());
		if (read != 0) {
			for (const auto &[reader, bytes] : readers[i]) {
				if (!written[reader]) {
					for_each_inside(reads[reader], written_by(header, i),
							[&](Range r) { order.saved.push_back(r); });
				}
			}
		}
		written[i] = true;
		order.chunks.push_back(i);
		for (const auto &[target, bytes] : targets[i]) {
			if (!written[target]) {
				next.erase({pending[target], target});
				pending[target] -= bytes;
				next.emplace(pending[target], target);
			}
		}
	}
	merge(order.saved);
	return order;
}

// Where a chunk reads old': old, with the saved bytes over it, a chunk's own saved bytes over those on a second try,
// and old's changed fields on top.
struct Sources {
	std::span<const std::byte> old;
	ReadGuard guard = nullptr;
	const Saved *saved = nullptr;
	const Saved *slot = nullptr;
	std::span<const OverlayField> overlay;
};

std::optional<Error> rebuild(const DecodedPatch &patch, std::uint64_t c, const Sources &from, std::span<std::byte> out)
{
	const auto &parts = patch.sections[c];
	Runs runs(parts[kRuns]);
	struct Job {
		const DecodedPatch *patch = nullptr;
		std::uint64_t c = 0;
		const Sources *from = nullptr;
		Runs *runs = nullptr;
		std::span<std::byte> out;
	} job{&patch, c, &from, &runs, out};
	const auto write = [](void *context) {
		const auto *j = static_cast<const Job *>(context);
		const auto &sections = j->patch->sections[j->c];
		Control entries(sections[kControl], 0, j->patch->header.old_size, j->out.size());
		std::size_t at = 0;
		std::size_t other_at = 0;
		std::size_t literal_at = 0;
		std::size_t hint = 0;
		while (!entries.at_end()) {
			const Entry entry = *entries.next();
			const auto copy = static_cast<std::size_t>(entry.copy);
			if (copy != 0) {
				const std::span<std::byte> piece = j->out.subspan(at, copy);
				std::memcpy(piece.data(), j->from->old.data() + entry.old_pos, copy);
				j->from->saved->put_over(entry.old_pos, piece);
				if (j->from->slot != nullptr) {
					j->from->slot->put_over(entry.old_pos, piece);
				}
				if (!j->from->overlay.empty()) {
					apply_overlay(j->from->overlay, entry.old_pos, piece, hint);
				}
				j->runs->apply(piece, sections[kOthers], other_at);
				at += copy;
			}
			const auto literal = static_cast<std::size_t>(entry.literal);
			if (literal != 0) {
				std::memcpy(j->out.data() + at, sections[kLiterals].data() + literal_at, literal);
			}
			literal_at += literal;
			at += literal;
		}
	};
	if (!read_old(from.old, from.guard, write, &job)) {
		return make_error(ErrorCode::kIo, 0, "reading the file failed");
	}
	if (patch.header.chunk_hashes() && chunk_hash(c, out) != patch.chunks[c].hash) {
		return make_error(ErrorCode::kNewMismatch, patch.chunk_offsets[c],
				  "a chunk of the new file does not match its hash in the patch");
	}
	return std::nullopt;
}

// Rebuilds the given chunks side by side, chunk i of them into outs[i].
std::optional<Error> rebuild_all(const DecodedPatch &patch, std::span<const std::uint64_t> chunks,
				 std::span<const std::span<std::byte>> outs, const Sources &from, const Sources &first,
				 Workers &workers)
{
	std::vector<std::optional<Error>> errors(chunks.size());
	workers.run(chunks.size(), [&](std::size_t i) {
		try {
			errors[i] = rebuild(patch, chunks[i], i == 0 ? first : from, outs[i]);
		} catch (...) {
			errors[i] = caught_error();
		}
	});
	for (const std::optional<Error> &error : errors) {
		if (error) {
			return error;
		}
	}
	return std::nullopt;
}

class Steps {
public:
	explicit Steps(InPlaceFaults *faults) noexcept : faults_(faults) {}

	// Whether the next write or flush may run.
	bool next() noexcept
	{
		if (faults_ == nullptr) {
			return true;
		}
		if (taken_ == faults_->steps) {
			faults_->hit = true;
			return false;
		}
		++taken_;
		return true;
	}

private:
	InPlaceFaults *faults_;
	std::uint64_t taken_ = 0;
};

Error crashed() noexcept
{
	return make_error(ErrorCode::kCancelled, 0, "stopped where a test asked");
}

std::expected<void, Error> write_step(UpdateFile &file, std::uint64_t at, std::span<const std::byte> data, Steps &steps)
{
	if (!steps.next()) {
		static_cast<void>(file.write(at, data.first(data.size() / 2)));
		return std::unexpected(crashed());
	}
	if (!file.write(at, data)) {
		return std::unexpected(file.error("write"));
	}
	return {};
}

std::expected<void, Error> sync_step(UpdateFile &file, bool flush, Steps &steps)
{
	if (!flush) {
		return {};
	}
	if (!steps.next()) {
		return std::unexpected(crashed());
	}
	if (!file.sync()) {
		return std::unexpected(file.error("flush"));
	}
	return {};
}

std::expected<void, Error> resize_step(UpdateFile &file, std::uint64_t size, Steps &steps)
{
	if (!steps.next()) {
		return std::unexpected(crashed());
	}
	if (!file.resize(size)) {
		return std::unexpected(file.error("resize"));
	}
	return {};
}

// What an apply needs to go on after a crash: written before the file is touched, then followed by records.
struct Journal {
	Hash patch_id{};
	std::uint64_t old_size = 0;
	std::uint64_t new_size = 0;
	std::vector<std::uint64_t> order;
	Saved saved;
	std::vector<OverlayField> overlay;
	std::uint64_t slot_capacity = 0;
	// Where the slot and the records start, and how many records there are.
	std::uint64_t slot_at = 0;
	std::uint64_t records_at = 0;
	std::uint64_t records = 0;
	// From the records: how many chunks of the order are written, and the slot of the next one when it is saved.
	std::uint64_t done = 0;
	std::optional<Saved> slot;
};

// The bytes of old' at a field's place before the field is written: old, with the saved bytes and the slot over it.
std::uint64_t old_value(const Sources &from, const OverlayField &field) noexcept
{
	std::array<std::byte, 8> bytes{};
	const std::span<std::byte> view = std::span(bytes).first(field.width());
	std::memcpy(view.data(), from.old.data() + field.location(), view.size());
	from.saved->put_over(field.location(), view);
	if (from.slot != nullptr) {
		from.slot->put_over(field.location(), view);
	}
	std::uint64_t value = 0;
	for (unsigned i = 0; i < field.width(); ++i) {
		value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
	}
	return value;
}

// Adds to, or with less subtracts from, each byte of a field's value the byte of old at its place, so that the
// journal holds each field as how its bytes differ from old's, mostly zeros: no carries cross bytes, so the bytes of
// a field that are still readable come back right when the others are gone.
bool shift_values(std::span<OverlayField> fields, const Sources &from, bool add_old) noexcept
{
	struct Job {
		std::span<OverlayField> fields;
		const Sources *from = nullptr;
		bool add_old = false;
	} job{fields, &from, add_old};
	return read_old(
		from.old, from.guard,
		[](void *context) {
			const auto *j = static_cast<const Job *>(context);
			for (OverlayField &field : j->fields) {
				const std::uint64_t old = old_value(*j->from, field);
				std::uint64_t value = 0;
				for (unsigned i = 0; i < field.width(); ++i) {
					const unsigned shift = 8 * i;
					const auto mine = static_cast<std::uint8_t>(field.value >> shift);
					const auto theirs = static_cast<std::uint8_t>(old >> shift);
					const auto byte =
						static_cast<std::uint8_t>(j->add_old ? mine + theirs : mine - theirs);
					value |= static_cast<std::uint64_t>(byte) << shift;
				}
				field.value = value;
			}
		},
		&job);
}

// The journal's head, then one zstd frame of its body: the order, the saved ranges, the fields as differences from
// old, and the saved bytes. differences holds the fields so.
std::expected<std::vector<std::byte>, Error> encode_journal(Journal &journal, std::span<const OverlayField> differences)
{
	std::vector<std::byte> body;
	for (const std::uint64_t c : journal.order) {
		put_uleb(body, c);
	}
	std::uint64_t end = 0;
	for (const Range &r : journal.saved.ranges) {
		put_uleb(body, r.begin - end);
		put_uleb(body, r.end - r.begin);
		end = r.end;
	}
	std::uint64_t place = 0;
	for (const OverlayField &f : differences) {
		put_uleb(body, f.place - place);
		place = f.place;
		for (unsigned i = 0; i < f.width(); ++i) {
			body.push_back(static_cast<std::byte>(f.value >> (8 * i)));
		}
	}
	body.insert(body.end(), journal.saved.data.begin(), journal.saved.data.end());
	std::vector<std::byte> out;
	put(out, kMagic);
	put(out, kJournalVersion);
	out.insert(out.end(), journal.patch_id.begin(), journal.patch_id.end());
	put(out, journal.old_size);
	put(out, journal.new_size);
	put(out, journal.order.size());
	put(out, journal.saved.ranges.size());
	put(out, journal.overlay.size());
	put(out, journal.slot_capacity);
	put(out, body.size());
	put(out, 0);
	out.resize(kHead + ZSTD_compressBound(body.size()));
	const std::size_t packed = zstd_compress(std::span(out).subspan(kHead), body, kJournalLevel);
	if (ZSTD_isError(packed) != 0) {
		return std::unexpected(make_error(ErrorCode::kOutOfMemory, 0, "out of memory"));
	}
	out.resize(kHead + packed);
	std::vector<std::byte> size;
	put(size, packed);
	std::ranges::copy(size, out.begin() + kHeadFields - 8);
	Hasher check;
	check.update(std::span(out).first(kHeadFields));
	check.update(std::span(out).subspan(kHead));
	const Hash digest = check.digest();
	std::ranges::copy(digest, out.begin() + kHeadFields);
	journal.slot_at = out.size();
	journal.records_at = journal.slot_at + journal.slot_capacity;
	return out;
}

std::array<std::byte, kRecordSize> encode_record(Record kind, std::uint64_t chunk, std::span<const std::byte> slot)
{
	std::vector<std::byte> fields;
	put(fields, static_cast<std::uint64_t>(kind));
	put(fields, chunk);
	put(fields, slot.size());
	const ChunkHash slot_check = chunk_hash(0, slot);
	fields.insert(fields.end(), slot_check.begin(), slot_check.end());
	const ChunkHash check = chunk_hash(1, fields);
	std::array<std::byte, kRecordSize> record{};
	std::ranges::copy(fields, record.begin());
	std::ranges::copy(check, record.begin() + static_cast<std::ptrdiff_t>(fields.size()));
	return record;
}

Error damaged(const std::filesystem::path &path) noexcept
{
	try {
		return make_error(ErrorCode::kInvalidArgument, 0,
				  path_text(path) + " is not an intact in-place journal");
	} catch (const std::exception &) {
		return make_error(ErrorCode::kInvalidArgument, 0, "the in-place journal is damaged");
	}
}

// Reads a journal whose head and saved bytes are intact and whose first record says it is ready, or none when the
// apply stopped before it was. Records after the first that is cut short or does not follow the order are left out.
std::expected<std::optional<Journal>, Error> load_journal(UpdateFile &file, const std::filesystem::path &path)
{
	std::array<std::byte, kHead> head{};
	if (file.size() < kHead) {
		return std::nullopt;
	}
	if (!file.read(0, head)) {
		return std::unexpected(file.error("read"));
	}
	const std::uint64_t magic = get(head, 0);
	if (magic != kMagic) {
		if (magic == 0) {
			return std::nullopt;
		}
		return std::unexpected(damaged(path));
	}
	if (get(head, 8) != kJournalVersion) {
		return std::unexpected(damaged(path));
	}
	Journal journal;
	std::ranges::copy(std::span(head).subspan(16, journal.patch_id.size()), journal.patch_id.begin());
	journal.old_size = get(head, 48);
	journal.new_size = get(head, 56);
	const std::uint64_t chunks = get(head, 64);
	const std::uint64_t ranges = get(head, 72);
	const std::uint64_t fields = get(head, 80);
	journal.slot_capacity = get(head, 88);
	const std::uint64_t raw = get(head, 96);
	const std::uint64_t packed = get(head, 104);
	// What a body can hold: up to 18 bytes a field and 2 saved bytes per old byte, besides the order and ranges.
	const std::uint64_t most = add(add(journal.old_size, 1) * 20, add(chunks, ranges) * 20);
	if (packed > file.size() - kHead || raw > most || fields > journal.old_size) {
		return std::nullopt;
	}
	std::vector<std::byte> frame(static_cast<std::size_t>(packed));
	if (!file.read(kHead, frame)) {
		return std::unexpected(file.error("read"));
	}
	Hasher check;
	check.update(std::span(head).first(kHeadFields));
	check.update(frame);
	const Hash digest = check.digest();
	if (!std::ranges::equal(digest, std::span(head).subspan(kHeadFields, digest.size()))) {
		return std::nullopt;
	}
	std::vector<std::byte> body(static_cast<std::size_t>(raw));
	if (zstd_decompress(body, frame) != body.size()) {
		return std::unexpected(damaged(path));
	}
	frame = {};
	std::size_t at = 0;
	const auto uleb = [&]() -> std::optional<std::uint64_t> {
		return get_uleb([&]() -> std::optional<std::byte> {
			if (at == body.size()) {
				return std::nullopt;
			}
			return body[at++];
		});
	};
	journal.order.resize(static_cast<std::size_t>(chunks));
	for (std::uint64_t &c : journal.order) {
		const std::optional<std::uint64_t> value = uleb();
		if (!value) {
			return std::unexpected(damaged(path));
		}
		c = *value;
	}
	std::uint64_t saved_bytes = 0;
	std::uint64_t end = 0;
	journal.saved.ranges.resize(static_cast<std::size_t>(ranges));
	for (Range &r : journal.saved.ranges) {
		const std::optional<std::uint64_t> gap = uleb();
		const std::optional<std::uint64_t> length = uleb();
		if (!gap || !length || *length == 0 || *gap > journal.old_size - end ||
		    *length > journal.old_size - end - *gap) {
			return std::unexpected(damaged(path));
		}
		r = {end + *gap, end + *gap + *length};
		end = r.end;
		saved_bytes += *length;
	}
	std::uint64_t place = 0;
	journal.overlay.resize(static_cast<std::size_t>(fields));
	for (OverlayField &f : journal.overlay) {
		const std::optional<std::uint64_t> step = uleb();
		if (!step || *step > std::numeric_limits<std::uint64_t>::max() - place) {
			return std::unexpected(damaged(path));
		}
		place += *step;
		f = {place, 0};
		if (f.location() > journal.old_size || journal.old_size - f.location() < f.width() ||
		    body.size() - at < f.width()) {
			return std::unexpected(damaged(path));
		}
		for (unsigned i = 0; i < f.width(); ++i) {
			f.value |= static_cast<std::uint64_t>(body[at++]) << (8 * i);
		}
	}
	if (body.size() - at != saved_bytes) {
		return std::unexpected(damaged(path));
	}
	journal.saved.data.assign(body.begin() + static_cast<std::ptrdiff_t>(at), body.end());
	journal.saved.index();
	journal.slot_at = kHead + packed;
	journal.records_at = add(journal.slot_at, journal.slot_capacity);
	std::optional<std::uint64_t> slot_length;
	ChunkHash slot_check{};
	for (;; ++journal.records) {
		std::array<std::byte, kRecordSize> record{};
		const std::uint64_t record_at = journal.records_at + (journal.records * kRecordSize);
		if (record_at > file.size() || file.size() - record_at < kRecordSize) {
			break;
		}
		if (!file.read(record_at, record)) {
			return std::unexpected(file.error("read"));
		}
		if (chunk_hash(1, std::span(record).first(kRecordFields + 16)) != hash_at(record, kRecordFields + 16)) {
			break;
		}
		const std::uint64_t kind = get(record, 0);
		const std::uint64_t chunk = get(record, 8);
		const bool ready = kind == static_cast<std::uint64_t>(Record::kReady);
		if ((journal.records == 0) != ready) {
			break;
		}
		if (!ready) {
			if (journal.done == journal.order.size() || chunk != journal.order[journal.done]) {
				return std::unexpected(damaged(path));
			}
			if (kind == static_cast<std::uint64_t>(Record::kDone)) {
				++journal.done;
				slot_length.reset();
			} else if (kind == static_cast<std::uint64_t>(Record::kSlot) &&
				   get(record, 16) <= journal.slot_capacity) {
				slot_length = get(record, 16);
				slot_check = hash_at(record, kRecordFields);
			} else {
				return std::unexpected(damaged(path));
			}
		}
	}
	if (journal.records == 0) {
		return std::nullopt;
	}
	// The slot holds the bytes of the last slot record only: each chunk's slot replaces the one before.
	if (slot_length) {
		std::vector<std::byte> data(static_cast<std::size_t>(*slot_length));
		if (!file.read(journal.slot_at, data)) {
			return std::unexpected(file.error("read"));
		}
		if (chunk_hash(0, data) != slot_check) {
			return std::unexpected(damaged(path));
		}
		journal.slot.emplace();
		journal.slot->data = std::move(data);
	}
	return journal;
}

class InPlace {
public:
	InPlace(const std::filesystem::path &file, const std::filesystem::path &journal_path,
		std::span<const std::byte> patch, const ApplyOptions &options, const InPlaceOptions &in_place,
		InPlaceFaults *faults)
		: file_path_(file),
		  journal_path_(journal_path),
		  patch_(patch),
		  options_(options),
		  in_place_(in_place),
		  steps_(faults),
		  threads_(thread_count(options.threads)),
		  workers_(threads_)
	{
	}

	std::expected<void, Error> run()
	{
		std::expected<UpdateFile, Error> target = UpdateFile::open(file_path_, false);
		if (!target) {
			return std::unexpected(std::move(target.error()));
		}
		target_ = std::make_unique<UpdateFile>(std::move(*target));
		const Hash patch_id = hash_of(patch_, &workers_);
		std::error_code error;
		if (std::filesystem::exists(journal_path_, error)) {
			std::expected<UpdateFile, Error> journal_file = UpdateFile::open(journal_path_, false);
			if (!journal_file) {
				return std::unexpected(std::move(journal_file.error()));
			}
			std::expected<std::optional<Journal>, Error> loaded =
				load_journal(*journal_file, journal_path_);
			if (!loaded) {
				return std::unexpected(std::move(loaded.error()));
			}
			if (*loaded) {
				if ((*loaded)->patch_id != patch_id) {
					return std::unexpected(make_error(
						ErrorCode::kExists, 0,
						path_text(file_path_) +
							" is being rebuilt in place from another patch; finish that first"));
				}
				journal_ = std::move(**loaded);
				journal_file_ = std::make_unique<UpdateFile>(std::move(*journal_file));
				return resume();
			}
		}
		return start(patch_id);
	}

private:
	std::uint64_t memory_limit() const noexcept
	{
		return options_.memory_limit != 0 ? options_.memory_limit : default_apply_memory_limit();
	}

	std::expected<void, Error> map_target()
	{
		target_->unmap();
		std::expected<std::span<const std::byte>, Error> mapped = target_->map();
		if (!mapped) {
			return std::unexpected(std::move(mapped.error()));
		}
		mapping_ = *mapped;
#if defined(__linux__) || defined(_WIN32)
		guard_ = !mapping_.empty() && install_read_guard() ? guard_mapped_read : nullptr;
#else
		guard_ = nullptr;
#endif
		return {};
	}

	std::expected<void, Error> decode(bool read_old)
	{
		ApplyOptions options = options_;
		if (!read_old) {
			options.verify_old = false;
		}
		std::expected<DecodedPatch, Error> decoded =
			decode_patch(mapping_.first(std::min<std::size_t>(mapping_.size(), patch_old_size_)), guard_,
				     patch_, options, threads_, read_old);
		if (!decoded) {
			return std::unexpected(std::move(decoded.error()));
		}
		decoded_ = std::make_unique<DecodedPatch>(std::move(*decoded));
		const Header &header = decoded_->header;
		for (std::size_t c = 0; c < decoded_->chunks.size(); ++c) {
			const auto &parts = decoded_->sections[c];
			if (const char *wrong = check_sections(parts[kControl], parts[kRuns], parts[kOthers],
							       parts[kLiterals], header.old_size,
							       header.chunk_length(c), header.control_size);
			    wrong != nullptr) {
				return std::unexpected(
					make_error(ErrorCode::kInvalidPatch, decoded_->chunk_offsets[c], wrong));
			}
		}
		reads_ = chunk_reads(*decoded_);
		return {};
	}

	Sources sources() const noexcept
	{
		return {.old = mapping_.first(std::min<std::size_t>(
				mapping_.size(), static_cast<std::size_t>(decoded_->header.old_size))),
			.guard = guard_,
			.saved = &journal_.saved,
			.slot = nullptr,
			.overlay = journal_.overlay};
	}

	// Chunks rebuilt at once when the new file is not held whole.
	std::size_t batch() const noexcept
	{
		const std::uint64_t room = memory_limit() - std::min(memory_limit(), decoded_->memory);
		return static_cast<std::size_t>(std::clamp<std::uint64_t>(
			room / std::max<std::uint64_t>(1, decoded_->header.chunk_size), 1, std::max(1U, threads_)));
	}

	std::expected<void, Error> start(const Hash &patch_id)
	{
		std::error_code error;
		std::filesystem::remove(journal_path_, error);
		if (error) {
			return std::unexpected(system_error("cannot delete", journal_path_, error));
		}
		if (std::expected<void, Error> peeked = peek(); !peeked) {
			return peeked;
		}
		if (target_->size() != patch_old_size_) {
			return std::unexpected(
				make_error(ErrorCode::kOldMismatch, 0, "the old file's size does not match the patch"));
		}
		if (std::expected<void, Error> mapped = map_target(); !mapped) {
			return mapped;
		}
		if (std::expected<void, Error> decoded = decode(true); !decoded) {
			return decoded;
		}
		const Header &header = decoded_->header;
		Order order = order_chunks(header, reads_);
		journal_.patch_id = patch_id;
		journal_.old_size = header.old_size;
		journal_.new_size = header.new_size;
		journal_.order = std::move(order.chunks);
		journal_.saved.ranges = std::move(order.saved);
		if (!fill(journal_.saved, sources().old, guard_)) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the file failed"));
		}
		journal_.overlay = std::move(decoded_->overlay);
		journal_.slot_capacity = order.slot;
		if (std::expected<void, Error> checked = check_new(); !checked) {
			return checked;
		}
		std::vector<OverlayField> differences = journal_.overlay;
		if (!shift_values(differences, sources(), false)) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the file failed"));
		}
		std::expected<std::vector<std::byte>, Error> journal_bytes = encode_journal(journal_, differences);
		if (!journal_bytes) {
			return std::unexpected(std::move(journal_bytes.error()));
		}
		differences = {};
		std::vector<std::byte> encoded = std::move(*journal_bytes);
		const std::uint64_t scratch =
			add(journal_.records_at, (1 + (2 * journal_.order.size())) * std::uint64_t{kRecordSize});
		if (in_place_.scratch_limit != 0 && scratch > in_place_.scratch_limit) {
			return std::unexpected(make_error(ErrorCode::kLimits, 0,
							  "rebuilding the file in place needs a journal of " +
								  std::to_string(scratch) +
								  " bytes, more than the scratch budget allows"));
		}
		std::expected<UpdateFile, Error> journal_file = UpdateFile::open(journal_path_, true);
		if (!journal_file) {
			return std::unexpected(std::move(journal_file.error()));
		}
		journal_file_ = std::make_unique<UpdateFile>(std::move(*journal_file));
		if (std::expected<void, Error> written = write_step(*journal_file_, 0, encoded, steps_); !written) {
			return written;
		}
		encoded = {};
		if (std::expected<void, Error> synced = sync_step(*journal_file_, in_place_.flush, steps_); !synced) {
			return synced;
		}
		if (in_place_.flush) {
			if (std::expected<void, Error> synced = sync_folder(folder_of(journal_path_)); !synced) {
				return synced;
			}
		}
		if (std::expected<void, Error> recorded = record(Record::kReady, 0, {}); !recorded) {
			return recorded;
		}
		return write_chunks();
	}

	// Reads the patch's header for what start() needs before decoding: the old size, and whether the patch is one
	// this can apply.
	std::expected<void, Error> peek()
	{
		std::expected<PatchInfo, Error> info = weld::inspect(patch_);
		if (!info) {
			return std::unexpected(std::move(info.error()));
		}
		if (info->compressed_streams != 0 || transformed(patch_)) {
			return std::unexpected(
				make_error(ErrorCode::kUnsupported, 0,
					   "a patch that rebuilds compressed streams cannot be applied in place"));
		}
		patch_old_size_ = static_cast<std::size_t>(info->old_size);
		return {};
	}

	static bool transformed(std::span<const std::byte> patch) noexcept
	{
		SpanSource source{patch};
		std::array<std::byte, kHeaderBufferSize> buffer{};
		PatchInput input(patch_reader(source), buffer);
		const std::expected<Header, Error> header = decode_header(input);
		return header && header->transformed();
	}

	static std::filesystem::path folder_of(const std::filesystem::path &path)
	{
		return path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
	}

	// Rebuilds every chunk from old as it is, which a crash cannot have touched yet, and checks the new file's hash
	// before anything is written. The new file is kept when the memory limit allows.
	std::expected<void, Error> check_new()
	{
		const Header &header = decoded_->header;
		const std::uint64_t count = header.chunk_count();
		const Sources from = sources();
		report(options_.progress, Phase::kRebuild, 0, header.new_size);
		if (add(decoded_->memory, header.new_size) <= memory_limit()) {
			built_ = std::make_unique_for_overwrite<std::byte[]>(static_cast<std::size_t>(header.new_size));
			const std::span<std::byte> all(built_.get(), static_cast<std::size_t>(header.new_size));
			std::vector<std::uint64_t> chunks(static_cast<std::size_t>(count));
			std::vector<std::span<std::byte>> outs(chunks.size());
			for (std::size_t c = 0; c < chunks.size(); ++c) {
				chunks[c] = c;
				const Range w = written_by(header, c);
				outs[c] = all.subspan(static_cast<std::size_t>(w.begin),
						      static_cast<std::size_t>(w.end - w.begin));
			}
			if (std::optional<Error> failed = rebuild_all(*decoded_, chunks, outs, from, from, workers_)) {
				return std::unexpected(std::move(*failed));
			}
			report(options_.progress, Phase::kRebuild, header.new_size, header.new_size);
			if (!header.matches(header.new_hash, hash_of(all, &workers_))) {
				return std::unexpected(make_error(ErrorCode::kNewMismatch, patch_.size(),
								  "the new file's hash does not match the patch"));
			}
			return {};
		}
		Hasher hasher;
		const std::size_t step = batch();
		std::vector<std::unique_ptr<std::byte[]>> buffers(step);
		for (std::uint64_t first = 0; first < count; first += step) {
			if (options_.stop.stop_requested()) {
				return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
			}
			const std::size_t size = static_cast<std::size_t>(std::min<std::uint64_t>(step, count - first));
			std::vector<std::uint64_t> chunks(size);
			std::vector<std::span<std::byte>> outs(size);
			for (std::size_t i = 0; i < size; ++i) {
				chunks[i] = first + i;
				if (!buffers[i]) {
					buffers[i] = std::make_unique_for_overwrite<std::byte[]>(
						static_cast<std::size_t>(header.chunk_size));
				}
				outs[i] = {buffers[i].get(), static_cast<std::size_t>(header.chunk_length(first + i))};
			}
			if (std::optional<Error> failed = rebuild_all(*decoded_, chunks, outs, from, from, workers_)) {
				return std::unexpected(std::move(*failed));
			}
			for (const std::span<std::byte> out : outs) {
				hasher.update(out);
			}
			report(options_.progress, Phase::kRebuild,
			       std::min(header.new_size, (first + size) * header.chunk_size), header.new_size);
		}
		if (!header.matches(header.new_hash, hasher.digest())) {
			return std::unexpected(make_error(ErrorCode::kNewMismatch, patch_.size(),
							  "the new file's hash does not match the patch"));
		}
		return {};
	}

	std::expected<void, Error> record(Record kind, std::uint64_t chunk, std::span<const std::byte> slot)
	{
		const std::array<std::byte, kRecordSize> bytes = encode_record(kind, chunk, slot);
		if (std::expected<void, Error> written = write_step(
			    *journal_file_, journal_.records_at + (journal_.records * kRecordSize), bytes, steps_);
		    !written) {
			return written;
		}
		++journal_.records;
		return sync_step(*journal_file_, in_place_.flush, steps_);
	}

	std::expected<void, Error> resume()
	{
		std::expected<PatchInfo, Error> info = weld::inspect(patch_);
		if (!info) {
			return std::unexpected(std::move(info.error()));
		}
		patch_old_size_ = static_cast<std::size_t>(info->old_size);
		const std::uint64_t whole = std::max(journal_.old_size, journal_.new_size);
		const bool all_done = journal_.done == journal_.order.size();
		const bool size_known = target_->size() == whole || target_->size() == journal_.old_size ||
					(all_done && target_->size() == journal_.new_size);
		if (info->old_size != journal_.old_size || info->new_size != journal_.new_size || !size_known) {
			return std::unexpected(
				make_error(ErrorCode::kOldMismatch, 0, "the file does not match its in-place journal"));
		}
		if (target_->size() < whole && !all_done) {
			if (std::expected<void, Error> grown = grow(); !grown) {
				return grown;
			}
		}
		if (std::expected<void, Error> mapped = map_target(); !mapped) {
			return mapped;
		}
		if (std::expected<void, Error> decoded = decode(false); !decoded) {
			return decoded;
		}
		const Header &header = decoded_->header;
		std::vector<bool> seen(static_cast<std::size_t>(header.chunk_count()));
		bool permutation = journal_.order.size() == seen.size();
		for (const std::uint64_t c : journal_.order) {
			permutation = permutation && c < seen.size() && !seen[static_cast<std::size_t>(c)];
			if (permutation) {
				seen[static_cast<std::size_t>(c)] = true;
			}
		}
		if (!permutation) {
			return std::unexpected(damaged(journal_path_));
		}
		if (header.chunk_hashes() && target_->size() >= header.new_size) {
			std::vector<std::uint8_t> matches(static_cast<std::size_t>(journal_.done));
			workers_.run(matches.size(), [&](std::size_t i) {
				const std::uint64_t c = journal_.order[i];
				const Range w = written_by(header, c);
				struct Job {
					std::span<const std::byte> bytes;
					std::uint64_t c = 0;
					ChunkHash hash{};
				} job{mapping_.subspan(static_cast<std::size_t>(w.begin),
						       static_cast<std::size_t>(w.end - w.begin)),
				      c};
				const bool read = read_old(
					mapping_, guard_,
					[](void *context) {
						auto *j = static_cast<Job *>(context);
						j->hash = chunk_hash(j->c, j->bytes);
					},
					&job);
				matches[i] = read && job.hash == decoded_->chunks[c].hash ? 1 : 0;
			});
			if (std::ranges::find(matches, std::uint8_t{0}) != matches.end()) {
				return std::unexpected(make_error(ErrorCode::kOldMismatch, 0,
								  "the file does not match its in-place journal"));
			}
		}
		if (journal_.slot) {
			journal_.slot->ranges = own_reads(journal_.order[static_cast<std::size_t>(journal_.done)]);
			journal_.slot->index();
			std::uint64_t slot_bytes = 0;
			for (const Range &r : journal_.slot->ranges) {
				slot_bytes += r.end - r.begin;
			}
			if (slot_bytes != journal_.slot->data.size()) {
				return std::unexpected(damaged(journal_path_));
			}
		}
		Sources from = sources();
		from.slot = journal_.slot ? &*journal_.slot : nullptr;
		if (journal_.done < journal_.order.size() && !shift_values(journal_.overlay, from, true)) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the file failed"));
		}
		return write_chunks();
	}

	std::expected<void, Error> grow()
	{
		target_->unmap();
		mapping_ = {};
		if (std::expected<void, Error> grown = resize_step(*target_, journal_.new_size, steps_); !grown) {
			return grown;
		}
		return sync_step(*target_, in_place_.flush, steps_);
	}

	// Writes the chunks from the journal's done count on, in its order, then ends the file at its new size and
	// checks it.
	std::expected<void, Error> write_chunks()
	{
		const Header &header = decoded_->header;
		if (journal_.done == 0 && target_->size() < header.new_size) {
			if (std::expected<void, Error> grown = grow(); !grown) {
				return grown;
			}
			if (std::expected<void, Error> mapped = map_target(); !mapped) {
				return mapped;
			}
		}
		const Sources from = sources();
		std::optional<Saved> pending_slot = std::move(journal_.slot);
		journal_.slot.reset();
		const std::size_t step = built_ ? 1 : batch();
		std::vector<std::unique_ptr<std::byte[]>> buffers(built_ ? 0 : step);
		std::uint64_t written = 0;
		for (std::uint64_t i = 0; i < journal_.done; ++i) {
			written += header.chunk_length(journal_.order[static_cast<std::size_t>(i)]);
		}
		report(options_.progress, Phase::kWrite, written, header.new_size);
		for (std::uint64_t at = journal_.done; at < journal_.order.size();) {
			if (options_.stop.stop_requested()) {
				return std::unexpected(make_error(ErrorCode::kCancelled, 0, "cancelled"));
			}
			const std::size_t size =
				static_cast<std::size_t>(std::min<std::uint64_t>(step, journal_.order.size() - at));
			const std::span<const std::uint64_t> chunks =
				std::span(journal_.order).subspan(static_cast<std::size_t>(at), size);
			std::vector<std::span<const std::byte>> outs(size);
			if (built_) {
				const Range w = written_by(header, chunks[0]);
				outs[0] = {built_.get() + w.begin, static_cast<std::size_t>(w.end - w.begin)};
			} else {
				std::vector<std::span<std::byte>> rooms(size);
				for (std::size_t i = 0; i < size; ++i) {
					if (!buffers[i]) {
						buffers[i] = std::make_unique_for_overwrite<std::byte[]>(
							static_cast<std::size_t>(header.chunk_size));
					}
					rooms[i] = {buffers[i].get(),
						    static_cast<std::size_t>(header.chunk_length(chunks[i]))};
					outs[i] = rooms[i];
				}
				Sources first = from;
				if (pending_slot) {
					first.slot = &*pending_slot;
				}
				if (std::optional<Error> failed =
					    rebuild_all(*decoded_, chunks, rooms, from, first, workers_)) {
					return std::unexpected(std::move(*failed));
				}
			}
			for (std::size_t i = 0; i < size; ++i, ++at) {
				if (std::expected<void, Error> chunk_written =
					    write_chunk(chunks[i], outs[i], pending_slot.has_value());
				    !chunk_written) {
					return chunk_written;
				}
				pending_slot.reset();
				written += header.chunk_length(chunks[i]);
				report(options_.progress, Phase::kWrite, written, header.new_size);
			}
		}
		return finish();
	}

	// The ranges of old that chunk c reads from where it is written.
	std::vector<Range> own_reads(std::uint64_t c) const
	{
		std::vector<Range> own;
		for_each_inside(reads_[static_cast<std::size_t>(c)], written_by(decoded_->header, c),
				[&](Range r) { own.push_back(r); });
		return own;
	}

	// Saves the old bytes the chunk reads from its own place unless they are saved already, writes it, then records it.
	std::expected<void, Error> write_chunk(std::uint64_t c, std::span<const std::byte> bytes, bool slot_saved)
	{
		const std::vector<Range> own = own_reads(c);
		if (!own.empty() && !slot_saved) {
			Saved slot;
			slot.ranges = own;
			if (!fill(slot, sources().old, guard_)) {
				return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the file failed"));
			}
			if (std::expected<void, Error> written =
				    write_step(*journal_file_, journal_.slot_at, slot.data, steps_);
			    !written) {
				return written;
			}
			if (std::expected<void, Error> recorded = record(Record::kSlot, c, slot.data); !recorded) {
				return recorded;
			}
		}
		if (std::expected<void, Error> written =
			    write_step(*target_, written_by(decoded_->header, c).begin, bytes, steps_);
		    !written) {
			return written;
		}
		if (std::expected<void, Error> synced = sync_step(*target_, in_place_.flush, steps_); !synced) {
			return synced;
		}
		if (std::expected<void, Error> recorded = record(Record::kDone, c, {}); !recorded) {
			return recorded;
		}
		++journal_.done;
		return {};
	}

	std::expected<void, Error> finish()
	{
		const Header &header = decoded_->header;
		if (target_->size() != header.new_size) {
			target_->unmap();
			mapping_ = {};
			if (std::expected<void, Error> cut = resize_step(*target_, header.new_size, steps_); !cut) {
				return cut;
			}
			if (std::expected<void, Error> synced = sync_step(*target_, in_place_.flush, steps_); !synced) {
				return synced;
			}
			if (std::expected<void, Error> mapped = map_target(); !mapped) {
				return mapped;
			}
		}
		struct Job {
			std::span<const std::byte> bytes;
			Workers *workers = nullptr;
			Hash hash{};
		} job{mapping_.first(static_cast<std::size_t>(header.new_size)), &workers_};
		const bool read = read_old(
			mapping_, guard_,
			[](void *context) {
				auto *j = static_cast<Job *>(context);
				j->hash = hash_of(j->bytes, j->workers);
			},
			&job);
		if (!read) {
			return std::unexpected(make_error(ErrorCode::kIo, 0, "reading the file failed"));
		}
		if (!header.matches(header.new_hash, job.hash)) {
			return std::unexpected(make_error(ErrorCode::kNewMismatch, patch_.size(),
							  "the file rebuilt in place does not match the patch's hash"));
		}
		target_->unmap();
		mapping_ = {};
		journal_file_.reset();
		if (!steps_.next()) {
			return std::unexpected(crashed());
		}
		std::error_code error;
		std::filesystem::remove(journal_path_, error);
		if (error) {
			return std::unexpected(system_error("cannot delete", journal_path_, error));
		}
		if (in_place_.flush) {
			return sync_folder(folder_of(journal_path_));
		}
		return {};
	}

	const std::filesystem::path &file_path_;
	const std::filesystem::path &journal_path_;
	std::span<const std::byte> patch_;
	const ApplyOptions &options_;
	const InPlaceOptions &in_place_;
	Steps steps_;
	unsigned threads_;
	Workers workers_;
	std::unique_ptr<UpdateFile> target_;
	std::unique_ptr<UpdateFile> journal_file_;
	std::span<const std::byte> mapping_;
	ReadGuard guard_ = nullptr;
	std::size_t patch_old_size_ = 0;
	std::unique_ptr<DecodedPatch> decoded_;
	std::vector<std::vector<Range>> reads_;
	Journal journal_;
	std::unique_ptr<std::byte[]> built_;
};

} // namespace

std::expected<void, Error> apply_in_place(const std::filesystem::path &file, const std::filesystem::path &patch,
					  const ApplyOptions &options, const InPlaceOptions &in_place,
					  InPlaceFaults *faults) noexcept
{
	try {
		if (options.threads < 0) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidArgument, 0, "the thread count is negative"));
		}
		std::filesystem::path journal = in_place.journal;
		if (journal.empty()) {
			journal = file;
			journal += ".weld-journal";
		}
		std::error_code error;
		if (std::filesystem::equivalent(file, patch, error) ||
		    std::filesystem::equivalent(journal, patch, error) ||
		    std::filesystem::equivalent(journal, file, error)) {
			return std::unexpected(
				make_error(ErrorCode::kInvalidArgument, 0,
					   "the file, its journal and the patch must be distinct files"));
		}
		std::expected<InputFile, Error> patch_input = InputFile::open(patch);
		if (!patch_input) {
			return std::unexpected(std::move(patch_input.error()));
		}
		// The patch is held whole, so its bytes count against the limit before any of them is read.
		const std::uint64_t limit = options.memory_limit != 0 ? options.memory_limit
								      : default_apply_memory_limit();
		if (patch_input->size() >= limit) {
			return std::unexpected(
				make_error(ErrorCode::kLimits, 0, "the patch needs more memory than the limit allows"));
		}
		ApplyOptions within = options;
		within.memory_limit = limit - patch_input->size();
		std::vector<std::byte> patch_bytes(static_cast<std::size_t>(patch_input->size()));
		if (!patch_input->read(0, patch_bytes)) {
			return std::unexpected(patch_input->error());
		}
		InPlace run(file, journal, patch_bytes, within, in_place, faults);
		return run.run();
	} catch (...) {
		return std::unexpected(caught_error());
	}
}

} // namespace weld::detail

namespace weld {

std::expected<void, Error> apply_in_place(const std::filesystem::path &file, const std::filesystem::path &patch,
					  const ApplyOptions &options, const InPlaceOptions &in_place) noexcept
{
	return detail::apply_in_place(file, patch, options, in_place, nullptr);
}

} // namespace weld
