// Word substitution for text: frequent words become one- or two-byte codes before the block sort.
//
// Fewer symbols means less to sort, code and invert, and longer effective contexts, so text gets both smaller
// and faster. The codes are byte values the text does not use (or hardly uses; those few are escaped).
//
// Rules of the token stream:
//  * A word is a maximal run of ASCII letters and bytes >= 0x80, a separator what lies between two words.
//    Whole words and separators of 2 to 16 bytes can be replaced.
//  * `cap` before a token capitalises its first letter, `upper` all of it.
//  * One space between two words is implied, i.e. not written, whenever at least one of the two is a token.
//    Separator tokens stand for exactly their bytes.
//  * `escape` makes the next byte literal.
#pragma once

#include <array>
#include <vector>

#include "core/base.hpp"
#include "core/pool.hpp"

namespace furl::text {

inline constexpr u32 kMaxWord = 16;

// Approximate word frequencies of a sample of the text. Parts are counted independently, then merged in
// order.
class WordCounter {
  public:
    static constexpr usize kMost = 16 * 1024;  // largest stretch: its list of words stays in the L1 cache

    // Adds up to kMost bytes, readable kSlack bytes past their end. `separators`: count what lies between
    // words, too.
    void add(ByteSpan text, bool separators);

  private:
    friend class Dictionary;
    static constexpr u32 kBits = 13;
    Buffer<__m128i> keys_;  // zero padded, case folded
    Buffer<u32> counts_;
    std::array<u32, 256> bytes_{};
};

class Dictionary {
  public:
    // Chooses codes and words. Every counted byte stands for `scale` bytes of text. Words have to occur
    // `least` times to earn back their place. Empty when substitution would not pay.
    static Dictionary build(std::span<const WordCounter> counts, u32 scale, u32 least, Pool& pool);
    // Compact form for the archive, and back. parse() returns false on malformed input.
    void serialize(std::vector<u8>& out) const;
    [[nodiscard]] bool parse(ByteSpan in);

    [[nodiscard]] bool empty() const noexcept { return len_.empty(); }
    [[nodiscard]] usize word_count() const noexcept { return len_.size(); }

    // Largest output encode() can produce for n input bytes.
    [[nodiscard]] static constexpr usize bound(usize n) noexcept { return 2 * n + kSlack; }
    // `text` must be readable kSlack bytes past its end. Codes for separators make prose and light markup
    // denser and a lot quicker to sort, but in program text they tear apart what belongs together. The
    // decoder need not know.
    usize encode(ByteSpan text, bool separators, u8* out) const;
    // Restores exactly out_size bytes and never writes past them; false when damaged.
    [[nodiscard]] bool decode(ByteSpan tokens, u8* out, usize out_size) const;

  private:
    enum Kind : u8 { kOther, kLetter, kToken1, kToken2, kCap, kUpper, kEscape };
    static constexpr usize kSpecial = 3;  // cap, upper, escape

    void assign_codes();
    void index_words();
    template <bool Escapes, bool Separators>
    usize encode_impl(ByteSpan text, u8* out) const;

    std::vector<u8> codes_;  // code bytes: cap, upper, escape, single codes, then leads
    u32 single_ = 0;         // how many words have one-byte codes
    Buffer<__m128i> text_;   // the words, zero padded, one-byte codes first
    std::vector<u8> len_;
    std::vector<u8> shape_;   // length, and in the top bit whether it is a word rather than a separator
    std::vector<u32> code_;   // code bytes in the low half, code length above
    std::vector<u16> table_;  // hash -> word index + 1
    u32 table_shift_ = 0;
    std::array<u8, 256> kind_{};
    std::array<u16, 256> base_{};  // word index of a one-byte code, or of a lead's first word
};

}  // namespace furl::text
