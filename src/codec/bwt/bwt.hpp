// Burrows-Wheeler transform of one block, and its inverse.
//
// Contract
//  - forward() computes the BWT of text[0, n) as if followed by a unique sentinel smaller than every
//    byte. Of the n + 1 rows of the sorted rotation matrix, the one whose last column holds the sentinel
//    is left out, so `out` has exactly n bytes.
//  - The text is cut into `lanes` pieces of piece_size(n, lanes) bytes. starts[k] is the row (1 to n) of
//    the suffix that begins at the first byte of piece k, or 0 when that piece is empty. starts[0] is the
//    classic primary index. With these the inverse can rebuild all pieces independently.
//  - Buffers need kSlack accessible bytes past their end. `text` is never modified by forward().
//  - Workspaces are not thread-safe: use one per thread (or one per job).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace furl::bwt {

inline constexpr std::size_t kMaxBlock = std::size_t{1} << 24;  // 16 MB
inline constexpr unsigned kMaxLanes = 256;
inline constexpr std::size_t kSlack = 64;

// Bytes per piece: always even, because the inverse produces two bytes per step.
[[nodiscard]] constexpr std::size_t piece_size(std::size_t n, unsigned lanes) noexcept {
    return ((n + lanes - 1) / lanes + 1) & ~std::size_t{1};
}

// Page-aligned scratch memory that only ever grows, so steady-state use does not allocate.
class Workspace {
  public:
    Workspace() = default;
    Workspace(Workspace&& o) noexcept
        : data_(std::exchange(o.data_, nullptr)), size_(std::exchange(o.size_, 0)) {}
    Workspace& operator=(Workspace&& o) noexcept {
        std::swap(data_, o.data_);
        std::swap(size_, o.size_);
        return *this;
    }
    ~Workspace() { release(); }

    // At least `bytes` bytes; earlier contents are lost when it has to grow. Throws std::bad_alloc.
    [[nodiscard]] std::byte* reserve(std::size_t bytes);
    void release() noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept { return size_; }

  private:
    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
};

// n <= kMaxBlock, 1 <= lanes <= kMaxLanes. Writes n bytes to `out` and `lanes` values to `starts`.
void forward(const std::uint8_t* text, std::size_t n, std::uint8_t* out, std::uint32_t* starts,
             unsigned lanes, Workspace& ws);

// The same transform by several threads. With four of them a block is ready in about half the time, and since
// fewer blocks are under way at once, all together take less memory. More than eight do not help.
//
//     ForwardJob job(text, n, out, starts, lanes, ws, 4);
//     pool.each(4, [&](auto) { job.work(); });
//     job.finish();
//
// The constructor does the first two to three percent of the work. work() takes part until there is nothing
// left for this thread; one of the threads stays until the end. It does not matter when the threads come, or
// whether they do: the others, even a single one, complete the job. They should share an L3 cache.
//
// With enough blocks for all threads, a block for each thread gives the most throughput. This is for when
// there are not, or when a block has to be ready soon. Blocks below 256 KB are left to finish().
class ForwardJob {
  public:
    ForwardJob(const std::uint8_t* text, std::size_t n, std::uint8_t* out, std::uint32_t* starts,
               unsigned lanes, Workspace& ws, unsigned threads);
    ~ForwardJob();
    ForwardJob(const ForwardJob&) = delete;
    ForwardJob& operator=(const ForwardJob&) = delete;

    // May be called by up to `threads` threads, each one once. More calls return at once.
    void work() noexcept;
    // To be called when all calls of work() have returned. Then the transform is complete.
    void finish();

  private:
    struct State;
    std::unique_ptr<State> state_;
};

// Exact inverse. Never reads or writes out of bounds, whatever the input; returns false when the data
// cannot have come from forward(). Damaged data may also decode to garbage with a true result.
//
// One thread per block is the way to go for blocks up to about 512 KB. Larger ones need a table that does not
// fit the caches when every thread has its own: use an InverseJob then.
[[nodiscard]] bool inverse(const std::uint8_t* bwt, std::size_t n, const std::uint32_t* starts,
                           unsigned lanes, std::uint8_t* text, Workspace& ws);

// The same by several threads, so that the table of the block (4 n bytes, above 2.5 MB 2.2 n) stays in the L3
// cache they share. With all threads busy this is several times faster than a block per thread.
//
//     InverseJob job(bwt, n, starts, lanes, text, ws);
//     pool.each(16, [&](auto) { job.work(); });
//     const bool valid = job.finish();
//
// It does not matter when the threads come, or whether they do: nobody waits for one that is not there, and a
// single one completes the job as well. 256 lanes are good for blocks from 1 MB up.
//
// In a series of blocks, threads for which one job has nothing left can begin the next one, with a second
// workspace. That is much faster than waiting for blocks up to 3 MB. Two of 8 MB get in each other's way in a
// cache of 32 MB: there it is better to do something else until the first one is complete.
class InverseJob {
  public:
    // Takes the memory for the table from `ws`. Throws std::bad_alloc. `crowded`: other threads need the
    // cache as well. A smaller table is worth its price then, which is a third more work.
    InverseJob(const std::uint8_t* bwt, std::size_t n, const std::uint32_t* starts, unsigned lanes,
               std::uint8_t* text, Workspace& ws, bool crowded);
    ~InverseJob();
    InverseJob(const InverseJob&) = delete;
    InverseJob& operator=(const InverseJob&) = delete;

    // Bytes that such a job goes through at random: the more of them stay in the cache, the better.
    [[nodiscard]] static std::size_t memory(std::size_t n, bool crowded) noexcept;
    // For any number of threads, each at any time. Takes part until there is nothing left to begin; others
    // may still be at their last portion then.
    void work() noexcept;
    // For one thread, when all calls of work() have returned: the block is complete then, and `ws` free for
    // another one. Returns false like inverse().
    [[nodiscard]] bool finish();

  private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace furl::bwt
