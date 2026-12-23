#include "core/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <map>
#include <new>
#include <utility>

#include "core/trace.hpp"

namespace furl::memory {
namespace {

inline constexpr std::size_t kHead = 64;  // in front of what the caller sees; holds the true size

struct Store {
    std::mutex mutex;
    std::multimap<std::size_t, void*> free;  // by true size
    Usage usage;
};
// Never destroyed: threads may still return memory while the program ends.
Store& store() {
    static Store* const s = new Store;
    return *s;
}

thread_local bool t_goodbye = false;
thread_local Arena* t_arena = nullptr;

// In front of what the caller sees.
struct Head {
    std::size_t size;   // of the whole block, or 0 if it belongs to an Arena
    std::size_t slice;  // it consists of allocations of this size, one behind the other, if not 0
};
static_assert(sizeof(Head) <= kHead);

// The system takes an allocation apart in a single thread, so big blocks consist of several.
inline constexpr std::size_t kSlice = std::size_t{8} << 20;

template <class F>
void each_piece(void* block, F&& f) {
    const Head head = *static_cast<Head*>(block);
    const std::size_t step = head.slice ? head.slice : head.size;
    for (std::size_t at = 0; at < head.size; at += step) f(static_cast<std::byte*>(block) + at);
}

// `bytes` is a multiple of 64 KB. Null if there is no memory.
void* fresh(std::size_t bytes) noexcept {
    using Allocate = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
    static const auto allocate = reinterpret_cast<Allocate>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2")));
    // Pages of 64 KB if the system has them: touched for the first time, they cost half as much as sixteen
    // small ones.
    constexpr ULONG kWay = MEM_RESERVE | MEM_COMMIT, k64KPages = 0x20400000;  // MEM_64K_PAGES
    const auto one = [&](void* at, std::size_t size, ULONG way) -> void* {
        if (!allocate) return nullptr;
        void* const p = allocate(nullptr, at, size, way | k64KPages, PAGE_READWRITE, nullptr, 0);
        return p ? p : allocate(nullptr, at, size, way, PAGE_READWRITE, nullptr, 0);
    };
    if (allocate && bytes >= 2 * kSlice) {
        std::byte* const base = static_cast<std::byte*>(allocate(
            nullptr, nullptr, bytes, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        std::size_t at = 0;
        for (; base && at < bytes; at += kSlice) {
            const bool last = bytes - at <= kSlice;
            const bool apart = last || VirtualFree(base + at, kSlice, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            if (apart && one(base + at, std::min(kSlice, bytes - at), kWay | MEM_REPLACE_PLACEHOLDER))
                continue;
            if (apart && !last) VirtualFree(base + at + kSlice, 0, MEM_RELEASE);
            VirtualFree(base + at, 0, MEM_RELEASE);
            while (at) VirtualFree(base + (at -= kSlice), 0, MEM_RELEASE);
            break;
        }
        if (at >= bytes) {
            *reinterpret_cast<Head*>(base) = {bytes, kSlice};
            return base;
        }
    }
    void* p = one(nullptr, bytes, kWay);
    if (!p) p = VirtualAlloc(nullptr, bytes, kWay, PAGE_READWRITE);
    if (p) *static_cast<Head*>(p) = {bytes, 0};
    return p;
}

}  // namespace

void* take(std::size_t bytes) {
#ifdef FURL_PLAIN_MEMORY
    // for AddressSanitizer: blocks that are shared and rounded up hide it when something runs past its end
    return ::operator new(bytes, std::align_val_t{64});
#endif
    if (bytes < kBig) return ::operator new(bytes, std::align_val_t{64});
    if (bytes > PTRDIFF_MAX / 2) throw std::bad_alloc();
    if (t_arena)
        if (void* const p = t_arena->take(bytes)) return p;
    // sizes in steps of an eighth, so that similar requests can share blocks
    std::size_t size = bytes + kHead;
    const std::size_t step = std::max(std::bit_floor(size) / 8, std::size_t{64} << 10);
    size = (size + step - 1) / step * step;
    Store& s = store();
    void* p = nullptr;
    {
        const std::scoped_lock lock(s.mutex);
        // Up to three times as big is fine: its pages are there already, which counts more than leaving some
        // unused.
        const auto it = s.free.lower_bound(size);
        if (it != s.free.end() && it->first <= 3 * size) {
            size = it->first;
            p = it->second;
            s.free.erase(it);
            s.usage.kept -= size;
        }
        s.usage.in_use += size;
        s.usage.peak = std::max(s.usage.peak, s.usage.in_use + s.usage.kept);
    }
#ifdef FURL_TRACE
    trace::allocated(size, p == nullptr);
#endif
    if (!p) {
        p = fresh(size);
        if (!p) {
            trim();
            p = fresh(size);
        }
        if (!p) {
            const std::scoped_lock lock(s.mutex);
            s.usage.in_use -= size;
            throw std::bad_alloc();
        }
    }
    return static_cast<std::byte*>(p) + kHead;
}

void give(void* p, std::size_t bytes) noexcept {
    if (!p) return;
#ifdef FURL_PLAIN_MEMORY
    return ::operator delete(p, std::align_val_t{64});
#endif
    if (bytes < kBig) {
        ::operator delete(p, std::align_val_t{64});
        return;
    }
    void* const block = static_cast<std::byte*>(p) - kHead;
    const std::size_t size = static_cast<Head*>(block)->size;
    if (size == 0 && Arena::give(block)) return;
    Store& s = store();
    {
        const std::scoped_lock lock(s.mutex);
        s.usage.in_use -= size;
        if (!t_goodbye) {
            try {
                s.free.emplace(size, block);
                s.usage.kept += size;
                return;
            } catch (...) {
            }
        }
    }
    each_piece(block, release);
}

Goodbye::Goodbye() noexcept : before_(std::exchange(t_goodbye, true)) {}
Goodbye::~Goodbye() {
    t_goodbye = before_;
}
void leave() noexcept {
    t_goodbye = true;
}

Arena::~Arena() {
    if (base_) VirtualFree(base_, 0, MEM_RELEASE);
}

void* Arena::take(std::size_t bytes) noexcept {
    if (!base_) base_ = static_cast<std::byte*>(VirtualAlloc(nullptr, kSize, MEM_RESERVE, PAGE_NOACCESS));
    if (!base_ || bytes > kSize - used_ - kHead) return nullptr;
    const std::size_t end = (used_ + kHead + bytes + 63) & ~std::size_t{63};
    if (end > there_) {
        const std::size_t step = std::size_t{4} << 20, more = std::min((end + step - 1) / step * step, kSize);
        if (!VirtualAlloc(base_ + there_, more - there_, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
        there_ = more;
    }
    std::byte* const block = base_ + used_;
    static_assert(sizeof(Head) <= kHead);
    *reinterpret_cast<Head*>(block) = {0, this, used_, end};
    used_ = end;
    return block + kHead;
}

bool Arena::give(void* block) noexcept {
    const Head& head = *static_cast<Head*>(block);
    if (head.none) return false;
    if (head.arena->used_ == head.end) head.arena->used_ = head.begin;
    return true;
}

Arena::Use::Use(Arena& arena) noexcept {
    arena.used_ = 0;
    t_arena = &arena;
}
Arena::Use::~Use() {
    t_arena = nullptr;
}
Arena::Outside::Outside() noexcept : before_(std::exchange(t_arena, nullptr)) {}
Arena::Outside::~Outside() {
    t_arena = before_;
}

std::vector<void*> drain() {
    Store& s = store();
    std::multimap<std::size_t, void*> all;
    {
        const std::scoped_lock lock(s.mutex);
        all.swap(s.free);
        s.usage.kept = 0;
    }
    std::vector<void*> out;
    try {
        std::size_t pieces = 0;
        for (const auto& [size, block] : all) pieces += 1 + size / kSlice;
        out.reserve(pieces);
    } catch (...) {
        for (const auto& [size, block] : all) each_piece(block, release);
        return out;
    }
    for (const auto& [size, block] : all) each_piece(block, [&](void* piece) { out.push_back(piece); });
    return out;
}

void release(void* piece) noexcept {
    VirtualFree(piece, 0, MEM_RELEASE);
}

void trim() noexcept {
    try {
        for (void* p : drain()) release(p);
    } catch (...) {  // no memory for the list: then not now
    }
}

Usage usage() noexcept {
    Store& s = store();
    const std::scoped_lock lock(s.mutex);
    return s.usage;
}

}  // namespace furl::memory
