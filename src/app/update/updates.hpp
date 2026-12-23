// New versions of Furl: finds them on GitHub, tells what is new in them, downloads and starts their
// installer.
//
// Nothing is trusted because of where it comes from. A release has a small manifest with the version, the
// size and the SHA-256 of its installer, and a signature of that manifest. Its key is only on the PC that
// makes the releases; the public half is in this program. Without a valid signature nothing is offered, and
// nothing is downloaded or installed that the user has not asked for.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace furl::app {

// Like 1.2 or 1.2.0.3. Parts that are missing are zero.
struct Version {
    std::array<std::uint32_t, 4> parts{};
    // Two to four numbers, with a "v" in front or without.
    [[nodiscard]] static std::optional<Version> parse(std::string_view text);
    [[nodiscard]] static Version current();
    [[nodiscard]] std::wstring text() const;  // at least three parts: "1.2.0"
    auto operator<=>(const Version&) const = default;
};

struct VersionNotes {
    Version version;
    std::vector<std::wstring> items;  // plain sentences
};

struct UpdateStatus {
    enum class Stage : std::uint8_t {
        unknown,  // nobody has looked yet
        checking,
        current,      // there is nothing newer
        available,    // `latest` can be had
        downloading,  // see `progress`
        ready,        // the installer is there and is what it should be: install() can start it
        failed        // see `message`
    };
    Stage stage = Stage::unknown;
    Version latest;                   // from Stage::current on
    std::vector<VersionNotes> notes;  // what is new since this version, newest first; may be empty
    double progress = 0;              // 0 to 1
    std::wstring message;             // one sentence for people when something failed
};

class Updates {
  public:
    virtual ~Updates() = default;
    [[nodiscard]] virtual UpdateStatus status() const = 0;
    // These return at once; what comes of it shows in status(). Not possible at the moment: nothing happens.
    virtual void check() = 0;
    virtual void download() = 0;
    virtual void cancel() = 0;  // the download
    // Looks at the installer once more and starts it. It closes Furl, puts the new version in its place and
    // starts it with "--updated". Returns whether that worked; if not, the status says why.
    [[nodiscard]] virtual bool install() = 0;
    // Whether this copy was put here by the installer. Others are not replaced: page() is where the new one
    // is.
    [[nodiscard]] virtual bool installed() const = 0;
    [[nodiscard]] virtual std::wstring page() const = 0;
};

// The real one. `changed` is called whenever the status is another one, from any thread.
[[nodiscard]] std::unique_ptr<Updates> make_updates(std::function<void()> changed);

}  // namespace furl::app
