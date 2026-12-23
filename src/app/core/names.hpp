// Comparing and searching file names the way people expect: "file2" before "file10", case and accents
// ignored. Fast enough for a million names; safe to call from any thread.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace furl::app {

[[nodiscard]] wchar_t fold(wchar_t ch);  // lower case without accents
[[nodiscard]] int compare_names(std::wstring_view a, std::wstring_view b);

// The name as it is safe to show. Invisible characters that turn the writing direction around can make
// "gpj.exe" read as "exe.jpg"; they and control characters are shown as a mark instead.
[[nodiscard]] std::wstring visible_name(std::wstring_view name);

// The name of an archive without what tells that it is one: "a.tar.gz" becomes "a". Any other name loses
// what follows its last dot.
[[nodiscard]] std::wstring bare_name(std::wstring_view file);
// What the folder for the contents of an archive is called. It goes beside the archive, so it cannot have the
// same name.
[[nodiscard]] std::wstring folder_name(std::wstring_view file);

// Leading characters packed into one integer, so most comparisons in a big sort never touch the strings.
// Equal keys say nothing; different keys order the same way compare_names() does.
[[nodiscard]] std::uint64_t name_key(std::wstring_view name);

// What was typed into the search field. Several words must all match; * and ? are wildcards for the whole
// name; a slash makes a word match against the path instead of the name.
class Query {
  public:
    explicit Query(std::wstring_view text);
    [[nodiscard]] bool empty() const { return words_.empty(); }
    [[nodiscard]] bool matches(std::wstring_view path, std::size_t name_at) const;
    // Where the first plain word occurs in `name`, for highlighting. {0, 0} when nowhere.
    [[nodiscard]] std::pair<std::size_t, std::size_t> highlight(std::wstring_view name) const;

  private:
    struct Word {
        std::wstring text;  // folded
        bool wildcard = false, path = false;
    };
    std::vector<Word> words_;
};

}  // namespace furl::app
