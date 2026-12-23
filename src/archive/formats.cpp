// Kinds of archives and their names.
#include <array>

#include "furl/furl.hpp"

namespace furl {
namespace {

using namespace std::string_view_literals;

constexpr std::array kFormats{
    FormatInfo{Format::furl, L"Furl", L".furl", L"Small and quick, hides names behind the password", true,
               true, true},
    FormatInfo{Format::zip, L"ZIP", L".zip", L"Opens everywhere without any program", true, false, true},
    FormatInfo{Format::seven_zip, L"7z", L".7z", L"For people who use 7-Zip", true, true, false},
    FormatInfo{Format::tar_gz, L"TAR.GZ", L".tar.gz", L"Usual on Linux and macOS", false, false, false},
    FormatInfo{Format::tar_xz, L"TAR.XZ", L".tar.xz", L"For Linux, smaller but slower", false, false, false},
    FormatInfo{Format::tar_zst, L"TAR.ZST", L".tar.zst", L"For Linux, small and quick", false, false, false},
    FormatInfo{Format::tar_bz2, L"TAR.BZ2", L".tar.bz2", L"For older Linux systems", false, false, false},
    FormatInfo{Format::tar, L"TAR", L".tar", L"Only puts files together", false, false, false},
};

struct Extension {
    std::wstring_view text;
    Format format;
};
// Two at once come before the single ones they end with.
constexpr std::array kExtensions{
    Extension{L".furl", Format::furl},     Extension{L".zip", Format::zip},
    Extension{L".7z", Format::seven_zip},  Extension{L".rar", Format::other},
    Extension{L".tar.gz", Format::tar_gz}, Extension{L".tar.bz2", Format::tar_bz2},
    Extension{L".tar.xz", Format::tar_xz}, Extension{L".tar.zst", Format::tar_zst},
    Extension{L".tar.lz4", Format::other}, Extension{L".tar.lzma", Format::other},
    Extension{L".tar.lz", Format::other},  Extension{L".tar.z", Format::other},
    Extension{L".tar", Format::tar},       Extension{L".tgz", Format::tar_gz},
    Extension{L".tbz2", Format::tar_bz2},  Extension{L".tbz", Format::tar_bz2},
    Extension{L".txz", Format::tar_xz},    Extension{L".tzst", Format::tar_zst},
    Extension{L".gz", Format::other},      Extension{L".bz2", Format::other},
    Extension{L".xz", Format::other},      Extension{L".zst", Format::other},
    Extension{L".lz4", Format::other},     Extension{L".lzma", Format::other},
    Extension{L".lz", Format::other},      Extension{L".z", Format::other},
    Extension{L".iso", Format::other},     Extension{L".cab", Format::other},
    Extension{L".lzh", Format::other},     Extension{L".lha", Format::other},
    Extension{L".cpio", Format::other},    Extension{L".xar", Format::other},
    Extension{L".rpm", Format::other},     Extension{L".deb", Format::other},
    Extension{L".jar", Format::zip},       Extension{L".zipx", Format::other},
    Extension{L".wim", Format::other},     Extension{L".arj", Format::other},
    Extension{L".7z.001", Format::other},  Extension{L".zip.001", Format::other},
    Extension{L".nupkg", Format::zip},     Extension{L".vsix", Format::zip},
};
constexpr auto kNames = [] {
    std::array<std::wstring_view, kExtensions.size()> names;
    for (std::size_t i = 0; i < names.size(); ++i) names[i] = kExtensions[i].text;
    return names;
}();

[[nodiscard]] constexpr wchar_t lower(wchar_t c) noexcept {
    return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c;
}
// A name that is nothing but an extension does not count: that is a hidden file.
[[nodiscard]] const Extension* extension_of(std::wstring_view name) noexcept {
    for (const Extension& e : kExtensions) {
        if (name.size() <= e.text.size()) continue;
        const std::wstring_view end = name.substr(name.size() - e.text.size());
        bool same = true;
        for (std::size_t i = 0; i < end.size(); ++i) same = same && lower(end[i]) == e.text[i];
        if (same) return &e;
    }
    return nullptr;
}

}  // namespace

std::span<const FormatInfo> creatable_formats() noexcept {
    return kFormats;
}

const FormatInfo* find_format(Format format) noexcept {
    for (const FormatInfo& f : kFormats)
        if (f.format == format) return &f;
    return nullptr;
}

std::optional<Format> format_of(const fs::path& name) noexcept {
    const std::wstring& path = name.native();
    const Extension* const e = extension_of(std::wstring_view(path).substr(path.find_last_of(L"/\\") + 1));
    if (!e || e->format == Format::other) return {};
    return e->format;
}

std::size_t extension_length(std::wstring_view name) noexcept {
    const Extension* const e = extension_of(name.substr(name.find_last_of(L"/\\") + 1));
    return e ? e->text.size() : 0;
}

std::span<const std::wstring_view> archive_extensions() noexcept {
    return kNames;
}

}  // namespace furl
