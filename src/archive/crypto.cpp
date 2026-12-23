#include "archive/crypto.hpp"

#include <windows.h>

#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <vector>

#include "archive/io.hpp"

namespace furl {

Cipher::Cipher(std::wstring_view password, std::span<const u8, kSalt> salt, u32 rounds) {
    std::string secret = io::to_utf8(password);
    std::array<u8, 32> raw{};
    BCRYPT_ALG_HANDLE hmac = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&hmac, BCRYPT_SHA512_ALGORITHM, nullptr,
                                          BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0;
    ok = ok && BCryptDeriveKeyPBKDF2(hmac, reinterpret_cast<PUCHAR>(secret.data()),
                                     static_cast<ULONG>(secret.size()), const_cast<PUCHAR>(salt.data()),
                                     static_cast<ULONG>(salt.size()), rounds, raw.data(),
                                     static_cast<ULONG>(raw.size()), 0) >= 0;
    if (hmac) BCryptCloseAlgorithmProvider(hmac, 0);
    SecureZeroMemory(secret.data(), secret.size());
    ok = ok && BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0;
    ok = ok && BCryptSetProperty(algorithm_, BCRYPT_CHAINING_MODE,
                                 reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                 sizeof BCRYPT_CHAIN_MODE_GCM, 0) >= 0;
    ok = ok && BCryptGenerateSymmetricKey(algorithm_, &key_, nullptr, 0, raw.data(),
                                          static_cast<ULONG>(raw.size()), 0) >= 0;
    SecureZeroMemory(raw.data(), raw.size());
    if (!ok) throw std::bad_alloc{};
}

Cipher::~Cipher() {
    if (key_) BCryptDestroyKey(key_);
    if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
}

bool Cipher::random(std::span<u8> out) noexcept {
    return BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

bool Cipher::seal(ByteSpan in, u64 context, u8* out) const noexcept {
    if (!random({out, 12})) return false;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = out;
    info.cbNonce = 12;
    info.pbAuthData = reinterpret_cast<PUCHAR>(&context);
    info.cbAuthData = sizeof context;
    info.pbTag = out + 12 + in.size();
    info.cbTag = 16;
    ULONG done = 0;
    return BCryptEncrypt(key_, const_cast<PUCHAR>(in.data()), static_cast<ULONG>(in.size()), &info, nullptr,
                         0, out + 12, static_cast<ULONG>(in.size()), &done, 0) >= 0;
}

bool Cipher::open(ByteSpan in, u64 context, u8* out) const noexcept {
    if (in.size() < kOverhead) return false;
    const usize n = in.size() - kOverhead;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = const_cast<PUCHAR>(in.data());
    info.cbNonce = 12;
    info.pbAuthData = reinterpret_cast<PUCHAR>(&context);
    info.cbAuthData = sizeof context;
    info.pbTag = const_cast<PUCHAR>(in.data() + 12 + n);
    info.cbTag = 16;
    ULONG done = 0;
    return BCryptDecrypt(key_, const_cast<PUCHAR>(in.data() + 12), static_cast<ULONG>(n), &info, nullptr, 0,
                         out, static_cast<ULONG>(n), &done, 0) >= 0;
}

SevenZipCipher::SevenZipCipher(std::wstring_view password) {
    // the password in UTF-16 and a counter of eight bytes, again and again
    const usize letters = password.size() * sizeof(wchar_t), step = letters + 8, at_once = 4096 / step + 1;
    std::vector<u8> text(step * at_once);
    for (usize i = 0; i < at_once; ++i)
        if (letters) std::memcpy(text.data() + i * step, password.data(), letters);
    std::array<u8, 32> raw{};
    BCRYPT_ALG_HANDLE sha = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
              BCryptCreateHash(sha, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    for (u64 round = 0; ok && round < u64{1} << kRounds;) {
        usize n = 0;
        for (; n < at_once && round < u64{1} << kRounds; ++n, ++round)
            std::memcpy(text.data() + n * step + letters, &round, sizeof round);
        ok = BCryptHashData(hash, text.data(), static_cast<ULONG>(n * step), 0) >= 0;
    }
    ok = ok && BCryptFinishHash(hash, raw.data(), static_cast<ULONG>(raw.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (sha) BCryptCloseAlgorithmProvider(sha, 0);
    SecureZeroMemory(text.data(), text.size());
    // chaining blocks is what CNG does unless it is told otherwise
    ok = ok && BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0;
    ok = ok && BCryptGenerateSymmetricKey(algorithm_, &key_, nullptr, 0, raw.data(),
                                          static_cast<ULONG>(raw.size()), 0) >= 0;
    SecureZeroMemory(raw.data(), raw.size());
    if (ok) return;
    if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
    throw std::bad_alloc{};
}

SevenZipCipher::~SevenZipCipher() {
    BCryptDestroyKey(key_);
    BCryptCloseAlgorithmProvider(algorithm_, 0);
}

SevenZipCipher::Start SevenZipCipher::begin() {
    Start start;
    if (!Cipher::random(start)) throw std::bad_alloc{};
    vector_ = {};
    std::ranges::copy(start, vector_.begin());
    return start;
}

void SevenZipCipher::encrypt(std::span<u8> data) {
    for (constexpr usize kMost = usize{1} << 30; !data.empty();) {
        const usize n = std::min(data.size(), kMost);
        ULONG done = 0;
        if (BCryptEncrypt(key_, data.data(), static_cast<ULONG>(n), nullptr, vector_.data(),
                          static_cast<ULONG>(vector_.size()), data.data(), static_cast<ULONG>(n), &done,
                          0) < 0 ||
            done != n)
            throw std::bad_alloc{};
        data = data.subspan(n);
    }
}

}  // namespace furl
