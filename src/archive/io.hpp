// Files and folders through the Win32 API: positional reads and writes from many threads, long paths, times.
#pragma once

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/base.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

namespace furl::io {

[[nodiscard]] Error last_error(const fs::path& path, std::wstring detail = {});

// Absolute path with the prefix that lifts the 260 character limit.
[[nodiscard]] std::wstring native(const fs::path& path);

// Files are only mapped into memory on disks that one of Microsoft's own file systems runs. This treats all
// disks as if they were run by something else, for tests.
void never_map(bool never) noexcept;
// Big files that are being made are mapped in parts of so many bytes: 16 MB unless a test wants something
// else, always a multiple of kHashLeaf. Not to be changed while anything is extracted.
[[nodiscard]] u64 part_size() noexcept;
void part_size(u64 bytes) noexcept;

class File {
  public:
    File() = default;
    File(File&& o) noexcept
        : handle_(std::exchange(o.handle_, nullptr)),
          path_(std::move(o.path_)),
          together_(std::move(o.together_)) {}
    File& operator=(File&& o) noexcept {
        std::swap(handle_, o.handle_);
        std::swap(path_, o.path_);
        std::swap(together_, o.together_);
        return *this;
    }
    ~File() { close(); }

    // With `keep_still` nobody else can change the file while it is open; fails if somebody could at the
    // moment.
    [[nodiscard]] static Result<File> open(const fs::path& path, bool keep_still = false);
    // Fails with Errc::already_exists unless `replace`.
    [[nodiscard]] static Result<File> create(const fs::path& path, bool replace);

    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }
    [[nodiscard]] Result<u64> size() const;
    // Both may be called by several threads at once. read_at returns fewer bytes only at the end of the file.
    [[nodiscard]] Result<usize> read_at(u64 offset, void* to, usize n) const;
    [[nodiscard]] Result<> write_at(u64 offset, const void* from, usize n) const;
    // Like read_at, but in steps: `seen`, if there is one, is called for every `step` bytes as soon as they
    // are there and still in the cache, with their position. `together`: other threads read the same file at
    // the same time. They would have to take turns with read_at.
    using Seen = std::function<void(const u8* bytes, usize at, usize size)>;
    [[nodiscard]] Result<usize> read_steps(u64 offset, void* to, usize n, bool together,
                                           usize step = usize{1} << 20, const Seen& seen = {}) const;
    [[nodiscard]] Result<> set_size(u64 n) const;
    // Marks the file for deletion when it is closed.
    void discard() noexcept;
    [[nodiscard]] Result<> set_modified(u64 filetime) const;
    void close() noexcept;

  private:
    friend class Mapping;
    friend class View;
    // A second handle through which several threads can read at the same time, opened when the first one
    // asks.
    struct Together {
        std::once_flag once;
        void* handle = nullptr;
        ~Together();
    };
    [[nodiscard]] void* parallel() const;

    void* handle_ = nullptr;
    fs::path path_;
    std::unique_ptr<Together> together_;
};

// Fills a file from front to back although its pieces come from many threads and in any order. Files that are
// not mapped need that: whoever writes beyond the end makes the file system fill the gap with zeros on the
// disk first, which takes up to a hundred times as long as the data itself.
class FrontToBack {
  public:
    explicit FrontToBack(u64 begin = 0) noexcept : next_(begin) {}
    // Writes a piece if everything before it is there, and then what has been waiting behind it. Otherwise
    // the piece waits, as a copy unless the data `stays` where it is. Reports each error once, to whoever was
    // writing.
    [[nodiscard]] Result<> write(const File& file, u64 offset, ByteSpan data, bool stays);
    // Waits for threads that are still writing. Call it when all pieces have come and before the file is
    // closed. False if a write has failed or a piece has never come.
    [[nodiscard]] bool settle();

  private:
    struct Piece {
        ByteSpan data;
        std::vector<u8> copy;
    };
    std::mutex mutex_;
    std::condition_variable idle_;
    std::map<u64, Piece> waiting_;
    u64 next_;
    bool busy_ = false, broken_ = false;
};

