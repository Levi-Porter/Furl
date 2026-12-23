#include "app/core/settings.hpp"

#include <fstream>
#include <iterator>

#include "app/base/json.hpp"
#include "app/base/win.hpp"

namespace furl::app {
namespace fs = std::filesystem;
namespace {

constexpr std::array<std::wstring_view, 3> kThemes = {L"system", L"light", L"dark"};
constexpr std::array<std::wstring_view, 4> kLevels = {L"store", L"fast", L"balanced", L"maximum"};

template <class E, std::size_t N>
E pick(const std::array<std::wstring_view, N>& names, const std::wstring& name, E fallback) {
    const auto it = std::ranges::find(names, name);
    return it == names.end() ? fallback : static_cast<E>(it - names.begin());
}

Json stripes_json(const Stripes& stripes) {
    Json::Array out;
    for (const auto& s : stripes) {
        out.emplace_back(Json::Array{Json(static_cast<int>(s.kind)),
                                     Json(std::round(static_cast<double>(s.share) * 10000) / 10000)});
    }
    return out;
}

Stripes stripes_from(const Json& json) {
    Stripes out;
    for (const auto& item : json.items()) {
        const auto& pair = item.items();
        if (pair.size() != 2) continue;
        const auto kind = pair[0].as_u64(kKinds);
        const auto share = static_cast<float>(pair[1].as_number(0));
        if (kind < kKinds && share > 0 && share <= 1 && out.size() < 64)
            out.push_back({static_cast<Kind>(kind), share});
    }
    return out;
}

// Times are written as text, because a number in JSON does not have enough digits.
std::uint64_t time_from(const Json& json) {
    std::uint64_t out = 0;
    for (const wchar_t ch : json.as_text())
        if (ch >= L'0' && ch <= L'9') out = out * 10 + static_cast<std::uint64_t>(ch - L'0');
    return out;
}

Json registry_json(const ExplorerRecord& record) {
    Json::Array values, keys;
    for (const auto& v : record.values)
        values.emplace_back(Json::Array{Json(v.key), Json(v.name), Json(v.data)});
    for (const auto& k : record.keys) keys.emplace_back(k);
    Json out;
    out.set("values", std::move(values)), out.set("keys", std::move(keys));
    return out;
}

ExplorerRecord registry_from(const Json& json) {
    ExplorerRecord out;
    for (const auto& item : json["values"].items())
        if (const auto& three = item.items(); three.size() == 3)
            out.values.push_back({three[0].as_text(), three[1].as_text(), three[2].as_text()});
    for (const auto& key : json["keys"].items())
        if (auto text = key.as_text(); !text.empty()) out.keys.push_back(std::move(text));
    return out;
}

bool same_path(const fs::path& a, const fs::path& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

}  // namespace

void Settings::remember(Recent item) {
    forget(item.path);
    recent.insert(recent.begin(), std::move(item));
    if (recent.size() > kMaxRecent) recent.resize(kMaxRecent);
}

void Settings::forget(const fs::path& path) {
    std::erase_if(recent, [&](const Recent& r) { return same_path(r.path, path); });
}

bool Settings::updates_due(std::uint64_t now) const {
    constexpr std::uint64_t kDay = 864'000'000'000ull;
    // A time in the future comes from a clock that was wrong; it must not put this off for years.
    return look_for_updates && (now < updates_checked || now - updates_checked >= kDay);
}

std::string Settings::to_json() const {
    Json out;
    out.set("theme", kThemes[static_cast<std::size_t>(theme)]);
    out.set("level", kLevels[static_cast<std::size_t>(level)]);
    if (const auto* info = find_format(format)) out.set("format", info->extension);
    out.set("besideFiles", beside);
    out.set("folder", folder.wstring());
    out.set("cores", static_cast<int>(threads));
    if (window.w > 0) {
        Json place;
        place.set("x", window.x), place.set("y", window.y), place.set("width", window.w),
            place.set("height", window.h);
        place.set("maximized", window.maximized);
        out.set("window", std::move(place));
    }
    Json::Array widths;
    for (const float w : columns) widths.emplace_back(static_cast<double>(w));
    out.set("columns", std::move(widths));
    out.set("sortColumn", sort_column);
    out.set("sortDescending", sort_descending);
    Json::Array list;
    for (const auto& r : recent) {
        Json item;
        item.set("path", r.path.wstring());
        item.set("size", r.size), item.set("packed", r.packed), item.set("opened", std::to_wstring(r.opened));
        item.set("roll", stripes_json(r.stripes));
        list.push_back(std::move(item));
    }
    out.set("recent", std::move(list));
    const auto record = [&](const char* name, const ExplorerRecord& r) {
        if (!r.empty()) out.set(name, registry_json(r));
    };
    record("explorerOpen", explorer.open), record("explorerMenu", explorer.menu);
    out.set("explorerOthers", explorer.others);
    record("explorerOpenOthers", explorer.open_others), record("explorerMenuOthers", explorer.menu_others);
    out.set("lookForUpdates", look_for_updates);
    out.set("updatesChecked", std::to_wstring(updates_checked));
    return out.dump();
}

Settings Settings::from_json(std::string_view text) {
    Settings s;
    const auto parsed = Json::parse(text);
    if (!parsed) return s;
    const Json& in = *parsed;
    s.theme = pick(kThemes, in["theme"].as_text(), s.theme);
    s.level = pick(kLevels, in["level"].as_text(), s.level);
    s.format = format_of(L"new" + in["format"].as_text()).value_or(s.format);
    s.beside = in["besideFiles"].as_bool(s.beside);
    s.folder = in["folder"].as_text();
    s.threads = static_cast<unsigned>(std::min<std::uint64_t>(in["cores"].as_u64(0), 1024));
    const auto& place = in["window"];
    const auto number = [&](std::string_view key) {
        return static_cast<int>(std::clamp(place[key].as_number(0), -1e6, 1e6));
    };
    s.window = {number("x"), number("y"), number("width"), number("height"),
                place["maximized"].as_bool(false)};
    for (const auto& w : in["columns"].items())
        s.columns.push_back(static_cast<float>(std::clamp(w.as_number(100), 40.0, 4000.0)));
    s.sort_column = static_cast<int>(in["sortColumn"].as_u64(0));
    s.sort_descending = in["sortDescending"].as_bool(false);
    for (const auto& item : in["recent"].items()) {
        Recent r{item["path"].as_text(), item["size"].as_u64(0), item["packed"].as_u64(0),
                 time_from(item["opened"]), stripes_from(item["roll"])};
        if (!r.path.empty() && s.recent.size() < kMaxRecent) s.recent.push_back(std::move(r));
    }
    s.explorer = {.open = registry_from(in["explorerOpen"]),
                  .menu = registry_from(in["explorerMenu"]),
                  .open_others = registry_from(in["explorerOpenOthers"]),
                  .menu_others = registry_from(in["explorerMenuOthers"]),
                  .others = in["explorerOthers"].as_bool(false)};
    s.look_for_updates = in["lookForUpdates"].as_bool(s.look_for_updates);
    s.updates_checked = time_from(in["updatesChecked"]);
    return s;
}

fs::path Settings::default_file() {
    PWSTR folder = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder))) out = folder;
    CoTaskMemFree(folder);
    return out.empty() ? out : out / L"Furl" / L"settings.json";
}

