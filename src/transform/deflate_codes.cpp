#include "transform/deflate_codes.hpp"

#include "transform/deflate.hpp"

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail::deflate {
namespace coding {

bool BitSink::grow()
{
	std::size_t size = kOutputChunk;
	if (budget_ != nullptr) {
		auto left = budget_->load(std::memory_order_relaxed);
		do {
			if (left == 0) {
				failed_ = true;
				pending_ = 0;
				return false;
			}
			size = std::min<std::size_t>(left, kOutputChunk);
		} while (!budget_->compare_exchange_weak(left, left - size, std::memory_order_relaxed));
	}
	available_ = chunks_.emplace_back(size);
	return true;
}

void BitSink::append(Bytes data)
{
	if (measuring_) {
		return;
	}
	while (!data.empty()) {
		if (available_.empty() && !grow()) {
			return;
		}
		const auto count = std::min(data.size(), available_.size());
		std::memcpy(available_.data(), data.data(), count);
		data = data.subspan(count);
		available_ = available_.subspan(count);
	}
}

bool BitSink::align(unsigned padding)
{
	const unsigned room = (8 - pending_) % 8;
	if (padding >= (1U << room)) {
		return false;
	}
	put(padding, room);
	return !failed_;
}

void BitSink::finish(Piece &piece)
{
	if (!available_.empty()) {
		const auto unused = available_.size();
		auto &last = chunks_.back();
		last.resize(last.size() - unused);
		last.shrink_to_fit();
		if (budget_ != nullptr) {
			budget_->fetch_add(unused, std::memory_order_relaxed);
		}
	}
	piece.chunks = std::move(chunks_);
	piece.pending = pending_;
	piece.tail = buffer_;
	piece.complete = !failed_;
}

namespace {

class BitSource {
public:
	explicit BitSource(Bytes data) : data_(data) {}
	// Bytes that wide_refill needs left.
	static constexpr std::size_t kWide = 8;
	bool wide() const noexcept { return data_.size() - next_ >= kWide; }
	// Leaves at least 56 bits held. Only the whole bytes that fit count as read, and the bits past them are theirs.
	void wide_refill() noexcept
	{
		std::uint64_t chunk = 0;
		std::memcpy(&chunk, data_.data() + next_, sizeof(chunk));
		if constexpr (std::endian::native == std::endian::big) {
			chunk = std::byteswap(chunk);
		}
		bits_ |= chunk << held_;
		next_ += (63 - held_) / 8;
		held_ |= 56U;
	}
	std::uint64_t bits() const noexcept { return bits_; }
	void skip(unsigned count) noexcept
	{
		bits_ >>= count;
		held_ -= count;
	}
	// Drops the bits past the held ones, which the other readers take to be zero.
	void settle() noexcept { bits_ &= (std::uint64_t{1} << held_) - 1; }
	unsigned peek(unsigned width) noexcept
	{
		if (held_ < width && data_.size() - next_ >= 4) {
			std::uint32_t chunk = 0;
			std::memcpy(&chunk, data_.data() + next_, sizeof(chunk));
			if constexpr (std::endian::native == std::endian::big) {
				chunk = std::byteswap(chunk);
			}
			bits_ |= static_cast<std::uint64_t>(chunk) << held_;
			next_ += 4;
			held_ += 32;
		}
		while (held_ < width && next_ < data_.size()) {
			bits_ |= static_cast<std::uint64_t>(data_[next_++]) << (held_ % 64);
			held_ += 8;
		}
		return static_cast<unsigned>(bits_) & ((1U << width) - 1);
	}
	bool discard(unsigned count) noexcept
	{
		if (held_ < count) {
			return false;
		}
		bits_ >>= count;
		held_ -= count;
		return true;
	}
	std::optional<unsigned> read(unsigned width) noexcept
	{
		const unsigned result = peek(width);
		if (!discard(width)) {
			return std::nullopt;
		}
		return result;
	}
	unsigned padding() noexcept { return peek(held_ % 8); }
	std::size_t consumed() const noexcept { return next_ - (held_ / 8); }
	unsigned bit() const noexcept { return (0U - held_) % 8; }
	std::optional<Bytes> stored() noexcept
	{
		if (padding() != 0) {
			return std::nullopt;
		}
		// Start the stored block header at the first whole byte, including any bytes read ahead.
		next_ = consumed();
		held_ = 0;
		bits_ = 0;
		const auto length = read(16);
		const auto inverse = read(16);
		if (!length || !inverse || (*length ^ *inverse) != 65535 || *length > data_.size() - next_) {
			return std::nullopt;
		}
		const auto part = data_.subspan(next_, *length);
		next_ += *length;
		return part;
	}

private:
	Bytes data_;
	std::size_t next_ = 0;
	unsigned held_ = 0;
	std::uint64_t bits_ = 0;
};

// Canonical codes in ascending length and symbol order. Only their low bits are reversed on the wire.
struct Canonical {
	std::array<unsigned, kMaxBits + 1> first{};
	std::array<unsigned, kMaxBits + 1> count{};
	bool build(std::span<const std::uint8_t> widths, bool meta) noexcept
	{
		count.fill(0);
		for (auto width : widths) {
			if (width > kMaxBits) {
				return false;
			}
			if (width != 0) {
				++count[width];
			}
		}
		unsigned next = 0;
		unsigned longest = 0;
		for (unsigned width = 1; width <= kMaxBits; ++width) {
			first[width] = next << 1U;
			next = first[width] + count[width];
			if (next > (1U << width)) {
				return false;
			}
			if (count[width] != 0) {
				longest = width;
			}
		}
		return next == (1U << kMaxBits) || longest == 0 || (!meta && longest == 1);
	}
};

unsigned reverse_code(unsigned value, unsigned width) noexcept
{
	unsigned reversed = 0;
	for (unsigned i = 0; i < width; ++i) {
		reversed = (reversed << 1U) | (value & 1U);
		value >>= 1U;
	}
	return reversed;
}

// What a code of up to kFast bits stands for: its symbol, and for a length or distance the least one it codes and the
// extra bits to add to that. Its width is 0 when the bits start a longer code or none.
class Entry {
public:
	Entry() noexcept = default;
	Entry(unsigned symbol, unsigned width, Range range) noexcept
		: value_(width | (range.bits << 4U) | (symbol << 8U) | (range.base << 17U))
	{
	}
	unsigned width() const noexcept { return value_ & 15U; }
	unsigned extra() const noexcept { return (value_ >> 4U) & 15U; }
	unsigned symbol() const noexcept { return (value_ >> 8U) & 511U; }
	unsigned base() const noexcept { return value_ >> 17U; }

private:
	std::uint32_t value_ = 0;
};

enum class Use : std::uint8_t { kLiterals, kDistances, kMeta };

class Decoder {
public:
	bool build(std::span<const std::uint8_t> lengths, Use use) noexcept
	{
		if (!codes_.build(lengths, use == Use::kMeta)) {
			return false;
		}
		fast_.fill({});
		unsigned offset = 0;
		for (unsigned width = 1; width <= kMaxBits; ++width) {
			offsets_[width] = offset;
			offset += codes_.count[width];
		}
		auto positions = offsets_;
		auto next = codes_.first;
		for (unsigned symbol = 0; symbol < lengths.size(); ++symbol) {
			const unsigned width = lengths[symbol];
			if (width == 0) {
				continue;
			}
			symbols_[positions[width]++] = static_cast<std::uint16_t>(symbol);
			if (width <= kFast) {
				Range range{};
				if (use == Use::kLiterals && symbol > kEnd && symbol < kLiterals) {
					range = kLength[symbol - 257];
				} else if (use == Use::kDistances && symbol < kDistances) {
					range = kDistance[symbol];
				}
				const auto key = reverse_code(next[width]++, width);
				for (unsigned i = key; i < fast_.size(); i += 1U << width) {
					fast_[i] = Entry(symbol, width, range);
				}
			}
		}
		return true;
	}
	Entry entry(std::uint64_t bits) const noexcept { return fast_[bits & ((1U << kFast) - 1)]; }
	std::optional<unsigned> decode(BitSource &in) const noexcept
	{
		const Entry found = entry(in.peek(kFast));
		if (found.width() != 0) {
			if (!in.discard(found.width())) {
				return std::nullopt;
			}
			return found.symbol();
		}
		unsigned code = reverse_code(in.peek(kFast), kFast);
		if (!in.discard(kFast)) {
			return std::nullopt;
		}
		for (unsigned width = kFast + 1; width <= kMaxBits; ++width) {
			const auto bit = in.read(1);
			if (!bit) {
				break;
			}
			code = (code << 1U) | *bit;
			const auto ordinal = code - codes_.first[width];
			if (ordinal < codes_.count[width]) {
				return symbols_[offsets_[width] + ordinal];
			}
		}
		return std::nullopt;
	}

private:
	static constexpr unsigned kFast = 10;
	Canonical codes_;
	std::array<unsigned, kMaxBits + 1> offsets_{};
	std::array<std::uint16_t, 288> symbols_{};
	std::array<Entry, 1U << kFast> fast_{};
};

class Encoder {
public:
	bool build(std::span<const std::uint8_t> lengths, Use use) noexcept
	{
		Canonical codes;
		if (!codes.build(lengths, use == Use::kMeta)) {
			return false;
		}
		for (std::size_t i = 0; i < lengths.size(); ++i) {
			const auto width = lengths[i];
			symbols_[i] = {reverse_code(codes.first[width]++, width), width};
		}
		size_ = lengths.size();
		return true;
	}
	bool send(BitSink &out, unsigned symbol) const
	{
		if (symbol >= size_ || symbols_[symbol].width == 0) {
			return false;
		}
		const auto code = symbols_[symbol];
		out.put(code.bits, code.width);
		return true;
	}

private:
	struct Code {
		unsigned bits;
		unsigned width;
	};
	std::array<Code, 288> symbols_{};
	std::size_t size_ = 0;
};

template<class Alphabet> struct Tables {
	Alphabet literals;
	Alphabet distances;
};

template<class Alphabet> const Tables<Alphabet> &fixed()
{
	static const auto kTables = [] {
		Tables<Alphabet> tables;
		std::array<std::uint8_t, 32> distances{};
		distances.fill(5);
		tables.literals.build(kFixedLengths, Use::kLiterals);
		tables.distances.build(distances, Use::kDistances);
		return tables;
	}();
	return kTables;
}

struct ReadHeader {
	BitSource &in;
	Header *header;
	std::optional<unsigned> save(std::optional<unsigned> number) const
	{
		if (header != nullptr && number) {
			header->push_back(static_cast<std::uint8_t>(*number));
		}
		return number;
	}
	std::optional<unsigned> field(unsigned bits) const { return save(in.read(bits)); }
	std::optional<unsigned> symbol(const Decoder &decoder) const { return save(decoder.decode(in)); }
	static bool done() noexcept { return true; }
};

struct WriteHeader {
	BitSink &out;
	std::span<const std::uint8_t> numbers;
	std::optional<unsigned> field(unsigned bits)
	{
		if (numbers.empty() || numbers.front() >= (1U << bits)) {
			return std::nullopt;
		}
		const unsigned value = numbers.front();
		numbers = numbers.subspan(1);
		out.put(value, bits);
		return value;
	}
	std::optional<unsigned> symbol(const Encoder &encoder)
	{
		if (numbers.empty() || !encoder.send(out, numbers.front())) {
			return std::nullopt;
		}
		const unsigned value = numbers.front();
		numbers = numbers.subspan(1);
		return value;
	}
	bool done() const noexcept { return numbers.empty(); }
};

// The recipe carries the actual run choices. Reading a stream saves those choices and replay consumes them.
// Both operations expand the same runs, including repeats crossing the two alphabets.
template<class Alphabet, class Fields> bool dynamic(Tables<Alphabet> &tables, Fields fields)
{
	const auto literals = fields.field(5);
	const auto distances = fields.field(5);
	const auto lengths = fields.field(4);
	if (!literals || !distances || !lengths || *literals + 257 > kLiterals || *distances + 1 > kDistances) {
		return false;
	}
	std::array<std::uint8_t, kLengths> widths{};
	for (unsigned i = 0; i < *lengths + 4; ++i) {
		const auto width = fields.field(3);
		if (!width) {
			return false;
		}
		widths[kOrder[i]] = static_cast<std::uint8_t>(*width);
	}
	Alphabet meta;
	if (!meta.build(widths, Use::kMeta)) {
		return false;
	}
	std::array<std::uint8_t, kLiterals + kDistances> expanded{};
	const auto split = *literals + 257;
	const auto total = split + *distances + 1;
	unsigned at = 0;
	while (at < total) {
		const auto code = fields.symbol(meta);
		if (!code || (*code == 16 && at == 0)) {
			return false;
		}
		if (*code < 16) {
			expanded[at++] = static_cast<std::uint8_t>(*code);
			continue;
		}
		const auto extra = fields.field(repeat_bits(*code));
		if (!extra) {
			return false;
		}
		const auto count = *extra + (*code == 18 ? 11U : 3U);
		if (count > total - at) {
			return false;
		}
		const auto value = *code == 16 ? expanded[at - 1] : std::uint8_t{0};
		std::fill_n(expanded.begin() + at, count, value);
		at += count;
	}
	return fields.done() && expanded[kEnd] != 0 &&
	       tables.literals.build(std::span(expanded).first(split), Use::kLiterals) &&
	       tables.distances.build(std::span(expanded).subspan(split, total - split), Use::kDistances);
}

std::optional<Token> read_match(BitSource &in, const Decoder &distances, unsigned symbol) noexcept
{
	const auto length = kLength[symbol - 257];
	const auto more = in.read(length.bits);
	const auto code = distances.decode(in);
	if (!more || !code || *code >= kDistances) {
		return std::nullopt;
	}
	const auto distance = kDistance[*code];
	const auto low = in.read(distance.bits);
	if (!low) {
		return std::nullopt;
	}
	return Token{static_cast<std::uint16_t>(length.base + *more), static_cast<std::uint16_t>(distance.base + *low)};
}

// Writes a match's bytes, whose source may include bytes that it writes. May write up to 15 bytes past them.
void copy_match(std::byte *to, unsigned distance, unsigned length) noexcept
{
	const std::byte *from = to - distance;
	if (distance >= 16) {
		for (unsigned i = 0; i < length; i += 16) {
			std::memcpy(to + i, from + i, 16);
		}
		return;
	}
	if (distance == 1) {
		std::memset(to, static_cast<int>(*from), length);
		return;
	}
	// Seed the repeating pattern, then double its filled prefix without overlapping memcpy.
	unsigned made = distance;
	std::memcpy(to, from, made);
	while (made < length) {
		const auto n = std::min(made, length - made);
		std::memcpy(to + made, to, n);
		made += n;
	}
}

// Discovery only needs the two sizes. Validate distances and block headers
// exactly as in a full parse, without allocating the plaintext or token lists.
template<bool Measure = false> class Plaintext {
public:
	explicit Plaintext(std::span<std::byte> out) : out_(out), limit_(out.size()) {}
	Plaintext(Stream &stream, std::uint64_t limit) : stream_(&stream), limit_(limit) {}
	bool stored(Bytes bytes)
	{
		if (bytes.size() > limit_ - size_) {
			return false;
		}
		if constexpr (!Measure) {
			room(bytes.size());
			std::ranges::copy(bytes, out_.subspan(size_).begin());
		}
		size_ += bytes.size();
		return true;
	}
	bool decode(BitSource &in, const Tables<Decoder> &tables, Block &block)
	{
		const std::size_t first = tokens_;
		for (;;) {
			if (!decode_fast(in, tables)) {
				return false;
			}
			const auto symbol = tables.literals.decode(in);
			if (!symbol || *symbol >= kLiterals) {
				return false;
			}
			if (*symbol == kEnd) {
				block.count = tokens_ - first;
				return true;
			}
			if (size_ == limit_) {
				return false;
			}
			if constexpr (!Measure) {
				room(kMargin);
			}
			if (*symbol < kEnd) {
				if constexpr (!Measure) {
					out_[size_] = static_cast<std::byte>(*symbol);
				}
				++size_;
				keep({});
				continue;
			}
			const auto match = read_match(in, tables.distances, *symbol);
			if (!match || match->distance > size_ || match->length > limit_ - size_) {
				return false;
			}
			if constexpr (!Measure) {
				// Near the end of a fixed buffer there is no room to write past the match.
				for (unsigned i = 0; i < match->length; ++i) {
					out_[size_ + i] = out_[size_ + i - match->distance];
				}
			}
			size_ += match->length;
			keep(*match);
		}
	}
	bool inflate(Bytes bytes, std::uint64_t expected = 0)
	{
		if constexpr (!Measure) {
			// Most streams inflate to less than four times their size.
			room(static_cast<std::size_t>(std::min({limit_, 4 * expected, kFirstRoom})) + kMargin);
		}
		BitSource in(bytes);
		Tables<Decoder> tables;
		bool last = false;
		do {
			Block block;
			block.bit = static_cast<std::uint8_t>(in.bit());
			const auto flags = in.read(3);
			if (!flags || *flags >= 6) {
				return false;
			}
			block.type = static_cast<std::uint8_t>(*flags >> 1U);
			last = (*flags & 1U) != 0;
			block.last = last;
			if (block.type == kStored) {
				const auto data = in.stored();
				if (!data || !stored(*data)) {
					return false;
				}
				block.count = data->size();
			} else {
				if (block.type == kDynamic &&
				    !dynamic(tables, ReadHeader{in, !Measure && stream_ != nullptr ? &block.header
												   : nullptr})) {
					return false;
				}
				if (!decode(in, block.type == kFixed ? fixed<Decoder>() : tables, block)) {
					return false;
				}
			}
			if (!Measure && stream_ != nullptr) {
				stream_->blocks.push_back(std::move(block));
			}
		} while (!last);
		if (stream_ == nullptr) {
			return size_ == limit_ && in.consumed() == bytes.size();
		}
		if constexpr (!Measure) {
			stream_->plain.resize(size_);
			stream_->tokens.resize(tokens_);
		}
		stream_->size = in.consumed();
		stream_->tail = static_cast<std::uint8_t>(in.padding());
		return true;
	}

	std::size_t size() const noexcept { return size_; }

private:
	// The longest match and what copy_match may write past it.
	static constexpr std::size_t kMargin = kMaxMatch + 16;
	static constexpr std::uint64_t kFirstRoom = std::uint64_t{16} << 20;

	// Makes room for count more bytes of a parse's plaintext. The end of inflate cuts what is not used.
	void room(std::size_t count)
	{
		if (stream_ != nullptr && out_.size() - size_ < count) {
			stream_->plain.resize(std::max(size_ + count, 2 * out_.size()));
			out_ = stream_->plain;
		}
	}

	// Where a parse's next tokens go, with room for as many as one step of the fast loop makes.
	Token *token_room(std::size_t used)
	{
		if (stream_ == nullptr) {
			return nullptr;
		}
		constexpr std::size_t kStep = 4;
		if (stream_->tokens.size() - used < kStep) {
			stream_->tokens.resize(std::max(std::size_t{1024}, 2 * stream_->tokens.size()));
		}
		return stream_->tokens.data() + used;
	}

	void keep(Token token)
	{
		if constexpr (!Measure) {
			if (Token *const to = token_room(tokens_); to != nullptr) {
				*to = token;
			}
		}
		++tokens_;
	}

	// Decodes while whole words of input and room for the longest match are left, up to a symbol that needs the careful
	// loop: the end of the block, a code past the tables, or one that is not valid.
	bool decode_fast(BitSource &source, const Tables<Decoder> &tables)
	{
		// The state in locals stays in registers. A literal's code takes 10 bits at most here, and a match 38.
		BitSource in = source;
		std::size_t size = size_;
		std::size_t used = tokens_;
		bool valid = true;
		while (in.wide() && limit_ - size >= kMargin) {
			std::byte *out = nullptr;
			Token *tokens = nullptr;
			if constexpr (!Measure) {
				size_ = size;
				room(kMargin);
				out = out_.data();
				tokens = token_room(used);
			}
			in.wide_refill();
			Entry entry = tables.literals.entry(in.bits());
			unsigned literals = 0;
			for (; literals < 3 && entry.symbol() < kEnd && entry.width() != 0; ++literals) {
				if constexpr (!Measure) {
					out[size] = static_cast<std::byte>(entry.symbol());
					if (tokens != nullptr) {
						*tokens++ = {};
					}
				}
				++size;
				++used;
				in.skip(entry.width());
				entry = tables.literals.entry(in.bits());
			}
			if (literals == 3) {
				continue;
			}
			if (literals == 2) {
				if (!in.wide()) {
					break;
				}
				in.wide_refill();
			}
			if (entry.width() == 0 || entry.symbol() == kEnd || entry.symbol() >= kLiterals) {
				break;
			}
			const BitSource before = in;
			in.skip(entry.width());
			const unsigned length =
				entry.base() + (static_cast<unsigned>(in.bits()) & ((1U << entry.extra()) - 1));
			in.skip(entry.extra());
			const Entry far = tables.distances.entry(in.bits());
			if (far.width() == 0 || far.symbol() >= kDistances) {
				in = before;
				break;
			}
			in.skip(far.width());
			const unsigned distance =
				far.base() + (static_cast<unsigned>(in.bits()) & ((1U << far.extra()) - 1));
			in.skip(far.extra());
			if (distance > size) {
				valid = false;
				break;
			}
			if constexpr (!Measure) {
				copy_match(out + size, distance, length);
				if (tokens != nullptr) {
					*tokens = {static_cast<std::uint16_t>(length),
						   static_cast<std::uint16_t>(distance)};
				}
			}
			size += length;
			++used;
		}
		in.settle();
		source = in;
		size_ = size;
		tokens_ = used;
		return valid;
	}

	std::span<std::byte> out_;
	Stream *stream_ = nullptr;
	std::uint64_t limit_;
	std::size_t size_ = 0;
	std::size_t tokens_ = 0;
};

bool write_tokens(BitSink &out, const Tables<Encoder> &tables, Bytes plain, std::span<const Token> tokens)
{
	std::size_t pos = 0;
	for (const auto token : tokens) {
		if (pos >= plain.size() || token.length > plain.size() - pos) {
			return false;
		}
		if (token.length == 0) {
			if (!tables.literals.send(out, static_cast<unsigned>(plain[pos++]))) {
				return false;
			}
		} else {
			const auto length = length_code(token.length);
			const auto distance = distance_code(token.distance);
			if (!tables.literals.send(out, 257 + length)) {
				return false;
			}
			out.put(token.length - kLength[length].base, kLength[length].bits);
			if (!tables.distances.send(out, distance)) {
				return false;
			}
			out.put(token.distance - kDistance[distance].base, kDistance[distance].bits);
			pos += token.length;
		}
	}
	return pos == plain.size() && tables.literals.send(out, kEnd) && !out.failed();
}

} // namespace

bool write_block(BitSink &out, const Encoding &encoding, bool last, Bytes plain, std::span<const Token> tokens)
{
	out.put((static_cast<unsigned>(encoding.type) << 1U) | static_cast<unsigned>(last), 3);
	if (encoding.type == kStored) {
		if (plain.size() > 65535 || !out.align(0)) {
			return false;
		}
		const auto length = static_cast<unsigned>(plain.size());
		out.put(length, 16);
		out.put(length ^ 65535U, 16);
		out.append(plain);
		return !out.failed();
	}
	if (encoding.type == kFixed) {
		return write_tokens(out, fixed<Encoder>(), plain, tokens);
	}
	Tables<Encoder> tables;
	return dynamic(tables, WriteHeader{out, encoding.header}) && write_tokens(out, tables, plain, tokens);
}

} // namespace coding

std::uint64_t measure(std::span<const std::byte> data, std::uint64_t max_plain, std::uint64_t &plain)
{
	Stream result;
	coding::Plaintext<true> reader(result, max_plain);
	if (!reader.inflate(data)) {
		return 0;
	}
	plain = reader.size();
	return result.size;
}

std::optional<Stream> parse(std::span<const std::byte> data, std::uint64_t max_plain, std::uint64_t expected)
{
	Stream result;
	if (!coding::Plaintext<>(result, max_plain).inflate(data, std::min<std::uint64_t>(data.size(), expected))) {
		return std::nullopt;
	}
	return result;
}

bool inflate(std::span<const std::byte> data, std::span<std::byte> out)
{
	return coding::Plaintext<>(out).inflate(data);
}

} // namespace weld::detail::deflate