// A stretch of a file mapped for writing. Several times faster than WriteFile when many threads fill it, and
// the order in which they do does not matter. Falls back to nothing: valid() is false on network drives and
// other disks where mappings are a bad idea, and the caller writes in the ordinary way.
class Mapping {
  public:
    Mapping() = default;
    Mapping(Mapping&& o) noexcept { *this = std::move(o); }
    Mapping& operator=(Mapping&& o) noexcept {
        std::swap(view_, o.view_);
        std::swap(section_, o.section_);
        std::swap(data_, o.data_);
        std::swap(part_, o.part_);
        gone_.swap(o.gone_);
        return *this;
    }
    ~Mapping() { close(); }
    // Makes the file at least offset + size bytes long and maps that stretch. Small ones only if asked for:
    // files written through mappings should not be written to in other ways as well.
    [[nodiscard]] static Result<Mapping> for_writing(const File& file, u64 offset, u64 size,
                                                     bool small_too = false);
    // The same for the first `size` bytes of a file, in parts that lie side by side in memory, if the system
    // can do that. A single view of everything would be a lot of work for one thread in the end, while all
    // others have nothing left to do.
    [[nodiscard]] static Result<Mapping> in_parts(const File& file, u64 size);
    // Nobody is going to touch bytes [part * part_size(), (part + 1) * part_size()) any more. For every part
    // at most once, by any thread. Does nothing when there is only one view.
    void let_go(usize part) noexcept;
    [[nodiscard]] bool valid() const noexcept { return data_ != nullptr; }
    // The memory itself. Touching it raises an exception of the operating system when the disk fails, see
    // run_with_disk().
    [[nodiscard]] u8* data() const noexcept { return data_; }
    // False when the disk fails; the reason is lost, as with every cached write.
    [[nodiscard]] bool put(u64 at, const void* from, usize n) const noexcept;
    void close() noexcept;

  private:
    [[nodiscard]] static Result<void*> section_of(const File& file, u64 size);

    void* view_ = nullptr;
    void* section_ = nullptr;
    u8* data_ = nullptr;
    u64 part_ = 0;              // size of the parts
    std::vector<char> gone_{};  // for each of several, whether it was let go of
};

// A stretch of a file as memory to read from. Reading raises an exception of the operating system when the
// disk fails, see run_with_disk(). The file must not change meanwhile. Make only one at a time of a file: the
// callbacks into the file system that come with each are not something to do from many threads at once.
class View {
  public:
    View() = default;
    View(View&& o) noexcept
        : view_(std::exchange(o.view_, nullptr)), data_(std::exchange(o.data_, nullptr)) {}
    View& operator=(View&& o) noexcept {
        std::swap(view_, o.view_);
        std::swap(data_, o.data_);
        return *this;
    }
    ~View();
    // Also makes sure that kSlack bytes behind the stretch are readable. Not valid when that is impossible or
    // the file should not be mapped where it is.
    [[nodiscard]] static View of(const File& file, u64 offset, u64 size) noexcept;
    [[nodiscard]] bool valid() const noexcept { return data_ != nullptr; }
    [[nodiscard]] const u8* data() const noexcept { return data_; }

  private:
    void* view_ = nullptr;
    const u8* data_ = nullptr;
};
// Asks the system to load a stretch of a view in big pieces, which is quicker than page by page.
void load_soon(const u8* data, usize size) noexcept;

struct Found {
    fs::path source;
    std::wstring name;  // archive path, '/' separated
    u64 size = 0;
    u64 modified = 0;
    u32 attributes = 0;
    bool folder = false;
};

// Lists files and folders below the inputs. Links to folders are recorded as empty folders, not followed.
[[nodiscard]] Result<> scan(std::span<const Input> inputs, std::span<const std::wstring> exclude, Pool& pool,
                            std::vector<Found>& found, std::vector<Skipped>& skipped,
                            const std::function<bool(const Found&)>& on_found);

// Asks for the size of the file itself instead of what its folder says about it.
void refresh_size(Found& file) noexcept;

[[nodiscard]] bool wildcard_match(std::wstring_view pattern, std::wstring_view name) noexcept;

// A file that is written under another name and takes the place of `target` when it is complete. If that does
// not happen, whatever the reason, nothing of it stays behind.
class NewFile {
  public:
    explicit NewFile(const fs::path& target);  // throws an Error
    ~NewFile();
    NewFile(const NewFile&) = delete;
    NewFile& operator=(const NewFile&) = delete;

    // Closes the file. Throws an Error.
    void replace_target(std::string_view web_mark);
    [[nodiscard]] const fs::path& temporary() const noexcept { return temporary_; }

    File file;

  private:
    const fs::path target_;
    fs::path temporary_;
    std::wstring from_,
        to_;              // the same as the system wants them, made early so that nothing can fail at the end
    bool there_ = false;  // the file, under its temporary name
};

// What marks a file as coming from the internet, to be handed on to files made from it. Empty if it does not.
[[nodiscard]] std::string web_mark(const fs::path& path);
void set_web_mark(
    const fs::path& path,
    std::string_view mark);  // does nothing when the mark is empty or the disk has no place for it
[[nodiscard]] Result<> set_folder_times(const fs::path& path, u64 modified);

[[nodiscard]] std::wstring lower(std::wstring s);  // the same for everyone, whatever their language
// Another name for a file when somebody has this one already: "folder/name (2).txt".
[[nodiscard]] std::wstring numbered(std::wstring_view path, u32 number);
// Whether all letters are complete. Names on disk can have just half a one, which UTF-8 has no way to say.
[[nodiscard]] bool is_unicode(std::wstring_view s) noexcept;
[[nodiscard]] std::string to_utf8(std::wstring_view s);
[[nodiscard]] std::wstring to_wide(std::string_view s);

}  // namespace furl::io