Settings Settings::load(const fs::path& file) {
    if (file.empty()) return {};
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    return from_json(text);
}

bool Settings::save(const fs::path& file) const {
    if (file.empty()) return false;
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    // Written beside the old file and swapped in, so a crash or a full disk cannot leave half a file.
    auto temporary = file;
    temporary += L".new";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        const auto text = to_json();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) return false;
    }
    return MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

bool add_to_menu(RegistryStore& store, const fs::path& settings_file, const std::wstring& exe) {
    auto s = Settings::load(settings_file);
    const bool open = !s.explorer.open.empty(), before = !s.explorer.menu.empty();
    const bool done = explorer_apply(store, {.open = open, .menu = true, .others = true}, exe, s.explorer);
    if (s.save(settings_file)) return done;
    // Nobody could take back what is not written down.
    if (!before) explorer_apply(store, {.open = open, .menu = false, .others = true}, exe, s.explorer);
    return false;
}

bool clean_up(RegistryStore& store, const fs::path& settings_file) {
    auto s = Settings::load(settings_file);
    const auto& e = s.explorer;
    if (e.open.empty() && e.menu.empty() && e.open_others.empty() && e.menu_others.empty()) return false;
    explorer_apply(store, {.open = false, .menu = false, .others = e.others}, {}, s.explorer);
    s.save(settings_file);
    return true;
}

}  // namespace furl::app
