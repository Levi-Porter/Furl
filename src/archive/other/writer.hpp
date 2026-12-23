// What writes an archive of another kind from front to back, one file after the other.
#pragma once

#include <memory>

#include "archive/io.hpp"
#include "archive/other/pack.hpp"

namespace furl::archive::other {

class Writer {
  public:
    // Everything here throws an Error, or Cancelled, when it does not work.
    virtual ~Writer() = default;
    // `size` must be what follows with put(). `attributes`: see Originals.
    virtual void begin(const std::wstring& name, bool folder, u64 size, u64 modified, u32 attributes) = 0;
    virtual void put(ByteSpan data) = 0;
    virtual void end() = 0;
    [[nodiscard]] virtual u64 finish() = 0;  // returns the size of the archive
};

// 7z, packed with LZMA2. With a password everything is encrypted, the names as well.
[[nodiscard]] std::unique_ptr<Writer> seven_zip_writer(const io::File& file, Level level,
                                                       std::wstring_view password, Pool& pool,
                                                       Reporter& reporter, const std::stop_token& stop);

}  // namespace furl::archive::other
