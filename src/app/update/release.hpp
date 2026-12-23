// Reads the newest release on GitHub and decides whether it can be offered.
#pragma once

#include "app/update/updates.hpp"
#include "app/update/web.hpp"

namespace furl::app {

struct Release {
    enum class Verdict : std::uint8_t {
        nothing_newer,
        good,      // newer, and everything about it is right
        doubtful,  // newer, but not offered, see `message`
        unknown    // nobody can tell, see `message`
    };
    Verdict verdict = Verdict::unknown;
    std::wstring message;
    Version version;
    // Of the installer, all of them from the signed manifest.
    std::string url, sha256;
    std::uint64_t size = 0;
    std::vector<VersionNotes> notes;  // only text to read: not signed, and it may be missing
};

[[nodiscard]] Release newest_release(Web& web, const Version& current, std::string_view public_key);

// What a CHANGELOG.md says about the versions after `current` up to `newest`, newest first: "## 1.2.0" begins
// a version,
// "- " an item, and an indented line goes on with the one above.
[[nodiscard]] std::vector<VersionNotes> notes_between(std::string_view changelog, const Version& current,
                                                      const Version& newest);

inline constexpr std::string_view kProject = "https://github.com/rockenrooster/Furl";
inline constexpr std::string_view kInstaller = "Furl-Setup.exe";

}  // namespace furl::app
