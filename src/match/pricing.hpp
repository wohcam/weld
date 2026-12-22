#pragma once

#include "core/types.hpp"

#include <weld/config.hpp> // IWYU pragma: export

#if WELD_IMPORT_STD
import std;
#else
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>
#endif

namespace weld::detail::pricing {

using Bytes = std::span<const std::byte>;

// Skip the implicit leading run of zeroes. A run has a control byte if it repeats or if its value
// is implicit (0 or 255). The caller decides how to charge the remaining, explicit values.
template<bool Difference, class Emit> std::size_t runs(Bytes data, Bytes base, const Emit &emit) noexcept
{
	const auto value = [&](std::size_t i) {
		const auto current = static_cast<std::uint8_t>(data[i]);
		if constexpr (Difference) {
			return static_cast<std::uint8_t>(current - static_cast<std::uint8_t>(base[i]));
		} else {
			return current;
		}
	};
	std::size_t controls = 0;
	std::size_t pos = 0;
	if constexpr (Difference) {
		pos = common_prefix(data, base);
	} else {
		while (pos < data.size() && value(pos) == 0) {
			++pos;
		}
	}
	while (pos < data.size()) {
		const std::size_t start = pos;
		const auto code = value(pos++);
		if constexpr (Difference) {
			if (code == 0) {
				pos += common_prefix(data.subspan(pos), base.subspan(pos));
				++controls;
				continue;
			}
		}
		while (pos < data.size() && value(pos) == code) {
			++pos;
		}
		if (code == 0 || code == 255) {
			++controls;
		} else {
			controls += static_cast<std::size_t>(pos - start > 1);
			emit(code);
		}
	}
	return controls;
}

inline std::size_t difference_cost(Bytes data, Bytes base) noexcept
{
	std::size_t codes = 0;
	const auto controls = runs<true>(data, base, [&](std::uint8_t) { ++codes; });
	return codes + controls;
}

constexpr std::size_t kStep = 1024;

// Statistics of explicit run values. The first code seeds the context. The ring holds the codes
// following that seed, and a pair expires when its second code leaves the ring.
class History {
public:
	explicit History(std::size_t limit) : pairs_(std::size_t{256} * 256) { configure(limit); }
	// byte_bits of the codes' entropy are priced as a byte.
	void configure(std::size_t limit, std::size_t byte_bits = 12)
	{
		byte_bits_ = byte_bits;
		capacity_ = std::clamp<std::size_t>(limit, 1, 1U << 19);
		if (ring_.size() < capacity_) {
			ring_.resize(capacity_);
		}
		clear();
	}
	void clear() noexcept
	{
		if (last_ == 0) {
			return;
		}
		singles_.fill(0);
		std::ranges::fill(pairs_, 0U);
		last_ = 0;
		expired_ = 0;
		size_ = 0;
		cursor_ = 0;
	}

	void add(Bytes data, Bytes base = {}) noexcept
	{
		constexpr std::size_t kResetCost = 5 + ((256 + (256 * 256)) * sizeof(std::uint32_t));
		if (data.size() > capacity_ + kResetCost) {
			clear();
			data = data.last(capacity_);
			if (!base.empty()) {
				base = base.last(capacity_);
			}
		}
		const auto record = [&](std::uint8_t code) {
			append(code);
		};
		steps(data, base, [&](Bytes part, Bytes from) {
			if (from.empty()) {
				runs<false>(part, {}, record);
			} else {
				runs<true>(part, from, record);
			}
		});
	}

	std::uint8_t context() const noexcept { return last_; }

	std::size_t bits(std::uint8_t before, std::uint8_t code) const noexcept
	{
		const auto frequency = pairs_[(256U * before) + code];
		const auto count = singles_[before];
		if (last_ == 0 || frequency * 2048U <= count + 1) {
			return 12;
		}
		return static_cast<std::size_t>(std::max(1, std::bit_width(count / frequency)));
	}

	std::size_t bytes(std::size_t bits) const noexcept { return (bits + 7) / byte_bits_; }

