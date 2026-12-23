// Password protection: AES-256-GCM per block with a key stretched from the password, all from Windows CNG.
#pragma once

#include <array>
#include <string_view>

#include "core/base.hpp"

namespace furl {

class Cipher {
  public:
    static constexpr usize kOverhead = 12 + 16;  // nonce in front, tag behind
    static constexpr usize kSalt = 16;

    // Slow on purpose (about a quarter of a second). Throws std::bad_alloc when CNG is not usable.
    Cipher(std::wstring_view password, std::span<const u8, kSalt> salt, u32 rounds);
    ~Cipher();
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;

    // out takes in.size() + kOverhead bytes. `context` is authenticated along with the data.
    [[nodiscard]] bool seal(ByteSpan in, u64 context, u8* out) const noexcept;
    // out takes in.size() - kOverhead bytes. False when the data was changed or the password is wrong.
    [[nodiscard]] bool open(ByteSpan in, u64 context, u8* out) const noexcept;

    [[nodiscard]] static bool random(std::span<u8> out) noexcept;

  private:
    void* algorithm_ = nullptr;
    void* key_ = nullptr;
};

// The encryption of 7z archives: AES-256 in CBC mode, with a key from 2^19 rounds of SHA-256.
class SevenZipCipher {
  public:
    static constexpr u32 kRounds = 19;  // as a power of two
    using Start = std::array<u8, 8>;    // the beginning of the first vector, the rest is zero

    // Throws std::bad_alloc when CNG is not usable, like everything here.
    explicit SevenZipCipher(std::wstring_view password);
    ~SevenZipCipher();
    SevenZipCipher(const SevenZipCipher&) = delete;
    SevenZipCipher& operator=(const SevenZipCipher&) = delete;

    // Begins another stream with a new random vector.
    [[nodiscard]] Start begin();
    // Goes on with it. `data` must be a multiple of 16 bytes.
    void encrypt(std::span<u8> data);

  private:
    void* algorithm_ = nullptr;
    void* key_ = nullptr;
    std::array<u8, 16> vector_{};
};

}  // namespace furl
