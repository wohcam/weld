#include "transform/deflate.hpp"

#include "core/parallel.hpp"
#include "core/types.hpp"
#include "transform/deflate_codes.hpp"
#include "transform/deflate_recipe.hpp"

#include <weld/io.hpp>

#if !WELD_IMPORT_STD
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#endif

namespace weld::detail::deflate {
namespace {

using coding::Bytes;
using coding::Encoding;
using coding::kMaxMatch;
using coding::kMinMatch;
using recipe::Boundary;
using recipe::Checkpoint;
using recipe::Method;
using recipe::Override;
using recipe::Recipe;

constexpr std::uint32_t kWindow = 32768;
constexpr std::uint32_t kLookahead = kMaxMatch + kMinMatch + 1;
constexpr std::uint32_t kReach = kWindow - kLookahead;
constexpr std::uint64_t kUnlimited = ~std::uint64_t{0};
constexpr std::size_t kBuffer = 16384;
// Bytes of plaintext between two checkpoints, and between two sections of a recording, at least.
constexpr std::size_t kSpacing = 1U << 20;

struct Level {
	unsigned good;
	unsigned lazy;
	unsigned nice;
	unsigned attempts;
	bool slow;
};

constexpr std::array<Level, 9> kLevels{{{4, 4, 8, 4, false},
					{4, 5, 16, 8, false},
					{4, 6, 32, 32, false},
					{4, 4, 16, 16, true},
					{8, 16, 32, 32, true},
					{8, 16, 128, 128, true},
					{8, 32, 128, 256, true},
					{32, 128, 258, 1024, true},
					{32, 258, 258, 4096, true}}};

std::uint32_t width(Token token) noexcept
{
	return token.length == 0 ? 1U : token.length;
}

std::uint32_t hash_at(Bytes window, std::uint32_t pos) noexcept
{
	const auto first = static_cast<std::uint32_t>(window[pos]);
	const auto second = static_cast<std::uint32_t>(window[pos + 1]);
	const auto third = static_cast<std::uint32_t>(window[pos + 2]);
	return ((first << 10U) ^ (second << 5U) ^ third) % kWindow;
}

// Positions are absolute. A sliding base still matters for deciding whether an entire block can be stored.
class Dictionary {
public:
	Dictionary(Bytes window, Level level)
		: window_(window),
		  size_(static_cast<std::uint32_t>(window.size() - kPadding)),
		  level_(level),
		  heads_(level.slow ? 0 : kWindow),
		  links_(level.slow ? 0 : kWindow)
	{
	}

	void insert_range(std::uint32_t first, std::uint32_t end) noexcept
	{
		for (auto pos = first; pos < end && pos + kMinMatch <= size_; ++pos) {
			insert(pos);
		}
	}

	unsigned search(Checkpoint &point, unsigned previous) noexcept
	{
		const auto pos = point.position;
		const auto remaining = size_ - pos;
		if (remaining < kMinMatch) {
			return 2;
		}
		// An overridden lazy match can leave the current position already inserted.
		const auto head = pos < point.inserted ? links_[pos % kWindow] : insert(pos);
		point.inserted = pos + 1;
		if (head == 0 || pos - head > kReach || previous >= level_.lazy) {
			return 2;
		}
		const auto limit = pos > kReach ? pos - kReach : 0;
		const auto nice = std::min(level_.nice, remaining);
		unsigned attempts = previous >= level_.good ? level_.attempts / 4 : level_.attempts;
		unsigned best = previous;
		// Look into the zero padding as deflate does. Clamp only after choosing the winning source.
		// Test both two-byte pairs before extending a candidate. memcpy supports unaligned input.
		const auto load = [&](std::uint32_t i) {
			std::uint16_t value = 0;
			std::memcpy(&value, window_.data() + i, sizeof(value));
			return value;
		};
		const auto first = load(pos);
		auto last = load(pos + best - 1);
		auto candidate = head;
		do {
			if (((load(candidate + best - 1) ^ last) | (load(candidate) ^ first)) != 0) {
				continue;
			}
			const auto length = 2U + static_cast<unsigned>(
							 common_prefix(window_.subspan(pos + 2, kMaxMatch - 2),
								       window_.subspan(candidate + 2, kMaxMatch - 2)));
			if (length > best) {
				best = length;
				last = load(pos + best - 1);
				point.source = candidate;
				if (best >= nice) {
					break;
				}
			}
		} while ((candidate = links_[candidate % kWindow]) > limit && --attempts != 0);
		return std::min(best, remaining);
	}

private:
	std::uint32_t insert(std::uint32_t pos) noexcept
	{
		const auto previous = std::exchange(heads_[hash_at(window_, pos)], pos);
		links_[pos % kWindow] = previous;
		return previous;
	}

