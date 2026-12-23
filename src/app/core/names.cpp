#include "app/core/names.hpp"

#include <array>
#include <memory>

#include "app/base/win.hpp"
#include "furl/furl.hpp"

namespace furl::app {
namespace {

constexpr std::size_t kUnits = 0x10000;

// One table lookup per character instead of a call into the system for each comparison.
std::unique_ptr<std::array<wchar_t, kUnits>> make_fold_table() {
    auto table = std::make_unique<std::array<wchar_t, kUnits>>();
    for (std::size_t i = 0; i < kUnits; ++i) (*table)[i] = static_cast<wchar_t>(i);
    const auto lower = [&](std::size_t from, std::size_t to) {
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, table->data() + from,
                      static_cast<int>(to - from), table->data() + from, static_cast<int>(to - from), nullptr,
                      nullptr, 0);
    };
    lower(1, 0xD800), lower(0xE000, kUnits);
    // Letters with accents in the Latin, Greek and Cyrillic blocks lose them.
    for (const auto [from, to] : {std::pair{0xC0, 0x530}, std::pair{0x1E00, 0x2000}}) {
        for (int i = from; i < to; ++i) {
            const auto ch = (*table)[static_cast<std::size_t>(i)];
            std::array<wchar_t, 8> parts{};
            const int n = FoldStringW(MAP_COMPOSITE, &ch, 1, parts.data(), static_cast<int>(parts.size()));
            if (n > 1 && parts[1] >= 0x300 && parts[1] < 0x370)
                (*table)[static_cast<std::size_t>(i)] = parts[0];
        }
    }
    return table;
}

const std::array<wchar_t, kUnits>& fold_table() {
    static const auto table = make_fold_table();
    return *table;
}

constexpr bool digit(wchar_t ch) {
    return ch >= L'0' && ch <= L'9';
}

// Both texts are folded already except `text`, which is folded on the way.
std::size_t find_folded(std::wstring_view text, std::wstring_view word) {
    const auto& table = fold_table();
    if (word.empty()) return 0;
    if (text.size() < word.size()) return text.npos;
    const wchar_t first = word[0];
    const std::size_t last = text.size() - word.size();
    for (std::size_t i = 0; i <= last; ++i) {
        if (table[text[i]] != first) continue;
        std::size_t k = 1;
        while (k < word.size() && table[text[i + k]] == word[k]) ++k;
        if (k == word.size()) return i;
    }
    return text.npos;
}

bool wildcard_match(std::wstring_view text, std::wstring_view pattern) {
    const auto& table = fold_table();
    std::size_t t = 0, p = 0, star = pattern.npos, resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == L'?' || pattern[p] == table[text[t]])) {
            ++t, ++p;
        } else if (p < pattern.size() && pattern[p] == L'*') {
            star = p++, resume = t;
        } else if (star != pattern.npos) {
            p = star + 1, t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == L'*') ++p;
    return p == pattern.size();
}

}  // namespace

wchar_t fold(wchar_t ch) {
    return fold_table()[ch];
}

int compare_names(std::wstring_view a, std::wstring_view b) {
    const auto& table = fold_table();
    std::size_t i = 0, k = 0;
    while (i < a.size() && k < b.size()) {
        if (digit(a[i]) && digit(b[k])) {
            // Compare runs of digits as numbers of any length: skip zeros, then the longer one is larger.
            std::size_t za = i, zb = k;
            while (za < a.size() && a[za] == L'0') ++za;
            while (zb < b.size() && b[zb] == L'0') ++zb;
            std::size_t ea = za, eb = zb;
            while (ea < a.size() && digit(a[ea])) ++ea;
            while (eb < b.size() && digit(b[eb])) ++eb;
            if (ea - za != eb - zb) return ea - za < eb - zb ? -1 : 1;
            for (; za < ea; ++za, ++zb)
                if (a[za] != b[zb]) return a[za] < b[zb] ? -1 : 1;
            i = ea, k = eb;
            continue;
        }
        const wchar_t x = table[a[i]], y = table[b[k]];
        if (x != y) return x < y ? -1 : 1;
        ++i, ++k;
    }
    if (i < a.size() || k < b.size()) return i < a.size() ? 1 : -1;
    const int tie = a.compare(b);  // same but for case or accents: any fixed order will do
    return tie < 0 ? -1 : tie > 0;
}

std::wstring visible_name(std::wstring_view name) {
    std::wstring out(name);
    for (auto& ch : out) {
        const bool turns =
            (ch >= 0x202A && ch <= 0x202E) || (ch >= 0x2066 && ch <= 0x2069) || ch == 0x200E || ch == 0x200F;
        if (turns || ch < 32 || ch == 127) ch = 0xFFFD;
    }
    return out;
}

std::wstring bare_name(std::wstring_view file) {
    if (const auto length = extension_length(file)) {
        file.remove_suffix(length);
    } else if (const auto dot = file.rfind(L'.'); dot != 0) {
        file = file.substr(0, dot);
    }
    return std::wstring(file);
}

std::wstring folder_name(std::wstring_view file) {
    auto name = bare_name(file);
    // Windows takes dots and spaces off the end of a name without saying so.
    while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
    if (name.empty()) return L"Archive";
    if (name == file) name += L" files";
    return name;
}

std::uint64_t name_key(std::wstring_view name) {
    const auto& table = fold_table();
    std::uint64_t key = 0;
    int left = 4;
    for (const wchar_t ch : name) {
        if (left == 0) break;
        if (digit(ch)) {
            // What follows compares as a number, which a prefix cannot express. All digits sort alike here.
            key = key << 16 | L'0';
            --left;
            break;
        }
        key = key << 16 | table[ch];
        --left;
    }
    return left == 4 ? 0 : key << (16 * left);
}

Query::Query(std::wstring_view text) {
    std::size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && text[at] == L' ') ++at;
        // Quotes keep words with spaces together.
        const bool quoted = at < text.size() && text[at] == L'"';
        if (quoted) ++at;
        const auto end = std::min(text.find(quoted ? L'"' : L' ', at), text.size());
        Word word;
        for (; at < end; ++at) {
            const wchar_t ch = text[at] == L'\\' ? L'/' : fold(text[at]);
            word.wildcard |= ch == L'*' || ch == L'?';
            word.path |= ch == L'/';
            word.text += ch;
        }
        if (quoted && at < text.size()) ++at;
        if (!word.text.empty()) words_.push_back(std::move(word));
    }
}

bool Query::matches(std::wstring_view path, std::size_t name_at) const {
    for (const auto& word : words_) {
        const auto text = word.path ? path : path.substr(name_at);
        if (word.wildcard ? !wildcard_match(text, word.text) : find_folded(text, word.text) == text.npos)
            return false;
    }
    return true;
}

std::pair<std::size_t, std::size_t> Query::highlight(std::wstring_view name) const {
    for (const auto& word : words_) {
        if (word.wildcard || word.path) continue;
        if (const auto at = find_folded(name, word.text); at != name.npos) return {at, word.text.size()};
    }
    return {0, 0};
}

}  // namespace furl::app