	std::size_t cost(Bytes data, Bytes base = {}) const noexcept
	{
		std::size_t total = 0;
		steps(data, base, [&](Bytes part, Bytes from) {
			std::size_t price = 0;
			auto previous = last_;
			const auto charge = [&](std::uint8_t code) {
				price += bits(previous, code);
				previous = code;
			};
			total += from.empty() ? runs<false>(part, {}, charge) : runs<true>(part, from, charge);
			total += bytes(price);
		});
		return total;
	}

private:
	template<class Visit> static void steps(Bytes data, Bytes base, const Visit &visit) noexcept
	{
		while (!data.empty()) {
			const std::size_t length = std::min(kStep, data.size());
			visit(data.first(length), base.empty() ? Bytes{} : base.first(length));
			data = data.subspan(length);
			if (!base.empty()) {
				base = base.subspan(length);
			}
		}
	}

	void append(std::uint8_t code) noexcept
	{
		++singles_[code];
		if (last_ != 0) {
			++pairs_[(256U * last_) + code];
			if (size_ == capacity_) {
				const auto removed = ring_[cursor_];
				--singles_[removed];
				if (expired_ != 0) {
					--pairs_[(256U * expired_) + removed];
				}
				expired_ = removed;
			} else {
				++size_;
			}
			ring_[cursor_++] = code;
			if (cursor_ == capacity_) {
				cursor_ = 0;
			}
		}
		last_ = code;
	}
	std::array<std::uint32_t, 256> singles_{};
	std::vector<std::uint32_t> pairs_;
	std::vector<std::uint8_t> ring_;
	std::size_t byte_bits_ = 12;
	std::size_t capacity_ = 0;
	std::size_t size_ = 0;
	std::size_t cursor_ = 0;
	std::uint8_t last_ = 0;
	std::uint8_t expired_ = 0;
};

// The incremental form charges a control on the first repeated byte. This makes the running
// price monotone and equal to History::cost at every possible stopping point.
class PrefixPrice {
public:
	explicit PrefixPrice(const History &history) : history_(history), previous_(history.context()) {}
	std::size_t value() const noexcept { return controls_ + history_.bytes(bits_); }
	void reset() noexcept
	{
		controls_ = 0;
		bits_ = 0;
		used_ = 0;
		current_ = 0;
		charged_ = true;
		previous_ = history_.context();
	}
	void push(std::byte byte) noexcept
	{
		if (used_ == kStep) {
			const auto done = value();
			reset();
			controls_ = done;
		}
		++used_;
		const auto code = static_cast<std::uint8_t>(byte);
		if (code == current_) {
			controls_ += static_cast<std::size_t>(!charged_);
			charged_ = true;
		} else {
			current_ = code;
			charged_ = code == 0 || code == 255;
			if (charged_) {
				++controls_;
			} else {
				bits_ += history_.bits(previous_, code);
				previous_ = code;
			}
		}
	}

private:
	const History &history_;
	std::size_t controls_ = 0;
	std::size_t bits_ = 0;
	std::size_t used_ = 0;
	std::uint8_t current_ = 0;
	bool charged_ = true;
	std::uint8_t previous_;
};

class LiteralIndex {
public:
	static constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();

	void allow_all(Bytes data)
	{
		data_ = data;
		allowed_.assign((data.size() + 63) / 64, ~std::uint64_t{0});
	}
	void exclude(std::size_t start, std::size_t length) noexcept
	{
		while (length != 0) {
			const std::size_t bits = std::min(length, 64 - (start % 64));
			const auto mask = (~std::uint64_t{0} >> (64 - bits)) << (start % 64);
			allowed_[start / 64] &= ~mask;
			start += bits;
			length -= bits;
		}
	}

	void build()
	{
		indexed_ = data_.size() >= kKey && data_.size() <= kEmpty;
		if (!indexed_) {
			return;
		}
		slots_.resize(kSets);
		heads_.fill(0);
		for (auto &set : slots_) {
			set.fill(kEmpty);
		}
		for (std::size_t w = 0; w < allowed_.size(); ++w) {
			for (auto word = allowed_[w]; word != 0; word &= word - 1) {
				const std::size_t at = (w * 64) + static_cast<unsigned>(std::countr_zero(word));
				if (at + kKey > data_.size()) {
					return;
				}
				const auto bucket = hash(key(at));
				auto &head = heads_[bucket];
				head = static_cast<std::uint8_t>((head + 1U) % kWays);
				slots_[bucket][head] = static_cast<std::uint32_t>(at);
			}
		}
	}

