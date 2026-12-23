// Writes 7z archives. The format is described by 7-Zip's 7zFormat.txt: the packed contents, then a header
// that says what is in them, and in front of all of it where that header lies.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "archive/crypto.hpp"
#include "archive/other/writer.hpp"
#include "archive/other/zip.hpp"

namespace furl::archive::other {
namespace {

enum Id : u8 {
    kEnd7 = 0x00,
    kHeader = 0x01,
    kMainStreams = 0x04,
    kFiles = 0x05,
    kPackInfo = 0x06,
    kUnpackInfo = 0x07,
    kSubStreams = 0x08,
    kSizes = 0x09,
    kChecksums = 0x0a,
    kFolders = 0x0b,
    kUnpackSizes = 0x0c,
    kCounts = 0x0d,
    kNoStream = 0x0e,
    kNoContent = 0x0f,
    kNames = 0x11,
    kModified = 0x14,
    kAttributes = 0x15,
    kPackedHeader = 0x17
};
constexpr usize kStartSize = 32;

struct Out {
    std::vector<u8> b;
    void byte(u32 v) { b.push_back(static_cast<u8>(v)); }
    template <std::integral T>
    void put(T v) {
        for (usize i = 0; i < sizeof v; ++i) byte(static_cast<u32>(static_cast<u64>(v) >> 8 * i & 0xff));
    }
    // The first byte tells with its upper bits how many more there are.
    void number(u64 v) {
        u32 first = 0, mask = 0x80;
        int more = 0;
        for (; more < 8; ++more, mask >>= 1) {
            if (v < u64{1} << 7 * (more + 1)) {
                first |= static_cast<u32>(v >> 8 * more);
                break;
            }
            first |= mask;
        }
        byte(first);
        for (int i = 0; i < more; ++i) byte(static_cast<u32>(v >> 8 * i & 0xff));
    }
    void bits(const std::vector<bool>& v) {  // the first one is the highest
        for (usize i = 0; i < v.size(); i += 8) {
            u32 x = 0;
            for (usize k = 0; k < 8 && i + k < v.size(); ++k) x |= static_cast<u32>(v[i + k]) << (7 - k);
            byte(x);
        }
    }
    void property(Id id, const Out& content) {
        byte(id);
        number(content.b.size());
        b.insert(b.end(), content.b.begin(), content.b.end());
    }
};

class SevenZipWriter final : public Writer {
  public:
    SevenZipWriter(const io::File& file, Level level, std::wstring_view password, Pool& pool,
                   Reporter& reporter, const std::stop_token& stop)
        : file_(file), level_(level), reporter_(reporter) {
        if (!password.empty()) cipher_.emplace(password), solid_.start = cipher_->begin();
        if (level != Level::store)
            packer_.emplace(Method::lzma2, level, pool, reporter, stop,
                            [this](ByteSpan data) { write(data); });
    }

    void begin(const std::wstring& name, bool folder, u64 size, u64 modified, u32 attributes) override {
        items_.push_back(
            {name, 0, modified, attributes | (folder ? FILE_ATTRIBUTE_DIRECTORY : 0u), 0, folder});
        expected_ = folder ? 0 : size;
    }
    void put(ByteSpan data) override {
        Item& x = items_.back();
        x.crc = crc32(x.crc, data);
        x.size += data.size();
        solid_.size += data.size();
        content_ += data.size();
        if (packer_) return packer_->put(data, content_);
        write(data);
        reporter_.bytes_done += data.size();
    }
    void end() override {
        if (items_.back().size != expected_) throw Error{Errc::io, {}, file_.path()};
        solid_.files += items_.back().size != 0;
        // Whoever wants a single file has to unpack all that lies in front of it. That should not take for
        // ever.
        if (solid_.size >= kSolid) end_solid();
    }
    [[nodiscard]] u64 finish() override {
        end_solid();
        const std::vector<u8> header = items_.empty() ? std::vector<u8>() : packed(this->header());
        const u64 at = at_;
        store(header);
        Out start;
        start.put(u64{at - kStartSize});
        start.put(u64{header.size()});
        start.put(crc32(0, header));
        Out head;
        for (const u32 c : {0x37u, 0x7au, 0xbcu, 0xafu, 0x27u, 0x1cu, 0u, 4u})
            head.byte(c);  // 7z, version 0.4
        head.put(crc32(0, start.b));
        head.b.insert(head.b.end(), start.b.begin(), start.b.end());
        if (const auto r = file_.write_at(0, head.b.data(), head.b.size()); !r) throw r.error();
        return at_;
    }