	Bytes window_;
	std::uint32_t size_;
	Level level_;
	std::vector<std::uint32_t> heads_;
	std::vector<std::uint32_t> links_;
};

// The dictionary of the slow levels, which insert every position. The positions of one hash lie next to each other in
// order, so a search reads them in a row, and can look for a longer match among the positions of the rarest of the
// strings it must hold instead of those of its first.
class SortedDictionary {
public:
	SortedDictionary(Bytes window, Level level)
		: window_(window),
		  size_(static_cast<std::uint32_t>(window.size() - kPadding)),
		  level_(level),
		  starts_(level.slow ? kWindow + 1 : 0),
		  sorted_(level.slow ? 2 * std::size_t{kWindow} : 0),
		  slots_(level.slow ? 2 * std::size_t{kWindow} : 0)
	{
	}

	// The length of the longest match longer than previous among the level's number of positions with the hash of the one
	// searched at, the nearest of the longest, or 2. Leaves its source in point.
	unsigned search(Checkpoint &point, unsigned previous) noexcept
	{
		const auto pos = point.position;
		const auto remaining = size_ - pos;
		if (remaining < kMinMatch) {
			return 2;
		}
		point.inserted = pos + 1;
		if (previous >= level_.lazy) {
			return 2;
		}
		if (pos - base_ >= count_) {
			sort(pos);
		}
		// Positions from here on are relative to base_.
		const auto at = pos - base_;
		const unsigned slot = slots_[at];
		const unsigned bucket = starts_[hash_at(window_, pos)];
		if (slot == bucket) {
			return 2;
		}
		const std::uint16_t *candidate = &sorted_[slot - 1];
		// Position 0 is no source, and the nearest may lie as far back as kReach, the others not quite.
		if (at - *candidate > kReach || base_ + *candidate == 0) {
			return 2;
		}
		const unsigned attempts = previous >= level_.good ? level_.attempts / 4 : level_.attempts;
		const std::uint16_t *const last = &sorted_[slot - std::min(slot - bucket, attempts)];
		const std::uint32_t limit = pos > kReach ? pos - kReach - base_ : 0;
		const auto nice = std::min(level_.nice, remaining);
		const auto *const here = window_.data() + pos;
		const auto *const base = window_.data() + base_;
		const auto load = [](const std::byte *from) {
			std::uint32_t value = 0;
			std::memcpy(&value, from, sizeof(value));
			return value;
		};
		const auto starts_alike = [&](std::uint32_t from) {
			return ((load(base + from) ^ load(here)) & kFirstThree) == 0;
		};
		unsigned best = previous;
		// The candidates down to stop hold a string of the match shift bytes from where it starts.
		const std::uint16_t *stop = last;
		std::uint32_t shift = 0;
		// Goes on from a candidate for the start of a match, in the smallest bucket of the strings of a longer one.
		const auto choose = [&](const std::uint16_t *start) {
			candidate = start;
			stop = last;
			shift = 0;
			constexpr std::uint32_t kFew = 128;
			auto fewest = static_cast<std::uint32_t>(start - last) + 1;
			if (fewest < kFew) {
				return true;
			}
			std::uint32_t hash = 0;
			for (std::uint32_t k = 1; k <= best - 2 && at + k < count_; ++k) {
				const auto other = hash_at(window_, pos + k);
				const auto size = starts_[other + 1] - starts_[other];
				if (size < fewest) {
					fewest = size;
					shift = k;
					hash = other;
				}
			}
			if (shift == 0) {
				return true;
			}
			stop = &sorted_[starts_[hash]];
			const auto *const past = std::upper_bound(stop, stop + fewest, *start + shift);
			if (past == stop || past[-1] <= limit + shift) {
				return false;
			}
			candidate = past - 1;
			return true;
		};
		// Moves candidate to the next that ends in the last four bytes of a longer match.
		const auto find = [&] {
			const auto *const ends = base + best - 3 - shift;
			const auto wanted = load(here + best - 3);
			for (;;) {
				if (candidate - stop >= 4 && candidate[-4] > limit + shift) {
					if (load(ends + candidate[0]) == wanted) {
						return true;
					}
					if (load(ends + candidate[-1]) == wanted) {
						candidate -= 1;
						return true;
					}
					if (load(ends + candidate[-2]) == wanted) {
						candidate -= 2;
						return true;
					}
					if (load(ends + candidate[-3]) == wanted) {
						candidate -= 3;
						return true;
					}
					candidate -= 4;
					continue;
				}
				if (load(ends + candidate[0]) == wanted) {
					return true;
				}
				if (candidate == stop || candidate[-1] <= limit + shift) {
					return false;
				}
				--candidate;
			}
		};
		if (previous >= kMinMatch && !choose(candidate)) {
			return 2;
		}
		for (;;) {
			if (best >= kMinMatch && !find()) {
				break;
			}
			const std::uint32_t from = *candidate - shift;
			// Look into the zero padding as deflate does. Clamp only after choosing the winning source.
			if (starts_alike(from)) {
				const auto length =
					kMinMatch +
					static_cast<unsigned>(common_prefix(
						window_.subspan(pos + kMinMatch, kMaxMatch - kMinMatch),
						window_.subspan(base_ + from + kMinMatch, kMaxMatch - kMinMatch)));
				if (length > best) {
					const auto *const start = &sorted_[slots_[from]];
					if (start < last) {
						break;
					}
					best = length;
					point.source = base_ + from;
					if (best >= nice || start == last || start[-1] <= limit || !choose(start - 1)) {
						break;
					}
					continue;
				}
			}
			if (candidate == stop || candidate[-1] <= limit + shift) {
				break;
			}
			--candidate;
		}
		best = std::min(best, remaining);
		return best == kMinMatch && pos - point.source > 4096 ? 2 : best;
	}

private:
	static constexpr std::uint32_t kFirstThree = std::endian::native == std::endian::big ? 0xFFFFFF00U
											     : 0x00FFFFFFU;

