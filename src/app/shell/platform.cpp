#include "app/shell/platform.hpp"

#include <iterator>

#include "furl/furl.hpp"

namespace furl::app {
namespace fs = std::filesystem;
namespace {

fs::path path_of(IShellItem* item) {
    PWSTR text = nullptr;
    fs::path out;
    if (item && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &text))) out = text;
    CoTaskMemFree(text);
    return out;
}

struct Picker {
    ComPtr<IFileOpenDialog> dialog;

    Picker(const wchar_t* title, const wchar_t* ok, FILEOPENDIALOGOPTIONS options) {
        if (FAILED(
                CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
            return;
        FILEOPENDIALOGOPTIONS defaults = 0;
        dialog->GetOptions(&defaults);
        dialog->SetOptions(defaults | options | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(title);
        if (ok) dialog->SetOkButtonLabel(ok);
    }
    void start_in(const fs::path& folder) const {
        ComPtr<IShellItem> item;
        if (dialog && !folder.empty() &&
            SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&item))))
            dialog->SetFolder(item.Get());
    }
    [[nodiscard]] std::vector<fs::path> run(HWND owner) const {
        std::vector<fs::path> out;
        ComPtr<IShellItemArray> items;
        if (!dialog || FAILED(dialog->Show(owner)) || FAILED(dialog->GetResults(&items))) return out;
        DWORD count = 0;
        items->GetCount(&count);
        for (DWORD i = 0; i < count; ++i) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(items->GetItemAt(i, &item)))
                if (auto path = path_of(item.Get()); !path.empty()) out.push_back(std::move(path));
        }
        return out;
    }
};

DWORD user_dword(const wchar_t* key, const wchar_t* name, DWORD fallback) {
    DWORD value = 0, size = sizeof value;
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size) ==
                   ERROR_SUCCESS
               ? value
               : fallback;
}

constexpr const wchar_t* kPersonalize = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

}  // namespace

std::vector<fs::path> pick_files(HWND owner) {
    return Picker(L"Add files", L"Add", FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST).run(owner);
}

std::vector<fs::path> pick_folders(HWND owner) {
    return Picker(L"Add folders", L"Add", FOS_ALLOWMULTISELECT | FOS_PICKFOLDERS).run(owner);
}

fs::path pick_folder(HWND owner, std::wstring_view title, const fs::path& start) {
    const Picker picker(std::wstring(title).c_str(), L"Select folder", FOS_PICKFOLDERS);
    picker.start_in(start);
    auto picked = picker.run(owner);
    return picked.empty() ? fs::path() : std::move(picked.front());
}

std::wstring archive_patterns() {
    std::wstring out;
    const auto all = archive_extensions();
    for (const auto extension : all) {
        // "*.gz" finds "a.tar.gz" as well.
        if (std::ranges::any_of(all, [&](std::wstring_view other) {
                return other.size() < extension.size() && extension.ends_with(other);
            }))
            continue;
        if (!out.empty()) out += L';';
        out += L'*', out += extension;
    }
    return out;
}

fs::path pick_archive(HWND owner) {
    const Picker picker(L"Open archive", nullptr, FOS_FILEMUSTEXIST);
    const auto patterns = archive_patterns();
    const COMDLG_FILTERSPEC types[] = {{L"Archives", patterns.c_str()}, {L"All files", L"*.*"}};
    if (picker.dialog) picker.dialog->SetFileTypes(static_cast<UINT>(std::size(types)), types);
    auto picked = picker.run(owner);
    return picked.empty() ? fs::path() : std::move(picked.front());
}

void reveal_in_explorer(HWND owner, const fs::path& path) {
    std::error_code error;
    if (fs::is_directory(path, error)) {
        ShellExecuteW(owner, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr))) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
    }
}

bool open_with_windows(HWND owner, const fs::path& file) {
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.hwnd = owner;
    info.lpFile = file.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info)) return true;
    if (GetLastError() == ERROR_CANCELLED) return true;
    const OPENASINFO choose{file.c_str(), nullptr, OAIF_EXEC | OAIF_ALLOW_REGISTRATION};
    const HRESULT hr = SHOpenWithDialog(owner, &choose);
    return SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

void open_in_browser(HWND owner, const std::wstring& page) {
    // Windows would start a program just as readily.
    if (page.starts_with(L"https://"))
        ShellExecuteW(owner, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::wstring clipboard_text(HWND owner) {
    std::wstring out;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(owner)) return out;
    if (const HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* text = static_cast<const wchar_t*>(GlobalLock(data))) {
            out.assign(text, wcsnlen(text, GlobalSize(data) / sizeof(wchar_t)));
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return out;
}

void set_clipboard_text(HWND owner, std::wstring_view text) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    if (const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
        if (auto* to = static_cast<wchar_t*>(GlobalLock(memory))) {
            std::ranges::copy(text, to);
            to[text.size()] = 0;
            GlobalUnlock(memory);
        }
        if (!SetClipboardData(CF_UNICODETEXT, memory)) GlobalFree(memory);
    }
    CloseClipboard();
}

bool system_uses_dark() {
    return user_dword(kPersonalize, L"AppsUseLightTheme", 1) == 0;
}
bool system_transparency() {
    return user_dword(kPersonalize, L"EnableTransparency", 1) != 0;
}

bool system_high_contrast() {
    HIGHCONTRASTW info{};
    info.cbSize = sizeof info;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof info, &info, 0) &&
           info.dwFlags & HCF_HIGHCONTRASTON;
}

bool system_animations() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    return on != FALSE;
}

std::wstring own_path() {
    std::wstring path(1024, 0);
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

}  // namespace furl::app