  private:
    static constexpr u64 kSolid = u64{256} << 20;
    struct Item {
        std::wstring name;
        u64 size, modified;
        u32 attributes, crc;
        bool folder;
    };
    struct Solid {  // several files that are packed together
        u64 size = 0, files = 0;
        u64 packed = 0, stored = 0;  // with zeros behind it when it is encrypted
        SevenZipCipher::Start start{};
    };

    void store(ByteSpan data) {
        if (const auto r = file_.write_at(at_, data.data(), data.size()); !r) throw r.error();
        at_ += data.size();
        solid_.stored += data.size();
        reporter_.bytes_packed = at_;
    }
    // What is packed goes to the file, through the cipher if there is one. That takes whole blocks only.
    void write(ByteSpan data) {
        solid_.packed += data.size();
        if (!cipher_) return store(data);
        rest_.insert(rest_.end(), data.begin(), data.end());
        encrypt(rest_.size() / kBlock * kBlock);
    }
    void encrypt(usize n) {
        cipher_->encrypt(std::span(rest_).first(n));
        store(std::span(rest_).first(n));
        rest_.erase(rest_.begin(), rest_.begin() + static_cast<std::ptrdiff_t>(n));
    }
    // Ends what is encrypted in one go, and begins the next.
    [[nodiscard]] Solid cut() {
        if (cipher_ && !rest_.empty()) {
            rest_.resize(kBlock);
            encrypt(kBlock);
        }
        const Solid done = std::exchange(solid_, {});
        if (cipher_) solid_.start = cipher_->begin();
        return done;
    }
    void end_solid() {
        if (solid_.size == 0) return;
        if (packer_) packer_->finish();
        solids_.push_back(cut());
    }
    // How something is packed. With two methods the first one gets what the second one has decrypted.
    void method(Out& o, const Solid& s) const {
        o.number(u64{packer_.has_value()} + cipher_.has_value() + (!packer_ && !cipher_));
        if (packer_) {
            for (const u32 c : {1u | 0x20u, 0x21u, 1u}) o.byte(c);
            o.byte(ParallelPacker::dictionary(level_));
        } else if (!cipher_) {
            for (const u32 c : {1u, 0u}) o.byte(c);
        }
        if (!cipher_) return;
        for (const u32 c : {4u | 0x20u, 0x06u, 0xf1u, 0x07u, 0x01u, 10u}) o.byte(c);
        o.byte(SevenZipCipher::kRounds | 0x40);  // no salt, but a vector
        o.byte(static_cast<u32>(s.start.size() - 1));
        for (const u8 c : s.start) o.byte(c);
        if (packer_) {
            o.number(0);
            o.number(1);
        }
    }
    void sizes(Out& o, const Solid& s) const {
        o.number(s.size);
        if (packer_ && cipher_) o.number(s.packed);
    }

