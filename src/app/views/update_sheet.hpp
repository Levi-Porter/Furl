// What is new in the next version of Furl, and the way to it.
#pragma once

#include "app/core/app.hpp"
#include "app/ui/dialog.hpp"

namespace furl::app {

[[nodiscard]] std::unique_ptr<Dialog> make_update_sheet(App& app);

// "Furl 1.1.0 is available": the same words wherever it is said.
[[nodiscard]] std::wstring available_text(const Version& version);

}  // namespace furl::app
