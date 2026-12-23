// ZIP files. Windows' library can write them as well, but only with one thread, and it cannot change them.
#pragma once

#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "archive/io.hpp"
#include "archive/progress.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

struct ZipEntry {
    std::string name;  // as it stands there
    u64 at = 0;        // of the local header
    u64 end = 0;       // of all that belongs to it: where the next one begins, or the directory
    u64 packed = 0, size = 0;
    std::span<const u8> record;  // in the directory
};
// What the end of a ZIP file says about its contents.
struct ZipDirectory {
    std::vector<u8> bytes;
    std::vector<ZipEntry> entries;  // in the order in which they lie in the file
    std::string comment;
    bool in_front = false, behind = false;  // whether there is something else: a program, or anything
};
// Nothing if the file is no ZIP file, one of several parts, or damaged. The library can often still read it.
[[nodiscard]] std::optional<ZipDirectory> read_zip_directory(const io::File& file);

// What the record of an entry says.
struct ZipFacts {
    std::wstring name;
    bool folder = false, link = false, encrypted = false;
    bool plain = false;  // unpack() can deal with it
    u64 modified = 0;    // FILETIME
    u32 attributes = 0;
    u32 crc = 0;
};
[[nodiscard]] ZipFacts facts_of(const ZipEntry& entry);

// Unpacks an entry that is `plain`, or the first `limit` bytes of it. Returns whether it is complete and its
// checksum agrees. Throws Damaged when it cannot be unpacked.
[[nodiscard]] bool unpack(const io::File& file, const ZipEntry& entry, u64 limit, const std::stop_token& stop,
                          const std::function<void(u64 offset, ByteSpan data)>& take);
// Whether what stands in front of the data says the same about the file as the directory does. Unpacking does
// not depend on it, but where they differ one of them is damaged.
[[nodiscard]] bool headers_agree(const io::File& file, const ZipEntry& entry);

// Writes a ZIP file from front to back: first what is kept from other ones, then new entries.
class ZipWriter {
  public:
    // All methods throw an Error when something does not work.
    ZipWriter(const io::File& file, Level level, std::stop_token stop) noexcept
        : file_(file), level_(level), stop_(std::move(stop)) {}

    // Copies an entry as it is.
    void copy(const io::File& from, const ZipEntry& entry, Reporter& reporter);
    // Packs files with many threads, large ones one after the other. What cannot be read is added to
    // `skipped`.
    void add(std::span<const io::Found> found, Pool& pool, Reporter& reporter, std::vector<Skipped>& skipped);
    // Writes the directory. Returns the size of the file.
    [[nodiscard]] u64 finish(std::string_view comment);

  private:
    struct Job;
    class Turns;
    void add_together(std::span<const io::Found> found, Pool& pool, Reporter& reporter,
                      std::vector<Skipped>& skipped);
    void pack(const io::Found& found, Job& job, Pool& pool, Reporter& reporter);

    const io::File& file_;
    const Level level_;
    const std::stop_token stop_;
    u64 at_ = 0;
    std::vector<u8> directory_;
    u64 count_ = 0;
};

[[nodiscard]] u32 crc32(u32 crc, ByteSpan data) noexcept;  // the one of ZIP and GZIP; begins with 0

}  // namespace furl::archive::other
