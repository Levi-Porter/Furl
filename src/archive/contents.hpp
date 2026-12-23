// What archives of all kinds have in common once it is known what is in them: choosing files, names that
// Windows takes, files that are in the way, folders, times and marks. How the contents are decoded is up to
// each kind.
#pragma once

#include <stop_token>
#include <vector>

#include "archive/index.hpp"
#include "archive/progress.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

namespace furl::archive {

[[nodiscard]] unsigned thread_count(unsigned wanted) noexcept;

// Where decoded files go.
class Target {
  public:
    virtual ~Target() = default;
    // A stretch of the content of `item`. Called from many threads; stretches do not overlap. The data stays
    // where it is until all of the group has been written.
    virtual void write(u32 item, u64 offset, ByteSpan data) = 0;
    // Memory that is the content of `item` from `offset` on, if there is such a thing. Data that is decoded
    // right into it does not go through write().
    [[nodiscard]] virtual u8* direct(u32 /*item*/, u64 /*offset*/) { return nullptr; }
    // Bytes [part * n, (part + 1) * n) of an item are complete, with n = io::part_size(), and nobody is going
    // to look at them again.
    virtual void let_go(u32 /*item*/, usize /*part*/) {}
    // The whole content has been written and its checksum agrees (or not).
    virtual void close(u32 item, bool good) = 0;
    // Nothing comes for this item, or nothing more, and why.
    virtual void refuse(u32 /*item*/, const Error& /*why*/) {}
    // Whether it tells its owner which items were refused or not good. If not, the first one is an error.
    [[nodiscard]] virtual bool keeps_a_list() const noexcept { return false; }
    // Whether the archive itself is of interest, and not only the files in it.
    [[nodiscard]] virtual bool is_a_test() const noexcept { return false; }
};

class Contents : public Archive {
  public:
    [[nodiscard]] const fs::path& path() const noexcept override { return path_; }
    [[nodiscard]] const ArchiveInfo& info() const noexcept override { return info_; }
    [[nodiscard]] std::span<const Entry> entries() const noexcept override { return entries_; }

    [[nodiscard]] Result<Stats> extract(std::span<const u32> which, const fs::path& destination,
                                        const ExtractOptions& options, const ProgressFn& progress,
                                        std::stop_token stop) override;
    [[nodiscard]] Result<Stats> test(const ProgressFn& progress, std::stop_token stop) override;
    [[nodiscard]] Result<std::vector<std::byte>> read(u32 entry, u64 limit) override;

  protected:
    explicit Contents(fs::path path) : path_(std::move(path)) {}

    // Lists the items, which have to stay where they are, and counts them. Paths must be plain and unique.
    void list(std::span<const Item> items);

    // Decodes the content of some items (not in any order, folders and empty files among them) and hands it
    // to the target. `limit` cuts every item short and turns the checksums off.
    [[nodiscard]] virtual Result<> decode(std::vector<u32> items, Target& target, Pool& pool,
                                          Reporter& reporter, std::stop_token stop, u64 limit) = 0;
    // Files without content come into being without decode(). Links have none either, but are refused there.
    [[nodiscard]] virtual bool has_content(u32 item) const { return items_[item].size != 0; }
    // Whether files are sure to become as large as their items say. If not, no space is set aside for them.
    [[nodiscard]] virtual bool sizes_are_certain() const noexcept = 0;

    fs::path path_;
    std::span<const Item> items_;
    std::vector<u32> order_;  // entry -> item
    std::vector<Entry> entries_;
    ArchiveInfo info_;

  private:
    [[nodiscard]] Result<Stats> extract_files(std::span<const u32> which, const fs::path& destination,
                                              const ExtractOptions& options, const ProgressFn& progress,
                                              const std::stop_token& stop);
    [[nodiscard]] Result<Stats> test_files(const ProgressFn& progress, const std::stop_token& stop);
    [[nodiscard]] Result<std::vector<std::byte>> read_file(u32 entry, u64 limit);
};

}  // namespace furl::archive
