// Unpacks DEFLATE, the method of ZIP and GZIP, and its variant with longer matches and twice the window,
// which Windows uses for large files in ZIP archives.
#pragma once

#include <array>
#include <functional>
#include <optional>

#include "core/base.hpp"

namespace furl::deflate {

// Bits from input that comes in portions.
class BitSource {
  public:
    using Read = std::function<ByteSpan()>;  // the next portion, empty at the end; may throw
    explicit BitSource(Read read) : read_(std::move(read)) {}

    // Makes sure that `n` bits are there, 32 at most. False when the input ends before.
    [[nodiscard]] FURL_INLINE bool need(u32 n) {
        if FURL_LIKELY (count_ >= n) return true;
        fill();
        return count_ >= n;
    }
    // As many as possible, at least 56 unless the input ends.
    FURL_INLINE void fill() {
        if FURL_LIKELY (end_ - at_ >= 8) {
            bits_ |= load<u64>(at_) << count_;
            const u32 bytes = (63 - count_) >> 3;
            at_ += bytes;
            count_ += bytes * 8;
        } else {
            fill_slowly();
        }
    }
    [[nodiscard]] FURL_INLINE u64 peek() const noexcept { return bits_; }  // zeros where nothing is
    [[nodiscard]] FURL_INLINE u32 count() const noexcept { return count_; }
    FURL_INLINE void drop(u32 n) noexcept {
        bits_ >>= n;
        count_ -= n;
    }
    // Only for bits that need() has made sure of.
    [[nodiscard]] FURL_INLINE u32 take(u32 n) noexcept {
        const u32 v = static_cast<u32>(bits_ & ((u64{1} << n) - 1));
        drop(n);
        return v;
    }
    void to_byte_border() noexcept { drop(count_ & 7); }
    // How many bits of all input have been taken.
    [[nodiscard]] u64 position() const noexcept {
        return (before_ + static_cast<u64>(at_ - begin_)) * 8 - count_;
    }
    // From a border on: the next byte, or -1 at the end.
    [[nodiscard]] int byte() { return need(8) ? static_cast<int>(take(8)) : -1; }
    // From a border on: up to `most` bytes as they lie in the input. Empty at the end.
    [[nodiscard]] ByteSpan bytes(usize most);

  private:
    void fill_slowly();
    [[nodiscard]] bool next_portion();

    Read read_;
    const u8 *at_ = nullptr, *end_ = nullptr;
    const u8* begin_ = nullptr;  // of the portion
    u64 before_ = 0;             // bytes in the portions before it
    u64 bits_ = 0;
    u32 count_ = 0;
    bool ended_ = false;
    std::array<u8, 8> single_{};
};

class Inflater {
  public:
    // `large`: the variant with a window of 64 KB. A stream may begin in the middle of the source, and leaves
    // it behind its last bit.
    explicit Inflater(BitSource& in, bool large = false);

    // The next stretch of the content, valid until the next call; empty at the end. Nothing when the data is
    // damaged.
    [[nodiscard]] std::optional<ByteSpan> next();
    // Where the last block begins, see BitSource::position(). Known at the end.
    [[nodiscard]] u64 last_block() const noexcept { return last_at_; }

  private:
    static constexpr usize kWindow = usize{1} << 16, kRoom = kWindow + (usize{256} << 10);
    static constexpr u32 kLiteralBits = 11, kDistanceBits = 9, kLongest = 15;

    struct Entry {
        u16 value;  // literal, base of a length or distance, or where another table begins
        u8 bits;    // to drop; of a further table: how many bits choose there
        u8 kind;    // see below
    };
    enum Kind : u8 {
        kBase = 0,
        kLiteral = 32,
        kEnd = 33,
        kTable = 34,
        kNothing = 35
    };  // up to 16: base plus so many bits

    [[nodiscard]] bool begin_block();
    [[nodiscard]] bool read_codes();
    [[nodiscard]] bool stored();
    [[nodiscard]] bool coded();
    void copy_match();
    template <usize Size>
    [[nodiscard]] bool build(std::array<Entry, Size>& table, u32 primary, const u8* lengths, u32 n,
                             bool distances);

    BitSource* in_;
    bool large_;
    enum class State : u8 { between, stored, coded, done } state_ = State::between;
    u64 last_at_ = 0;
    bool last_ = false;      // block
    usize stored_left_ = 0;  // of a stored block
    usize match_left_ = 0;   // of a match that did not fit
    usize distance_ = 0;
    usize at_ = 0;  // in the buffer
    Buffer<u8> out_;
    std::array<Entry, 2048 + 1024> literals_;
    std::array<Entry, 512 + 512> distances_;
};

}  // namespace furl::deflate
