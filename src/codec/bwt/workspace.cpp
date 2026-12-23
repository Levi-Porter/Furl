#include "bwt.hpp"
#include "core/memory.hpp"

namespace furl::bwt {
namespace {
constexpr std::size_t kPage = 4096;
}

std::byte* Workspace::reserve(std::size_t bytes) {
    bytes += kPage;
    if (bytes > size_) {
        release();
        data_ = static_cast<std::byte*>(memory::take(bytes));
        size_ = bytes;
    }
    return reinterpret_cast<std::byte*>((reinterpret_cast<std::uintptr_t>(data_) + kPage - 1) & ~(kPage - 1));
}

void Workspace::release() noexcept {
    memory::give(data_, size_);
    data_ = nullptr;
    size_ = 0;
}

}  // namespace furl::bwt
