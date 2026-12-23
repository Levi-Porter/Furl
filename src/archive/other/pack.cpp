#include "archive/other/pack.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "archive/group.hpp"
#include "archive/io.hpp"
#include "archive/other/library.hpp"
#include "archive/other/reader.hpp"
#include "archive/other/zip.hpp"
#include "codec/deflate/inflate.hpp"
#include "core/trace.hpp"

namespace furl::archive::other {
namespace {

constexpr usize kMega = usize{1} << 20;

struct Strength {
    int level;
    usize part;    // bytes packed at once
    usize memory;  // that takes beside them
};
// For LZMA the sizes follow from the dictionary: a part of two or three times its size hardly loses anything.
[[nodiscard]] Strength strength_of(Method method, Level level) noexcept {
    const int k = level == Level::maximum ? 2 : level == Level::balanced ? 1 : 0;
    constexpr Strength deflate[] = {{1, 2 * kMega, kMega}, {6, 2 * kMega, kMega}, {9, 2 * kMega, kMega}};
    // whole blocks of 900,000 bytes
    constexpr Strength bzip2[] = {
        {1, 3'600'000, 8 * kMega}, {9, 3'600'000, 8 * kMega}, {9, 3'600'000, 8 * kMega}};
    constexpr Strength lzma[] = {
        {1, 3 * kMega, 9 * kMega}, {6, 16 * kMega, 94 * kMega}, {8, 64 * kMega, 370 * kMega}};
    return method == Method::deflate ? deflate[k] : method == Method::bzip2 ? bzip2[k] : lzma[k];
}

// Sends data through one of the library's filters.
[[nodiscard]] std::vector<u8> filtered(int (*filter)(archive*), const std::string& options, ByteSpan in) {
    std::vector<u8> out;
    out.reserve(in.size() / 3 + 100);
    Filter f(filter, options, [&](ByteSpan data) { out.insert(out.end(), data.begin(), data.end()); });
    f.put(in);
    f.finish();
    return out;
}

[[noreturn]] void surprised() {
    throw Error{Errc::unsupported, L"The library of this version of Windows does not do what was expected."};
}

// ---- DEFLATE

// Lets a complete stream go on: its last block is not the last one any more, and it ends with a whole byte.
void open_end(std::vector<u8>& stream) {
    bool given = false;
    deflate::BitSource in([&]() -> ByteSpan {
        if (std::exchange(given, true)) return {};
        return stream;
    });
    deflate::Inflater inflate(in);
    while (true) {
        const auto data = inflate.next();
        if (!data) surprised();
        if (data->empty()) break;
    }
    const u64 last = inflate.last_block(), end = in.position();
    stream[static_cast<usize>(last / 8)] &= static_cast<u8>(~(1u << last % 8));
    // an empty block that is stored fills up the byte
    stream.resize(static_cast<usize>((end + 3 + 7) / 8));
    if (end % 8) stream[static_cast<usize>(end / 8)] &= static_cast<u8>((1u << end % 8) - 1);
    stream.insert(stream.end(), {0, 0, 0xff, 0xff});
}

// ---- XZ

struct XzBlock {
    ByteSpan header;  // of the file
    ByteSpan lzma2;   // with the mark at the end
    ByteSpan check;   // of what is in it
    u8 dictionary = 0;
};
// What the library makes of one part is a file with a single block.
[[nodiscard]] XzBlock look_into(ByteSpan xz) {
    constexpr usize kHeader = 12;
    XzBlock x;
    const auto need = [&](usize n) {
        if (n > xz.size()) surprised();
    };
    need(kHeader + 12);
    x.header = xz.first(kHeader);
    if (std::memcmp(xz.data(), "\xFD\x37\x7A\x58\x5A\x00", 6)) surprised();
    const u32 kind = xz[7] & 15;
    const usize check = kind == 0 ? 0 : kind == 1 ? 4 : kind == 4 ? 8 : kind == 10 ? 32 : ~usize{0};
    const usize head = (usize{xz[kHeader]} + 1) * 4;
    // one filter, no sizes, LZMA2 with its one byte
    if (check == ~usize{0} || xz[kHeader] == 0 || xz[kHeader + 1] != 0 || xz[kHeader + 2] != 0x21 ||
        xz[kHeader + 3] != 1)
        surprised();
    x.dictionary = xz[kHeader + 4];
    const usize begin = kHeader + head;
    usize at = begin;
    while (true) {
        need(at + 6);
        const u8* const p = xz.data() + at;
        if (p[0] == 0) break;
        at += p[0] >= 0x80 ? 5 + (p[0] >= 0xc0) + (usize{p[3]} << 8 | p[4]) + 1
                           : 3 + (usize{p[1]} << 8 | p[2]) + 1;
    }
    ++at;
    x.lzma2 = xz.subspan(begin, at - begin);
    at = (at + 3) & ~usize{3};
    need(at + check);
    x.check = xz.subspan(at, check);
    return x;
}

void put_number(std::vector<u8>& b, u64 v) {
    for (; v >= 0x80; v >>= 7) b.push_back(static_cast<u8>(v | 0x80));
    b.push_back(static_cast<u8>(v));
}
void put32(std::vector<u8>& b, u32 v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<u8>(v >> 8 * i));
}
// The block of a part once more, but with its sizes in front: only then can others unpack several at a time.
// `bare` becomes its size without what fills it up.
[[nodiscard]] std::vector<u8> with_sizes(const XzBlock& x, u64 size, u64& bare) {
    std::vector<u8> b{0, 0xc0};
    put_number(b, x.lzma2.size());
    put_number(b, size);
    b.insert(b.end(), {0x21, 1, x.dictionary});
    while (b.size() % 4) b.push_back(0);
    b[0] = static_cast<u8>(b.size() / 4);
    put32(b, crc32(0, b));
    bare = b.size() + x.lzma2.size() + x.check.size();
    b.insert(b.end(), x.lzma2.begin(), x.lzma2.end());
    while (b.size() % 4) b.push_back(0);
    b.insert(b.end(), x.check.begin(), x.check.end());
    return b;
}
// How large all blocks are, and what ends the file.
[[nodiscard]] std::vector<u8> xz_end(std::span<const std::pair<u64, u64>> blocks, ByteSpan header) {
    std::vector<u8> b{0};
    put_number(b, blocks.size());
    for (const auto& [bare, size] : blocks) {
        put_number(b, bare);
        put_number(b, size);
    }
    while (b.size() % 4) b.push_back(0);
    put32(b, crc32(0, b));
    std::vector<u8> tail;
    put32(tail, static_cast<u32>(b.size() / 4 - 1));
    tail.insert(tail.end(), {header[6], header[7]});
    put32(b, crc32(0, tail));
    b.insert(b.end(), tail.begin(), tail.end());
    b.insert(b.end(), {'Y', 'Z'});
    return b;
}

}  // namespace

