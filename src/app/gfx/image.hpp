// Writes pixels to PNG and ICO files.
#pragma once

#include <filesystem>
#include <span>

#include "app/gfx/device.hpp"

namespace furl::app {

HRESULT save_png(const Image& image, const std::filesystem::path& path);
HRESULT encode_png(const Image& image, std::vector<std::byte>& out);

// One icon file with every size given. 256 px is stored as PNG, the rest as plain bitmaps, which every
// version of Windows and every resource compiler reads.
HRESULT save_ico(std::span<const Image> sizes, const std::filesystem::path& path);

}  // namespace furl::app
