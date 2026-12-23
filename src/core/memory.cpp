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

// Pages of 64 KB if the system has them: touched for the first time, they cost half as much as sixteen small
// ones.
void* fresh(std::size_t bytes) noexcept {
    using Allocate = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
    static const auto allocate = reinterpret_cast<Allocate>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2")));
    constexpr ULONG k64KPages = 0x20400000;  // MEM_64K_PAGES
    if (allocate)
        if (void* p = allocate(nullptr, nullptr, bytes, MEM_RESERVE | MEM_COMMIT | k64KPages, PAGE_READWRITE,
                               nullptr, 0))
            return p;
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

}  // namespace

void* take(std::size_t bytes) {
#ifdef FURL_PLAIN_MEMORY
    // for AddressSanitizer: blocks that are shared and rounded up hide it when something runs past its end
    return ::operator new(bytes, std::align_val_t{64});
#endif
    if (bytes < kBig) return ::operator new(bytes, std::align_val_t{64});
    if (bytes > PTRDIFF_MAX / 2) throw std::bad_alloc();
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
        *static_cast<std::size_t*>(p) = size;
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
    const std::size_t size = *static_cast<std::size_t*>(block);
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
    VirtualFree(block, 0, MEM_RELEASE);
}

Goodbye::Goodbye() noexcept : before_(std::exchange(t_goodbye, true)) {}
Goodbye::~Goodbye() {
    t_goodbye = before_;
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
        out.reserve(all.size());
    } catch (...) {
        for (const auto& [size, block] : all) release(block);
        return out;
    }
    for (const auto& [size, block] : all) out.push_back(block);
    return out;
}

void release(void* drained) noexcept {
    VirtualFree(drained, 0, MEM_RELEASE);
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
