#include "app/update/trust.hpp"

#include <windows.h>

#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace furl::app {
namespace {

using Digest = std::array<unsigned char, 32>;

std::string hexadecimal(const Digest& d) {
    std::string s;
    for (const unsigned char c : d) {
        s += "0123456789abcdef"[c >> 4];
        s += "0123456789abcdef"[c & 15];
    }
    return s;
}

struct Key {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~Key() {
        if (h) BCryptDestroyKey(h);
    }
};

bool read_key(std::string_view pem, Key& key) {
    DWORD size = 0;
    const auto length = static_cast<DWORD>(pem.size());
    if (!CryptStringToBinaryA(pem.data(), length, CRYPT_STRING_BASE64HEADER, nullptr, &size, nullptr,
                              nullptr))
        return false;
    std::vector<BYTE> der(size);
    if (!CryptStringToBinaryA(pem.data(), length, CRYPT_STRING_BASE64HEADER, der.data(), &size, nullptr,
                              nullptr))
        return false;
    CERT_PUBLIC_KEY_INFO* info = nullptr;
    DWORD info_size = 0;
    if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, der.data(), size,
                             CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &info_size))
        return false;
    const std::unique_ptr<void, decltype(&LocalFree)> owner(info, &LocalFree);
    return CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, nullptr, &key.h) != FALSE;
}

}  // namespace

Sha256::Sha256() {
    if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0)
        (void)BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0);
}

Sha256::~Sha256() {
    if (hash_) BCryptDestroyHash(hash_);
    if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
}

void Sha256::add(std::string_view data) {
    while (hash_ && !data.empty()) {
        const auto n = std::min<std::size_t>(data.size(), std::size_t{1} << 30);
        const auto at = reinterpret_cast<PUCHAR>(const_cast<char*>(data.data()));
        if (BCryptHashData(hash_, at, static_cast<ULONG>(n), 0) < 0) {
            BCryptDestroyHash(hash_);
            hash_ = nullptr;
        }
        data.remove_prefix(n);
    }
}

std::string Sha256::finish() {
    Digest d{};
    if (!hash_ || BCryptFinishHash(hash_, d.data(), static_cast<ULONG>(d.size()), 0) < 0) return {};
    return hexadecimal(d);
}

bool is_signed(std::string_view data, std::string_view signature, std::string_view public_key) {
    Key key;
    if (signature.empty() || !read_key(public_key, key)) return false;
    BCRYPT_ALG_HANDLE sha = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    Digest digest{};
    const auto bytes = [](std::string_view s) {
        return reinterpret_cast<PUCHAR>(const_cast<char*>(s.data()));
    };
    bool ok = BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
              BCryptCreateHash(sha, &hash, nullptr, 0, nullptr, 0, 0) >= 0 &&
              BCryptHashData(hash, bytes(data), static_cast<ULONG>(data.size()), 0) >= 0 &&
              BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (sha) BCryptCloseAlgorithmProvider(sha, 0);
    BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
    return ok && BCryptVerifySignature(key.h, &padding, digest.data(), static_cast<ULONG>(digest.size()),
                                       bytes(signature), static_cast<ULONG>(signature.size()),
                                       BCRYPT_PAD_PKCS1) >= 0;
}

}  // namespace furl::app