Filter::Filter(int (*add)(archive*), const std::string& options, Out out)
    : out_(std::move(out)),
      h_{Library::get(), Library::get().archive_write_new(), Library::get().archive_entry_new()} {
    const Library& lib = h_.lib;
    if (!add)
        throw Error{Errc::unsupported, L"This version of Windows has no support for archives of this kind."};
    if (!h_.a || !h_.e) throw std::bad_alloc();
    lib.archive_write_set_format_raw(h_.a);
    add(h_.a);
    lib.archive_write_set_options(h_.a, options.c_str());
    lib.archive_write_set_bytes_per_block(h_.a, 0);
    lib.archive_write_set_bytes_in_last_block(h_.a, 1);
    lib.archive_entry_set_filetype(h_.e, kFile);
    lib.archive_entry_copy_pathname_w(h_.e, L"data");
    const auto write = [](archive*, void* self, const void* data, usize n) noexcept -> i64 {
        Filter& f = *static_cast<Filter*>(self);
        try {
            f.out_({static_cast<const u8*>(data), n});
            return static_cast<i64>(n);
        } catch (...) {
            f.error_ = std::current_exception();
            return kFatal;
        }
    };
    h_.open = true;
    check(lib.archive_write_open(h_.a, this, nullptr, write, nullptr));
    check(lib.archive_write_header(h_.a, h_.e));
}
Filter::Handles::~Handles() {
    if (a && open) lib.archive_write_fail(a);  // or it would try to complete it
    if (e) lib.archive_entry_free(e);
    if (a) lib.archive_write_free(a);
}
void Filter::check(int r) {
    if (error_) std::rethrow_exception(error_);
    if (r >= kWarn) return;
    const char* const said = h_.lib.archive_error_string(h_.a);
    throw Error{Errc::io, io::to_wide(said ? said : "")};
}
void Filter::put(ByteSpan data) {
    while (!data.empty()) {
        const i64 n = h_.lib.archive_write_data(h_.a, data.data(), data.size());
        if (n <= 0) check(kFatal);
        data = data.subspan(static_cast<usize>(n));
    }
}
void Filter::finish() {
    check(h_.lib.archive_write_close(h_.a));
    h_.open = false;
}

