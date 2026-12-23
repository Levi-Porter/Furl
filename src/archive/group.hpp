// Encoding and decoding of one group: a stretch of the stream held in memory.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <stop_token>

#include "archive/classify.hpp"
#include "archive/index.hpp"
#include "archive/repeats.hpp"
#include "codec/text/words.hpp"
#include "core/pool.hpp"

namespace furl::archive {

// Where a file lies in the group (or the part of it that does).
struct FilePart {
    u64 offset = 0;  // in the group
    u64 size = 0;
    u64 file_offset = 0;  // of its first byte within the file
};

struct Cancelled {};  // thrown inside the engine when the caller asks to stop
struct Damaged {};    // thrown when data cannot be decoded

struct Job {
    Pool& pool;
    std::stop_token stop;
    std::atomic<u64>& bytes_done;

    void check() const {
        if (stop.stop_requested()) throw Cancelled{};
    }
};

// Receives finished blocks: their number, position within the group's payload and content. Called from many
// threads, but numbers and positions are given out in order.
using BlockSink = std::function<void(usize block, u64 at, ByteSpan payload)>;

// The bytes of a group, readable kSlack bytes past their end.
struct RawGroup {
    ByteSpan bytes;
    bool scratch = false;               // may serve as working space and be garbage afterwards
    std::shared_ptr<const void> owner;  // lets go of them; happens as soon as they are not needed any more
    // Copies bytes of the group, for whoever needs a good deal of them and only once: when they lie in a
    // file, that takes less than to look at them there. Null if they are in memory. What cannot be read is
    // zero.
    std::function<void(u64 at, u8* to, usize size)> read{};
    std::shared_ptr<const void> view{};          // of the file: `bytes` are only valid as long as this lives
    std::span<u64> leaves{};                     // checksums of the content that are still to be made, if any
    std::span<const text::WordCounter> words{};  // of samples, if they have been counted already
    Stock<memory::Arena>* space = nullptr;       // working memory that all groups have in common
    bool last = false;                           // no other group comes after this one
    bool alone = false;                          // nor before
    bool thorough = false;                       // how to pack it, see Patience
    // Called once, by any thread: there is hardly more left to begin than the threads can do at a time, so
    // the next group should make its preparations.
    std::function<void()> nearly_done{};
};

// Maximum packs everything the thorough way. The standard level does so where it hardly shows in the time.
// Tests change the limits to see all ways at work.
struct Patience {
    // For text, if there is no more of it than this: not enough for blocks for all threads anyway.
    std::atomic<u64> text{u64{64} << 20};
    // For everything, if files are no larger than this on average. To open them takes longer than all else
    // then, as a virus scanner looks at each of them. Most of them are source code and the like, which gains
    // the most.
    std::atomic<u64> file{u64{48} << 10};
};
inline constinit Patience patience;

// `survey` must have looked at everything, and so must `repeats` unless it is null, which leaves repeats in.
// The result lacks the positions in the stream and in the archive file.
[[nodiscard]] Group encode_group(RawGroup raw, std::span<const FilePart> files, const Survey& survey,
                                 RepeatFinder* repeats, Level level, const Job& job, const BlockSink& sink);

// Restores the parts of the group that lie in `wanted` (sorted, disjoint stretches; empty = everything) into
// the memory that raw() returns, with room for the whole group plus kSlack. raw() is called by worker
// threads, for the first time when a good part of the work is done, and always has the same result.
// `payload(block)` reads the bytes of a block, with kSlack readable bytes past their end. Calls
// `ready(offset, size)` from worker threads as stretches are completed. `chained`: whether LZ blocks probably
// need earlier ones, a guess that only decides on the order of work.
struct Stretch {
    u64 offset = 0, size = 0;
};
void decode_group(const Group& group, std::span<const Stretch> wanted, const std::function<u8*()>& raw,
                  const std::function<Buffer<u8>(usize block)>& payload,
                  const std::function<void(u64, u64)>& ready, const Job& job, bool chained);

// Small metadata is packed with whatever codec suits it best. The first byte of the result names it.
[[nodiscard]] std::vector<u8> pack_small(ByteSpan data);
[[nodiscard]] bool unpack_small(ByteSpan packed, std::vector<u8>& data);

}  // namespace furl::archive
