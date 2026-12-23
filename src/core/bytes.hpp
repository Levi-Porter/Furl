// Reading and writing of the variable-length integers and columns that metadata is made of.
#pragma once

#include <vector>

#include "core/base.hpp"

namespace furl {

class ByteWriter {
  public:
    void byte(u32 v) { out_.push_back(static_cast<u8>(v)); }
    void number(u64 v) {
        while (v >= 0x80) {
            byte(static_cast<u32>(v) | 0x80);
            v >>= 7;
        }
        byte(static_cast<u32>(v));
    }
    void number_signed(i64 v) { number(static_cast<u64>(v) << 1 ^ static_cast<u64>(v >> 63)); }
    void fixed64(u64 v) {
        for (int i = 0; i < 8; ++i) byte(static_cast<u32>(v >> (8 * i)) & 0xff);
    }
    void bytes(ByteSpan b) { out_.insert(out_.end(), b.begin(), b.end()); }
    void sized(ByteSpan b) {
        number(b.size());
        bytes(b);
    }
    [[nodiscard]] std::vector<u8>& data() noexcept { return out_; }
    [[nodiscard]] const std::vector<u8>& data() const noexcept { return out_; }
    [[nodiscard]] usize size() const noexcept { return out_.size(); }

  private:
    std::vector<u8> out_;
};

// Never reads outside its span. After any failure ok() is false and all further values are zero.
class ByteReader {
  public:
    explicit ByteReader(ByteSpan in) noexcept : p_(in.data()), end_(in.data() + in.size()) {}
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool at_end() const noexcept { return p_ == end_; }
    [[nodiscard]] usize left() const noexcept { return static_cast<usize>(end_ - p_); }
    void fail() noexcept {
        ok_ = false;
        p_ = end_;
    }
    u8 byte() noexcept {
        if (p_ == end_) {
            ok_ = false;
            return 0;
        }
        return *p_++;
    }
    u64 number() noexcept {
        u64 v = 0;
        for (u32 shift = 0; shift < 64; shift += 7) {
            const u8 b = byte();
            v |= static_cast<u64>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        fail();
        return 0;
    }
    // A number that must not exceed `most`.
    u64 number(u64 most) noexcept {
        const u64 v = number();
        if (v > most) {
            fail();
            return 0;
        }
        return v;
    }
    i64 number_signed() noexcept {
        const u64 v = number();
        return static_cast<i64>(v >> 1) ^ -static_cast<i64>(v & 1);
    }
    u64 fixed64() noexcept {
        const ByteSpan b = bytes(8);
        return b.size() == 8 ? load<u64>(b.data()) : 0;
    }
    ByteSpan bytes(u64 n) noexcept {
        if (n > left()) {
            fail();
            return {};
        }
        const ByteSpan b{p_, static_cast<usize>(n)};
        p_ += n;
        return b;
    }
    ByteSpan sized() noexcept { return bytes(number()); }

  private:
    const u8* p_;
    const u8* end_;
    bool ok_ = true;
};

}  // namespace furl