	// Sorts the positions of the kWindow bytes that pos lies in and of those before them.
	void sort(std::uint32_t pos) noexcept
	{
		const auto block = pos / kWindow;
		base_ = block == 0 ? 0 : (block - 1) * kWindow;
		count_ = std::min((block + 1) * kWindow, size_ - kMinMatch + 1) - base_;
		std::ranges::fill(starts_, 0);
		for (std::uint32_t i = 0; i < count_; ++i) {
			++starts_[hash_at(window_, base_ + i)];
		}
		std::uint32_t end = 0;
		for (auto &start : starts_) {
			end += start;
			start = end;
		}
		for (std::uint32_t i = count_; i-- > 0;) {
			const auto slot = --starts_[hash_at(window_, base_ + i)];
			sorted_[slot] = static_cast<std::uint16_t>(i);
			slots_[i] = static_cast<std::uint16_t>(slot);
		}
	}

	Bytes window_;
	std::uint32_t size_;
	Level level_;
	// The positions sorted: count_ from base_ on.
	std::uint32_t base_ = 0;
	std::uint32_t count_ = 0;
	// Where each hash's positions start among sorted_, and where each position lies there.
	std::vector<std::uint32_t> starts_;
	std::vector<std::uint16_t> sorted_;
	std::vector<std::uint16_t> slots_;
};

void set_boundary(Override &change, const Block &block) noexcept
{
	if (block.last) {
		change.boundary = Boundary::kFinal;
		return;
	}
	change.boundary = block.type == kStored ? Boundary::kBytes : Boundary::kTokens;
	change.count = block.count;
}

// The two operations below supply the decisions at the same points in the predictor. Changes use absolute
// token and block numbers in memory. Gaps are only needed at the wire boundary.
struct Recording {
	const Stream &stream;
	std::uint64_t limit = kUnlimited;
	Recipe result;
	std::size_t token = 0;
	std::size_t block = 0;
	// The token before which to stop.
	std::size_t end = ~std::size_t{0};
	// The most departures of tokens to record. One more fails.
	std::uint64_t most = kUnlimited;
	bool limited = false;