	// Rebuilding would resurrect displaced entries. Filter in probe order instead.
	void prune() noexcept
	{
		if (!indexed_) {
			return;
		}
		for (std::size_t i = 0; i < kSets; ++i) {
			auto &set = slots_[i];
			const std::size_t head = heads_[i];
			std::size_t kept = 0;
			for (std::size_t j = 0; j < kWays; ++j) {
				const auto pos = set[(head - j) % kWays];
				if (pos != kEmpty && allowed(pos)) {
					set[(head - kept++) % kWays] = pos;
				}
			}
			while (kept < kWays) {
				set[(head - kept++) % kWays] = kEmpty;
			}
		}
	}

	std::size_t cost(std::size_t begin, std::size_t length, const History &history, bool first,
			 std::size_t stop) const noexcept
	{
		if (!indexed_ || length < kKey) {
			return history.cost(data_.subspan(begin, length));
		}
		return stop == kUnlimited ? price<false>(begin, begin + length, history, first, stop)
					  : price<true>(begin, begin + length, history, first, stop);
	}

private:
	static constexpr std::size_t kSets = 4096;
	static constexpr std::size_t kWays = 8;
	static constexpr std::uint32_t kEmpty = ~std::uint32_t{0};
	static constexpr std::size_t kKey = 4;
	struct Hit {
		std::size_t source = 0;
		std::size_t length = 0;
	};

	bool allowed(std::size_t pos) const noexcept { return ((allowed_[pos / 64] >> (pos % 64)) & 1U) != 0; }
	static std::size_t hash(std::uint32_t word) noexcept { return (word * 2654435761U) >> 20U; }
	std::uint32_t key(std::size_t at) const noexcept
	{
		std::uint32_t word = 0;
		std::memcpy(&word, &data_[at], sizeof word);
		if constexpr (std::endian::native == std::endian::big) {
			return std::byteswap(word);
		}
		return word;
	}

	Hit probe(std::size_t pos, std::size_t end, bool first) const noexcept
	{
		Hit best;
		if (end - pos < kKey) {
			return best;
		}
		const auto target = key(pos);
		const std::size_t bucket = hash(target);
		const std::size_t head = heads_[bucket];
		for (std::size_t j = 0; j < kWays; ++j) {
			const std::size_t source = slots_[bucket][(head - j) % kWays];
			if (source == kEmpty) {
				break;
			}
			if ((source >= pos && source < end) || (!first && !allowed(source)) || key(source) != target) {
				continue;
			}
			const auto limit = std::min(end - pos, data_.size() - source);
			std::size_t length = kKey;
			while (length < limit && data_[source + length] == data_[pos + length] &&
			       allowed(source + length)) {
				++length;
			}
			if (length > best.length) {
				best = {source, length};
				if (length >= 32) {
					break;
				}
			}
		}
		return best;
	}

	template<bool Bounded>
	std::size_t price(std::size_t pos, std::size_t end, const History &history, bool first,
			  std::size_t stop) const noexcept
	{
		PrefixPrice prefix(history);
		std::size_t start = pos;
		const auto pending = [&]() {
			if constexpr (Bounded) {
				return prefix.value();
			} else {
				return history.cost(data_.subspan(start, pos - start));
			}
		};
		std::size_t total = 0;
		while (pos < end) {
			const auto hit = probe(pos, end, first);
			if (hit.length == 0) {
				if constexpr (Bounded) {
					prefix.push(data_[pos]);
					if (total + prefix.value() >= stop) {
						return total + prefix.value();
					}
				}
				++pos;
				continue;
			}
			total += pending();
			prefix.reset();
			const bool forward = hit.source > pos;
			const std::size_t distance = forward ? hit.source - pos : pos - hit.source;
			const std::size_t token = distance < 4096 ? 4 : 5;
			const auto raw = history.cost(data_.subspan(pos, hit.length));
			// A later occurrence only helps if it too becomes literal. Give that saving three quarters weight.
			total += std::min(raw, forward ? (raw + (3 * token)) / 4 : token);
			if (total >= stop) {
				return total;
			}
			pos += hit.length;
			start = pos;
		}
		return total + pending();
	}
	Bytes data_;
	bool indexed_ = false;
	std::vector<std::uint64_t> allowed_;
	std::vector<std::array<std::uint32_t, kWays>> slots_;
	std::array<std::uint8_t, kSets> heads_{};
};

} // namespace weld::detail::pricing
