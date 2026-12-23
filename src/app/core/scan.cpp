#include "app/core/scan.hpp"

#include <chrono>

#include "app/base/win.hpp"

namespace furl::app {
namespace fs = std::filesystem;
namespace {

struct FindCloser {
    void operator()(HANDLE h) const { FindClose(h); }
};
using FindHandle = std::unique_ptr<void, FindCloser>;

// "\\?\" lifts the 260 character limit for the plain Win32 calls.
std::wstring long_path(const fs::path& path) {
    const auto text = path.wstring();
    if (text.starts_with(L"\\\\?\\") || !path.is_absolute()) return text;
    if (text.starts_with(L"\\\\")) return L"\\\\?\\UNC" + text.substr(1);
    return L"\\\\?\\" + text;
}

// Calls `found` for everything directly inside a folder.
template <class F>
void each_in(const std::wstring& folder, F&& found) {
    WIN32_FIND_DATAW data{};
    const HANDLE raw = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &data,
                                        FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (raw == INVALID_HANDLE_VALUE) return;
    const FindHandle handle(raw);
    do {
        const std::wstring_view name = data.cFileName;
        if (name == L"." || name == L"..") continue;
        if (!found(data)) return;
    } while (FindNextFileW(raw, &data));
}

std::uint64_t size_of(const WIN32_FIND_DATAW& d) {
    return static_cast<std::uint64_t>(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
}

}  // namespace

void ScanTotals::add(const ScanTotals& o) {
    bytes += o.bytes, files += o.files, folders += o.folders;
    for (std::size_t i = 0; i < kKinds; ++i) kinds[i] += o.kinds[i];
}

ScanTotals scan(const fs::path& source, std::stop_token stop,
                const std::function<void(const ScanTotals&)>& news) {
    ScanTotals totals;
    StripeBuilder stripes;
    const auto count = [&](std::wstring_view name, std::uint64_t bytes) {
        const Kind kind = kind_of(name);
        ++totals.files;
        totals.bytes += bytes;
        totals.kinds[static_cast<std::size_t>(kind)] += bytes;
        stripes.add(kind, bytes);
    };

    WIN32_FILE_ATTRIBUTE_DATA info{};
    const auto root = long_path(source);
    if (!GetFileAttributesExW(root.c_str(), GetFileExInfoStandard, &info)) return totals;
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        count(source.filename().wstring(),
              static_cast<std::uint64_t>(info.nFileSizeHigh) << 32 | info.nFileSizeLow);
        totals.stripes = stripes.finish();
        return totals;
    }

    auto last_news = std::chrono::steady_clock::now();
    std::vector<std::wstring> open{root};
    ++totals.folders;
    while (!open.empty() && !stop.stop_requested()) {
        const auto folder = std::move(open.back());
        open.pop_back();
        each_in(folder, [&](const WIN32_FIND_DATAW& d) {
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // Junctions and links could lead in circles or out of the folder.
                if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return true;
                ++totals.folders;
                open.push_back(folder + L'\\' + d.cFileName);
            } else {
                count(d.cFileName, size_of(d));
            }
            return !stop.stop_requested();
        });
        if (const auto now = std::chrono::steady_clock::now();
            news && now - last_news > std::chrono::milliseconds(120)) {
            last_news = now;
            totals.stripes = stripes.finish();
            news(totals);
        }
    }
    totals.stripes = stripes.finish();
    return totals;
}

Stripes glance(std::span<const fs::path> paths) {
    StripeBuilder stripes;
    int budget = 400;  // names looked at in total
    for (const auto& path : paths) {
        if (--budget < 0) break;
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && attributes & FILE_ATTRIBUTE_DIRECTORY) {
            each_in(long_path(path), [&](const WIN32_FIND_DATAW& d) {
                if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    stripes.add(kind_of(d.cFileName), size_of(d) + 4096);
                return --budget > 0;
            });
        } else {
            stripes.add(kind_of(path.filename().wstring()), 65536);
        }
    }
    return stripes.finish(12);
}

}  // namespace furl::app
