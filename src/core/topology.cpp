#include "core/topology.hpp"

#include <windows.h>

namespace furl {
namespace {

// The processors this program is limited to, all of them in the same group, or 0 if there is no limit.
[[nodiscard]] u64 limit() noexcept {
    DWORD_PTR ours = 0, all = 0;
    return GetProcessAffinityMask(GetCurrentProcess(), &ours, &all) && ours != all ? ours : 0;
}

}  // namespace

unsigned processor_count() noexcept {
    const u64 limited = limit();
    return std::max(1u, limited ? static_cast<unsigned>(std::popcount(limited))
                                : static_cast<unsigned>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
}

const std::vector<CacheGroup>& cache_groups() {
    static const std::vector<CacheGroup> groups = [] {
        std::vector<CacheGroup> out;
        const u64 limited = limit();
        USHORT count = 1, own = 0;
        if (limited) GetProcessGroupAffinity(GetCurrentProcess(), &count, &own);
        DWORD size = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &size);
        std::vector<std::byte> buffer(size);
        if (size && GetLogicalProcessorInformationEx(
                        RelationCache,
                        reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &size)) {
            for (DWORD at = 0; at < size;) {
                const auto* i =
                    reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
                at += i->Size;
                const CACHE_RELATIONSHIP& c = i->Cache;
                if (c.Level != 3 || c.Type == CacheInstruction) continue;
                const u64 mask = !limited                   ? c.GroupMask.Mask
                                 : c.GroupMask.Group == own ? c.GroupMask.Mask & limited
                                                            : 0;
                if (mask)
                    out.push_back(
                        {c.GroupMask.Group, mask, static_cast<unsigned>(std::popcount(mask)), c.CacheSize});
            }
        }
        if (out.empty()) {
            SYSTEM_INFO s;
            GetSystemInfo(&s);
            out.push_back(
                {own, limited ? limited : s.dwActiveProcessorMask, processor_count(), usize{8} << 20});
        }
        return out;
    }();
    return groups;
}

StayNear::StayNear(const CacheGroup& g) noexcept {
    GROUP_AFFINITY want{}, old{};
    want.Group = g.group;
    want.Mask = g.mask;
    if (SetThreadGroupAffinity(GetCurrentThread(), &want, &old)) {
        old_mask_ = old.Mask;
        old_group_ = old.Group;
        changed_ = true;
    }
}

StayNear::~StayNear() {
    if (!changed_) return;
    GROUP_AFFINITY old{};
    old.Group = old_group_;
    old.Mask = old_mask_;
    SetThreadGroupAffinity(GetCurrentThread(), &old, nullptr);
}

}  // namespace furl
