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
			bits_ |= static_cast<unsigned>(data_[next_++]) << held_;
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

class Decoder {
public:
	bool build(std::span<const std::uint8_t> lengths, bool meta = false) noexcept
	{
		if (!codes_.build(lengths, meta)) {
			return false;
		}
		fast_.fill(0);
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
				const auto key = reverse_code(next[width]++, width);
				for (unsigned i = key; i < fast_.size(); i += 1U << width) {
					fast_[i] = static_cast<std::uint16_t>((symbol << 4U) | width);
				}
			}
		}
		return true;
	}
	std::optional<unsigned> decode(BitSource &in) const noexcept
	{
		const auto entry = fast_[in.peek(kFast)];
		if (entry != 0) {
			if (!in.discard(entry & 15U)) {
				return std::nullopt;
			}
			return entry >> 4U;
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
	std::array<std::uint16_t, 1U << kFast> fast_{};
};

class Encoder {
public:
	bool build(std::span<const std::uint8_t> lengths, bool meta = false) noexcept
	{
		Canonical codes;
		if (!codes.build(lengths, meta)) {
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
		tables.literals.build(kFixedLengths);
		tables.distances.build(distances);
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
	if (!meta.build(widths, true)) {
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
	return fields.done() && expanded[kEnd] != 0 && tables.literals.build(std::span(expanded).first(split)) &&
	       tables.distances.build(std::span(expanded).subspan(split, total - split));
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
			if (stream_ != nullptr) {
				stream_->plain.insert(stream_->plain.end(), bytes.begin(), bytes.end());
			} else {
				std::ranges::copy(bytes, out_.subspan(size_).begin());
			}
		}
		size_ += bytes.size();
		return true;
	}
	bool decode(BitSource &in, const Tables<Decoder> &tables, Block &block)
	{
		for (;;) {
			const auto symbol = tables.literals.decode(in);
			if (!symbol || *symbol >= kLiterals) {
				return false;
			}
			if (*symbol == kEnd) {
				return true;
			}
			if (size_ == limit_) {
				return false;
			}
			Token token;
			if (*symbol < kEnd) {
				if constexpr (!Measure) {
					const auto byte = static_cast<std::byte>(*symbol);
					if (stream_ != nullptr) {
						stream_->plain.push_back(byte);
					} else {
						out_[size_] = byte;
					}
				}
				++size_;
			} else {
				const auto match = read_match(in, tables.distances, *symbol);
				if (!match || match->distance > size_ || match->length > limit_ - size_) {
					return false;
				}
				if constexpr (Measure) {
					size_ += match->length;
				} else {
					token = *match;
					auto plain = out_;
					if (stream_ != nullptr) {
						stream_->plain.resize(size_ + token.length);
						plain = stream_->plain;
					}
					// The source may include bytes produced by this same token.
					auto *dst = plain.data() + size_;
					const auto *from = dst - token.distance;
					if (token.distance >= token.length) {
						std::memcpy(dst, from, token.length);
					} else if (token.distance == 1) {
						std::memset(dst, static_cast<int>(*from), token.length);
					} else {
						// Seed the repeating pattern, then double its filled prefix without overlapping memcpy.
						unsigned made = token.distance;
						std::memcpy(dst, from, made);
						while (made < token.length) {
							const auto n = std::min<unsigned>(made, token.length - made);
							std::memcpy(dst + made, dst, n);
							made += n;
						}
					}
					size_ += token.length;
				}
			}
			if constexpr (!Measure) {
				if (stream_ != nullptr) {
					stream_->tokens.push_back(token);
				}
				++block.count;
			}
		}
	}
	bool inflate(Bytes bytes)
	{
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
		stream_->size = in.consumed();
		stream_->tail = static_cast<std::uint8_t>(in.padding());
		return true;
	}

	std::size_t size() const noexcept { return size_; }

private:
	std::span<std::byte> out_;
	Stream *stream_ = nullptr;
	std::uint64_t limit_;
	std::size_t size_ = 0;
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

std::optional<Stream> parse(std::span<const std::byte> data, std::uint64_t max_plain)
{
	Stream result;
	if (!coding::Plaintext<>(result, max_plain).inflate(data)) {
		return std::nullopt;
	}
	return result;
}

bool inflate(std::span<const std::byte> data, std::span<std::byte> out)
{
	return coding::Plaintext<>(out).inflate(data);
}

} // namespace weld::detail::deflate