    [[nodiscard]] std::vector<u8> header() const {
        Out o;
        o.byte(kHeader);
        if (!solids_.empty()) {
            o.byte(kMainStreams);
            o.byte(kPackInfo);
            o.number(0);
            o.number(solids_.size());
            o.byte(kSizes);
            for (const Solid& s : solids_) o.number(s.stored);
            o.byte(kEnd7);
            o.byte(kUnpackInfo);
            o.byte(kFolders);
            o.number(solids_.size());
            o.byte(0);
            for (const Solid& s : solids_) method(o, s);
            o.byte(kUnpackSizes);
            for (const Solid& s : solids_) sizes(o, s);
            o.byte(kEnd7);
            o.byte(kSubStreams);
            o.byte(kCounts);
            for (const Solid& s : solids_) o.number(s.files);
            o.byte(kSizes);  // of all but the last one of each
            auto item = items_.begin();
            for (const Solid& s : solids_)
                for (u64 k = 0; k < s.files; ++item) {
                    if (item->size == 0) continue;
                    if (++k < s.files) o.number(item->size);
                }
            o.byte(kChecksums);
            o.byte(1);
            for (const Item& x : items_)
                if (x.size) o.put(x.crc);
            o.byte(kEnd7);
            o.byte(kEnd7);
        }
        o.byte(kFiles);
        o.number(items_.size());
        std::vector<bool> none, empty, timed;
        for (const Item& x : items_) {
            none.push_back(x.size == 0);
            if (x.size == 0) empty.push_back(!x.folder);
            timed.push_back(x.modified != 0);
        }
        if (std::ranges::contains(none, true)) {
            Out p;
            p.bits(none);
            o.property(kNoStream, p);
        }
        if (std::ranges::contains(empty, true)) {
            Out p;
            p.bits(empty);
            o.property(kNoContent, p);
        }
        Out names, times, attributes;
        names.byte(0);
        for (const Item& x : items_) {
            for (const wchar_t c : x.name) names.put(static_cast<u16>(c));
            names.put(u16{0});
        }
        o.property(kNames, names);
        const bool all = !std::ranges::contains(timed, false);
        times.byte(all);
        if (!all) times.bits(timed);
        times.byte(0);
        for (const Item& x : items_)
            if (x.modified) times.put(x.modified);
        if (std::ranges::contains(timed, true)) o.property(kModified, times);
        attributes.byte(1);
        attributes.byte(0);
        for (const Item& x : items_) attributes.put(x.attributes);
        o.property(kAttributes, attributes);
        o.byte(kEnd7);
        o.byte(kEnd7);
        return std::move(o.b);
    }
    // The header can be packed like the files, and is encrypted like them. Then another one says how.
    [[nodiscard]] std::vector<u8> packed(std::vector<u8> plain) {
        if (!cipher_ && (!packer_ || plain.size() < 200)) return plain;
        const u64 at = at_ - kStartSize;
        solid_.size = plain.size();
        write(packer_ ? pack_part(Method::lzma2, level_, plain) : plain);
        const Solid s = cut();
        Out o;
        o.byte(kPackedHeader);
        o.byte(kPackInfo);
        o.number(at);
        o.number(1);
        o.byte(kSizes);
        o.number(s.stored);
        o.byte(kEnd7);
        o.byte(kUnpackInfo);
        o.byte(kFolders);
        o.number(1);
        o.byte(0);
        method(o, s);
        o.byte(kUnpackSizes);
        sizes(o, s);
        o.byte(kChecksums);
        o.byte(1);
        o.put(crc32(0, plain));
        o.byte(kEnd7);
        o.byte(kEnd7);
        return std::move(o.b);
    }

    static constexpr usize kBlock = 16;
    const io::File& file_;
    const Level level_;
    Reporter& reporter_;
    std::optional<ParallelPacker> packer_;
    std::optional<SevenZipCipher> cipher_;
    std::vector<u8> rest_;  // not encrypted yet
    std::vector<Item> items_;
    std::vector<Solid> solids_;
    Solid solid_;
    u64 at_ = kStartSize, content_ = 0, expected_ = 0;
};

}  // namespace

std::unique_ptr<Writer> seven_zip_writer(const io::File& file, Level level, std::wstring_view password,
                                         Pool& pool, Reporter& reporter, const std::stop_token& stop) {
    return std::make_unique<SevenZipWriter>(file, level, password, pool, reporter, stop);
}

}  // namespace furl::archive::other