	bool begin(Override &change, std::uint64_t /*number*/) const
	{
		if (block >= stream.blocks.size()) {
			return false;
		}
		const auto &actual = stream.blocks[block];
		if (!actual.last && actual.count == 0) {
			set_boundary(change, actual);
		}
		return true;
	}
	void constrain(Override &change, std::uint64_t bytes) const noexcept
	{
		const auto &actual = stream.blocks[block];
		if (change.boundary == Boundary::kNatural && actual.type == kStored && !actual.last &&
		    bytes > actual.count) {
			set_boundary(change, actual);
		}
	}
	std::optional<Token> choose(Token proposal, std::uint64_t number)
	{
		if (number >= limit) {
			limited = true;
			return std::nullopt;
		}
		if (stream.blocks[block].type == kStored) {
			return proposal;
		}
		if (token >= stream.tokens.size()) {
			return std::nullopt;
		}
		const auto actual = stream.tokens[token++];
		if (actual != proposal) {
			if (result.tokens.size() == most) {
				return std::nullopt;
			}
			result.tokens.push_back({number, actual});
		}
		return actual;
	}
	void observe(Override &change, bool natural, std::size_t tokens, std::uint32_t bytes) const noexcept
	{
		const auto &actual = stream.blocks[block];
		const bool ends = !actual.last && (actual.type == kStored ? bytes : tokens) == actual.count;
		if (change.boundary == Boundary::kNatural && ends != natural) {
			set_boundary(change, actual);
		}
	}
	bool finish_block(Override &change, Encoding &encoding, bool last)
	{
		const auto &actual = stream.blocks[block];
		if (actual.last != last) {
			return false;
		}
		if (encoding.type != actual.type || (actual.type == kDynamic && encoding.header != actual.header)) {
			switch (actual.type) {
			case kFixed:
				change.method = Method::kFixed;
				break;
			case kDynamic:
				change.method = Method::kDynamic;
				change.header = actual.header;
				break;
			case kStored:
				change.method = Method::kStored;
				break;
			default:
				return false;
			}
			encoding = {actual.type, change.header};
		}
		if (change.boundary != Boundary::kNatural || change.method != Method::kPredicted) {
			result.blocks.push_back({block, std::move(change)});
		}
		++block;
		return true;
	}
	bool complete(std::uint64_t emissions) const noexcept
	{
		return (block == stream.blocks.size() && token == stream.tokens.size()) || emissions >= limit;
	}
	bool checkpoint(const Checkpoint &point, std::size_t size)
	{
		if (limit == kUnlimited && size - point.position >= kSpacing &&
		    point.position - point.block_start <= 1 && point.inserted - point.position <= 1 &&
		    point.source <= point.position) {
			result.checkpoints.push_back(point);
		}
		return false;
	}
	static bool reached() noexcept { return false; }
	bool ended() const noexcept { return token == end; }
	static bool missed(const Checkpoint & /*point*/) noexcept { return false; }
};

template<class Value>
std::span<const recipe::Change<Value>> remaining(const std::vector<recipe::Change<Value>> &changes, std::uint64_t at)
{
	const auto first = std::ranges::lower_bound(changes, at, {}, &recipe::Change<Value>::at);
	return {first, changes.end()};
}

struct Replay {
	std::span<const recipe::Change<Token>> tokens;
	std::span<const recipe::Change<Override>> blocks;
	const Checkpoint *stop = nullptr;
	bool matched = false;

