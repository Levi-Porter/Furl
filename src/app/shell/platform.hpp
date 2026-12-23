// Small wrappers around the parts of Windows the app talks to.
#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "app/base/win.hpp"

namespace furl::app {

[[nodiscard]] std::vector<std::filesystem::path> pick_files(HWND owner);
[[nodiscard]] std::vector<std::filesystem::path> pick_folders(HWND owner);
[[nodiscard]] std::filesystem::path pick_folder(HWND owner, std::wstring_view title,
                                                const std::filesystem::path& start);
[[nodiscard]] std::filesystem::path pick_archive(HWND owner);
[[nodiscard]] std::wstring archive_patterns();  // what that one shows at first: L"*.furl;*.zip;..."

void reveal_in_explorer(HWND owner, const std::filesystem::path& path);
[[nodiscard]] bool open_with_windows(HWND owner, const std::filesystem::path& file);
void open_in_browser(HWND owner, const std::wstring& page);

[[nodiscard]] std::wstring clipboard_text(HWND owner);
void set_clipboard_text(HWND owner, std::wstring_view text);

[[nodiscard]] bool system_uses_dark();  // the "app mode" colour setting
[[nodiscard]] bool system_high_contrast();
[[nodiscard]] bool system_transparency();  // transparency effects, needed for Mica
[[nodiscard]] bool system_animations();

[[nodiscard]] std::wstring own_path();  // of the running program

}  // namespace furl::app
