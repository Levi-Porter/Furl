#include "app/shell/explorer.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <ranges>

#include "app/base/win.hpp"
#include "furl/furl.hpp"

namespace furl::app {
namespace {

// The names under which Windows knows .furl files, and archives of other kinds that are opened with Furl.
constexpr std::wstring_view kProgram = L"Furl.Archive", kOtherProgram = L"Furl.OtherArchive";

class UserClasses final : public RegistryStore {
  public:
    bool exists(const std::wstring& key) const override {
        HKEY handle = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, full(key).c_str(), 0, KEY_READ, &handle) != ERROR_SUCCESS)
            return false;
        RegCloseKey(handle);
        return true;
    }
    std::optional<std::wstring> read(const std::wstring& key, const std::wstring& name) const override {
        DWORD bytes = 0;
        const auto path = full(key);
        if (RegGetValueW(HKEY_CURRENT_USER, path.c_str(), name.empty() ? nullptr : name.c_str(),
                         RRF_RT_REG_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS)
            return std::nullopt;
        std::wstring data(bytes / sizeof(wchar_t), 0);
        if (RegGetValueW(HKEY_CURRENT_USER, path.c_str(), name.empty() ? nullptr : name.c_str(),
                         RRF_RT_REG_SZ, nullptr, data.data(), &bytes) != ERROR_SUCCESS)
            return std::nullopt;
        data.resize(bytes / sizeof(wchar_t));
        while (!data.empty() && data.back() == 0) data.pop_back();
        return data;
    }
    bool write(const RegistryValue& v) override {
        return RegSetKeyValueW(HKEY_CURRENT_USER, full(v.key).c_str(),
                               v.name.empty() ? nullptr : v.name.c_str(), REG_SZ, v.data.c_str(),
                               static_cast<DWORD>((v.data.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    }
    void erase(const std::wstring& key, const std::wstring& name) override {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, full(key).c_str(), name.empty() ? nullptr : name.c_str());
    }
    void prune(const std::wstring& key) override {
        HKEY handle = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, full(key).c_str(), 0, KEY_READ, &handle) != ERROR_SUCCESS)
            return;
        DWORD keys = 0, values = 0;
        const auto status = RegQueryInfoKeyW(handle, nullptr, nullptr, nullptr, &keys, nullptr, nullptr,
                                             &values, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(handle);
        if (status == ERROR_SUCCESS && !keys && !values)
            RegDeleteKeyExW(HKEY_CURRENT_USER, full(key).c_str(), 0, 0);
    }

  private:
    static std::wstring full(const std::wstring& key) { return L"Software\\Classes\\" + key; }
};

// Of all archives but Furl's own. Windows only looks at what follows the last dot.
std::vector<std::wstring> other_extensions() {
    std::vector<std::wstring> out;
    for (const auto extension : archive_extensions())
        if (extension != kExtension && extension.rfind(L'.') == 0) out.emplace_back(extension);
    return out;
}

}  // namespace

std::unique_ptr<RegistryStore> user_classes() {
    return std::make_unique<UserClasses>();
}

std::vector<RegistryValue> explorer_values(ExplorerPart part, const std::wstring& exe) {
    std::vector<RegistryValue> out;
    const auto verb = [&](const std::wstring& key, std::wstring_view text, std::wstring_view arguments,
                          bool many) {
        out.push_back({key, L"MUIVerb", std::wstring(text)});
        out.push_back({key, L"Icon", std::format(L"\"{}\",0", exe)});
        // All selected files at once; each arrives in its own process, which hands it to the first one.
        if (many) out.push_back({key, L"MultiSelectModel", L"Player"});
        out.push_back({key + L"\\command", L"", std::format(L"\"{}\" {} \"%1\"", exe, arguments)});
    };
    const auto program = [&](std::wstring_view id, std::wstring_view type) {
        const std::wstring key(id);
        out.push_back({key, L"", std::wstring(type)});
        out.push_back({key + L"\\DefaultIcon", L"", std::format(L"\"{}\",-2", exe)});
        out.push_back({key + L"\\shell\\open\\command", L"", std::format(L"\"{}\" \"%1\"", exe)});
    };
    const auto offer = [&](std::wstring_view extension, std::wstring_view id) {
        out.push_back({std::format(L"{}\\OpenWithProgids", extension), std::wstring(id), L""});
    };
    // Attached to the extension, so they show up whichever program opens these files.
    const auto shell_of = [](std::wstring_view extension) {
        return std::format(L"SystemFileAssociations\\{}\\shell\\", extension);
    };
    const auto extract = [&](std::wstring_view extension) {
        verb(shell_of(extension) + L"Furl.Extract1Here", L"Unfurl here", L"--extract-here", false);
        verb(shell_of(extension) + L"Furl.Extract2To", L"Unfurl to...", L"--extract", false);
    };
    switch (part) {
        case ExplorerPart::open_files:
            program(kProgram, L"Furl archive");
            offer(kExtension, kProgram);
            out.push_back({std::wstring(kExtension), L"", std::wstring(kProgram)});
            break;
        case ExplorerPart::menu:
            verb(L"*\\shell\\Furl.Create", L"Furl into an archive", L"--create", true);
            verb(L"Directory\\shell\\Furl.Create", L"Furl into an archive", L"--create", true);
            extract(kExtension);
            verb(shell_of(kExtension) + L"Furl.Extract3Test", L"Test archive", L"--test", false);
            break;
        case ExplorerPart::open_others:
            program(kOtherProgram, L"Archive");
            for (const auto& extension : other_extensions()) offer(extension, kOtherProgram);
            break;
        case ExplorerPart::menu_others:
            for (const auto& extension : other_extensions()) extract(extension);
            break;
    }
    return out;
}

ExplorerRecord explorer_add(RegistryStore& store, const std::vector<RegistryValue>& values) {
    ExplorerRecord record;
    for (const auto& v : values) {
        // Someone else's value stays; ours would not come back out cleanly.
        if (const auto there = store.read(v.key, v.name); there && *there != v.data) continue;
        for (std::size_t end = 0; end != v.key.npos;) {
            end = v.key.find(L'\\', end ? end + 1 : 0);
            const auto key = v.key.substr(0, end);
            if (!store.exists(key) && !std::ranges::contains(record.keys, key)) record.keys.push_back(key);
        }
        if (!store.write(v)) {
            explorer_remove(store, record);
            return {};
        }
        record.values.push_back(v);
    }
    return record;
}

void explorer_remove(RegistryStore& store, const ExplorerRecord& record) {
    for (const auto& v : record.values)
        if (store.read(v.key, v.name) == v.data) store.erase(v.key, v.name);
    for (const auto& key : record.keys | std::views::reverse) store.prune(key);
}

bool explorer_intact(const RegistryStore& store, const ExplorerRecord& record) {
    return !record.empty() && std::ranges::all_of(record.values, [&](const RegistryValue& v) {
        return store.read(v.key, v.name) == v.data;
    });
}

bool explorer_apply(RegistryStore& store, const ExplorerWish& wish, const std::wstring& exe,
                    ExplorerState& state) {
    struct Part {
        ExplorerPart id;
        bool on;
        ExplorerRecord& record;
    };
    const std::array parts = {
        Part{ExplorerPart::open_files, wish.open, state.open},
        Part{ExplorerPart::menu, wish.menu, state.menu},
        Part{ExplorerPart::open_others, wish.open && wish.others, state.open_others},
        Part{ExplorerPart::menu_others, wish.menu && wish.others, state.menu_others},
    };
    state.others = wish.others;
    // The last ones first: they may use a key that an earlier one made, and that has to be empty to go.
    for (const auto& part : parts | std::views::reverse) {
        if (part.on && explorer_intact(store, part.record)) continue;
        explorer_remove(store, part.record);
        part.record = {};
    }
    bool all = true;
    for (const auto& part : parts) {
        if (!part.on || !part.record.empty()) continue;
        part.record = explorer_add(store, explorer_values(part.id, exe));
        all = all && !part.record.empty();
    }
    return all;
}

void explorer_notify() {
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

}  // namespace furl::app
