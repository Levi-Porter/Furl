#include "archive/other/library.hpp"

#include <windows.h>

#include <optional>
#include <string_view>

#include "furl/furl.hpp"

namespace furl::archive::other {

const Library& Library::get() {
    // tried once; the library stays loaded
    static const std::optional<Library> library = []() -> std::optional<Library> {
        const HMODULE module = LoadLibraryExW(L"archiveint.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return {};
        Library l;
        bool complete = true;
        // older versions know fewer kinds, which is no reason to do without the others
#define FURL_FIND(name, result, arguments)                                                               \
    l.name = reinterpret_cast<decltype(l.name)>(reinterpret_cast<void*>(GetProcAddress(module, #name))); \
    complete = complete && (l.name || std::string_view(#name).contains("_support_") ||                   \
                            std::string_view(#name).contains("_add_filter_"));
        FURL_LIBARCHIVE(FURL_FIND)
#undef FURL_FIND
        if (!complete) return {};
        return l;
    }();
    if (!library)
        throw Error{Errc::unsupported, L"This version of Windows has no support for archives of this kind."};
    return *library;
}

}  // namespace furl::archive::other
