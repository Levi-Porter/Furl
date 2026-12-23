#include "coder.hpp"

namespace furl::exe::detail {

u8* SymbolSink::finish(u8* at) const noexcept {
    u32 x = kStateMin;
    const u32* const intervals = intervals_.data();
    for (std::size_t i = size_; i-- > 0;) {
        const u32 low = intervals[i] & 0xFFFF;
        const u32 frequency = intervals[i] >> 16;
        if (x >= u64{frequency} << 17) {  // a symbol never needs more than one word
            store(at -= 2, static_cast<u16>(x));
            x >>= 16;
        }
        x = (x / frequency << kProbBits) + x % frequency + low;
    }
    store(at -= 4, x);
    return at;
}

}  // namespace furl::exe::detail
