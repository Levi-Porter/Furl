// The library of 7-Zip, if that is installed on this PC. It knows more kinds of archives than the one of
// Windows, and what that one cannot do with 7z and RAR: passwords, several volumes, rare methods.
#pragma once

#include <memory>
#include <stop_token>
#include <string>

#include "archive/io.hpp"
#include "archive/other/open.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

class SevenZip {
  public:
    // Loaded once and for good: the one that comes with Furl, else the one that is installed. Null if there
    // is none.
    [[nodiscard]] static const SevenZip* get();
    // For tests: from now on there is none.
    static void hide() noexcept;

    struct Item {
        std::wstring name;
        bool folder = false, link = false, encrypted = false;
        u64 size = 0, packed = 0;
        u64 modified = 0;
        u32 attributes = 0;  // see Originals
        bool size_is_known = false;
    };
    class Opened {
      public:
        virtual ~Opened() = default;
        [[nodiscard]] virtual const std::vector<Item>& items() const noexcept = 0;
        [[nodiscard]] virtual const std::wstring& format_name() const noexcept = 0;
        [[nodiscard]] virtual const std::wstring& comment() const noexcept = 0;
        [[nodiscard]] virtual bool has_checksums() const noexcept = 0;  // for the contents of items
        // Whether something is missing or makes no sense, apart from the contents of single items.
        [[nodiscard]] virtual bool is_damaged() const noexcept = 0;
        [[nodiscard]] virtual u64 position() const noexcept = 0;  // how far the file has been read
        // Unpacks some items; their numbers must be in order. Throws when it does not work at all.
        virtual void extract(std::span<const u32> items, Receiver& receiver, const std::stop_token& stop) = 0;
    };
    // Throws an Error or Cancelled when that does not work.
    [[nodiscard]] std::unique_ptr<Opened> open(const fs::path& path, std::wstring_view password,
                                               const std::stop_token& stop) const;

  private:
    void* create_ = nullptr;
};

}  // namespace furl::archive::other
