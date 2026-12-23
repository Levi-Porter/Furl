// What makes an update trustworthy: checksums and signatures, computed by Windows (CNG).
#pragma once

#include <array>
#include <string>
#include <string_view>

namespace furl::app {

// SHA-256 of data that comes piece by piece. Without CNG the result is empty, which equals nothing.
class Sha256 {
  public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    void add(std::string_view data);
    [[nodiscard]] std::string finish();  // 64 hexadecimal digits in lower case

  private:
    void* algorithm_ = nullptr;
    void* hash_ = nullptr;
};

// Whether `signature` is one of the owner of the key: RSA, PKCS #1 v1.5, over the SHA-256 of `data`.
// `public_key` is a PEM text ("-----BEGIN PUBLIC KEY-----").
[[nodiscard]] bool is_signed(std::string_view data, std::string_view signature, std::string_view public_key);

}  // namespace furl::app