std::vector<u8> pack_part(Method method, Level level, ByteSpan in) {
    FURL_SPAN("pack for others");
    const Library& lib = Library::get();
    const std::string strength = std::to_string(strength_of(method, level).level);
    switch (method) {
        case Method::deflate: {
            auto out = filtered(lib.archive_write_add_filter_gzip,
                                "gzip:!timestamp,gzip:compression-level=" + strength, in);
            constexpr usize kHead = 10, kTail = 8;
            if (out.size() < kHead + kTail + 1 || out[3] != 0) surprised();
            out.resize(out.size() - kTail);
            out.erase(out.begin(), out.begin() + kHead);
            return out;
        }
        case Method::bzip2:
            return filtered(lib.archive_write_add_filter_bzip2, "bzip2:compression-level=" + strength, in);
        default: {
            auto out = filtered(lib.archive_write_add_filter_xz,
                                "xz:compression-level=" + strength + ",xz:threads=1", in);
            if (method == Method::xz) return out;
            const XzBlock x = look_into(out);
            if (x.dictionary != ParallelPacker::dictionary(level)) surprised();
            return {x.lzma2.begin(), x.lzma2.end()};
        }
    }
}

u8 ParallelPacker::dictionary(Level level) noexcept {
    // 1, 8 and 32 MB: two for every doubling from 4 KB on
    const int size = strength_of(Method::lzma2, level).level;
    return size == 1 ? 16 : size == 6 ? 22 : 26;
}

ParallelPacker::ParallelPacker(Method method, Level level, Pool& pool, Reporter& reporter,
                               std::stop_token stop, Out out)
    : method_(method),
      level_(level),
      pool_(pool),
      reporter_(reporter),
      stop_(std::move(stop)),
      out_(std::move(out)),
      part_size_(strength_of(method, level).part) {
    // As many at once as there are threads, unless that takes more than half of the memory that is free.
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    const u64 free = GlobalMemoryStatusEx(&memory) ? memory.ullAvailPhys : u64{4} << 30;
    const u64 each = 2 * part_size_ + strength_of(method, level).memory;
    parts_.resize(static_cast<usize>(std::clamp<u64>(free / 2 / each, 1, pool.size())));
}

void ParallelPacker::put(ByteSpan data, u64 content) {
    while (!data.empty()) {
        if (at_ == parts_.size()) pack(false);
        Part& p = parts_[at_];
        const usize n = std::min(part_size_ - p.in.size(), data.size());
        if (p.in.capacity() < part_size_ && p.in.size() + n > kMega) p.in.reserve(part_size_);
        p.in.insert(p.in.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
        data = data.subspan(n);
        p.content = content;
        if (p.in.size() == part_size_) ++at_;
    }
}

void ParallelPacker::pack(bool last) {
    const usize count = at_ + (at_ < parts_.size() && !parts_[at_].in.empty());
    pool_.each(count, Priority::normal, [&](usize k) {
        if (stop_.stop_requested()) throw Cancelled{};
        Part& p = parts_[k];
        p.out = pack_part(method_, level_, p.in);
        p.size = p.in.size();
        // The very last one may be the end. For the others something follows.
        if (method_ == Method::deflate && !(last && k + 1 == count)) open_end(p.out);
        if (method_ == Method::lzma2 && !(last && k + 1 == count)) p.out.pop_back();
        const u64 before = k ? parts_[k - 1].content : reported_;
        reporter_.bytes_done += p.content - before;
    });
    if (count) reported_ = parts_[count - 1].content;
    for (usize k = 0; k < count; ++k) {
        Part& p = parts_[k];
        if (method_ == Method::xz) {
            const XzBlock x = look_into(p.out);
            if (!begun_) xz_header_.assign(x.header.begin(), x.header.end()), out_(xz_header_);
            u64 bare = 0;
            out_(with_sizes(x, p.size, bare));
            blocks_.emplace_back(bare, p.size);
        } else {
            out_(p.out);
        }
        begun_ = true;
        p.in.clear();
        p.out = {};
    }
    at_ = 0;
}

void ParallelPacker::finish() {
    // An end of its own is needed if the last part has gone already without one.
    const bool open = at_ == 0 && parts_[0].in.empty();
    pack(true);
    if (method_ == Method::deflate && open) out_(std::array<u8, 2>{3, 0});
    if (method_ == Method::lzma2 && open) out_(std::array<u8, 1>{0});
    if (method_ == Method::xz && begun_) out_(xz_end(blocks_, xz_header_));
    blocks_.clear();
    begun_ = false;
}

}  // namespace furl::archive::other
