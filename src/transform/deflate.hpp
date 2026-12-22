#pragma once

#include <weld/config.hpp> // IWYU pragma: export
#include <weld/io.hpp>

#if WELD_IMPORT_STD
import std;
#else
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#endif

namespace weld::detail {
class Workers;
}

namespace weld::detail::deflate {

// A literal (length 0, its byte taken from the plaintext) or a copy of length 3 to 258 bytes from distance 1 to 32768
// back.
struct Token {
	std::uint16_t length = 0;
	std::uint16_t distance = 0;

	friend bool operator==(const Token &, const Token &) = default;
};

inline constexpr std::uint8_t kStored = 0;
inline constexpr std::uint8_t kFixed = 1;
inline constexpr std::uint8_t kDynamic = 2;

// A block as the stream codes it. A dynamic block's header is its numbers in order: HLIT, HDIST, HCLEN, the HCLEN + 4
// code length code lengths, then each code length symbol followed, for 16, 17 and 18, by its extra bits' value.
struct Block {
	std::uint8_t type = kFixed;
	bool last = false;
	// Tokens of a fixed or dynamic block; plaintext bytes of a stored one.
	std::uint64_t count = 0;
	std::vector<std::uint8_t> header;
	// The bits before the block in the byte it starts in.
	std::uint8_t bit = 0;

	friend bool operator==(const Block &, const Block &) = default;
};

// A raw DEFLATE stream (RFC 1951) taken apart.
struct Stream {
	std::vector<std::byte> plain;
	std::vector<Token> tokens;
	std::vector<Block> blocks;
	// Bytes of the stream, up to and with the byte its last block ends in.
	std::uint64_t size = 0;
	// The bits of that byte after the last block, from its lowest unused bit.
	std::uint8_t tail = 0;
};

// Reads the raw DEFLATE stream at the start of data, or nothing when it is malformed, ends past data, would produce
// more than max_plain bytes, or skips bits that are not 0 before a stored block's length. When data goes on after the
// stream, expected, about the bytes it takes, saves room.
std::optional<Stream> parse(std::span<const std::byte> data, std::uint64_t max_plain,
			    std::uint64_t expected = ~std::uint64_t{0});

// Validate as parse does, returning the consumed bytes and setting plain to
// the output length, or returning zero for an invalid stream.
std::uint64_t measure(std::span<const std::byte> data, std::uint64_t max_plain, std::uint64_t &plain);

// Inflates the raw DEFLATE stream at the start of data into out, which it must fill exactly, ending exactly at
// data's end; returns false otherwise.
bool inflate(std::span<const std::byte> data, std::span<std::byte> out);

// How a stream departs from zlib's deflate at the level a recipe names: the tokens zlib would not have chosen, the
// blocks it would have ended elsewhere or coded otherwise, and the bits after the last block.
std::optional<std::vector<std::byte>> make_recipe(const Stream &stream, int level);

// The stream that plain and a recipe make, or nothing when the recipe is malformed or does not fit plain.
std::optional<std::vector<std::byte>> rebuild(std::span<const std::byte> plain, std::span<const std::byte> recipe);

// The zero bytes after a stream's plaintext that zlib's matcher reads past its end.
inline constexpr std::size_t kPadding = (2 * std::size_t{258}) + 8;
// The most tokens deflate tallies for a block of a recipe's stream at baselines 1 to 9: 16-bit counts hold them all.
inline constexpr std::uint64_t kMaxBlockTokens = 65535;
// Output bytes a rebuilding piece claims at a time from a shared budget.
inline constexpr std::size_t kOutputChunk = std::size_t{64} << 10U;

// plain followed by kPadding zero bytes.
std::vector<std::byte> padded(std::span<const std::byte> plain);

// What a recipe is for a stream of plain_size bytes: one this reader replays; one whose first byte, from 10 to 255,
// names a baseline that later readers may define, which is read before any limit of baselines 1 to 9; or a malformed
// one, a limit of baselines 1 to 9 included.
enum class RecipeKind : std::uint8_t { kValid, kReserved, kMalformed };
RecipeKind check_recipe(std::span<const std::byte> recipe, std::uint64_t plain_size);

// rebuild() in pieces that do not depend on each other, so that they can run side by side: a recipe of a long stream
// at a slow level marks where rebuilding can start afresh.
class Rebuild {
public:
	// window is the plaintext followed by kPadding zero bytes; it must outlive the rebuild. The plaintext may still be
	// missing.
	Rebuild(std::span<const std::byte> window, std::span<const std::byte> recipe);
	Rebuild(const Rebuild &) = delete;
	Rebuild &operator=(const Rebuild &) = delete;
	Rebuild(Rebuild &&) noexcept;
	Rebuild &operator=(Rebuild &&) noexcept;
	~Rebuild();

	// False when the recipe is malformed or names a baseline this reader does not know.
	bool valid() const noexcept;
	// Whether the recipe's first byte is from 10 to 255: a baseline that later readers may define.
	bool reserved() const noexcept;
	std::size_t pieces() const noexcept;
	// How much of the plaintext, from its start, must be there before piece i runs. Never less than for the piece
	// before it.
	std::size_t needs(std::size_t i) const noexcept;
	// Rebuilds piece i of a valid rebuild. Distinct pieces may run at once. With a budget, the piece takes the bytes it
	// writes from it, kOutputChunk at a time, gives back what it did not use, and fails when the budget runs out.
	void run(std::size_t i, std::atomic<std::uint64_t> *budget = nullptr);
	// Lets go of the parsed recipe once every piece ran; joining needs only the pieces, not the window either.
	void release_recipe() noexcept;
	// The stream once every piece ran, or nothing when a piece failed.
	std::optional<std::vector<std::byte>> join();
	// Writes the stream to out, which must take exactly size bytes in all; false otherwise, when a piece failed or when
	// out fails.
	bool join(Writer out, std::uint64_t size);

private:
	struct State;
	std::unique_ptr<State> state_;
	bool reserved_ = false;
};

// The recipe at the level of zlib's deflate whose choices of tokens a stream shares the most of in its first tokens,
// or, when that level departs from the stream more after them, the smallest recipe of the levels that share as many;
// nothing when no level describes the stream. Workers share the work on a long stream and do not change its recipe.
std::optional<std::vector<std::byte>> best_recipe(const Stream &stream, Workers *workers = nullptr);

} // namespace weld::detail::deflate
