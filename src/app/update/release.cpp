#include "app/update/release.hpp"

#include <algorithm>

#include "app/base/json.hpp"
#include "app/update/trust.hpp"

namespace furl::app {
namespace {

constexpr std::size_t kSmall = std::size_t{2} << 20;        // answers that are only text
constexpr std::uint64_t kLargest = std::uint64_t{1} << 30;  // no installer of Furl will ever come near it

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

// Takes the marks of Markdown for bold and code out.
std::wstring plain(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '`') continue;
        if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '*') {
            ++i;
            continue;
        }
        out += s[i];
    }
    return from_utf8(out);
}

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

struct Asset {
    std::string name, url;
    std::uint64_t size = 0;
};
const Asset* find(const std::vector<Asset>& all, const std::string& name) {
    const auto it = std::ranges::find(all, name, &Asset::name);
    return it == all.end() ? nullptr : &*it;
}

// What is wrong with a manifest whose signature is right: it could still be the one of another release.
std::wstring flaw_of(const Json& manifest, const std::string& tag, const Version& version,
                     const Asset& installer) {
    const auto text = [&](std::string_view key) { return to_utf8(manifest[key].as_text()); };
    if (manifest["schemaVersion"].as_u64(0) != 1) return L"it has an unknown form";
    if (text("tag") != tag || Version::parse(text("version")) != version)
        return L"it belongs to another version";
    if (text("assetName") != kInstaller) return L"it belongs to another file";
    const std::string url =
        std::string(kProject) + "/releases/download/" + tag + "/" + std::string(kInstaller);
    if (text("downloadUrl") != url || installer.url != url)
        return L"the address is not the one of this project";
    const std::uint64_t size = manifest["sizeBytes"].as_u64(0);
    if (size == 0 || size > kLargest || size != installer.size) return L"the size is another one";
    const std::string sha = text("sha256");
    const bool digits =
        std::ranges::all_of(sha, [](char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); });
    if (sha.size() != 64 || !digits) return L"it has no checksum";
    return {};
}

}  // namespace

std::optional<Version> Version::parse(std::string_view text) {
    text = trimmed(text);
    if (!text.empty() && (text[0] == 'v' || text[0] == 'V')) text.remove_prefix(1);
    Version v;
    std::size_t count = 0;
    while (true) {
        const std::size_t end = std::min(text.find('.'), text.size());
        const std::string_view part = text.substr(0, end);
        if (count == v.parts.size() || part.empty() || part.size() > 9 ||
            !std::ranges::all_of(part, is_digit))
            return {};
        std::uint32_t n = 0;
        for (const char c : part) n = n * 10 + static_cast<std::uint32_t>(c - '0');
        v.parts[count++] = n;
        if (end == text.size()) break;
        text.remove_prefix(end + 1);
    }
    return count >= 2 ? std::optional(v) : std::nullopt;
}

std::wstring Version::text() const {
    std::wstring s =
        std::to_wstring(parts[0]) + L'.' + std::to_wstring(parts[1]) + L'.' + std::to_wstring(parts[2]);
    if (parts[3]) s += L'.' + std::to_wstring(parts[3]);
    return s;
}

std::vector<VersionNotes> notes_between(std::string_view changelog, const Version& current,
                                        const Version& newest) {
    std::vector<VersionNotes> out;
    bool wanted = false;
    while (!changelog.empty()) {
        const std::size_t end = std::min(changelog.find('\n'), changelog.size());
        const std::string_view line = changelog.substr(0, end), text = trimmed(line);
        changelog.remove_prefix(std::min(end + 1, changelog.size()));
        if (line.starts_with("## ")) {
            const std::string_view title = trimmed(line.substr(3));
            const auto version = Version::parse(title.substr(0, std::min(title.find(' '), title.size())));
            wanted = version && *version > current && *version <= newest;
            if (wanted) out.push_back({*version, {}});
            continue;
        }
        if (!wanted || text.empty() || text[0] == '#') continue;
        auto& items = out.back().items;
        if (line.starts_with("- "))
            items.push_back(plain(trimmed(line.substr(2))));
        else if (line[0] == ' ' && !items.empty())
            items.back() += L' ' + plain(text);
        else
            items.push_back(plain(text));
    }
    std::ranges::stable_sort(out, std::greater{}, &VersionNotes::version);
    return out;
}

Release newest_release(Web& web, const Version& current, std::string_view public_key) {
    Release r;
    const auto refuse = [&](Release::Verdict verdict, std::wstring why) {
        r.verdict = verdict;
        r.message = std::move(why);
        return r;
    };
    using enum Release::Verdict;
    const std::string project(kProject.substr(kProject.find(".com/") + 5));
    const Answer answer = web.get("https://api.github.com/repos/" + project + "/releases/latest", kSmall);
    if (answer.status == 404) return refuse(nothing_newer, {});  // no release so far
    if (answer.status == 403 || answer.status == 429)
        return refuse(unknown, L"GitHub does not answer that many questions. Try again in an hour.");
    if (!answer.good() || !answer.error.empty())
        return refuse(unknown, answer.error.empty() ? L"GitHub does not answer (error " +
                                                          std::to_wstring(answer.status) + L")."
                                                    : answer.error);
    const auto json = Json::parse(answer.body);
    const std::string tag = json ? to_utf8((*json)["tag_name"].as_text()) : std::string();
    const auto version = Version::parse(tag);
    if (!version) return refuse(unknown, L"GitHub's answer makes no sense.");
    r.version = *version;
    if (r.version <= current) return refuse(nothing_newer, {});

    std::vector<Asset> assets;
    for (const Json& a : (*json)["assets"].items())
        assets.push_back({to_utf8(a["name"].as_text()), to_utf8(a["browser_download_url"].as_text()),
                          a["size"].as_u64(0)});
    const std::string name(kInstaller);
    const Asset *const installer = find(assets, name),
                       *const manifest = find(assets, name + ".manifest.json"),
                       *const signature = find(assets, name + ".manifest.sig");
    const std::wstring there = L"Furl " + r.version.text() + L" is there, but ";
    if (!installer || !manifest || !signature)
        return refuse(doubtful, there + L"it cannot be checked. Look at the download page.");
    const Answer body = web.get(manifest->url, kSmall), sign = web.get(signature->url, kSmall);
    for (const Answer* const a : {&body, &sign})
        if (!a->good() || !a->error.empty())
            return refuse(unknown, a->error.empty() ? L"GitHub does not answer (error " +
                                                          std::to_wstring(a->status) + L")."
                                                    : a->error);
    // not a single value counts before this
    if (!is_signed(body.body, sign.body, public_key))
        return refuse(doubtful, there + L"its signature is not right. Do not install it.");
    const auto facts = Json::parse(body.body);
    if (const std::wstring flaw = facts ? flaw_of(*facts, tag, r.version, *installer) : L"it cannot be read";
        !flaw.empty())
        return refuse(doubtful, there + L"something about it is not right: " + flaw + L".");
    r.url = installer->url;
    r.size = installer->size;
    r.sha256 = to_utf8((*facts)["sha256"].as_text());
    const Answer changes =
        web.get("https://raw.githubusercontent.com/" + project + "/" + tag + "/CHANGELOG.md", kSmall);
    if (changes.good() && changes.error.empty()) r.notes = notes_between(changes.body, current, r.version);
    return refuse(good, {});
}

}  // namespace furl::app
