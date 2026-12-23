// What the app remembers between runs: %LOCALAPPDATA%\Furl\settings.json.
#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <vector>

#include "app/gfx/roll.hpp"
#include "app/shell/explorer.hpp"
#include "furl/furl.hpp"

namespace furl::app {

enum class ThemeChoice : std::uint8_t { system, light, dark };

struct Recent {
    std::filesystem::path path;
    std::uint64_t size = 0;  // unpacked
    std::uint64_t packed = 0;
    std::uint64_t opened = 0;  // FILETIME
    Stripes stripes;           // so the roll can be drawn without opening the archive
};

struct WindowPlace {
    int x = 0, y = 0, w = 0, h = 0;  // pixels, normal position; w == 0 means never saved
    bool maximized = false;
};

struct Settings {
    static constexpr std::size_t kMaxRecent = 8;

    ThemeChoice theme = ThemeChoice::system;
    Level level = Level::balanced;
    Format format = Format::furl;  // of new archives: what was used last
    bool beside = true;            // new archives go next to the files...
    std::filesystem::path folder;  // ...or here
    unsigned threads = 0;          // 0 = all cores
    WindowPlace window;
    std::vector<float> columns;  // widths in the archive list, empty = defaults
    int sort_column = 0;
    bool sort_descending = false;
    std::vector<Recent> recent;  // newest first
    ExplorerState explorer;
    bool look_for_updates = true;       // when Furl starts, once a day
    std::uint64_t updates_checked = 0;  // FILETIME of the last time

    // Whether it is time to look again.
    [[nodiscard]] bool updates_due(std::uint64_t now) const;

    void remember(Recent item);  // moves it to the front
    void forget(const std::filesystem::path& path);

    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] static Settings from_json(std::string_view text);  // falls back to defaults piece by piece

    [[nodiscard]] static std::filesystem::path default_file();
    [[nodiscard]] static Settings load(const std::filesystem::path& file);
    bool save(const std::filesystem::path& file) const;  // atomically
};

// For the installer: switches the right-click entries on, for archives of all kinds. Returns whether they are
// there and written down.
bool add_to_menu(RegistryStore& store, const std::filesystem::path& settings_file, const std::wstring& exe);

// For the uninstaller: takes back what the Explorer switches have written, as switching them off does.
// Returns whether there was anything.
bool clean_up(RegistryStore& store, const std::filesystem::path& settings_file);

}  // namespace furl::app