	bool begin(Override &change, std::uint64_t number)
	{
		if (!blocks.empty() && blocks.front().at == number) {
			change = blocks.front().value;
			blocks = blocks.subspan(1);
		}
		return true;
	}
	static void constrain(Override & /*change*/, std::uint64_t /*bytes*/) noexcept {}
	static void observe(Override & /*change*/, bool /*natural*/, std::size_t /*tokens*/,
			    std::uint32_t /*bytes*/) noexcept
	{
	}
	std::optional<Token> choose(Token proposal, std::uint64_t number) noexcept
	{
		if (tokens.empty() || tokens.front().at != number) {
			return proposal;
		}
		const auto fixed = tokens.front().value;
		tokens = tokens.subspan(1);
		if (fixed == proposal) {
			return std::nullopt;
		}
		return fixed;
	}
	static bool finish_block(Override &change, Encoding &encoding, bool /*last*/)
	{
		switch (change.method) {
		case Method::kPredicted:
			break;
		case Method::kFixed:
			encoding.type = kFixed;
			break;
		case Method::kStored:
			encoding.type = kStored;
			break;
		case Method::kDynamic:
			encoding = {kDynamic, std::move(change.header)};
			break;
		}
		return true;
	}
	bool complete(std::uint64_t /*emissions*/) const noexcept
	{
		return tokens.empty() && blocks.empty() && stop == nullptr;
	}
	bool checkpoint(const Checkpoint &point, std::size_t /*size*/) noexcept
	{
		if (stop == nullptr || stop->position != point.position || stop->blocks != point.blocks ||
		    stop->emissions != point.emissions) {
			return false;
		}
		matched = point == *stop;
		return true;
	}
	bool reached() const noexcept { return matched; }
	static bool ended() noexcept { return false; }
	// A piece that missed the state it should end in must not look at plaintext that may not be there yet.
	bool missed(const Checkpoint &point) const noexcept
	{
		return stop != nullptr && point.position > stop->position;
	}
};

template<class Operation> class Predictor {
public:
	Predictor(Bytes window, int level, unsigned tail, Operation &operation, coding::BitSink &output)
		: plain_(window.first(window.size() - kPadding)),
		  level_(kLevels[static_cast<std::size_t>(level - 1)]),
		  dictionary_(window, level_),
		  sorted_(window, level_),
		  tail_(tail),
		  operation_(operation),
		  output_(output)
	{
		tokens_.reserve(std::min(kBuffer, plain_.size() + 1));
	}

	bool run(const Checkpoint *start = nullptr)
	{
		if (start != nullptr) {
			point_ = *start;
			// Other pieces may be running concurrently. Do not trust a preceding piece to have checked this state.
			if (point_.position - point_.block_start != static_cast<unsigned>(point_.pending) ||
			    point_.length < 2 ||
			    (point_.length >= kMinMatch && (!point_.pending || point_.source >= point_.position - 1 ||
							    point_.position - 1 - point_.source > kReach))) {
				return false;
			}
			if (!operation_.begin(change_, point_.blocks - 1)) {
				return false;
			}
		} else if (!begin()) {
			return false;
		}
		return level_.slow ? lazy() : fast();
	}

	// Goes on at a slow level from inside a block, after tokens of it that end in a match.
	bool resume(const Checkpoint &start, std::span<const Token> tokens)
	{
		point_ = start;
		auto pos = point_.block_start;
		for (const auto token : tokens) {
			frequencies_.add(token, plain_[pos]);
			pos += width(token);
		}
		tokens_.assign(tokens.begin(), tokens.end());
		return lazy();
	}

	const Checkpoint &point() const noexcept { return point_; }

private:
	bool begin()
	{
		for (;;) {
			point_.block_start = point_.position;
			change_ = {};
			began_ = true;
			if (!operation_.begin(change_, point_.blocks++)) {
				return false;
			}
			if (!change_.counted() || change_.count != 0) {
				return true;
			}
			if (!write(false)) {
				return false;
			}
		}
	}

	bool write(bool last)
	{
		const auto bytes = plain_.subspan(point_.block_start, point_.position - point_.block_start);
		auto encoding = coding::predict(frequencies_, bytes.size(), point_.block_start >= point_.base);
		if (!operation_.finish_block(change_, encoding, last) ||
		    !coding::write_block(output_, encoding, last, bytes, tokens_)) {
			return false;
		}
		tokens_.clear();
		frequencies_ = {};
		return !last || output_.align(tail_);
	}

	bool boundary(bool check = true)
	{
		const bool natural = check && tokens_.size() == kBuffer - 1;
		const auto bytes = point_.position - point_.block_start;
		operation_.observe(change_, natural, tokens_.size(), bytes);
		bool full = false;
		switch (change_.boundary) {
		case Boundary::kNatural:
			full = natural;
			break;
		case Boundary::kTokens:
			full = change_.count == tokens_.size();
			break;
		case Boundary::kBytes:
			full = change_.count == bytes;
			break;
		case Boundary::kFinal:
			break;
		}
		return !full || (write(false) && begin());
	}

	// A proposal can be shortened at a stored block boundary. A replacement must fit as supplied.
	std::optional<Token> emit(std::uint32_t pos, Token proposal)
	{
		operation_.constrain(change_, pos + width(proposal) - point_.block_start);
		const auto end = point_.block_start + change_.count;
		if (change_.boundary == Boundary::kBytes) {
			if (pos >= end) {
				return std::nullopt;
			}
			if (pos + width(proposal) > end) {
				if (end - pos < kMinMatch) {
					proposal = {};
				} else {
					proposal.length = static_cast<std::uint16_t>(end - pos);
				}
			}
		}
		const auto chosen = operation_.choose(proposal, point_.emissions++);
		if (!chosen || tokens_.size() >= kMaxBlockTokens || width(*chosen) > plain_.size() - pos) {
			return std::nullopt;
		}
		if (change_.boundary == Boundary::kBytes && pos + width(*chosen) > end) {
			return std::nullopt;
		}
		if (chosen->length != 0 && *chosen != proposal) {
			if (chosen->length < kMinMatch || chosen->length > kMaxMatch || chosen->distance == 0 ||
			    chosen->distance > kWindow || chosen->distance > pos ||
			    std::memcmp(&plain_[pos - chosen->distance], &plain_[pos], chosen->length) != 0) {
				return std::nullopt;
			}
		}
		if (tokens_.size() == tokens_.capacity()) {
			tokens_.reserve(std::min(
				{2 * tokens_.size(), plain_.size() + 1, static_cast<std::size_t>(kMaxBlockTokens)}));
		}
		frequencies_.add(*chosen, plain_[pos]);
		tokens_.push_back(*chosen);
		return chosen;
	}

	bool ready() noexcept
	{
		if (point_.position - point_.base >= kWindow + kReach &&
		    std::min<std::uint64_t>(plain_.size(), point_.base + (std::uint64_t{2} * kWindow)) -
				    point_.position <
			    kLookahead) {
			point_.base += kWindow;
		}
		return point_.position < plain_.size();
	}

	void advance(std::uint32_t pos, Token token) noexcept
	{
		const auto next = pos + width(token);
		if (!level_.slow && token.length != 0 && token.length <= level_.lazy &&
		    plain_.size() - next >= kMinMatch) {
			dictionary_.insert_range(point_.inserted, next);
		}
		point_.inserted = std::max(point_.inserted, next);
		point_.position = next;
		point_.pending = false;
		point_.length = 2;
	}

	static Token match(std::uint32_t pos, std::uint32_t source, unsigned length) noexcept
	{
		return {static_cast<std::uint16_t>(length), static_cast<std::uint16_t>(pos - source)};
	}

	bool fast()
	{
		while (ready()) {
			const auto pos = point_.position;
			const auto length = dictionary_.search(point_, 2);
			const auto token = emit(pos, length >= kMinMatch ? match(pos, point_.source, length) : Token{});
			if (!token) {
				return false;
			}
			advance(pos, *token);
			if (!boundary()) {
				return false;
			}
		}
		return finish();
	}

	// Hold back one byte while searching for a better match. When the held byte is emitted as a
	// literal, the block ends before moving past the newly searched position.
	bool lazy()
	{
		for (;;) {
			if (began_) {
				began_ = false;
				point_.bit = output_.pending();
				if (operation_.checkpoint(point_, plain_.size())) {
					return operation_.reached();
				}
			}
			if (operation_.ended()) {
				return true;
			}
			if (operation_.missed(point_)) {
				return false;
			}
			if (!ready()) {
				break;
			}
			const auto previous = point_.length;
			const auto source = point_.source;
			point_.length = sorted_.search(point_, previous);
			const bool take = previous >= kMinMatch && point_.length <= previous;
			if (!take && !point_.pending) {
				point_.pending = true;
				++point_.position;
				continue;
			}
			const auto pos = point_.position - 1;
			const auto token = emit(pos, take ? match(pos, source, previous) : Token{});
			if (!token) {
				return false;
			}
			if (take || token->length != 0) {
				advance(pos, *token);
				if (!boundary()) {
					return false;
				}
			} else {
				if (!boundary()) {
					return false;
				}
				++point_.position;
			}
		}
		if (point_.pending) {
			const auto last = emit(point_.position - 1, {});
			point_.pending = false;
			if (!last || last->length != 0 || !boundary(false)) {
				return false;
			}
		}
		return finish();
	}

	bool finish() { return !change_.counted() && write(true) && operation_.complete(point_.emissions); }

	Bytes plain_;
	Level level_;
	Dictionary dictionary_;
	SortedDictionary sorted_;
	unsigned tail_;
	Operation &operation_;
	coding::BitSink &output_;
	Checkpoint point_;
	Override change_;
	bool began_ = false;
	coding::Frequencies frequencies_;
	std::vector<Token> tokens_;
};

using Result = std::optional<std::vector<std::byte>>;
struct Attempt {
	Result bytes;
	std::uint64_t fixes = kUnlimited;
};

// A place in a stream where a recording at a slow level can start afresh: after a match, deflate holds back no literal
// and has the last 32768 positions in its hash chains. The rest of its state follows from the stream, but for the
// source of a match it dropped before.
struct Section {
	Checkpoint point;
	std::size_t token = 0;
	std::size_t block = 0;
	std::size_t block_token = 0;
};

std::vector<Section> sections(const Stream &stream)
{
	std::vector<Section> result{{}};
	std::size_t token = 0;
	std::uint32_t position = 0;
	for (std::size_t i = 0; i < stream.blocks.size(); ++i) {
		const auto &block = stream.blocks[i];
		if (block.type == kStored) {
			position += static_cast<std::uint32_t>(block.count);
			continue;
		}
		const auto start = position;
		for (std::size_t k = 0; k < block.count; ++k) {
			const auto length = stream.tokens[token + k].length;
			position += width(stream.tokens[token + k]);
			// A block that goes on past the tokens deflate buffers is already an override by then.
			if (position - result.back().point.position < kSpacing || length == 0 || k + 1 == block.count ||
			    k + 2 >= kBuffer || stream.plain.size() - position < kSpacing) {
				continue;
			}
			// The window slides when deflate looks at a position this far into it, last at the one after the match began.
			constexpr std::uint32_t kSlide = kWindow + kReach + 1;
			const auto looked = position - length + 1;
			const std::uint64_t base = looked < kSlide ? 0 : (((looked - kSlide) / kWindow) + 1) * kWindow;
			result.push_back({.point = {.position = position,
						    .block_start = start,
						    .inserted = position,
						    .base = base,
						    .bit = block.bit,
						    .blocks = i + 1},
					  .token = token + k + 1,
					  .block = i,
					  .block_token = token});
		}
		token += block.count;
	}
	return result;
}

// Drops the checkpoints less than kSpacing after the one before.
void space_out(std::vector<Checkpoint> &points)
{
	std::uint32_t last = 0;
	std::erase_if(points, [&](const Checkpoint &point) {
		if (point.position - last < kSpacing) {
			return true;
		}
		last = point.position;
		return false;
	});
}

Attempt finished(Recipe &recipe)
{
	space_out(recipe.checkpoints);
	return {.bytes = recipe::encode(recipe), .fixes = recipe.tokens.size()};
}

Attempt record(const Stream &stream, Bytes window, int level, std::uint64_t limit = kUnlimited,
	       std::uint64_t most = kUnlimited)
{
	Recording operation{.stream = stream, .limit = limit, .result = {}, .most = most};
	operation.result.level = level;
	operation.result.tail = stream.tail;
	coding::BitSink output;
	Predictor predictor(window, level, stream.tail, operation, output);
	if (predictor.run()) {
		return finished(operation.result);
	}
	if (operation.limited) {
		return {.bytes = std::nullopt, .fixes = operation.result.tokens.size()};
	}
	return {};
}

// As record, but in sections that run side by side.
Attempt record(const Stream &stream, Bytes window, int level, std::span<const Section> parts, Workers *workers)
{
	if (parts.size() < 2 || !kLevels[static_cast<std::size_t>(level - 1)].slow) {
		return record(stream, window, level);
	}
	struct Part {
		Recipe recipe;
		Checkpoint end;
		bool complete = false;
	};
	std::vector<Part> made(parts.size());
	const auto run = [&](std::size_t i) {
		const auto &part = parts[i];
		Recording operation{stream, kUnlimited, {}, part.token, part.block};
		if (i + 1 < parts.size()) {
			operation.end = parts[i + 1].token;
		}
		coding::BitSink output(part.point.bit);
		Predictor predictor(window, level, stream.tail, operation, output);
		made[i].complete =
			i == 0 ? predictor.run()
			       : predictor.resume(part.point,
						  std::span(stream.tokens)
							  .subspan(part.block_token, part.token - part.block_token));
		made[i].recipe = std::move(operation.result);
		made[i].end = predictor.point();
	};
	if (workers != nullptr) {
		workers->run(parts.size(), run);
	} else {
		for (std::size_t i = 0; i < parts.size(); ++i) {
			run(i);
		}
	}
	Recipe whole;
	whole.level = level;
	whole.tail = stream.tail;
	std::uint64_t emissions = 0;
	std::uint32_t source = 0;
	for (std::size_t i = 0; i < made.size(); ++i) {
		auto &part = made[i];
		if (!part.complete) {
			return {};
		}
		for (const auto &change : part.recipe.tokens) {
			whole.tokens.push_back({change.at + emissions, change.value});
		}
		std::ranges::move(part.recipe.blocks, std::back_inserter(whole.blocks));
		// No match starts at 0, so there a section has found none yet.
		for (auto point : part.recipe.checkpoints) {
			point.emissions += emissions;
			point.source = point.source == 0 ? source : point.source;
			whole.checkpoints.push_back(point);
		}
		source = part.end.source == 0 ? source : part.end.source;
		if (i + 1 < made.size()) {
			auto expected = parts[i + 1].point;
			expected.emissions = part.end.emissions;
			expected.source = part.end.source;
			if (part.end != expected) {
				return record(stream, window, level);
			}
		}
		emissions += part.end.emissions;
	}
	return finished(whole);
}

template<class Write> bool assemble(std::span<coding::Piece> pieces, const Write &write)
{
	unsigned saved = 0;
	unsigned pending = 0;
	for (auto &piece : pieces) {
		if (!piece.complete || piece.offset != pending) {
			return false;
		}
		if (piece.chunks.empty()) {
			if (piece.pending < pending) {
				return false;
			}
			saved |= piece.tail;
		} else {
			// The low offset bits of a piece are zero placeholders for the preceding one's partial byte.
			auto &first = piece.chunks.front();
			first.front() |= static_cast<std::byte>(saved);
			if (!write(Bytes(first).first(1)) || !write(Bytes(first).subspan(1))) {
				return false;
			}
			for (const auto &chunk : std::span(piece.chunks).subspan(1)) {
				if (!write(Bytes(chunk))) {
					return false;
				}
			}
			coding::Chunks{}.swap(piece.chunks);
			saved = piece.tail;
		}
		pending = piece.pending;
	}
	return pending == 0;
}

} // namespace

std::vector<std::byte> padded(Bytes plain)
{
	std::vector<std::byte> window(plain.size() + kPadding);
	std::ranges::copy(plain, window.begin());
	return window;
}

Result make_recipe(const Stream &stream, int level)
{
	if (level < 1 || level > 9 || stream.plain.size() >= recipe::kPlainLimit) {
		return std::nullopt;
	}
	return record(stream, padded(stream.plain), level, sections(stream), nullptr).bytes;
}

Result best_recipe(const Stream &stream, Workers *workers)
{
	if (stream.plain.size() >= recipe::kPlainLimit) {
		return std::nullopt;
	}
	constexpr std::array kOrder{6, 9, 1, 2, 3, 4, 5, 7, 8};
	const auto window = padded(stream.plain);
	const bool whole =
		stream.tokens.size() <= kBuffer &&
		std::ranges::none_of(stream.blocks, [](const Block &block) { return block.type == kStored; });
	std::array<std::uint64_t, kOrder.size()> scores{};
	std::size_t best = 0;
	Result bytes;
	std::size_t tested = 0;
	while (tested < kOrder.size()) {
		const auto i = tested++;
		auto trial = record(stream, window, kOrder[i], whole ? kUnlimited : kBuffer,
				    i == 0 ? kUnlimited : scores[best]);
		scores[i] = trial.fixes;
		if (i == 0 || scores[i] < scores[best]) {
			best = i;
			bytes = std::move(trial.bytes);
		}
		if (scores[best] == 0) {
			break;
		}
	}
	if (whole) {
		return bytes;
	}
	const auto parts = sections(stream);
	auto chosen = record(stream, window, kOrder[best], parts, workers);
	if (scores[best] == kUnlimited || (chosen.bytes && chosen.fixes == scores[best])) {
		return std::move(chosen.bytes);
	}
	// Levels may agree on the probe but diverge later. Only ties compete on complete recipe size.
	for (std::size_t i = 0; i < kOrder.size(); ++i) {
		if (i >= tested) {
			scores[i] = record(stream, window, kOrder[i], kBuffer, scores[best]).fixes;
		}
		if (i == best || scores[i] != scores[best]) {
			continue;
		}
		auto other = record(stream, window, kOrder[i], parts, workers);
		if (other.bytes && (!chosen.bytes || other.bytes->size() < chosen.bytes->size())) {
			chosen = std::move(other);
			if (chosen.fixes == scores[best]) {
				break;
			}
		}
	}
	return std::move(chosen.bytes);
}

struct Rebuild::State {
	Bytes window;
	Recipe plan;
	std::vector<coding::Piece> pieces;
};

Rebuild::Rebuild(Bytes window, Bytes recipe)
{
	if (window.size() < kPadding) {
		return;
	}
	auto parsed = recipe::decode(recipe, window.size() - kPadding, reserved_);
	if (parsed) {
		state_ = std::make_unique<State>();
		state_->window = window;
		state_->pieces.resize(parsed->checkpoints.size() + 1);
		state_->plan = std::move(*parsed);
	}
}

Rebuild::Rebuild(Rebuild &&) noexcept = default;
Rebuild &Rebuild::operator=(Rebuild &&) noexcept = default;
Rebuild::~Rebuild() = default;
bool Rebuild::valid() const noexcept
{
	return state_ != nullptr;
}
bool Rebuild::reserved() const noexcept
{
	return reserved_;
}
std::size_t Rebuild::pieces() const noexcept
{
	return state_ ? state_->pieces.size() : 0;
}

std::size_t Rebuild::needs(std::size_t i) const noexcept
{
	const std::size_t size = state_->window.size() - kPadding;
	const auto &points = state_->plan.checkpoints;
	if (i == points.size()) {
		return size;
	}
	// The last position searched is the checkpoint's. Its match may be of any length, and the dictionary sorts all the
	// strings that start in its kWindow bytes.
	const std::size_t position = points[i].position;
	const std::size_t sorted = ((position / kWindow) + 1) * kWindow;
	return std::min(size, std::max(position + kMaxMatch, sorted) + kMinMatch);
}

void Rebuild::run(std::size_t i, std::atomic<std::uint64_t> *budget)
{
	const auto &plan = state_->plan;
	const auto &points = plan.checkpoints;
	const auto *start = i == 0 ? nullptr : &points[i - 1];
	const auto *stop = i < points.size() ? &points[i] : nullptr;
	auto &piece = state_->pieces[i];
	piece.offset = start == nullptr ? 0 : start->bit;
	Replay operation{remaining(plan.tokens, start == nullptr ? 0 : start->emissions),
			 remaining(plan.blocks, start == nullptr ? 0 : start->blocks - 1), stop};
	coding::BitSink output(budget, piece.offset);
	Predictor predictor(state_->window, plan.level, plan.tail, operation, output);
	piece.complete = false;
	if (predictor.run(start)) {
		output.finish(piece);
	}
}

void Rebuild::release_recipe() noexcept
{
	if (state_) {
		state_->plan = {};
	}
}

Result Rebuild::join()
{
	std::vector<std::byte> bytes;
	if (!state_ || !assemble(state_->pieces, [&](Bytes part) {
		    bytes.insert(bytes.end(), part.begin(), part.end());
		    return true;
	    })) {
		return std::nullopt;
	}
	return bytes;
}

bool Rebuild::join(Writer out, std::uint64_t size)
{
	return state_ &&
	       assemble(state_->pieces,
			[&](Bytes part) {
				if (part.size() > size) {
					return false;
				}
				size -= part.size();
				return part.empty() || out.write(out.context, part);
			}) &&
	       size == 0;
}

Result rebuild(Bytes plain, Bytes recipe)
{
	const auto window = padded(plain);
	Rebuild job(window, recipe);
	for (std::size_t i = 0; i < job.pieces(); ++i) {
		job.run(i);
	}
	return job.join();
}

} // namespace weld::detail::deflate
