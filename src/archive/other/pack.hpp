// Packs a stream with many threads for the formats of others: cuts it into parts of a fixed size, packs each
// of them on its own and joins the results, so that they are one ordinary stream again. The parts are packed
// by the library of Windows, which does that with a single thread, or with as many as it is told, however
// much memory that takes.
#pragma once

#include <functional>
#include <stop_token>
#include <string>
#include <vector>

#include "archive/progress.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

namespace furl::archive::other {

enum class Method : u8 {
    deflate,  // without a header, as ZIP and GZIP have it inside
    bzip2,  // a .bz2 file; several streams one behind the other, as other programs with many threads make it
    xz,     // an .xz file with a block for every part
    lzma2   // as 7z archives have it inside
};

struct archive;
struct archive_entry;
struct Library;

// One of the library's filters, for a stream that comes bit by bit.
class Filter {
  public:
    using Out = std::function<void(ByteSpan)>;
    // `add`: null if this Windows does not have it. Throws an Error, like everything here.
    Filter(int (*add)(archive*), const std::string& options, Out out);
    Filter(const Filter&) = delete;
    Filter& operator=(const Filter&) = delete;
    void put(ByteSpan data);
    void finish();

  private:
    void check(int r);
    struct Handles {
        const Library& lib;
        archive* a;
        archive_entry* e;
        bool open = false;
        ~Handles();
    };
    const Out out_;
    std::exception_ptr error_;  // of `out_`
    Handles h_;
};

// Everything at once, with the calling thread alone. Throws an Error.
[[nodiscard]] std::vector<u8> pack_part(Method method, Level level, ByteSpan in);

class ParallelPacker {
  public:
    using Out = std::function<void(ByteSpan)>;
    // Throws an Error or Cancelled, like everything here. Tells the reporter what is finished.
    ParallelPacker(Method method, Level level, Pool& pool, Reporter& reporter, std::stop_token stop, Out out);

    // `content`: how many bytes of files there are in the stream up to the end of `data`.
    void put(ByteSpan data, u64 content);
    // Ends the stream. What comes next begins another one.
    void finish();

    // What a decoder of LZMA2 has to know about the size of the dictionary.
    [[nodiscard]] static u8 dictionary(Level level) noexcept;

  private:
    struct Part {
        std::vector<u8> in, out;
        u64 content = 0;  // up to its end
        u64 size = 0;     // of `in`, for the index of an .xz file
    };
    void pack(bool last);

    const Method method_;
    const Level level_;
    Pool& pool_;
    Reporter& reporter_;
    const std::stop_token stop_;
    const Out out_;
    const usize part_size_;
    std::vector<Part> parts_;
    usize at_ = 0;        // the part that is being filled
    bool begun_ = false;  // something of the stream has gone out
    u64 reported_ = 0;
    std::vector<std::pair<u64, u64>> blocks_;  // of an .xz file
    std::vector<u8> xz_header_;
};

}  // namespace furl::archive::other
