// What the writer needs from an archive that is going to be changed.
#pragma once

#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "archive/index.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

// Where contents go, item after item, in a single thread.
class Receiver {
  public:
    virtual ~Receiver() = default;
    virtual void begin(u32 item) = 0;
    virtual void data(u32 item, u64 offset, ByteSpan data) = 0;
    virtual void end(u32 item, const Error* why) = 0;  // `why` is null if all went well
};

// What stands in an archive, by the number of the item: names as they are there, but for parts that mean
// nothing, and attributes with the mode of other systems in their upper half. Items have what Windows can
// take of that.
struct Originals {
    std::vector<std::wstring> names;  // empty if it is the item's path
    std::vector<u32> attributes;
};
// All of these only for archives that come from open(). Their items: what is listed, under names that are
// plain and unique.
[[nodiscard]] std::span<const Item> items_of(const Archive& archive) noexcept;
[[nodiscard]] const Originals& originals_of(const Archive& archive) noexcept;
// Goes through those that are `wanted` (one flag for each), folders among them, in the order of the archive.
void walk(Archive& archive, std::span<const char> wanted, Receiver& receiver, const std::stop_token& stop);
// The same for TAR archives, byte by byte: nothing gets lost, not even what nobody here knows about. Throws
// an Error if something else is needed by what is wanted.
void copy_tar(const Archive& archive, std::span<const char> wanted, const std::function<void(ByteSpan)>& put,
              const std::stop_token& stop);
// The items that the entries of a ZIP file belong to, in the order of its directory. Folders can come several
// times. -1: a folder without a name, less: a file that a later one of the same name replaces.
[[nodiscard]] std::span<const i32> items_in_zip(const Archive& archive) noexcept;

}  // namespace furl::archive::other
