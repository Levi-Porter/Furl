// Looks at files and folders on disk before they go into an archive: how many, how big, what kind.
#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>

#include "app/core/archive_model.hpp"

namespace furl::app {

struct ScanTotals {
    std::uint64_t bytes = 0;
    std::uint32_t files = 0, folders = 0;
    KindTotals kinds{};
    Stripes stripes;

    void add(const ScanTotals& o);  // everything but the stripes
};

// `news` hears about the running totals a few times a second. Stops early when asked to.
[[nodiscard]] ScanTotals scan(const std::filesystem::path& source, std::stop_token stop,
                              const std::function<void(const ScanTotals&)>& news = {});

// A guess from the names alone, quick enough to run while files are being dragged over the window.
[[nodiscard]] Stripes glance(std::span<const std::filesystem::path> paths);

}  // namespace furl::app
