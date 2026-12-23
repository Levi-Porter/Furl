// Goes through an archive of another kind from its beginning to its end.
#pragma once

#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "archive/io.hpp"
#include "archive/other/library.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

// A file, or several ones that have been cut from one and are called a.001, a.002 and so on.
class Volumes {
  public:
    explicit Volumes(const fs::path& path, bool look_for_more = true);  // throws an Error
    [[nodiscard]] u64 size() const noexcept { return ends_.back(); }
    // Returns fewer bytes only at the end. Throws an Error.
    [[nodiscard]] usize read_at(u64 offset, void* to, usize n) const;
    // What it was called before it was cut.
    [[nodiscard]] static fs::path name(const fs::path& path);

  private:
    std::vector<io::File> files_;
    std::vector<u64> ends_;
};

// Unpacks a file as a whole before the library sees it.
class Unpacker {
  public:
    virtual ~Unpacker() = default;
    // The next stretch of the content, empty at the end. Throws Damaged or an Error.
    [[nodiscard]] virtual ByteSpan next() = 0;
    [[nodiscard]] virtual std::optional<u64> position() const noexcept {
        return {};
    }  // if it reads the file itself
};

class Reader {
  public:
    struct Manner {
        // Names that do not say what they are written in are not in UTF-8 but in the character set of the
        // command line, as they were in the past.
        bool old_names = false;
        bool one_file = false;  // what is packed, or the file itself, whatever it looks like
    };
    // Everything here throws an Error, or Cancelled, when it does not work.
    Reader(const fs::path& path, std::wstring_view password, std::stop_token stop, Manner manner);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    [[nodiscard]] bool next();  // goes to the next entry; false after the last one

    // About the archive. Known once next() has been called.
    [[nodiscard]] Format format() const;
    [[nodiscard]] std::wstring format_name() const;
    [[nodiscard]] bool has_checksums() const;   // for the contents
    [[nodiscard]] bool is_packed() const;       // as a whole
    [[nodiscard]] bool is_single_file() const;  // packed, but not an archive: the name comes from outside
    [[nodiscard]] u64 position() const;         // how much of the file has been read
    // Whether headers that make no sense had to be passed over.
    [[nodiscard]] bool is_damaged() const noexcept { return damaged_; }

    // About the entry.
    [[nodiscard]] bool is_folder() const;
    [[nodiscard]] bool is_file() const;                      // else a link or a device
    [[nodiscard]] std::optional<std::wstring> name() const;  // nothing if it must be an old one
    [[nodiscard]] std::optional<std::wstring> twin() const;  // an earlier entry that this is another name of
    [[nodiscard]] std::optional<u64> size() const;
    [[nodiscard]] u64 modified() const;    // FILETIME, 0 if not known
    [[nodiscard]] u32 attributes() const;  // read-only, hidden, system
    [[nodiscard]] bool is_encrypted() const;
    // Where it begins in what is packed as a whole; after the last one: where all of them end.
    [[nodiscard]] u64 begin() const;

    // The content of the entry, piece by piece and without gaps, as long as `take` returns true. When it
    // throws, is_lost() says whether that was all, or other entries may still be in order.
    void content(const std::function<bool(u64 offset, ByteSpan data)>& take);
    // The same for `one_file`, one stretch at a time. Empty at the end.
    [[nodiscard]] ByteSpan stretch();
    [[nodiscard]] bool is_lost() const noexcept { return lost_; }

  private:
    class Whole;
    struct Source {
        fs::path path;
        std::optional<Volumes> file;
        u64 at = 0;
        std::vector<u8> buffer;
        std::stop_token stop;
        std::exception_ptr error;
        std::unique_ptr<Unpacker> unpacker;  // if something else comes before the library
        int filter = 0;                      // what that takes off

        ByteSpan read();
    };
    [[noreturn]] void fail();
    [[nodiscard]] int filter() const;  // how the archive as a whole is packed
    const Library& lib_;
    Source source_;
    archive* a_ = nullptr;
    archive_entry* entry_ = nullptr;
    const bool one_file_;
    bool lost_ = false, damaged_ = false, has_password_ = false, first_ = true;
};

// Nobody has ever laid down which bytes a password with letters beyond ASCII stands for. These are the ways
// it is done, the one that programs for Windows use for ZIP files first, if it can express all letters.
[[nodiscard]] std::vector<std::string> password_bytes(std::wstring_view password);

// The same name without parts that mean nothing: "./a//b/" is "a/b". Parts are separated by '/' in the
// result.
[[nodiscard]] std::wstring tidy_name(std::wstring_view name, bool backslash_separates);
// Makes a path out of a tidy name: none of its parts leads anywhere else or cannot be the name of a file on
// Windows. Empty if nothing is left.
[[nodiscard]] std::wstring plain_path(std::wstring name);

}  // namespace furl::archive::other
