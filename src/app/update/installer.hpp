// The installer (installer\Furl.iss) as seen from the program.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "app/update/updates.hpp"
#include "app/update/web.hpp"

namespace furl::app {

// Whether this program is where the installer has put it.
[[nodiscard]] bool is_installed_copy();

// Checks size and SHA-256 once more, while nobody can change the file any more, and starts it. `why`: one
// sentence when that does not work.
[[nodiscard]] bool start_installer(const std::filesystem::path& file, std::uint64_t size,
                                   std::string_view sha256, std::wstring& why);

// make_updates() with everything exchangeable, for tests.
[[nodiscard]] std::unique_ptr<Updates> make_updates_with(std::unique_ptr<Web> web, std::string_view key,
                                                         Version current, std::filesystem::path folder,
                                                         std::function<void()> changed);

}  // namespace furl::app
