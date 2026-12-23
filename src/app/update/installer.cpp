#include "app/update/installer.hpp"

#include <windows.h>

#include <vector>

#include "app/update/trust.hpp"

namespace furl::app {
namespace {

// AppId in installer\Furl.iss. Never to be changed: another one would install a second copy beside the first.
constexpr const wchar_t* kEntry =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{E6A8C772-4A80-4EC4-AA5F-BCE8049E0667}_is1";
// It asks nothing and only shows how far it is, so that the moment between closing and opening is not a
// blank.
constexpr const wchar_t* kArguments = L" /SILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS";

std::wstring own_folder() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path.substr(0, path.rfind(L'\\') + 1);
}

// Windows lets nobody write to a program that is running.
bool command_is_running() {
    const HANDLE h = CreateFileW((own_folder() + L"furl.exe").c_str(), GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return false;
}

}  // namespace

bool is_installed_copy() {
    std::wstring there(32768, L'\0');
    DWORD size = static_cast<DWORD>(there.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kEntry, L"InstallLocation", RRF_RT_REG_SZ, nullptr, there.data(),
                     &size) != ERROR_SUCCESS)
        return false;
    there.resize(wcslen(there.c_str()));
    if (!there.ends_with(L'\\')) there += L'\\';
    return CompareStringOrdinal(there.c_str(), -1, own_folder().c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool start_installer(const std::filesystem::path& file, std::uint64_t size, std::string_view sha256,
                     std::wstring& why) {
    if (command_is_running()) {  // the installer would end it in the middle of its work
        why = L"The furl command is still working. Try again when it is done.";
        return false;
    }
    // As long as this handle is open nobody can write to the file or put another one in its place.
    const HANDLE h =
        CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        why = L"The installer is not there any more. Download it again.";
        return false;
    }
    Sha256 sha;
    std::uint64_t got = 0;
    std::vector<char> buffer(std::size_t{1} << 20);
    for (DWORD n = 0; ReadFile(h, buffer.data(), static_cast<DWORD>(buffer.size()), &n, nullptr) && n;
         got += n)
        sha.add({buffer.data(), n});
    bool started = false;
    if (got != size || sha.finish() != sha256) {
        why = L"The installer is not what it should be. Download it again.";
    } else {
        std::wstring command = L"\"" + file.wstring() + L"\"" + kArguments;
        STARTUPINFOW start{};
        start.cb = sizeof start;
        PROCESS_INFORMATION process{};
        started = CreateProcessW(file.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                 &start, &process) != FALSE;
        if (started) {
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        } else {
            why = L"Windows did not allow the installer to start.";
        }
    }
    CloseHandle(h);
    return started;
}

}  // namespace furl::app
