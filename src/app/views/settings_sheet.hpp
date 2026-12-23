// Settings: every change takes effect at once, there is nothing to confirm.
#pragma once

#include "app/core/app.hpp"
#include "app/ui/dialog.hpp"

namespace furl::app {

[[nodiscard]] std::unique_ptr<Dialog> make_settings_sheet(App& app);

}  // namespace furl::app
