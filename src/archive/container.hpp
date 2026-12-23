// The outside of an archive file: header, position of the index, encryption.
//
//   0  signature "FURL" 1A 0D 0A, format version
//   8  flags: 1 = encrypted
//  12  rounds of the password function
//  16  position of the index     24  its size     32  its checksum
//  40  salt (16 bytes)
//  56  checksum of the 56 bytes before
//  64  payload of the groups, then the index: size of its first half (4 bytes), then both halves, each packed
#pragma once

#include <array>
#include <memory>
#include <stop_token>
#include <system_error>

#include "archive/crypto.hpp"
#include "archive/group.hpp"
#include "archive/index.hpp"
#include "archive/io.hpp"

namespace furl::archive {

inline constexpr u64 kHeaderSize = 64;
inline constexpr u32 kFormatVersion = 1;
inline constexpr u32 kPasswordRounds = 210'000;  // PBKDF2-HMAC-SHA512
inline constexpr u32 kMostRounds = 10'000'000;   // a few seconds, which nobody can cancel
inline constexpr std::array<u8, 7> kSignature{'F', 'U', 'R', 'L', 0x1A, 0x0D, 0x0A};

struct Header {
    bool encrypted = false;
    u32 rounds = kPasswordRounds;
    u64 index_at = 0, index_size = 0, index_check = 0;
    std::array<u8, Cipher::kSalt> salt{};

    [[nodiscard]] std::array<u8, kHeaderSize> pack() const noexcept;
    [[nodiscard]] static Result<Header> unpack(ByteSpan in, const fs::path& path);
};

// An archive file opened for reading.
struct Container {
    io::File file;
    Header header;
    u64 file_size = 0;
    std::unique_ptr<Cipher> cipher;
    Index index;

    [[nodiscard]] static Result<Container> open(const fs::path& path, std::wstring_view password,
                                                const std::stop_token& stop = {});
    // Reads and, if needed, decrypts the payload of a block; the result is readable kSlack bytes past
    // block.size.
    [[nodiscard]] Result<Buffer<u8>> read(const Group& group, usize block) const;
};

// The payloads of an archive as they lie in the file, mapped into memory once and for all: with many threads
// at work, mapping every block for itself makes them wait for each other. Reading them raises an exception of
// the operating system when the disk fails, see run_with_disk().
class Payloads {
  public:
    explicit Payloads(const Container& c);
    // Empty when the payload has to be read with Container::read(): it is encrypted, the file cannot be
    // mapped, or somebody is changing it. Readable kSlack bytes past the end; what is there belongs to
    // something else.
    [[nodiscard]] ByteSpan of(const Group& group, usize block) const noexcept;

  private:
    io::File file_;
    io::View view_;
    u64 size_ = 0;
};

// Encrypted payloads are longer than the block says; blocks lie one behind the other.
[[nodiscard]] constexpr u64 stored_size(const Group& g, bool encrypted) noexcept {
    return g.size + (encrypted ? g.blocks.size() * Cipher::kOverhead : 0);
}
[[nodiscard]] constexpr u64 stored_at(const Group& g, usize block, bool encrypted) noexcept {
    return g.at + g.blocks[block].at + (encrypted ? block * Cipher::kOverhead : 0);
}
// Ties encrypted data to its place in the stream, so blocks cannot be swapped.
[[nodiscard]] constexpr u64 cipher_context(u64 group_start, usize block) noexcept {
    return group_start * 65537 + block;
}
inline constexpr u64 kIndexContext = ~u64{0};

[[nodiscard]] Error corrupt(const fs::path& path);

// Runs f and turns whatever the engine throws inside into errors. Every public function needs it.
template <class F>
[[nodiscard]] auto guarded(const fs::path& path, F&& f) -> decltype(f()) {
    try {
        return f();
    } catch (const Cancelled&) {
        return std::unexpected(Error{Errc::cancelled});
    } catch (const Damaged&) {
        return std::unexpected(corrupt(path));
    } catch (const DiskFailed&) {
        return std::unexpected(Error{Errc::io, L"The disk failed.", {}});
    } catch (const Error& e) {
        return std::unexpected(e);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{Errc::out_of_memory, {}, path});
    } catch (const std::system_error& e) {  // this is what comes when there is no memory for a thread
        return std::unexpected(
            Error{e.code() == std::errc::resource_unavailable_try_again ? Errc::out_of_memory : Errc::io,
                  {},
                  path});
    } catch (const std::exception&) {
        return std::unexpected(Error{Errc::io, {}, path});
    }
}

}  // namespace furl::archive
