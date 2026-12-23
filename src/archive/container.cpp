#include "archive/container.hpp"

#include "archive/group.hpp"
#include "core/hash.hpp"

namespace furl::archive {

Error corrupt(const fs::path& path) {
    return {Errc::corrupt, L"The archive is damaged.", path};
}

std::array<u8, kHeaderSize> Header::pack() const noexcept {
    std::array<u8, kHeaderSize> h{};
    std::ranges::copy(kSignature, h.begin());
    h[7] = static_cast<u8>(kFormatVersion);
    store<u32>(h.data() + 8, encrypted ? 1 : 0);
    store<u32>(h.data() + 12, rounds);
    store<u64>(h.data() + 16, index_at);
    store<u64>(h.data() + 24, index_size);
    store<u64>(h.data() + 32, index_check);
    std::ranges::copy(salt, h.begin() + 40);
    store<u64>(h.data() + 56, hash_leaf({h.data(), 56}));
    return h;
}

Result<Header> Header::unpack(ByteSpan in, const fs::path& path) {
    if (in.size() < kSignature.size() || !std::equal(kSignature.begin(), kSignature.end(), in.begin()))
        return std::unexpected(Error{Errc::not_an_archive, {}, path});
    if (in.size() < kHeaderSize) return std::unexpected(corrupt(path));
    if (in[7] > kFormatVersion) return std::unexpected(Error{Errc::unsupported_version, {}, path});
    if (load<u64>(in.data() + 56) != hash_leaf(in.first(56))) return std::unexpected(corrupt(path));
    Header h;
    const u32 flags = load<u32>(in.data() + 8);
    if (flags > 1) return std::unexpected(Error{Errc::unsupported_version, {}, path});
    h.encrypted = flags & 1;
    h.rounds = load<u32>(in.data() + 12);
    h.index_at = load<u64>(in.data() + 16);
    h.index_size = load<u64>(in.data() + 24);
    h.index_check = load<u64>(in.data() + 32);
    std::copy_n(in.begin() + 40, Cipher::kSalt, h.salt.begin());
    if (h.encrypted && (h.rounds == 0 || h.rounds > kMostRounds)) return std::unexpected(corrupt(path));
    return h;
}

Result<Container> Container::open(const fs::path& path, std::wstring_view password,
                                  const std::stop_token& stop) {
    Container c;
    auto file = io::File::open(path);
    if (!file) return std::unexpected(file.error());
    c.file = std::move(*file);
    const auto size = c.file.size();
    if (!size) return std::unexpected(size.error());
    c.file_size = *size;
    std::array<u8, kHeaderSize> head{};
    const auto got = c.file.read_at(0, head.data(), head.size());
    if (!got) return std::unexpected(got.error());
    const auto header = Header::unpack({head.data(), *got}, path);
    if (!header) return std::unexpected(header.error());
    c.header = *header;
    const Header& h = c.header;
    if (h.index_at < kHeaderSize || h.index_at > c.file_size || h.index_size > c.file_size - h.index_at ||
        h.index_size > (u64{1} << 31))
        return std::unexpected(corrupt(path));
    if (h.encrypted) {
        if (password.empty()) return std::unexpected(Error{Errc::password_required, {}, path});
        c.cipher = std::make_unique<Cipher>(password, h.salt, h.rounds);
    }
    // the checksum covers the stored bytes, so damage and a wrong password can be told apart
    Buffer<u8> stored(static_cast<usize>(h.index_size) + kSlack);
    const auto n = c.file.read_at(h.index_at, stored.data(), static_cast<usize>(h.index_size));
    if (!n) return std::unexpected(n.error());
    if (*n != h.index_size || hash_leaf({stored.data(), *n}) != h.index_check)
        return std::unexpected(corrupt(path));
    Buffer<u8> packed;
    usize packed_size = *n;
    if (c.cipher) {
        if (*n < Cipher::kOverhead) return std::unexpected(corrupt(path));
        packed_size = *n - Cipher::kOverhead;
        packed.resize(packed_size + kSlack);
        if (!c.cipher->open({stored.data(), *n}, kIndexContext, packed.data()))
            return std::unexpected(Error{Errc::wrong_password, {}, path});
    } else {
        packed = std::move(stored);
    }
    if (stop.stop_requested()) return std::unexpected(Error{Errc::cancelled});
    std::vector<u8> groups, items;
    if (packed_size < 4) return std::unexpected(corrupt(path));
    const usize first = load<u32>(packed.data());
    if (first > packed_size - 4 || !unpack_small({packed.data() + 4, first}, groups) ||
        !unpack_small({packed.data() + 4 + first, packed_size - 4 - first}, items) ||
        !c.index.parse(groups, items, h.index_at, packed_size - 4 - first))
        return std::unexpected(corrupt(path));
    return c;
}

Result<Buffer<u8>> Container::read(const Group& group, usize block) const {
    const usize plain_size = group.blocks[block].size;
    const usize size = plain_size + (cipher ? Cipher::kOverhead : 0);
    Buffer<u8> stored(size + kSlack);
    const auto n = file.read_steps(stored_at(group, block, cipher != nullptr), stored.data(), size, true);
    if (!n) return std::unexpected(n.error());
    if (*n != size) return std::unexpected(corrupt(file.path()));
    if (!cipher) {
        std::memset(stored.data() + size, 0, kSlack);
        return stored;
    }
    Buffer<u8> plain(plain_size + kSlack);
    if (!cipher->open({stored.data(), size}, cipher_context(group.start, block), plain.data()))
        return std::unexpected(corrupt(file.path()));
    std::memset(plain.data() + plain_size, 0, kSlack);
    return plain;
}

Payloads::Payloads(const Container& c) {
    if (c.cipher || c.header.index_at <= kHeaderSize) return;
    file_ = c.file.held_still();
    if (!file_) return;
    view_ = io::View::of(file_, 0, c.header.index_at);  // the index behind it serves as slack
    if (view_.valid()) size_ = c.header.index_at;
}

ByteSpan Payloads::of(const Group& group, usize block) const noexcept {
    const u64 at = stored_at(group, block, false), n = group.blocks[block].size;
    if (at > size_ || n > size_ - at) return {};
    const u8* const p = view_.data() + at;
    if (n >= (u64{64} << 10)) io::load_soon(p, static_cast<usize>(n));
    return {p, static_cast<usize>(n)};
}

}  // namespace furl::archive
